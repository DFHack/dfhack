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

// Which tiles are in the border. Only their positions on the map are kept here; the caller has an
// array of cell_columns * cell_rows cells for the tiles themselves, stored column by column as DF
// does.
//
// A tile's cell follows from its position: (x modulo cell_columns, y modulo cell_rows). With 22
// columns of cells, map column 25 goes in cell column 3, and so does column 47. So when the camera
// moves, the tiles already in the border stay where they are, and only new ones are copied. There
// are cells for the view and the border together, so no two tiles of the border share one.
struct border_tiles {
    // Of a tile on the map, or of a cell.
    struct position {
        int32_t x, y;
        bool operator==(const position &) const = default;
    };
    // Tiles to copy from the view to the border. They lie next to each other in both, so only the
    // index of the first is given.
    struct copy_range {
        size_t first_in_view, first_in_border, count;
    };

    int32_t cell_columns = 0, cell_rows = 0;
    std::vector<std::optional<position>> tile_in_cell; // by index_of the cell
    std::vector<copy_range> ranges_to_copy;            // for the last camera move

    // Empties the border and makes it fit a view of this many columns and rows.
    void reset(int32_t view_dim_x, int32_t view_dim_y) {
        // The border is one tile wide on each side of the view. That is enough, as the map is
        // always less than a tile behind the camera.
        cell_columns = view_dim_x + 2;
        cell_rows = view_dim_y + 2;
        tile_in_cell.assign(size_t(cell_columns) * size_t(cell_rows), std::nullopt);
    }

    // The cell for a map tile, which may be left of the map or above it.
    position cell_of(position tile) const {
        return {(tile.x % cell_columns + cell_columns) % cell_columns,
                (tile.y % cell_rows + cell_rows) % cell_rows};
    }

    // Where a cell is in the caller's array.
    size_t index_of(position cell) const { return size_t(cell.x * cell_rows + cell.y); }

    // The cell that holds this map tile, if it is in the border.
    std::optional<position> find(position tile) const {
        const position cell = cell_of(tile);
        if (tile_in_cell[index_of(cell)] != tile)
            return std::nullopt;
        return cell;
    }

    // Puts a tile in the border that was never in the view, and returns the index of the cell to
    // fill for it.
    size_t add(position tile) {
        const size_t index = index_of(cell_of(tile));
        tile_in_cell[index] = tile;
        return index;
    }

