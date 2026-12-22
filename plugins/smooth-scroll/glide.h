#pragma once

// The scrolling logic of smooth-scroll, apart from DF so it can be tested.
//
// The idea: DF can only put its camera (window_x and window_y) on a whole tile, so by itself the
// map jumps from tile to tile. This plugin lets the camera go ahead and draws the map a little
// behind it, closer every frame, until the two meet. The words used below:
//   camera     where DF looks: always a whole tile
//   map        where the map is drawn on screen: anywhere between two tiles
//   lag        how far the map is still behind the camera, in tiles: less than 1 along x and y
//   view       the tiles the camera sees; DF knows how to draw these tiles and no others
//   border     the tiles just outside the view, as they looked when they were last in it
//
// Why a border: say the camera goes from tile 10 to 11 and the map is drawn at 10.3. The left
// edge of the screen still shows most of tile 10, but the view now starts at tile 11. So tile 10
// is drawn from the border.
//
// In this file:
//   tile_px         where a column or row of tiles is on screen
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
#include <optional>
#include <utility>
#include <vector>

namespace smooth_scroll {

// How fast a held camera key moves the map, in tiles per second, unless `smooth-scroll speed`
// says otherwise.
constexpr float default_speed = 12;

// Each frame moves the map by its speed times the time since the frame before. After a hitch (DF
// saving, a slow frame) that would be a jump of many tiles, so a frame counts for at most this
// long: the map stands still with the game, then goes on from where it was.
constexpr uint32_t max_frame_ms = 100;

// How many columns and rows the border has on each side of the view. The map lags less than a tile,
// so only the ones right next to the view are ever drawn, and a straight scroll needs no more.
//
// The second is for the corners of a diagonal scroll. Say column 98 is the left edge of the view.
// The player scrolls right until the view starts at column 100, so 98 is now two columns outside
// it. Then the player scrolls up and to the left. When the view is back at column 98 it has also
// moved up a row, and its old bottom row shows below it for a moment. The left end of that row is
// in column 98, which was not in view since: only the border still has that tile.
constexpr int32_t border_width = 2;

// Where column n or row n of the view is drawn on screen. This works on one axis at a time: for a
// column the result is its left edge, for a row its top edge, in pixels from column or row 0.
// It must round as DF's update_viewport_tile does, or gaps show between tiles. Columns left of the
// view and rows above it have a negative n; those round down too, to be spaced like the others.
inline int32_t tile_px(int32_t zoom, int32_t n) {
    const int64_t px_times_128 = int64_t(zoom) * 32 * n;
    return int32_t(px_times_128 >= 0 ? px_times_128 / 128 : -((-px_times_128 + 127) / 128));
}

// Which tiles are in the border. Only their places are kept here; the caller has an array of
// dim_x * dim_y cells for the tiles themselves, stored column by column as DF does.
//
// A map tile's cell follows from its place on the map: (x modulo dim_x, y modulo dim_y). So when
// the camera moves, the tiles already in the border stay where they are, and only those that just
// left the view are copied. The cells have room for the view and the border together, so no two
// tiles of the border share one.
struct border_tiles {
    struct tile {
        int32_t x, y;
        bool operator==(const tile &) const = default;
    };
    // Tiles to copy that lie next to each other, both in the view and in the border's cells.
    struct run {
        size_t view_first, border_first, count;
    };

    int32_t dim_x = 0, dim_y = 0;
    std::vector<std::optional<tile>> tile_in; // by cell
    std::vector<run> runs;                    // what the last camera move has to copy

    // Empties the border, for a view of this many columns and rows.
    void clear(int32_t view_dim_x, int32_t view_dim_y) {
        dim_x = view_dim_x + 2 * border_width;
        dim_y = view_dim_y + 2 * border_width;
        tile_in.assign(size_t(dim_x) * size_t(dim_y), std::nullopt);
    }

    // The cell for a map tile, which may be left of the map or above it.
    tile cell_of(tile t) const {
        return {(t.x % dim_x + dim_x) % dim_x, (t.y % dim_y + dim_y) % dim_y};
    }

