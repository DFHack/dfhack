#pragma once

// The logic of smooth-scroll. It never touches the game, so it can be tested without it.
//
// The idea: the screen shows a part of the map. By itself DF can only show a part that starts at a
// whole tile, so when it scrolls, the map jumps from tile to tile. This plugin also shows the
// places in between. The words used below:
//   map             all tiles of the level the player looks at; "the map moves" means on screen
//   view            the part of the map that DF has the graphics of for this frame: a rectangle of
//                   tiles that fills the screen. DF does not support fractional tiles here: the
//                   view always starts at a whole tile
//   view position   the tile at the top left of the view (window_x and window_y); always whole
//                   numbers, such as 11
//   drawn position  the place on the map that is at the top left of the screen; can be fractional,
//                   such as 10.3, which is 0.3 of the way into tile 10. When nothing scrolls it is
//                   the view position
//   tiles behind    how far the drawn position is behind the view position, in tiles; can be
//                   fractional, such as 0.7, and is at most 1 along x and 1 along y
//   shift           the same in whole pixels: how far from its normal place DF's picture is drawn
//   scroll          while a key is held: the drawn position moves at a steady speed, and the view
//                   position is the next whole tile ahead of it
//   catch up        after that: the drawn position moves on to the view position and stops there
//   fill            DF writes the graphics of the tiles in the view to its arrays
//   border          the tiles exactly one tile outside the view; we keep graphics of them while the
//                   drawn position is behind
//   uncovered tile  a tile in the border that is on screen, because DF's picture is drawn shifted
//   missing tile    an uncovered tile that we have no graphics of; we have DF fill it
//
// For example, along x: a scroll to the right is at drawn position 10.3, so the view position is 11
// and the map is 0.7 tiles behind. The left edge of the screen shows the last 0.7 of tile 10, but
// the view starts at tile 11. So tile 10 is uncovered, and is drawn from the border.
//
// In this file:
//   tile_start_px   where a tile starts on screen
//   border_tiles    the graphics of the tiles in the border
//   held_keys       in which directions the player is scrolling now
//   axis_motion     scrolling and catching up along x or y
//   drawn_map       what is needed to draw the map: an axis_motion for x and for y, and the border
//   minimap_redraw  when to have DF redraw the minimap during a scroll

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <unordered_map>
#include <vector>

#include "df/coord2d.h"

