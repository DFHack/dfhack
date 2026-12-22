#pragma once

// The scrolling logic of smooth-scroll, apart from DF so it can be tested. In order:
//   tile_px                where a tile is on screen
//   each_scrolled_out_run  the tiles a camera move takes out of DF's arrays
//   held_keys              which directions the player is holding, from key events
//   axis                   how the map moves along x or y
//   map_glide              both axes, and where to find the tiles DF's arrays no longer hold
//   minimap_redraw         how often DF redraws the minimap
//
// The camera (DF's window_x and window_y) is always on a whole tile. The map on screen may lag
// behind it, by a part of a tile while a key is held and by more after another camera move.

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
// glides to the new place. Each glide takes as long as the time since the last such move, so that
// the map arrives just as the next one comes and a followed unit scrolls by evenly. After a pause
// that time could be minutes: a glide never takes longer than this.
constexpr uint32_t max_glide_ms = 400;

// Each frame moves the map by its speed times the time since the frame before. After a hitch (DF
// saving, a slow frame) that would be a jump of many tiles, so a frame counts for at most this
// long: the map stands still with the game, then goes on from where it was.
constexpr uint32_t max_frame_ms = 100;

// A ghost is a copy of the arrays DF filled before one of the camera's latest moves. A diagonal
// scroll needs two, as its moves along x and y take turns and each uncovers another edge; turning
// back in the middle of it needs one more.
constexpr size_t max_ghosts = 3;

// Left edge of tile n, in pixels from the viewport origin, as DF's update_viewport_tile
// places it; floored for n < 0 so the tiles off the arrays' edge keep the same spacing.
inline int32_t tile_px(int32_t zoom, int32_t n) {
    const int64_t px_times_128 = int64_t(zoom) * 32 * n;
    return int32_t(px_times_128 >= 0 ? px_times_128 / 128 : -((-px_times_128 + 127) / 128));
}

// Calls copy(first, count) for each run of tiles that left DF's arrays when the camera moved by
// (dx, dy): all a ghost is ever asked for. DF keeps tile (x, y) at x * dim_y + y.
template <class Copy>
void each_scrolled_out_run(int32_t dx, int32_t dy, int32_t dim_x, int32_t dim_y, Copy copy) {
    const int32_t rows_out = std::abs(dy), first_row_out = dy < 0 ? dim_y - rows_out : 0;
    for (int32_t x = 0; x < dim_x; ++x) {
        const bool column_out = x - dx < 0 || x - dx >= dim_x;
        if (column_out)
            copy(size_t(x * dim_y), size_t(dim_y));
        else if (rows_out)
            copy(size_t(x * dim_y + first_row_out), size_t(rows_out));
    }
}

enum direction { up, down, left, right };

// SDL scancodes, named here so this file needs no SDL.
constexpr size_t scancode_a = 4, scancode_d = 7, scancode_s = 22, scancode_w = 26;
constexpr size_t first_modifier = 224, last_modifier = 231; // Ctrl, Shift, Alt, GUI

// Which physical key scrolls in each direction. DF only says that a camera key was pressed, so
// the key is taken to be the one known for that direction, else the one that went down last.
struct held_keys {
    // DF may handle a tap only after the key is up; it still counts for this many frames.
    static constexpr int tap_frames = 4;

    struct physical_key {
        bool is_down = false;
        uint32_t press_number = 0; // higher for a later press, 0 once it no longer counts
        int frames_released = 0;
    };
    struct scroll_key {
        size_t code = 0; // SDL scancode, 0 for none
        bool fast = false;
        bool has_moved_map = false; // for at least a frame
    };

    std::array<physical_key, 512> keyboard{}; // by scancode
    std::array<scroll_key, 4> scroll_keys{};  // by direction
    // The scancode seen for each direction. Until one is, DF's default.
    std::array<size_t, 4> known_codes{scancode_w, scancode_s, scancode_a, scancode_d};
    uint32_t press_count = 0;