    // The cell that holds this map tile, if it is in the border.
    std::optional<tile> find(tile t) const {
        const tile cell = cell_of(t);
        if (tile_in[size_t(cell.x * dim_y + cell.y)] != t)
            return std::nullopt;
        return cell;
    }

    // The top left tile of the view was `from` and is now `to`. Puts the tiles that left the view
    // in the border, and returns what the caller must copy for that.
    const std::vector<run> &camera_moved(tile from, tile to) {
        runs.clear();
        const int32_t view_dim_x = dim_x - 2 * border_width, view_dim_y = dim_y - 2 * border_width;
        // The part of the old view that is in the new view or its border.
        const int32_t first_x = std::max(from.x, to.x - border_width);
        const int32_t end_x = std::min(from.x, to.x + border_width) + view_dim_x;
        const int32_t first_y = std::max(from.y, to.y - border_width);
        const int32_t end_y = std::min(from.y, to.y + border_width) + view_dim_y;
        const auto keep = [&](int32_t x, int32_t y, int32_t past_y) {
            while (y < past_y) {
                const tile cell = cell_of({x, y});
                const int32_t count = std::min(past_y - y, dim_y - cell.y);
                const size_t border_first = size_t(cell.x * dim_y + cell.y);
                runs.push_back({size_t((x - from.x) * view_dim_y + y - from.y), border_first,
                                size_t(count)});
                for (int32_t i = 0; i < count; ++i)
                    tile_in[border_first + size_t(i)] = tile{x, y + i};
                y += count;
            }
        };
        for (int32_t x = first_x; x < end_x; ++x) {
            if (x < to.x || x >= to.x + view_dim_x) {
                keep(x, first_y, end_y);
            } else {
                keep(x, first_y, std::min(end_y, to.y));
                keep(x, std::max(first_y, to.y + view_dim_y), end_y);
            }
        }
        return runs;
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
    std::pair<int32_t, int32_t> shift_px(int32_t zoom) const {
        const auto px = [zoom](float lag) { // a tile is zoom * 32 / 128 = zoom / 4 pixels
            return int32_t(std::lround(lag * float(zoom) / 4));
        };
        return {px(lag_x.tiles), px(lag_y.tiles)};
    }

    // The map is drawn where the camera is.
    void jump_to_camera() { lag_x.tiles = lag_y.tiles = 0; }

    // Finds what to draw on the part of the screen that the view no longer covers, now that the
    // map is drawn shifted by (shift_x, shift_y) pixels; camera is the top left tile of the view.
    // For each tile there it calls draw(in_border, x, y, px, py): draw the tile in cell (x, y) of
    // the border at (px, py), in pixels from where the map starts without a shift. A diagonal
    // scroll also uncovers a bit of the corners, where the tile was often never in view. If the
    // border does not have it, in_border is false and (x, y) is the nearest tile of the view,
    // drawn there as a stand-in.
    template <class Draw>
    void each_uncovered_tile(int32_t zoom, border_tiles::tile camera, int32_t dim_x, int32_t dim_y,
                             int32_t shift_x, int32_t shift_y, Draw draw) const {
        const int32_t tile_size = std::max(tile_px(zoom, 1), 1);
        const int32_t width = tile_px(zoom, dim_x), height = tile_px(zoom, dim_y);
        const auto draw_if_visible = [&](int32_t tx, int32_t ty) {
            const int32_t px = shift_x + tile_px(zoom, tx), py = shift_y + tile_px(zoom, ty);
            if (px + tile_size <= 0 || px >= width || py + tile_size <= 0 || py >= height)
                return;
            if (const auto cell = border.find({camera.x + tx, camera.y + ty}))
                draw(true, cell->x, cell->y, px, py);
            else
                draw(false, std::clamp(tx, 0, dim_x - 1), std::clamp(ty, 0, dim_y - 1), px, py);
        };

        // The map lags less than a tile, so only the tiles right next to the view can show.
        for (int32_t tx = -1; tx <= dim_x; ++tx) {
            draw_if_visible(tx, -1);
            if (tx < 0 || tx >= dim_x)
                for (int32_t ty = 0; ty < dim_y; ++ty)
                    draw_if_visible(tx, ty);
            draw_if_visible(tx, dim_y);
        }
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
