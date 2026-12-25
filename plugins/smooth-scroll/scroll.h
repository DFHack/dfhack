#pragma once

// The logic of smooth-scroll. It never touches the game, so it can be tested without it.
//
// The idea: DF's camera can only be on a whole tile, so when it scrolls, the map jumps from tile to
// tile. While a key is held, this plugin moves a virtual camera smoothly, keeps DF's camera on the
// next whole tile ahead of it, and draws what the virtual camera sees. The words used below:
//   map             all tiles of the level the player looks at
//   df_camera       DF's own camera (window_x and window_y): the top left tile of what DF draws;
//                   always whole numbers, such as 11
//   virtual_camera  our camera: the place on the map at the top left of what the player sees; can
//                   be fractional, such as 10.3, which is 0.3 of the way into tile 10. When
//                   nothing scrolls it is where DF's camera is
//   df_view         the part of the map that DF's camera sees, and that DF has the graphics of for
//                   this frame. DF does not support fractional tiles here: it always starts at a
//                   whole tile
//   virtual_view    the part of the map that the virtual camera sees, and that the player gets to
//                   see; the same size as df_view, but it can start partway into a tile
//   shift           how far from its normal place DF's picture is drawn, in whole pixels. This is
//                   how far the virtual camera is behind DF's camera: at most a tile along x and y
//   scroll          while a key is held: the virtual camera moves at a steady speed, and DF's
//                   camera is on the next whole tile ahead of it
//   catch up        after that: the virtual camera moves on to DF's camera and stops there
//   fill            DF writes the graphics of the tiles in df_view to its arrays
//   border          the tiles exactly one tile outside df_view; we keep graphics of them while the
//                   virtual camera is behind. The tiles that are in virtual_view, if only partly,
//                   but not in df_view are always border tiles
//   border tile without graphics
//                   a border tile in virtual_view that we have no graphics of; we have DF fill it
//
// For example, along x: in a scroll to the right the virtual camera is at 10.3, so DF's camera is
// at 11 and the virtual camera is 0.7 tiles behind. Say both views are 20 tiles wide.
// df_view is then tiles 11 to 30, and virtual_view is the last 0.7 of tile 10, tiles 11 to 29 and
// the first 0.3 of tile 30. So tile 10 is a border tile in virtual_view, and is drawn from the
// graphics we kept of it.
//
// In this file:
//   tile_start_px   where a tile starts, in pixels
//   df_view         which tiles are in it, in its border, and in the border and virtual_view
//   border_tiles    the graphics of the border tiles, and which of those tiles have none yet
//   held_keys       in which directions the player is scrolling now
//   virtual_camera  where the virtual camera is, and how it scrolls and catches up
//   minimap_redraw  when to have DF redraw the minimap during a scroll

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "df/coord2d.h"

namespace smooth_scroll {

// How fast a held scroll key moves the virtual camera, in tiles per second, unless
// `smooth-scroll speed` says otherwise.
constexpr float default_speed = 12;

// Each frame moves the virtual camera by its speed times the time since the frame before. After a
// hitch (DF saving, a slow frame) that would be a jump of many tiles, so a frame counts for at most
// this long: the virtual camera stands still with the game, then goes on from where it was.
constexpr uint32_t max_frame_ms = 100;

// Where tile n of a row starts, in pixels from the start of tile 0, the first one of df_view; for a
// column of tiles it works the same, from top to bottom. A tile is viewport_zoom_factor / 4 pixels
// wide: DF's normal zoom is 128, and a tile is then 32 pixels. At zoom 192 it is 48 pixels, so tile
// 2 starts at 96, and tile -1, just left of df_view, at -48.
//
// This must round the same way as DF does in update_viewport_tile: at zoom 101 a tile is 25.25
// pixels, and a tile we draw next to DF's would else overlap it or leave a gap.
inline int32_t tile_start_px(int32_t viewport_zoom_factor, int32_t n) {
    return viewport_zoom_factor * n / 4;
}

// A df_view: which part of the map DF's camera sees from one place. It always starts at a whole
// tile, so it cannot describe virtual_view, which can start partway into one.
struct df_view {
    df::coord2d df_camera;
    int32_t dim_x = 0, dim_y = 0; // how many columns and rows of tiles it has

    bool contains(df::coord2d tile) const {
        return tile.x >= df_camera.x && tile.x < df_camera.x + dim_x && tile.y >= df_camera.y && tile.y < df_camera.y + dim_y;
    }

    // Whether a map tile is in the border: exactly one tile outside this view, corners included.
    bool in_border(df::coord2d tile) const {
        return !contains(tile) &&
               tile.x >= df_camera.x - 1 && tile.x <= df_camera.x + dim_x &&
               tile.y >= df_camera.y - 1 && tile.y <= df_camera.y + dim_y;
    }

