#pragma once

// The scrolling logic of smooth-scroll. It never touches the game, so it can be tested without it.
//
// The idea: DF can only put its camera (window_x and window_y) on a whole tile, so by itself the
// map jumps from tile to tile. This plugin lets the camera go ahead and draws the map a little
// behind it, closer every frame, until the two meet. The words used below:
//   camera     where DF looks: always a whole tile
//   map        where the map is drawn on screen: anywhere between two tiles
//   lag        how far the map is still behind the camera, in tiles: less than 1 along x and y
//   view       the tiles the camera sees; DF knows how to draw these tiles and no others
//   border     the tiles just outside the view, as they looked when they were last in it; a corner
//              tile that never was in it is filled in specially
//
// Why a border: say the camera goes from tile 10 to 11 and the map is drawn at 10.3. The left
// edge of the screen still shows most of tile 10, but the view now starts at tile 11. So tile 10
// is drawn from the border.
//
// In this file:
//   tile_start_px   where a tile starts on screen
//   border_tiles    which tiles are in the border, and what to copy there when the camera moves
//   held_keys       in which directions the player is scrolling now
//   map_lag         how far the map is behind the camera along x or y, and catching up
//   drawn_map       the map as drawn on screen: its lag along x and y, and its border
//   minimap_redraw  how often DF redraws the minimap

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <numeric>
#include <optional>
#include <unordered_map>
#include <vector>

#include "df/coord2d.h"

namespace smooth_scroll {

// How fast a held camera key moves the map, in tiles per second, unless `smooth-scroll speed`
// says otherwise.
constexpr float default_speed = 12;

// Each frame moves the map by its speed times the time since the frame before. After a hitch (DF
// saving, a slow frame) that would be a jump of many tiles, so a frame counts for at most this
// long: the map stands still with the game, then goes on from where it was.
constexpr uint32_t max_frame_ms = 100;

// Where tile n of a row starts on screen, in pixels from the start of tile 0; for a column of tiles
// it works the same, from top to bottom. A tile is viewport_zoom_factor / 4 pixels wide: DF's
// normal zoom is 128, and a tile is then 32 pixels. At zoom 192 it is 48 pixels, so tile 2 starts
// at 96, and tile -1, just left of the view, at -48.
//
// This must round the same way as DF does in update_viewport_tile: at zoom 101 a tile is 25.25
// pixels, and a tile we draw next to DF's would else overlap it or leave a gap.
inline int32_t tile_start_px(int32_t viewport_zoom_factor, int32_t n) {
    return viewport_zoom_factor * n / 4;
}

// Calls visit(x, y) for each tile right next to a view of dim_x by dim_y tiles, corners included,
// counted from the view's top left tile.
template <class Visit> void each_tile_around_view(int32_t dim_x, int32_t dim_y, Visit visit) {
    for (int32_t x = -1; x <= dim_x; ++x) {
        visit(x, -1);
        visit(x, dim_y);
    }
    for (int32_t y = 0; y < dim_y; ++y) {
        visit(-1, y);
        visit(dim_x, y);
    }
}

// Which tiles are in the border, and where the picture of each is kept. The pictures themselves are
// in arrays that the caller has, with room for one picture per border tile.
//
// Those arrays have no order: a new tile gets any free index, and index_of_tile remembers which.
// Say tile (10, 15) gets index 7. Its picture stays at 7 until the tile is no longer next to the
// view; then 7 is free for another tile. So a camera move copies only the new tiles' pictures.
struct border_tiles {
    // A tile to copy from the view to the border. The pictures are in one-dimensional arrays, so a
    // single index says where a tile is:
    //   view_index    in DF's arrays: column by column, each from top to bottom. In a view of 20 by
    //                 20 tiles, the tile at x 2 and y 3 is at 2 * 20 + 3 = 43.
    //   border_index  in the caller's arrays: these have no order, see above.
    struct tile_copy {
        size_t view_index, border_index;
    };
    // Tells index_of_tile how to hash a tile, as DFHack has no std::hash for a coord2d. Calling a
    // coord2d gives its hash.
    struct tile_hash {
        size_t operator()(df::coord2d tile) const { return tile(); }
    };