namespace smooth_scroll {

// How fast a held scroll key moves the map, in tiles per second, unless `smooth-scroll speed`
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

// The border: which tiles are in it, and the graphics of each. A tile's graphics are the values
// that DF draws it from: its floor, item, creature and so on. Graphics is the type that holds them:
// tile_graphics in smooth-scroll.cpp, just a number in the unit test.
template <class Graphics> struct border_tiles {
    // DFHack has no std::hash for a coord2d, but calling one gives its hash.
    struct tile_hash {
        size_t operator()(df::coord2d tile) const { return tile(); }
    };

    int32_t view_dim_x = 0, view_dim_y = 0;
    std::unordered_map<df::coord2d, Graphics, tile_hash> graphics;

    // Empties the border, for a view of this many columns and rows. Emptying matters when the level
    // changes: the same x and y is then another tile, and the old graphics must not be used.
    void reset(int32_t dim_x, int32_t dim_y) {
        view_dim_x = dim_x;
        view_dim_y = dim_y;
        graphics.clear();
    }

    // Whether a map tile is in the view when the view is at this position.
    bool in_view(df::coord2d view_pos, df::coord2d tile) const {
        return tile.x >= view_pos.x && tile.x < view_pos.x + view_dim_x &&
               tile.y >= view_pos.y && tile.y < view_pos.y + view_dim_y;
    }

    // Whether a map tile belongs in the border of that view: exactly one tile outside it, corners
    // included.
    bool belongs_in_border(df::coord2d view_pos, df::coord2d tile) const {
        return !in_view(view_pos, tile) &&
               tile.x >= view_pos.x - 1 && tile.x <= view_pos.x + view_dim_x &&
               tile.y >= view_pos.y - 1 && tile.y <= view_pos.y + view_dim_y;
    }

    // Calls visit(tile) for each map tile that belongs in the border of that view.
    template <class Visit> void each_tile_around_view(df::coord2d view_pos, Visit visit) const {
        for (int32_t x = -1; x <= view_dim_x; ++x) {
            visit(view_pos + df::coord2d(x, -1));
            visit(view_pos + df::coord2d(x, view_dim_y));
        }
        for (int32_t y = 0; y < view_dim_y; ++y) {
            visit(view_pos + df::coord2d(-1, y));
            visit(view_pos + df::coord2d(view_dim_x, y));
        }
    }

    // The view moved. Removes the tiles that do not belong in the border of the new view, and adds
    // those that do and that were in the old view.
    // copy(tile) must return the graphics of a map tile that was in the old view.
    template <class Copy>
    void view_moved(df::coord2d old_view_pos, df::coord2d new_view_pos, Copy copy) {
        std::erase_if(graphics, [&](const auto &entry) {
            const auto &[tile, its_graphics] = entry;
            return !belongs_in_border(new_view_pos, tile);
        });
        each_tile_around_view(new_view_pos, [&](df::coord2d tile) {
            if (in_view(old_view_pos, tile))
                graphics[tile] = copy(tile);
        });
    }
};

enum direction { up, down, left, right };

// SDL scancodes, named here so this file needs no SDL.
constexpr size_t scancode_a = 4, scancode_d = 7, scancode_s = 22, scancode_w = 26;
constexpr size_t first_modifier = 224, last_modifier = 231; // Ctrl, Shift, Alt, GUI

// In which directions the player is scrolling. DF tells us that a scroll key was pressed ("scroll
// left") but not when it is let go, and SDL tells us which keys on the keyboard go down and up but
// not what they are for. So this matches the two: when DF scrolls left, the key for left is the one
// that did so before, or else the one pressed last. The map then scrolls left until that key is up.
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
    // scrolls the map with no other key down.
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

    // DF handled a scroll key: scroll in dir from now on, until the key is up. Returns false if no
    // key on the keyboard can have done it; then a script sent it, and nothing is held.
    bool start_scroll(direction dir, bool fast) {
        auto &key = scroll_keys[dir];
        if (!key.code)
            key.code = find_key_for(dir);
        key.fast = fast;
        return key.code != 0;
    }

    // DF got the scroll key for dir but did not move the view: a menu used the key, or the map
    // ends there.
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

// Scrolling and catching up along x or y: there is one of these for each.
struct axis_motion {
    float tiles_behind = 0;   // view position minus drawn position; below 0 for left or up
    float catch_up_speed = 0; // the speed of the last scroll, in tiles per ms

    // No key is held for this axis: the drawn position moves towards the view position for
    // elapsed_ms, and stops there.
    void catch_up(uint32_t elapsed_ms) {
        const float step = catch_up_speed * float(elapsed_ms);
        tiles_behind -= std::clamp(tiles_behind, -step, step);
    }