    // The camera moved: the top left tile of the view was old_view and is now new_view. Of the
    // tiles that left the view, puts those right next to the new view in the border, and returns
    // what the caller must copy for that.
    const std::vector<copy_range> &camera_moved(position old_view, position new_view) {
        ranges_to_copy.clear();
        const int32_t view_dim_x = cell_columns - 2, view_dim_y = cell_rows - 2;
        // The part of the old view that is in the new view or its border.
        const int32_t first_x = std::max(old_view.x, new_view.x - 1);
        const int32_t end_x = std::min(old_view.x, new_view.x + 1) + view_dim_x;
        const int32_t first_y = std::max(old_view.y, new_view.y - 1);
        const int32_t end_y = std::min(old_view.y, new_view.y + 1) + view_dim_y;
        // Adds the tiles of column x from row y up to part_end_y. Where the cells wrap
        // around to row 0, a new range starts.
        const auto add_column_part = [&](int32_t x, int32_t y, int32_t part_end_y) {
            while (y < part_end_y) {
                const position cell = cell_of({x, y});
                const int32_t count = std::min(part_end_y - y, cell_rows - cell.y);
                const int32_t first_in_view = (x - old_view.x) * view_dim_y + y - old_view.y;
                const size_t first_in_border = index_of(cell);
                ranges_to_copy.push_back({size_t(first_in_view), first_in_border, size_t(count)});
                for (int32_t i = 0; i < count; ++i)
                    tile_in_cell[first_in_border + size_t(i)] = position{x, y + i};
                y += count;
            }
        };
        for (int32_t x = first_x; x < end_x; ++x) {
            if (x < new_view.x || x >= new_view.x + view_dim_x) {
                add_column_part(x, first_y, end_y);
            } else { // only the rows above and below the new view
                add_column_part(x, first_y, std::min(end_y, new_view.y));
                add_column_part(x, std::max(first_y, new_view.y + view_dim_y), end_y);
            }
        }
        return ranges_to_copy;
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
    std::pair<int32_t, int32_t> shift_px(int32_t viewport_zoom_factor) const {
        const auto px = [viewport_zoom_factor](float lag) {
            return int32_t(std::lround(lag * float(viewport_zoom_factor) / 4));
        };
        return {px(lag_x.tiles), px(lag_y.tiles)};
    }

    // The map is drawn where the camera is.
    void jump_to_camera() { lag_x.tiles = lag_y.tiles = 0; }

    // Finds the tiles on the part of the screen that the view does not cover while the map is drawn
    // shifted by (shift_x, shift_y) pixels. For each it calls visit(x, y, px, py): tile (x, y),
    // counted from the view's top left tile, belongs at (px, py), in pixels from where the map
    // starts without a shift.
    template <class Visit>
    static void each_uncovered_tile(int32_t viewport_zoom_factor, int32_t dim_x, int32_t dim_y,
                                    int32_t shift_x, int32_t shift_y, Visit visit) {
        const int32_t tile_size = std::max(tile_start_px(viewport_zoom_factor, 1), 1);
        const int32_t width = tile_start_px(viewport_zoom_factor, dim_x);
        const int32_t height = tile_start_px(viewport_zoom_factor, dim_y);
        const auto visit_if_visible = [&](int32_t tx, int32_t ty) {
            const int32_t px = shift_x + tile_start_px(viewport_zoom_factor, tx);
            const int32_t py = shift_y + tile_start_px(viewport_zoom_factor, ty);
            if (px + tile_size > 0 && px < width && py + tile_size > 0 && py < height)
                visit(tx, ty, px, py);
        };

        // The map lags less than a tile, so only the tiles right next to the view can show.
        for (int32_t tx = -1; tx <= dim_x; ++tx) {
            visit_if_visible(tx, -1);
            if (tx < 0 || tx >= dim_x)
                for (int32_t ty = 0; ty < dim_y; ++ty)
                    visit_if_visible(tx, ty);
            visit_if_visible(tx, dim_y);
        }
    }

    // The tiles on that part of the screen that we have no picture of: they are not in the border,
    // nor were they in the last view (what leaves the view goes in the border). `last` and `camera`
    // are the top left tiles of the last view and the new one.
    //
    // Only a diagonal scroll has such tiles, two for each tile it moves. Say the camera goes from
    // (10, 10) to (11, 11) with a view of 20 by 20. Column 10 and row 10 still show at the left and
    // the top of the screen, down to tile (10, 30) and across to tile (30, 10). The last view ended
    // at column 29 and row 29, so it had neither of those two.
    std::vector<border_tiles::position> unknown_tiles(int32_t viewport_zoom_factor,
                                                  border_tiles::position last,
                                                  border_tiles::position camera, int32_t dim_x,
                                                  int32_t dim_y) const {
        std::vector<border_tiles::position> unknown;
        const auto [shift_x, shift_y] = shift_px(viewport_zoom_factor);
        each_uncovered_tile(viewport_zoom_factor, dim_x, dim_y, shift_x, shift_y,
                            [&](int32_t tx, int32_t ty, int32_t, int32_t) {
            const border_tiles::position t = {camera.x + tx, camera.y + ty};
            const bool in_last_view = t.x >= last.x && t.x < last.x + dim_x &&
                                      t.y >= last.y && t.y < last.y + dim_y;
            if (!in_last_view && !border.find(t))
                unknown.push_back(t);
        });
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