    // Calls visit(tile) for each map tile in the border.
    template <class Visit> void each_border_tile(Visit visit) const {
        for (int32_t x = -1; x <= dim_x; ++x) {
            visit(df_camera + df::coord2d(x, -1));
            visit(df_camera + df::coord2d(x, dim_y));
        }
        for (int32_t y = 0; y < dim_y; ++y) {
            visit(df_camera + df::coord2d(-1, y));
            visit(df_camera + df::coord2d(dim_x, y));
        }
    }

    // Calls visit(tile) for each border tile in virtual_view while DF's picture of this df_view is
    // drawn shifted by this many pixels: those on the left if it is shifted right, and so on. The
    // shift is never more than one tile, as the virtual camera is at most one tile behind.
    template <class Visit>
    void each_border_tile_in_virtual_view(DFHack::Coord2d<int32_t> shift, Visit visit) const {
        const int32_t column = shift.x > 0 ? -1 : dim_x;
        const int32_t row = shift.y > 0 ? -1 : dim_y;
        if (shift.x)
            for (int32_t y = 0; y < dim_y; ++y)
                visit(df_camera + df::coord2d(column, y));
        if (shift.y)
            for (int32_t x = 0; x < dim_x; ++x)
                visit(df_camera + df::coord2d(x, row));
        if (shift.x && shift.y)
            visit(df_camera + df::coord2d(column, row));
    }
};

// The graphics of the tiles in the border. A tile's graphics are the values that DF draws it from:
// its floor, item, creature and so on. Graphics is the type that holds them: tile_graphics in
// smooth-scroll.cpp, just a number in the unit test.
template <class Graphics> struct border_tiles {
    // DFHack has no std::hash for a coord2d, but calling one gives its hash.
    struct tile_hash {
        size_t operator()(df::coord2d tile) const { return tile(); }
    };

    std::unordered_map<df::coord2d, Graphics, tile_hash> graphics;

    // Updates the graphics after DF's camera moved: removes those of tiles that are not in the
    // new view's border, and adds those of tiles that are and that were in the old view.
    // copy(tile) must return the graphics of a map tile that was in the old view.
    template <class Copy>
    void update_graphics(const df_view &old_df_view, const df_view &new_df_view, Copy copy) {
        std::erase_if(graphics, [&](const auto &entry) {
            const auto &[tile, its_graphics] = entry;
            return !new_df_view.in_border(tile);
        });
        new_df_view.each_border_tile([&](df::coord2d tile) {
            if (old_df_view.contains(tile))
                graphics[tile] = copy(tile);
        });
    }

    // The border tiles in virtual_view that we have no graphics of. Call update_graphics first: it
    // adds the graphics of those that were in the old df_view.
    //
    // A diagonal scroll has such tiles: one for each tile it moves along x and one for each along
    // y. Say DF's camera goes from (10, 10) to (11, 11), and df_view is 20 by 20. Column 10
    // and row 10 are still partly in virtual_view, down to tile (10, 30) and across to tile
    // (30, 10). The old df_view ended at column 29 and row 29, so it had neither of those.
    // A straight scroll has them only while the virtual camera still catches up along the other
    // axis, or if it moves more than a whole df_view in one frame.
    //
    // shift is as in each_border_tile_in_virtual_view. The caller gets the graphics of these tiles
    // and adds them to graphics.
    std::vector<df::coord2d> tiles_without_graphics(DFHack::Coord2d<int32_t> shift, const df_view &df_view) const {
        std::vector<df::coord2d> tiles;
        df_view.each_border_tile_in_virtual_view(shift, [&](df::coord2d tile) {
            if (!graphics.contains(tile))
                tiles.push_back(tile);
        });
        return tiles;
    }
};

enum direction { up, down, left, right };

// SDL scancodes, named here so this file needs no SDL.
constexpr size_t scancode_a = 4, scancode_d = 7, scancode_s = 22, scancode_w = 26;
constexpr size_t first_modifier = 224, last_modifier = 231; // Ctrl, Shift, Alt, GUI

// In which directions the player is scrolling. DF tells us that a scroll key was pressed ("scroll
// left") but not when it is let go, and SDL tells us which keys on the keyboard go down and up but
// not what they are for. So this matches the two: when DF scrolls left, the key for left is the one
// that did so before, or else the one pressed last. The virtual camera then
// scrolls left until that key is up.
struct held_keys {
    // DF may get to a short tap only after the key is up again. So that the tap still scrolls, a
    // key can be matched for this many frames after it was let go.
    static constexpr int tap_counts_for_frames = 4;

