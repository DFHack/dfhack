#pragma once

// The scrolling logic of smooth-scroll, apart from DF so it can be tested.
//
// The idea: DF can only put its camera (window_x and window_y) on a whole tile, so by itself the
// map jumps from tile to tile. This plugin lets the camera go ahead and draws the map a little
// behind it, closer every frame, until the two meet. The words used below:
//   camera     where DF looks: always a whole tile
//   map        where the map is drawn on screen: anywhere between two tiles
//   lag        how far the map is still behind the camera, in tiles
//   view       the tiles the camera sees; DF knows how to draw these tiles and no others
//   past view  what this plugin keeps of the view from before a camera move
//
// Why past views: say the camera goes from tile 10 to 11 and the map is drawn at 10.3. The left
// edge of the screen still shows most of tile 10, but the view now starts at tile 11. So tile 10
// is drawn from the past view.
//
// In this file:
//   tile_px                  where a column or row of tiles is on screen
//   copy_tiles_leaving_view  copies the tiles that only the view before a camera move has
//   held_keys                in which directions the player is scrolling now
//   map_lag                  how far the map is behind the camera along x or y, and catching up
//   drawn_map                the map as drawn on screen: its lag along x and y, and which past
//                            views fill the edge that the lag uncovers
//   minimap_redraw           how often DF redraws the minimap

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <utility>

namespace smooth_scroll {

// How fast a held camera key moves the map, in tiles per second, unless `smooth-scroll speed`
// says otherwise.
constexpr float default_speed = 12;

// When something other than a held key moves the camera (a script, or DF following a unit), the map
// glides to the new place. How long should that take? Say DF follows a unit that takes a step
// every 200 ms. If each glide took 100 ms, the map would move, wait, move, wait. If it took 200 ms,
// each glide would end just as the next step comes, and the map would move evenly. We cannot know
// when the next move comes, so we expect the same wait as last time: a glide takes as long as the
// time between the last two moves. If the last move was a minute ago, that would be far too slow,
// so a glide takes at most this long.
constexpr uint32_t max_glide_ms = 400;

// Each frame moves the map by its speed times the time since the frame before. After a hitch (DF
// saving, a slow frame) that would be a jump of many tiles, so a frame counts for at most this
// long: the map stands still with the game, then goes on from where it was.
constexpr uint32_t max_frame_ms = 100;

// How many past views are kept: one for each of the latest camera moves. A diagonal
// scroll needs two, and three when it turns back halfway through a tile. For example, with the
// camera at (10, 5):
//   1. it moves right to (11, 5): column 10 is still partly on screen
//   2. it moves down to (11, 6):  row 5 is still partly on screen too
//   3. the player turns left, and it moves back to (10, 6): row 5 is still partly on screen, and
//      so is the column on the right that this move took out of view
// That column is in the past view from before move 3. Row 5 is in the one from before move 2,
// except its first tile (10, 5), which only the one from before move 1 has.
constexpr size_t max_past_views = 3;

// Where column n or row n of the view is drawn on screen. This works on one axis at a time: for a
// column the result is its left edge, for a row its top edge, in pixels from column or row 0.
// It must round as DF's update_viewport_tile does, or gaps show between tiles. Columns left of the
// view and rows above it have a negative n; those round down too, to be spaced like the others.
inline int32_t tile_px(int32_t zoom, int32_t n) {
    const int64_t px_times_128 = int64_t(zoom) * 32 * n;
    return int32_t(px_times_128 >= 0 ? px_times_128 / 128 : -((-px_times_128 + 127) / 128));
}

// Copies the tiles that are in the view before the camera moves by (dx, dy) but not after. DF is
// about to forget them, but the lagging map still shows them, so they go into a past view.
// The caller's copy(first, count) does the copying. It is called for each run of such tiles that
// lie next to each other in memory: DF stores its tiles column by column, with tile (x, y) at
// x * dim_y + y.
template <class Copy>
void copy_tiles_leaving_view(int32_t dx, int32_t dy, int32_t dim_x, int32_t dim_y, Copy copy) {
    const int32_t leaving_rows = std::abs(dy);
    const int32_t first_leaving_row = dy < 0 ? dim_y - leaving_rows : 0;
    for (int32_t x = 0; x < dim_x; ++x) {
        const bool column_leaves = x - dx < 0 || x - dx >= dim_x;
        if (column_leaves)
            copy(size_t(x * dim_y), size_t(dim_y));
        else if (leaving_rows)
            copy(size_t(x * dim_y + first_leaving_row), size_t(leaving_rows));
    }
}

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