    // SDL saw a key go down (or repeat) or up.
    void key_event(size_t code, bool is_down) {
        if (code == 0 || code >= keyboard.size()) // 0: a key SDL cannot name
            return;
        auto &key = keyboard[code];
        if (is_down && !key.is_down)
            key.press_number = ++press_count;
        key.is_down = is_down;
        key.frames_released = 0;
    }

    // Call before each frame's push: a key that is up stops, after at least one frame.
    void next_frame() {
        for (auto &key : keyboard)
            if (!key.is_down && key.press_number && ++key.frames_released > tap_frames)
                key.press_number = 0;
        for (auto &key : scroll_keys) {
            if (key.has_moved_map && !keyboard[key.code].is_down)
                key = {};
            key.has_moved_map = key.code != 0;
        }
    }

    // DF moved the camera for a camera key (key_event has the physical ones). False if no key is
    // down that could be it (a script sent it).
    bool press(direction dir, bool fast) {
        auto &key = scroll_keys[dir];
        if (!key.code)
            key.code = find_key(dir);
        key.fast = fast;
        return key.code != 0;
    }

    // DF ignored the camera key for dir.
    void stop(direction dir) { scroll_keys[dir] = {}; }

    // Where the held keys push the map along one axis: -1, 0 or 1, twice that if fast.
    int push(direction backward, direction forward) const {
        const auto strength = [this](direction dir) {
            const auto &key = scroll_keys[dir];
            return !key.code ? 0 : key.fast ? 2 : 1;
        };
        return strength(forward) - strength(backward);
    }

private:
    // Whether this key may be the one DF just moved the camera for.
    bool is_candidate(size_t code) const {
        const bool modifier = code >= first_modifier && code <= last_modifier;
        const bool taken = std::any_of(scroll_keys.begin(), scroll_keys.end(),
                                       [code](const auto &key) { return key.code == code; });
        return keyboard[code].press_number && !modifier && !taken;
    }

    // The scancode of the key that was pressed for dir, 0 if there is none. When only one key
    // can be it, that key is known for dir from then on.
    size_t find_key(direction dir) {
        if (is_candidate(known_codes[dir]))
            return known_codes[dir];
        size_t latest = 0;
        int candidates = 0;
        for (size_t code = 1; code < keyboard.size(); ++code) {
            if (!is_candidate(code))
                continue;
            ++candidates;
            if (keyboard[code].press_number > keyboard[latest].press_number)
                latest = code;
        }
        if (candidates == 1)
            known_codes[dir] = latest;
        return latest;
    }
};

// One axis of the map's place on screen.
struct axis {
    float lag = 0;            // the camera's place minus the map's on screen, in tiles
    float catch_up_speed = 0; // how fast the map goes to the camera, in tiles per ms

    // The map goes on towards the camera for elapsed_ms.
    void settle(uint32_t elapsed_ms) {
        const float distance = std::min(catch_up_speed * float(elapsed_ms), std::fabs(lag));
        lag -= std::copysign(distance, lag);
    }

    // The map glides the rest of the way to the camera in ms.
    void arrive_in(uint32_t ms) { catch_up_speed = std::fabs(lag) / float(ms); }

    // A held key moves the map at velocity (tiles per ms, not 0) for elapsed_ms. Returns the
    // camera's new place: the next whole tile ahead of the map, so DF fills the tiles coming into
    // view. The camera goes no further than lowest..highest unless it is there already.
    int32_t scroll(int32_t camera, float velocity, uint32_t elapsed_ms, int32_t lowest,
                   int32_t highest) {
        // A map this close to a whole tile is on it: rounding must not add a tile.
        constexpr float tolerance = 1e-3f;
        const bool forward = velocity > 0;
        float map = float(camera) - lag + velocity * float(elapsed_ms);
        const float next_tile = forward ? std::ceil(map - tolerance) : std::floor(map + tolerance);
        camera = std::clamp(int32_t(next_tile), std::min(lowest, camera),
                            std::max(highest, camera));
        map = forward ? std::min(map, float(camera)) : std::max(map, float(camera));
        lag = float(camera) - map;
        catch_up_speed = std::fabs(velocity);
        return camera;
    }
};