    struct physical_key {
        bool is_down = false;
        uint32_t press_number = 0; // higher for a later press, 0 if it cannot be matched
        int frames_released = 0;
    };
    struct scroll_key {
        size_t code = 0; // the key that scrolls this way, 0 if none does now
        bool fast = false;          // DF's fast scroll (with Shift)
        bool has_moved_map = false; // for at least one frame
    };

    std::array<physical_key, 512> keyboard{}; // by scancode
    std::array<scroll_key, 4> scroll_keys{};  // by direction
    // The key we expect to scroll in each direction, to pick the right one when several are down.
    // At first these are DF's default keys. If the player uses another key, we learn it when it
    // scrolls with no other key down.
    std::array<size_t, 4> learned_codes{scancode_w, scancode_s, scancode_a, scancode_d};
    uint32_t press_count = 0; // gives each press its number

    // Call when a key on the keyboard goes down or up. DF never says that a key was let go, so this
    // is how we know when to stop scrolling. The press numbers tell which key was pressed last:
    // that is most likely the one DF scrolls for. While a key is held, SDL reports it again and
    // again; only the first report is a press.
    void key_event(size_t code, bool is_down) {
        if (code == 0 || code >= keyboard.size()) // 0: a key SDL cannot name
            return;
        auto &key = keyboard[code];
        if (is_down && !key.is_down)
            key.press_number = ++press_count;
        key.is_down = is_down;
        key.frames_released = 0;
    }

    // Ends the scroll of every key that is up, but not before it moved the virtual camera for one
    // frame, so that the shortest tap does something. Also stops matching keys that were let go
    // too long ago (see tap_counts_for_frames). Call once a frame, before speed_factor.
    void forget_released_keys() {
        for (auto &key : keyboard)
            if (!key.is_down && key.press_number && ++key.frames_released > tap_counts_for_frames)
                key.press_number = 0;
        for (auto &key : scroll_keys) {
            if (key.has_moved_map && !keyboard[key.code].is_down)
                key = {};
            key.has_moved_map = key.code != 0;
        }
    }

    // DF handled a scroll key: scroll in dir from now on, until the key is up. Returns false if no
    // key on the keyboard can have done it; then a script sent it, and nothing is held.
    bool start_scroll(direction dir, bool fast) {
        auto &key = scroll_keys[dir];
        if (!key.code)
            key.code = find_key_for(dir);
        key.fast = fast;
        return key.code != 0;
    }

    // DF got the scroll key for dir but did not move its camera: a menu used the key, or the
    // map ends there.
    void stop_scroll(direction dir) { scroll_keys[dir] = {}; }

    // How the held keys move the virtual camera along one axis, as a factor for the scroll
    // speed: 1 is forward (right or down), -1 backward, 0 not at all or both at once; 2 and -2 are
    // fast.
    int speed_factor(direction backward, direction forward) const {
        const auto factor = [this](direction dir) {
            const auto &key = scroll_keys[dir];
            return !key.code ? 0 : key.fast ? 2 : 1;
        };
        return factor(forward) - factor(backward);
    }

private:
    // Whether this key can be the one DF just scrolled for: pressed, not Shift or the like, and
    // not already scrolling in some direction.
    bool could_be_scroll_key(size_t code) const {
        const bool modifier = code >= first_modifier && code <= last_modifier;
        const bool taken = std::any_of(scroll_keys.begin(), scroll_keys.end(),
                                       [code](const auto &key) { return key.code == code; });
        return keyboard[code].press_number && !modifier && !taken;
    }

    // The key that scrolls in dir: the one we expect if it is down, else the one pressed last; 0 if
    // there is none. Learns the key only if no other key is down.
    size_t find_key_for(direction dir) {
        if (could_be_scroll_key(learned_codes[dir]))
            return learned_codes[dir];
        size_t latest = 0;
        int candidates = 0;
        for (size_t code = 1; code < keyboard.size(); ++code) {
            if (!could_be_scroll_key(code))
                continue;
            ++candidates;
            if (keyboard[code].press_number > keyboard[latest].press_number)
                latest = code;
        }
        const bool scrolling = std::any_of(scroll_keys.begin(), scroll_keys.end(),
                                           [](const auto &key) { return key.code != 0; });
        if (candidates == 1 && !scrolling)
            learned_codes[dir] = latest;
        return latest;
    }
};

// The virtual camera: where it is, and how it scrolls and catches up.
struct virtual_camera {
    DFHack::Coord2d<float> pos{0, 0};            // where it is, in tiles; can be fractional
    DFHack::Coord2d<float> last_key_speed{0, 0}; // the last key_speed (see move) that was not 0, along x and along y