    // Sets the speed at which the map gets to the camera in this many ms.
    void catch_up_within(uint32_t ms) { catch_up_speed = std::fabs(tiles) / float(ms); }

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

// The map as it is drawn on screen: how far it lags behind the camera along x and y, and which past
// views fill the edge of the screen that the lag uncovers. Only the places of the past views are
// kept here; the caller keeps the tiles themselves.
struct drawn_map {
    using offsets = std::array<int32_t, max_past_views>;

    map_lag lag_x, lag_y;
    uint32_t last_glide_start_ms = 0; // for camera moves no held key made
    size_t past_view_count = 0;       // past view 0 is the newest
    // How far the camera has moved since past view i was the view, so where to find a tile in it:
    // what is at (x, y) in the view is at (x + past_offset_x[i], y + past_offset_y[i]) in past
    // view i.
    offsets past_offset_x{}, past_offset_y{};

    // The lag in pixels: how far from its normal place on screen the map must be drawn.
    std::pair<int32_t, int32_t> shift_px(int32_t zoom) const {
        const auto px = [zoom](float lag) { // a tile is zoom * 32 / 128 = zoom / 4 pixels
            return int32_t(std::lround(lag * float(zoom) / 4));
        };
        return {px(lag_x.tiles), px(lag_y.tiles)};
    }

    // Whether the map is more than a tile behind, in a glide no held key made. A key pressed now
    // cannot go on from there: each tile it scrolls adds a past view, which would push out the ones
    // that the rest of the glide needs.
    bool lags_over_a_tile() const {
        return std::fabs(lag_x.tiles) > 1 || std::fabs(lag_y.tiles) > 1;
    }

    // Ends any glide: the map is drawn where the camera is.
    void jump_to_camera() {
        lag_x.tiles = lag_y.tiles = 0;
        past_view_count = 0;
    }

    // The camera moved by (dx, dy) tiles and DF has filled the view for its new place. The view
    // from before becomes past view 0 and the others move up one; the caller must do the same with
    // the tiles. Returns false if the camera moved so far that the old and new view have no tile
    // in common: there is nothing to glide over then, so the map jumps.
    bool add_past_view(int32_t dx, int32_t dy, int32_t dim_x, int32_t dim_y) {
        if (std::abs(dx) >= dim_x || std::abs(dy) >= dim_y) {
            jump_to_camera();
            return false;
        }
        past_view_count = std::min(past_view_count + 1, max_past_views);
        for (size_t i = past_view_count - 1; i > 0; --i) {
            past_offset_x[i] = past_offset_x[i - 1] + dx;
            past_offset_y[i] = past_offset_y[i - 1] + dy;
        }
        past_offset_x[0] = dx;
        past_offset_y[0] = dy;
        return true;
    }

    // Call after add_past_view if no held key made the move. Starts the glide to the camera's new
    // place. See max_glide_ms for how long it takes.
    void glide_to_camera(int32_t dx, int32_t dy, uint32_t now_ms) {
        const uint32_t glide_ms = std::clamp(now_ms - last_glide_start_ms, 1u, max_glide_ms);
        last_glide_start_ms = now_ms;
        if (dx && dy)
            glide_diagonally(dx, dy);
        else if (dx)
            glide_along(lag_x, dx, past_offset_x, lag_y, past_offset_y);
        else
            glide_along(lag_y, dy, past_offset_y, lag_x, past_offset_x);
        lag_x.catch_up_within(glide_ms);
        lag_y.catch_up_within(glide_ms);
    }