    int32_t view_dim_x = 0, view_dim_y = 0;
    // Every tile that is in the border now, with the index of its picture in the caller's arrays.
    std::unordered_map<df::coord2d, size_t, tile_hash> index_of_tile;
    // The other indexes in those arrays: no tile uses them now, so a new tile can get one.
    std::vector<size_t> free_indexes;
    // What camera_moved returns. It is kept only to use its memory again for the next move.
    std::vector<tile_copy> tiles_to_copy;

    // How many tiles fit in the border: all those around the view, with the four corners. That is
    // enough, as the map is always less than a tile behind the camera.
    size_t capacity() const { return size_t(2 * (view_dim_x + view_dim_y) + 4); }

    // Empties the border and makes it fit a view of this many columns and rows. Emptying matters
    // when the level changes: the same x and y is then another tile, and the old picture must not
    // be used.
    void reset(int32_t dim_x, int32_t dim_y) {
        view_dim_x = dim_x;
        view_dim_y = dim_y;
        index_of_tile.clear();
        free_indexes.resize(capacity());
        std::iota(free_indexes.begin(), free_indexes.end(), size_t(0));
    }

    // The index of this tile's picture, if the tile is in the border.
    std::optional<size_t> find(df::coord2d tile) const {
        const auto found = index_of_tile.find(tile);
        if (found == index_of_tile.end())
            return std::nullopt;
        return found->second;
    }

    // Puts a tile in the border, and returns the index to put its picture at. The tile must be next
    // to the view, and remove_far_tiles must have run for that view, so that there is room.
    size_t add(df::coord2d tile) {
        const auto [entry, is_new] = index_of_tile.try_emplace(tile, 0);
        if (is_new) {
            entry->second = free_indexes.back();
            free_indexes.pop_back();
        }
        return entry->second;
    }

    // Removes the tiles that are not next to the view that has this top left tile.
    void remove_far_tiles(df::coord2d view) {
        std::erase_if(index_of_tile, [&](const auto &entry) {
            const df::coord2d tile = entry.first;
            const bool next_to_view = !in_view(view, tile) &&
                                      tile.x >= view.x - 1 && tile.x <= view.x + view_dim_x &&
                                      tile.y >= view.y - 1 && tile.y <= view.y + view_dim_y;
            if (!next_to_view)
                free_indexes.push_back(entry.second);
            return !next_to_view;
        });
    }

    // Whether a map tile is in the view that has this top left tile.
    bool in_view(df::coord2d view, df::coord2d tile) const {
        return tile.x >= view.x && tile.x < view.x + view_dim_x &&
               tile.y >= view.y && tile.y < view.y + view_dim_y;
    }

    // The camera moved: the top left tile of the view was old_view and is now new_view. Puts in
    // the border the tiles around the new view that were in the old view, and returns what the
    // caller must copy for that.
    const std::vector<tile_copy> &camera_moved(df::coord2d old_view, df::coord2d new_view) {
        remove_far_tiles(new_view);
        tiles_to_copy.clear();
        each_tile_around_view(view_dim_x, view_dim_y, [&](int32_t x, int32_t y) {
            const df::coord2d tile = new_view + df::coord2d(x, y);
            if (!in_view(old_view, tile))
                return;
            const int32_t index = (tile.x - old_view.x) * view_dim_y + tile.y - old_view.y;
            tiles_to_copy.push_back({size_t(index), add(tile)});
        });
        return tiles_to_copy;
    }
};

enum direction { up, down, left, right };

// SDL scancodes, named here so this file needs no SDL.
constexpr size_t scancode_a = 4, scancode_d = 7, scancode_s = 22, scancode_w = 26;
constexpr size_t first_modifier = 224, last_modifier = 231; // Ctrl, Shift, Alt, GUI

// In which directions the player is scrolling, and for how long. DF tells us that a camera key
// was pressed ("scroll left") but not when it is let go, and SDL tells us which keys on the
// keyboard go down and up but not what they are for. So this matches the two: when DF scrolls
// left, the key for left is the one that did so before, or else the one pressed last. The map
// then scrolls left until that key is up.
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
    // The key last seen to scroll in each direction, so it is found again when several are down.
    // Starts with DF's default keys; a player who changed them is learned from.
    std::array<size_t, 4> learned_codes{scancode_w, scancode_s, scancode_a, scancode_d};
    uint32_t press_count = 0; // gives each press its number