    // A key is held: the drawn position moves at velocity (in tiles per ms, below 0 for left or
    // up, never 0) for elapsed_ms, and stops at min_view_pos or max_view_pos. This is for one
    // axis, so each position here is only an x or a y. Returns the new view position: the next
    // whole tile ahead of the drawn position, or that position itself if it is a whole tile.
    int32_t scroll(int32_t old_view_pos, float velocity, uint32_t elapsed_ms, int32_t min_view_pos,
                   int32_t max_view_pos) {
        const bool forward = velocity > 0;
        const float old_drawn_pos = float(old_view_pos) - tiles_behind;
        float new_drawn_pos = old_drawn_pos + velocity * float(elapsed_ms);
        // It stops at the limit. If it is already past that, it goes on to the next whole tile.
        if (forward)
            new_drawn_pos =
                std::min(new_drawn_pos, std::max(float(max_view_pos), std::ceil(old_drawn_pos)));
        else
            new_drawn_pos =
                std::max(new_drawn_pos, std::min(float(min_view_pos), std::floor(old_drawn_pos)));
        const int32_t new_view_pos =
            int32_t(forward ? std::ceil(new_drawn_pos) : std::floor(new_drawn_pos));
        tiles_behind = float(new_view_pos) - new_drawn_pos;
        catch_up_speed = std::fabs(velocity);
        return new_view_pos;
    }
};

// What is needed to draw the map: how far it is behind along x and y, and the border that the
// uncovered tiles are drawn from.
template <class Graphics> struct drawn_map {
    axis_motion x_axis, y_axis;
    border_tiles<Graphics> border;

    // How far from its normal place DF's picture is drawn, in pixels.
    DFHack::Coord2d<int32_t> shift_px(int32_t viewport_zoom_factor) const {
        const auto px = [viewport_zoom_factor](float tiles) {
            return int32_t(std::lround(tiles * float(viewport_zoom_factor) / 4));
        };
        return {px(x_axis.tiles_behind), px(y_axis.tiles_behind)};
    }

    // Makes the drawn position the view position.
    void jump_to_view() { x_axis.tiles_behind = y_axis.tiles_behind = 0; }

    // Call after each fill. Once the map has caught up the border does not show.
    // Its graphics would be old by the next scroll, so they are dropped.
    void empty_border_if_caught_up() {
        if (x_axis.tiles_behind == 0 && y_axis.tiles_behind == 0)
            border.graphics.clear();
    }

    // Calls visit(tile) for each map tile around the view at this position that is uncovered
    // while the map is drawn shifted by this many pixels: those on the left if it is shifted right,
    // and so on. If the shift is a whole tile, some of them are just off the screen.
    template <class Visit>
    void each_uncovered_tile(df::coord2d view_pos, DFHack::Coord2d<int32_t> shift,
                             Visit visit) const {
        const int32_t column = shift.x > 0 ? -1 : border.view_dim_x;
        const int32_t row = shift.y > 0 ? -1 : border.view_dim_y;
        if (shift.x)
            for (int32_t y = 0; y < border.view_dim_y; ++y)
                visit(view_pos + df::coord2d(column, y));
        if (shift.y)
            for (int32_t x = 0; x < border.view_dim_x; ++x)
                visit(view_pos + df::coord2d(x, row));
        if (shift.x && shift.y)
            visit(view_pos + df::coord2d(column, row));
    }

    // The uncovered tiles that we have no graphics of: they are not in the border, nor were they in
    // the old view (what leaves the view goes in the border).
    //
    // A diagonal scroll has such tiles: one for each tile it moves along x and one for each along
    // y. Say the view position goes from (10, 10) to (11, 11), and the view is 20 by 20. Column 10
    // and row 10 still show at the left and the top of the screen, down to tile (10, 30) and across
    // to tile (30, 10). The old view ended at column 29 and row 29, so it had neither of those two.
    // A straight scroll has them only while the map still catches up along the other axis, or if it
    // moves more than a whole view in one frame.
    //
    // The caller gets their graphics and adds them to the border.
    std::vector<df::coord2d> missing_tiles(int32_t viewport_zoom_factor, df::coord2d old_view_pos,
                                           df::coord2d new_view_pos) const {
        std::vector<df::coord2d> missing;
        each_uncovered_tile(new_view_pos, shift_px(viewport_zoom_factor), [&](df::coord2d tile) {
            if (!border.in_view(old_view_pos, tile) && !border.graphics.contains(tile))
                missing.push_back(tile);
        });
        return missing;
    }
};

// When to have DF redraw the minimap, which shows a box where the view is. A redraw takes about
// 3 ms (measured under Wine), far more than the rest of the plugin, so doing it for every tile
// would slow the scroll down.
struct minimap_redraw {
    static constexpr uint32_t interval_ms = 200; // between two redraws during a scroll
    bool redraw_due = false; // the view moved since the last redraw
    uint32_t last_redraw_ms = 0;

    // Call once a frame. Returns true if DF should redraw the minimap now. If the view moved
    // since the last redraw, that is every interval_ms during a scroll and once more when it ends,
    // so that the box ends up in the right place.
    bool next_frame(bool view_moved, bool scrolling, uint32_t now_ms) {
        redraw_due |= view_moved;
        if (!redraw_due || (scrolling && now_ms - last_redraw_ms < interval_ms))
            return false;
        redraw_due = false;
        last_redraw_ms = now_ms;
        return true;
    }
};

} // namespace smooth_scroll