// Where the map is on screen while it catches up with the camera, and which ghosts fill the strip
// that uncovers.
struct map_glide {
    using offsets = std::array<int32_t, max_ghosts>;

    axis x, y;
    uint32_t last_glide_start_ms = 0; // the last camera move no held key made
    size_t ghost_count = 0;           // the newest ghost is number 0
    // Tile (x, y) of DF's arrays is tile (x + ghost_offset_x[i], y + ghost_offset_y[i]) of ghost i.
    offsets ghost_offset_x{}, ghost_offset_y{};

    // How far the map is drawn from its place, in pixels.
    std::pair<int32_t, int32_t> shift_px(int32_t zoom) const {
        const auto px = [zoom](float lag) { // a tile is zoom * 32 / 128 pixels
            return int32_t(std::lround(lag * float(zoom) / 4));
        };
        return {px(x.lag), px(y.lag)};
    }

    // Still gliding over more than a tile. A scroll cannot go on from there: its own moves would
    // push out the ghosts the glide needs.
    bool over_a_tile() const {
        return std::fabs(x.lag) > 1 || std::fabs(y.lag) > 1;
    }

    // The map is at the camera's place at once.
    void jump_to_camera() {
        x.lag = y.lag = 0;
        ghost_count = 0;
    }

    // DF has refilled its arrays with the camera moved by (dx, dy) tiles. The caller keeps the
    // arrays shown before as the new ghost 0 and moves the others down one, dropping the last.
    // Returns false when none of the old arrays is of use; the map then jumps.
    bool add_ghost(int32_t dx, int32_t dy, int32_t dim_x, int32_t dim_y) {
        if (std::abs(dx) >= dim_x || std::abs(dy) >= dim_y) {
            jump_to_camera();
            return false;
        }
        ghost_count = std::min(ghost_count + 1, max_ghosts);
        for (size_t i = ghost_count - 1; i > 0; --i) {
            ghost_offset_x[i] = ghost_offset_x[i - 1] + dx;
            ghost_offset_y[i] = ghost_offset_y[i - 1] + dy;
        }
        ghost_offset_x[0] = dx;
        ghost_offset_y[0] = dy;
        return true;
    }

    // After add_ghost, for a move no held key made: glide there, in the time since the last such
    // move, so that a row of them (a followed unit) becomes one steady glide.
    void glide_to_camera(int32_t dx, int32_t dy, uint32_t now_ms) {
        const uint32_t glide_ms = std::clamp(now_ms - last_glide_start_ms, 1u, max_glide_ms);
        last_glide_start_ms = now_ms;
        if (dx && dy)
            glide_diagonally(dx, dy);
        else if (dx)
            glide_along(x, dx, ghost_offset_x, y, ghost_offset_y);
        else
            glide_along(y, dy, ghost_offset_y, x, ghost_offset_x);
        x.arrive_in(glide_ms);
        y.arrive_in(glide_ms);
    }