    // Call when a key on the keyboard goes down or up. DF never says that a key was let go, so this
    // is how we know when to stop scrolling. The press numbers tell which key was pressed last:
    // that is most likely the one DF scrolls for. SDL reports a key that is held down again and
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

    // Call once a frame, before speed_factor. Ends the scroll of every key that is up, but not
    // before it moved the map for one frame, so that the shortest tap does something.
    void next_frame() {
        for (auto &key : keyboard)
            if (!key.is_down && key.press_number && ++key.frames_released > tap_counts_for_frames)
                key.press_number = 0;
        for (auto &key : scroll_keys) {
            if (key.has_moved_map && !keyboard[key.code].is_down)
                key = {};
            key.has_moved_map = key.code != 0;
        }
    }

    // DF handled a camera key: scroll in dir from now on, until the key is up. Returns false if no
    // key on the keyboard can have done it; then a script sent it, and nothing is held.
    bool start_scroll(direction dir, bool fast) {
        auto &key = scroll_keys[dir];
        if (!key.code)
            key.code = find_key_for(dir);
        key.fast = fast;
        return key.code != 0;
    }

    // DF got the camera key for dir but did not move the camera (a menu used the key, say).
    void stop_scroll(direction dir) { scroll_keys[dir] = {}; }

    // How the held keys move the map along one axis, as a factor for the scroll speed: 1 is
    // forward (right or down), -1 backward, 0 not at all or both at once; 2 and -2 are fast.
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
    bool could_be_camera_key(size_t code) const {
        const bool modifier = code >= first_modifier && code <= last_modifier;
        const bool taken = std::any_of(scroll_keys.begin(), scroll_keys.end(),
                                       [code](const auto &key) { return key.code == code; });
        return keyboard[code].press_number && !modifier && !taken;
    }

    // The key that scrolls in dir: the one learned before if it is down, else the one pressed
    // last; 0 if there is none. Learns the key only if it is the one key down that it can be.
    size_t find_key_for(direction dir) {
        if (could_be_camera_key(learned_codes[dir]))
            return learned_codes[dir];
        size_t latest = 0;
        int candidates = 0;
        for (size_t code = 1; code < keyboard.size(); ++code) {
            if (!could_be_camera_key(code))
                continue;
            ++candidates;
            if (keyboard[code].press_number > keyboard[latest].press_number)
                latest = code;
        }
        if (candidates == 1)
            learned_codes[dir] = latest;
        return latest;
    }
};

// How far the map is behind the camera in one direction: there is one of these for x and one for y.
// For example, with the camera at tile 11 and the map drawn at 10.3 the lag is 0.7 tiles. Every
// frame the map moves a little closer to the camera, so the lag shrinks.
struct map_lag {
    float tiles = 0;          // camera minus map; below 0 if the camera went left or up
    float catch_up_speed = 0; // how fast the lag shrinks, in tiles per ms

    // No key is held: the map moves on towards the camera for elapsed_ms, and stops there.
    void catch_up(uint32_t elapsed_ms) {
        const float distance = std::min(catch_up_speed * float(elapsed_ms), std::fabs(tiles));
        tiles -= std::copysign(distance, tiles);
    }

    // A key is held: the map moves at velocity (in tiles per ms, below 0 for left or up, never 0)
    // for elapsed_ms, and the camera goes to the next whole tile ahead of it. It has to be ahead:
    // that makes DF fill in the tiles that are about to come into view. Returns the camera's new
    // place, which stays within min_camera..max_camera unless the camera was outside already.
    int32_t scroll(int32_t camera, float velocity, uint32_t elapsed_ms, int32_t min_camera,
                   int32_t max_camera) {
        // Rounding errors can put a map that is on tile 5 at 5.00001. Without a tolerance the
        // camera would then go on to tile 6.
        constexpr float tolerance = 1e-3f;
        const bool forward = velocity > 0;
        float map = float(camera) - tiles + velocity * float(elapsed_ms);
        const float next_tile = forward ? std::ceil(map - tolerance) : std::floor(map + tolerance);
        camera = std::clamp(int32_t(next_tile), std::min(min_camera, camera),
                            std::max(max_camera, camera));
        map = forward ? std::min(map, float(camera)) : std::max(map, float(camera));
        tiles = float(camera) - map;
        catch_up_speed = std::fabs(velocity);
        return camera;
    }
};