    // Finds what to draw on the part of the screen that the view no longer covers, now that the
    // map is drawn shifted by (shift_x, shift_y) pixels. For each tile there it calls
    // draw(past_view, x, y, px, py): draw tile (x, y) of that past view at (px, py), in pixels from
    // where the map starts without a shift. A diagonal scroll also uncovers a bit of two corners
    // that were never in view, so no past view has them. For those, past_view is nullopt and (x, y)
    // is the nearest tile of the view, drawn there as a stand-in.
    template <class Draw>
    void each_uncovered_tile(int32_t zoom, int32_t dim_x, int32_t dim_y, int32_t shift_x,
                             int32_t shift_y, Draw draw) const {
        const int32_t tile_size = std::max(tile_px(zoom, 1), 1);
        const int32_t width = tile_px(zoom, dim_x), height = tile_px(zoom, dim_y);
        const auto on_screen = [&](int32_t px, int32_t py) {
            return px + tile_size > 0 && px < width && py + tile_size > 0 && py < height;
        };
        const auto newest_past_view_with = [&](int32_t tx, int32_t ty) -> std::optional<size_t> {
            for (size_t i = 0; i < past_view_count; ++i) {
                const int32_t past_x = tx + past_offset_x[i], past_y = ty + past_offset_y[i];
                if (past_x >= 0 && past_x < dim_x && past_y >= 0 && past_y < dim_y)
                    return i;
            }
            return std::nullopt;
        };
        const auto draw_if_visible = [&](int32_t tx, int32_t ty) {
            const int32_t px = shift_x + tile_px(zoom, tx), py = shift_y + tile_px(zoom, ty);
            if (!on_screen(px, py))
                return;
            if (const auto past_view = newest_past_view_with(tx, ty))
                draw(past_view, tx + past_offset_x[*past_view], ty + past_offset_y[*past_view], px,
                     py);
            else
                draw(past_view, std::clamp(tx, 0, dim_x - 1), std::clamp(ty, 0, dim_y - 1), px, py);
        };

        // Visit the tiles outside the view, but only as far out as the shift can bring on screen:
        // for each column those above the view, then those beside them, then those below.
        const int32_t reach_x = std::abs(shift_x) / tile_size + 1;
        const int32_t reach_y = std::abs(shift_y) / tile_size + 1;
        for (int32_t tx = -reach_x; tx < dim_x + reach_x; ++tx) {
            for (int32_t ty = -reach_y; ty < 0; ++ty)
                draw_if_visible(tx, ty);
            if (tx < 0 || tx >= dim_x)
                for (int32_t ty = 0; ty < dim_y; ++ty)
                    draw_if_visible(tx, ty);
            for (int32_t ty = dim_y; ty < dim_y + reach_y; ++ty)
                draw_if_visible(tx, ty);
        }
    }

private:
    // Starts a glide for a camera move along one axis. A glide still going on is added to it, but
    // the map can only lag as far as there are past views to fill the edge. A past view from before
    // a move along the other axis lacks part of that edge, so it and the older ones do not count.
    void glide_along(map_lag &along, int32_t moved, const offsets &offset_along, map_lag &across,
                     const offsets &offset_across) {
        int32_t min_lag = 0, max_lag = 0;
        for (size_t i = 0; i < past_view_count && !offset_across[i]; ++i) {
            min_lag = std::min(min_lag, offset_along[i]);
            max_lag = std::max(max_lag, offset_along[i]);
        }
        along.tiles = std::clamp(along.tiles + float(moved), float(min_lag), float(max_lag));
        across.tiles = 0; // a glide along the other axis ends here
    }

    // Starts a glide for a camera move along both axes at once.
    // shortcut: only a single step glides (walking in adventure mode), a longer one jumps. No
    // past view has the corners it uncovers. The nearest tile can stand in for one, but a larger
    // corner would look wrong. To glide further, DF would have to fill the corners first.
    void glide_diagonally(int32_t dx, int32_t dy) {
        const bool single_step = std::abs(dx) == 1 && std::abs(dy) == 1;
        lag_x.tiles = single_step ? std::clamp(lag_x.tiles + float(dx), -1.0f, 1.0f) : 0;
        lag_y.tiles = single_step ? std::clamp(lag_y.tiles + float(dy), -1.0f, 1.0f) : 0;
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