    // Calls draw(ghost, x, y, px, py) for every tile on screen that DF's arrays do not hold, for
    // a map drawn shifted by (shift_x, shift_y) pixels over arrays of dim_x by dim_y tiles: tile
    // (x, y) of that ghost goes at (px, py), in pixels from the unshifted origin. A diagonal
    // scroll uncovers part of two corner tiles that DF never filled, so no ghost holds them: there
    // ghost is nullopt, and (x, y) the nearest tile of DF's own arrays.
    template <class Draw>
    void each_uncovered_tile(int32_t zoom, int32_t dim_x, int32_t dim_y, int32_t shift_x,
                             int32_t shift_y, Draw draw) const {
        const int32_t tile_size = std::max(tile_px(zoom, 1), 1);
        const int32_t width = tile_px(zoom, dim_x), height = tile_px(zoom, dim_y);
        const auto on_screen = [&](int32_t px, int32_t py) {
            return px + tile_size > 0 && px < width && py + tile_size > 0 && py < height;
        };
        const auto newest_ghost_with = [&](int32_t tx, int32_t ty) -> std::optional<size_t> {
            for (size_t i = 0; i < ghost_count; ++i) {
                const int32_t gx = tx + ghost_offset_x[i], gy = ty + ghost_offset_y[i];
                if (gx >= 0 && gx < dim_x && gy >= 0 && gy < dim_y)
                    return i;
            }
            return std::nullopt;
        };
        const auto visit = [&](int32_t tx, int32_t ty) {
            const int32_t px = shift_x + tile_px(zoom, tx), py = shift_y + tile_px(zoom, ty);
            if (!on_screen(px, py))
                return;
            if (const auto ghost = newest_ghost_with(tx, ty))
                draw(ghost, tx + ghost_offset_x[*ghost], ty + ghost_offset_y[*ghost], px, py);
            else
                draw(ghost, std::clamp(tx, 0, dim_x - 1), std::clamp(ty, 0, dim_y - 1), px, py);
        };

        // Only the tiles around DF's arrays, as far out as the shift can bring into view.
        const int32_t reach_x = std::abs(shift_x) / tile_size + 1;
        const int32_t reach_y = std::abs(shift_y) / tile_size + 1;
        for (int32_t tx = -reach_x; tx < dim_x + reach_x; ++tx) {
            for (int32_t ty = -reach_y; ty < 0; ++ty)
                visit(tx, ty);
            if (tx < 0 || tx >= dim_x)
                for (int32_t ty = 0; ty < dim_y; ++ty)
                    visit(tx, ty);
            for (int32_t ty = dim_y; ty < dim_y + reach_y; ++ty)
                visit(tx, ty);
        }
    }

private:
    // A move of some tiles along one axis: the map may lag as far as the ghosts reach. Ghosts from
    // before a move along the other axis miss a part of the strip, so those do not count.
    void glide_along(axis &along, int32_t tiles, const offsets &offset_along, axis &across,
                     const offsets &offset_across) {
        int32_t lowest = 0, highest = 0;
        for (size_t i = 0; i < ghost_count && !offset_across[i]; ++i) {
            lowest = std::min(lowest, offset_along[i]);
            highest = std::max(highest, offset_along[i]);
        }
        along.lag = std::clamp(along.lag + float(tiles), float(lowest), float(highest));
        across.lag = 0; // the other axis lands at once
    }

    // shortcut: of the diagonal moves only a single step (walking in adventure mode) glides.
    // DF never filled the corners a move uncovers: a tile beside them passes for one tile,
    // not for more.
    void glide_diagonally(int32_t dx, int32_t dy) {
        const bool single_step = std::abs(dx) == 1 && std::abs(dy) == 1;
        x.lag = single_step ? std::clamp(x.lag + float(dx), -1.0f, 1.0f) : 0;
        y.lag = single_step ? std::clamp(y.lag + float(dy), -1.0f, 1.0f) : 0;
    }
};

// When to have DF redraw the minimap, for the box that shows the camera. One redraw takes about
// 3 ms (measured under Wine), far more than the rest of the plugin, so not for every tile.
struct minimap_redraw {
    static constexpr uint32_t interval_ms = 200;
    bool due = false;
    uint32_t last_redraw_ms = 0;

    // Call each frame. True if DF should redraw now: at times during a scroll, and at its end.
    bool next_frame(bool camera_moved, bool scrolling, uint32_t now_ms) {
        due |= camera_moved;
        if (!due || (scrolling && now_ms - last_redraw_ms < interval_ms))
            return false;
        due = false;
        last_redraw_ms = now_ms;
        return true;
    }
};

} // namespace smooth_scroll