// The map as it is drawn on screen: how far it lags behind the camera along x and y, and the border
// that fills the edge of the screen which the lag uncovers.
struct drawn_map {
    map_lag lag_x, lag_y;
    border_tiles border;

    // The lag in pixels: how far from its normal place on screen the map must be drawn.
    DFHack::Coord2d<int32_t> shift_px(int32_t viewport_zoom_factor) const {
        const auto px = [viewport_zoom_factor](float lag) {
            return int32_t(std::lround(lag * float(viewport_zoom_factor) / 4));
        };
        return {px(lag_x.tiles), px(lag_y.tiles)};
    }

    // The map is drawn where the camera is.
    void jump_to_camera() { lag_x.tiles = lag_y.tiles = 0; }

    // Calls visit(x, y) for each tile next to the view that shows while the map is drawn shifted by
    // this many pixels: those on the left if it is shifted right, and so on. They are counted from
    // the view's top left tile. If the shift is a whole tile, some of them are just off the screen.
    template <class Visit>
    void each_uncovered_tile(DFHack::Coord2d<int32_t> shift, Visit visit) const {
        const int32_t dim_x = border.view_dim_x, dim_y = border.view_dim_y;
        each_tile_around_view(dim_x, dim_y, [&](int32_t x, int32_t y) {
            const bool hidden = (x < 0 && shift.x <= 0) || (x == dim_x && shift.x >= 0) ||
                                (y < 0 && shift.y <= 0) || (y == dim_y && shift.y >= 0);
            if (!hidden)
                visit(x, y);
        });
    }

    // The tiles from each_uncovered_tile that we have no picture of: they are not in the border,
    // nor were they in the last view (what leaves the view goes in the border). `last` and `camera`
    // are the top left tiles of the last view and the new one.
    //
    // Only a diagonal scroll has such tiles, two for each tile it moves. Say the camera goes from
    // (10, 10) to (11, 11) with a view of 20 by 20. Column 10 and row 10 still show at the left and
    // the top of the screen, down to tile (10, 30) and across to tile (30, 10). The last view ended
    // at column 29 and row 29, so it had neither of those two.
    //
    // The caller gets their pictures and adds them to the border; this makes room for them there.
    std::vector<df::coord2d> unknown_tiles(int32_t viewport_zoom_factor, df::coord2d last,
                                           df::coord2d camera) {
        std::vector<df::coord2d> unknown;
        each_uncovered_tile(shift_px(viewport_zoom_factor), [&](int32_t x, int32_t y) {
            const df::coord2d tile = camera + df::coord2d(x, y);
            if (!border.in_view(last, tile) && !border.find(tile))
                unknown.push_back(tile);
        });
        if (!unknown.empty())
            border.remove_far_tiles(camera);
        return unknown;
    }
};

// When to have DF redraw the minimap, which shows a box where the camera is. A redraw takes about
// 3 ms (measured under Wine), far more than the rest of the plugin, so doing it for every tile
// would slow the scroll down.
struct minimap_redraw {
    static constexpr uint32_t interval_ms = 200; // between two redraws during a scroll
    bool redraw_due = false; // the camera moved since the last redraw
    uint32_t last_redraw_ms = 0;

    // Call once a frame. Returns true if DF should redraw the minimap now: every interval_ms during
    // a scroll, and once more when it ends, so that the box ends up in the right place.
    bool next_frame(bool camera_moved, bool scrolling, uint32_t now_ms) {
        redraw_due |= camera_moved;
        if (!redraw_due || (scrolling && now_ms - last_redraw_ms < interval_ms))
            return false;
        redraw_due = false;
        last_redraw_ms = now_ms;
        return true;
    }
};

} // namespace smooth_scroll
