#pragma once

// The logic of smooth-scroll. It never touches the game, so it can be tested without it.
//
// The idea: DF's camera can only be on a whole tile, so when it scrolls, the map jumps from tile to
// tile. While a key is held, this plugin moves a virtual camera smoothly, keeps DF's camera on the
// whole tile that it is in, and draws DF's picture shifted by the rest. The words used below:
//   map             all tiles of the level the player looks at
//   df_camera       DF's own camera (window_x and window_y): the top left tile of what DF draws;
//                   always whole numbers, such as 10
//   virtual_camera  our camera: the place on the map at the top left of what the player sees; can
//                   be fractional, such as 10.3, which is 0.3 of the way into tile 10. DF's camera is
//                   then at 10. When nothing scrolls both are at the same place
//   shift           how far from its normal place DF's picture is drawn, in whole pixels: less than a
//                   tile, to the left and up, so never above 0
//   fill            DF writes the graphics of the tiles that its camera sees to its arrays
//   extra tile      DF's arrays have two columns and three rows more than fit in the window. The first shows on
//                   the right and at the bottom when the picture is shifted. The others never show, but DF only
//                   draws the head of a giant on the tile above it if the giant's own tile is in its arrays.
//                   What DF draws furthest from its own tile is the top of a wagon: one column and two rows away
//   scroll          while a key is held: the virtual camera moves at a steady speed
//   catch up        after that: the virtual camera moves on to the next whole tile and stops there
//
// For example, along x: in a scroll to the right the virtual camera is at 10.3, so DF's camera is at
// 10. Say 20 tiles fit in the window. DF then fills tiles 10 to 31, and its picture is drawn 0.3 tiles to
// the left. The player sees the last 0.7 of tile 10, tiles 11 to 29 and the first 0.3 of tile 30.
//
// In this file:
//   held_keys       in which directions the player is scrolling now
//   virtual_camera  where the virtual camera is, and how it scrolls and catches up
//   within_map, camera_that_shows  where DF lets its camera be, and where it puts that for an announcement
//   minimap_redraw  when to have DF redraw the minimap during a scroll

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "df/coord2d.h"

namespace smooth_scroll {

// How fast a held scroll key moves the virtual camera, in tiles per second, unless
// `smooth-scroll speed` says otherwise.
constexpr float default_speed = 12;

// Each frame moves the virtual camera by its speed times the time since the frame before. After a
// hitch (DF saving, a slow frame) that would be a jump of many tiles, so a frame counts for at most
// this long: the virtual camera stands still with the game, then goes on from where it was.
constexpr uint32_t max_frame_ms = 100;

// How many columns (x) and rows (y) of extra tiles DF's arrays have.
const df::coord2d extra_tiles(2, 3);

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
    DFHack::Coord2d<float> pos{0, 0};   // where it is, in tiles; can be fractional
    DFHack::Coord2d<float> speed{0, 0}; // of the last scroll along x and along y, in tiles per ms; below 0 for left or up
    df::coord2d target{0, 0};           // the whole tile that it moves to, and where it stops

    // Moves the virtual camera for elapsed_ms. While a key is held, its target goes ahead. It always
    // moves towards that and stops there, so after the key is let go it catches up.
    // For example, at 10 and then D held for two frames, at 0.25 tiles a frame:
    //   key    target   pos     df_camera
    //   held   11       10.25   10
    //   held   11       10.5    10
    //   up     11       10.75   10
    //   up     11       11      11
    // new_speed is how fast the held keys scroll, in tiles per ms: below 0 for left or up, and 0
    // along an axis without a held key.
    // min_df_camera and max_df_camera are the lowest and highest places on the map that DF lets its
    // camera be. About half of the window is then off the map. For example, along x that is -12 and
    // 179 for a map of 192 tiles and a window that 25 tiles fit in.
    void move(DFHack::Coord2d<float> new_speed, uint32_t elapsed_ms, df::coord2d min_df_camera, df::coord2d max_df_camera) {
        if (new_speed.x != 0)
            speed.x = new_speed.x;
        if (new_speed.y != 0)
            speed.y = new_speed.y;

        // How far the virtual camera may go in this frame. After the key is let go, it catches up at
        // the same speed.
        const DFHack::Coord2d<float> step(std::fabs(speed.x) * float(elapsed_ms),
                                          std::fabs(speed.y) * float(elapsed_ms));

        target.x = tile_ahead(pos.x, new_speed.x, step.x, target.x, min_df_camera.x, max_df_camera.x);
        target.y = tile_ahead(pos.y, new_speed.y, step.y, target.y, min_df_camera.y, max_df_camera.y);

        // Then it moves towards the target by at most step, with or without a held key. For example,
        // from 10.5 towards 11 with a step of 0.25 gives 10.75.
        pos.x = std::clamp(float(target.x), pos.x - step.x, pos.x + step.x);
        pos.y = std::clamp(float(target.y), pos.y - step.y, pos.y + step.y);
    }