    // Moves the virtual camera for elapsed_ms, and returns the new place for DF's camera.
    // While a key is held, DF's camera goes ahead. The virtual camera always moves towards it and
    // stops there, so after the key is let go it catches up.
    // For example, with both cameras at 10 and then D held for two frames, at 0.25 tiles a frame:
    //   key    df_camera   virtual_camera
    //   held   11          10.25
    //   held   11          10.5
    //   up     11          10.75
    //   up     11          11
    // key_speed is how fast the held keys scroll, in tiles per ms: below 0 for left or up, and 0
    // along an axis without a held key.
    // min_df_camera and max_df_camera are the lowest and highest places on the map that DF lets its
    // camera be. The first or last tile of the map is then in the middle of df_view. For example,
    // along x that is -12 and 179 for a map of 192 tiles and a df_view of 25.
    df::coord2d move(df::coord2d old_df_camera, DFHack::Coord2d<float> key_speed,
                     uint32_t elapsed_ms, df::coord2d min_df_camera, df::coord2d max_df_camera) {
        if (key_speed.x != 0)
            last_key_speed.x = key_speed.x;
        if (key_speed.y != 0)
            last_key_speed.y = key_speed.y;

        // How far the virtual camera may go in this frame. After the key is let go, it catches up at
        // the last speed.
        const DFHack::Coord2d<float> step(std::fabs(last_key_speed.x) * float(elapsed_ms),
                                          std::fabs(last_key_speed.y) * float(elapsed_ms));

        // First DF's camera goes ahead, if a key is held.
        const df::coord2d new_df_camera(
            tile_ahead(pos.x, key_speed.x, step.x, old_df_camera.x, min_df_camera.x, max_df_camera.x),
            tile_ahead(pos.y, key_speed.y, step.y, old_df_camera.y, min_df_camera.y, max_df_camera.y));

        // Then the virtual camera moves towards it, with or without a held key.
        pos = {move_towards(pos.x, new_df_camera.x, step.x), move_towards(pos.y, new_df_camera.y, step.y)};
        return new_df_camera;
    }

    // Where DF's camera goes along x or y. With a held key that is the next whole tile ahead of the
    // virtual camera, once that has moved by step. Without one, DF's camera stays where it is.
    static int32_t tile_ahead(float virtual_camera, float key_speed, float step,
                              int32_t old_df_camera, int32_t min_df_camera, int32_t max_df_camera) {
        if (key_speed == 0)
            return old_df_camera;
        const float ahead = key_speed > 0 ? std::ceil(virtual_camera + step) : std::floor(virtual_camera - step);
        // A script may have put DF's camera past its limits; jumping back would leave a gap.
        return std::clamp(int32_t(ahead), std::min(min_df_camera, old_df_camera), std::max(max_df_camera, old_df_camera));
    }

    // Goes along x or y towards a place, by at most step. For example, from 10.5 towards 11 with a
    // step of 0.25 gives 10.75.
    static float move_towards(float from, float to, float step) { return std::clamp(to, from - step, from + step); }

    // Puts the virtual camera at this place, without scrolling there.
    void jump_to(df::coord2d df_camera) { pos = {float(df_camera.x), float(df_camera.y)}; }

    // Whether the virtual camera is where DF's camera is.
    bool is_at(df::coord2d df_camera) const { return pos.x == df_camera.x && pos.y == df_camera.y; }

    // How far from its normal place DF's picture is drawn, in pixels. It rounds down like
    // tile_start_px: a shift of 26 pixels for a tile of 25.75 would leave a gap of a pixel at the
    // edge of virtual_view, as the border tile starts only 25 pixels before df_view.
    DFHack::Coord2d<int32_t> shift_px(df::coord2d df_camera, int32_t viewport_zoom_factor) const {
        const auto px = [viewport_zoom_factor](float tiles) {
            return int32_t(tiles * float(viewport_zoom_factor) / 4);
        };
        return {px(df_camera.x - pos.x), px(df_camera.y - pos.y)};
    }
};

// When to have DF redraw the minimap, which shows a box where DF's camera is. A redraw takes about
// 3 ms (measured under Wine), far more than the rest of the plugin, so doing it for every tile
// would slow the scroll down.
struct minimap_redraw {
    static constexpr uint32_t interval_ms = 200; // between two redraws during a scroll
    bool redraw_due = false; // DF's camera moved since the last redraw
    uint32_t last_redraw_ms = 0;

    // Whether DF should redraw the minimap now; if so, the caller has it do that. If DF's camera
    // moved since the last redraw, that is every interval_ms during a scroll and once more when it
    // ends, so that the box ends up in the right place. Call once a frame.
    bool should_redraw(bool df_camera_moved, bool scrolling, uint32_t now_ms) {
        redraw_due |= df_camera_moved;
        if (!redraw_due || (scrolling && now_ms - last_redraw_ms < interval_ms))
            return false;
        redraw_due = false;
        last_redraw_ms = now_ms;
        return true;
    }
};

} // namespace smooth_scroll