    // The new target along x or y. With a held key that is the next whole tile ahead of the virtual
    // camera, once that has moved by step. Without one, the target stays where it is, unless a zoom or
    // a new window size has put DF's limit before it.
    static int32_t tile_ahead(float pos, float new_speed, float step, int32_t old_target,
                              int32_t min_df_camera, int32_t max_df_camera) {
        const float ahead = new_speed > 0 ? std::ceil(pos + step) : new_speed < 0 ? std::floor(pos - step) : float(old_target);
        // A script may have put DF's camera past its limits; jumping back would leave a gap.
        return std::clamp(int32_t(ahead), std::min(min_df_camera, int32_t(std::ceil(pos))),
                          std::max(max_df_camera, int32_t(std::floor(pos))));
    }

    // Puts the virtual camera at this place, without scrolling there.
    void jump_to(df::coord2d df_camera) {
        target = df_camera;
        pos = {float(df_camera.x), float(df_camera.y)};
    }

    // Goes to where DF's camera is, if something else moved that. Only along the axis that it moved on: edgescroll can move it to
    // the left ten times per second while a key scrolls down, and that scroll must go on from the part of a tile it is at.
    // An axis that was not moved also still catches up, by less than a tile.
    void follow(df::coord2d moved_df_camera) {
        const df::coord2d old = df_camera();
        if (moved_df_camera.x != old.x)
            pos.x = float(target.x = moved_df_camera.x);
        if (moved_df_camera.y != old.y)
            pos.y = float(target.y = moved_df_camera.y);
    }

    bool is_at_target() const { return pos.x == target.x && pos.y == target.y; }

    // Where DF's camera has to be: on the tile that the virtual camera is in.
    df::coord2d df_camera() const { return df::coord2d(int32_t(std::floor(pos.x)), int32_t(std::floor(pos.y))); }

    // How far from its normal place DF's picture is drawn then, in pixels. A tile is viewport_zoom_factor / 4
    // pixels wide: DF's normal zoom is 128, and a tile is then 32 pixels.
    DFHack::Coord2d<int32_t> shift_px(int32_t viewport_zoom_factor) const {
        const auto px = [viewport_zoom_factor](float tiles) {
            return int32_t(tiles * float(viewport_zoom_factor) / 4);
        };
        return {px(df_camera().x - pos.x), px(df_camera().y - pos.y)};
    }
};

// The nearest camera along one axis that is within DF's limits: about half of the window can be off the map. For a map of
// 192 tiles that is -12 to 179 in a window of 25 tiles, and -15 to 177 in one of 30.
inline int32_t within_map(int32_t camera, int32_t dim, int32_t map_size) {
    return std::max(std::min(camera, map_size - (dim - dim / 2)), -(dim / 2));
}

inline df::coord2d within_map(df::coord2d camera, df::coord2d dim, df::coord2d map_size) {
    return df::coord2d(within_map(camera.x, dim.x, map_size.x), within_map(camera.y, dim.y, map_size.y));
}

// Where DF moves its camera along one axis to show the place of an announcement: in steps of 10 tiles, until the place is
// at least 5 tiles from the edges of the window.
inline int32_t camera_that_shows(int32_t place, int32_t camera, int32_t dim, int32_t map_size) {
    const auto steps = [](int32_t tiles) { return (tiles + 9) / 10 * 10; };
    if (camera > place - 5)
        camera -= steps(camera - (place - 5));
    if (camera < place - dim + 5)
        camera += steps(place - dim + 5 - camera);
    return within_map(camera, dim, map_size);
}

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
        const bool too_soon = scrolling && now_ms - last_redraw_ms < interval_ms;
        if (redraw_due && !too_soon) {
            redraw_due = false;
            last_redraw_ms = now_ms;
            return true;
        }
        return false;
    }
};

} // namespace smooth_scroll
