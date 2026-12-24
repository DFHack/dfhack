#ifdef NDEBUG
#undef NDEBUG
#endif

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <utility>
#include <vector>

#include "scroll.h"

using namespace smooth_scroll;

namespace {

constexpr int32_t dim_x = 25, dim_y = 17;

// The view and the map as the plugin moves them, one call per frame. Each tile of the map has its
// own number, so that a test can tell which one is drawn.
struct view {
    drawn_map<int32_t> g;
    int32_t x = 100, y = 100;
    int32_t zoom = 32;
    int missing_filled = 0;

    view() { g.border.reset(dim_x, dim_y); }
    static int32_t number(int32_t tx, int32_t ty) { return (tx + 500) * 1000 + ty + 500; }
    float drawn_x() const { return float(x) - g.x_axis.tiles_behind; }
    float drawn_y() const { return float(y) - g.y_axis.tiles_behind; }
    void frame(float vx, float vy, uint32_t ms) {
        const int32_t px = x, py = y;
        if (vx != 0) x = g.x_axis.scroll(x, vx, ms, -12, 179); else g.x_axis.catch_up(ms);
        if (vy != 0) y = g.y_axis.scroll(y, vy, ms, -8, 183); else g.y_axis.catch_up(ms);
        fill_missing_tiles(px, py);
        if (x != px || y != py)
            view_moved(px, py);
        g.empty_border_if_caught_up();
    }
    // As the plugin does, before the tiles that left the view are copied.
    void fill_missing_tiles(int32_t from_x, int32_t from_y) {
        const auto missing = g.missing_tiles(zoom, df::coord2d(from_x, from_y), df::coord2d(x, y));
        assert(missing.size() <= size_t(std::abs(x - from_x) + std::abs(y - from_y)));
        for (const auto &t : missing)
            g.border.graphics[t] = number(t.x, t.y);
        missing_filled += int(missing.size());
    }
    void view_moved(int32_t from_x, int32_t from_y) {
        const df::coord2d from(from_x, from_y);
        g.border.view_moved(from, df::coord2d(x, y), [&](df::coord2d tile) {
            assert(g.border.in_view(from, tile)); // DF's arrays have no other tiles
            return number(tile.x, tile.y);
        });
    }

    // Checks that the map covers the screen: every pixel drawn once, and each uncovered tile with
    // the right graphics.
    void check_cover() {
        const auto shift = g.shift_px(zoom);
        const int32_t t = tile_start_px(zoom, 1);
        const int32_t w = tile_start_px(zoom, dim_x), h = tile_start_px(zoom, dim_y);
        std::vector<uint8_t> drawn(size_t(w * h), 0);
        const auto mark = [&](int32_t px, int32_t py) {
            assert(px >= -t && px <= w && py >= -t && py <= h); // at most just off screen
            for (int32_t j = std::max(py, 0); j < std::min(py + t, h); ++j)
                for (int32_t i = std::max(px, 0); i < std::min(px + t, w); ++i)
                    assert(!drawn[size_t(j * w + i)]++);
        };
        for (int32_t i = 0; i < dim_x; ++i)
            for (int32_t j = 0; j < dim_y; ++j) {
                const int32_t px = shift.x + tile_start_px(zoom, i);
                const int32_t py = shift.y + tile_start_px(zoom, j);
                if (px > -t && px < w && py > -t && py < h)
                    mark(px, py);
            }
        g.each_uncovered_tile(df::coord2d(x, y), shift, [&](df::coord2d tile) {
            mark(shift.x + tile_start_px(zoom, tile.x - x),
                 shift.y + tile_start_px(zoom, tile.y - y));
            assert(g.border.graphics.at(tile) == number(tile.x, tile.y));
        });
        for (const auto d : drawn)
            assert(d);
    }
};

bool near(float a, float b) { return std::fabs(a - b) < 2e-3f; }

// Tiles start where DF draws them, and the tile before the view ends where the view starts.
void test_tile_spacing() {
    assert(tile_start_px(128, 1) == 32 && tile_start_px(192, 1) == 48);
    assert(tile_start_px(192, 2) == 96 && tile_start_px(192, -1) == -48);
    assert(tile_start_px(101, 1) == 25 && tile_start_px(101, 4) == 101);
    for (int32_t zoom = 4; zoom < 1000; ++zoom)
        assert(tile_start_px(zoom, -1) + tile_start_px(zoom, 1) == 0);
}

// Held: the map moves at the set speed from the first frame, the view under a tile ahead.
// Let go: it goes on at that speed to the next whole tile and no further.
void test_held_key_moves_the_map() {
    for (const float v : {0.008f, -0.008f, 0.025f, -0.025f, 0.1f})
        for (const uint32_t ms : {7u, 20u, 50u})
            for (int frames = 1; frames < 15; ++frames) {
                view s;
                for (int i = 1; i <= frames; ++i) {
                    s.frame(v, 0, ms);
                    assert(near(s.drawn_x(), 100 + v * float(ms) * float(i)));
                    assert(s.g.x_axis.tiles_behind * (v > 0 ? 1 : -1) > -2e-3f);
                    assert(std::fabs(s.g.x_axis.tiles_behind) < 1);
                    s.check_cover();
                }
                const int32_t end = s.x;
                const float from = s.drawn_x();
                s.frame(0, 0, 1);
                assert(near(std::fabs(s.drawn_x() - from),
                            std::min(std::fabs(v), std::fabs(float(end) - from))));
                s.frame(0, 0, 1000);
                assert(s.x == end && s.g.x_axis.tiles_behind == 0 && s.y == 100);
                assert(s.missing_filled == 0); // only a diagonal scroll has them
            }
}

// Turning back starts from where the map is drawn.
void test_turning_back() {
    view s;
    for (int i = 0; i < 5; ++i)
        s.frame(0.025f, 0, 20);
    s.frame(0.025f, 0, 8); // 2.7 tiles
    s.frame(-0.025f, 0, 8);
    assert(near(s.drawn_x(), 102.5f) && s.x == 102 && near(s.g.x_axis.tiles_behind, -0.5f));
    s.check_cover();
    s.frame(0.025f, 0, 0); // no time passed: the map stands still
    assert(near(s.drawn_x(), 102.5f) && s.x == 103);
}

// The map stops at DF's limit. One that is already past it is not pulled back, and stops at the
// next whole tile.
void test_map_edge() {
    view s;
    for (int i = 0; i < 400; ++i)
        s.frame(0.025f, -0.025f, 20);
    assert(s.x == 179 && s.y == -8 && s.g.x_axis.tiles_behind == 0 && s.g.y_axis.tiles_behind == 0);
    s.x = 185;
    s.frame(0.025f, 0, 20);
    assert(s.x == 185 && s.g.x_axis.tiles_behind == 0);
    s.frame(-0.025f, 0, 20);
    assert(s.x == 184 && near(s.drawn_x(), 184.5f));
    s.frame(0.025f, 0, 10); // turning back there does not make the map jump
    assert(near(s.drawn_x(), 184.75f));
    s.frame(0.025f, 0, 20); // and it stops on a whole tile
    assert(s.x == 185 && s.g.x_axis.tiles_behind == 0);
    s = {};
    s.x = -20;
    s.frame(-0.025f, 0, 20);
    assert(s.x == -20 && s.g.x_axis.tiles_behind == 0);
    s.frame(0.025f, 0, 20);
    s.frame(-0.025f, 0, 10);
    assert(near(s.drawn_x(), -19.75f));
    s.frame(-0.025f, 0, 20);
    assert(s.x == -20 && s.g.x_axis.tiles_behind == 0);
}

// The map also moves many tiles in one frame: 40 at 400 tiles per second and 100 ms.
void test_big_step() {
    view s;
    s.frame(0.4f, 0, 100);
    assert(s.x == 140 && near(s.drawn_x(), 140));
    s.check_cover();
}

// Any keys at any time, straight or diagonal, leave no gap.
void test_random_scrolling() {
    uint32_t seed = 12345;
    const auto rnd = [&](uint32_t n) {
        seed = seed * 1103515245u + 12345u;
        return (seed >> 8) % n;
    };
    for (const int32_t zoom : {16, 20, 32}) {
        view s;
        s.zoom = zoom;
        int vx = 0, vy = 0;
        for (int i = 0; i < 4000; ++i) {
            if (rnd(10) == 0) {
                vx = int(rnd(3)) - 1;
                vy = int(rnd(3)) - 1;
            }
            s.frame(0.025f * float(vx), 0.025f * float(vy), 5 + rnd(35));
            s.check_cover();
        }
    }
}

// After the key is let go the map catches up at the speed it had last, not at an earlier one.
void test_catch_up_speed() {
    view s;
    s.frame(0.024f, 0, 10); // fast, with Shift
    s.frame(0.012f, 0, 10); // Shift is let go
    s.frame(0, 0, 10);      // and the other key too
    assert(std::fabs(s.drawn_x() - 100.48f) < 0.001f);
}

// The slowest speed, 1 tile per second, also moves the map when a frame takes only 1 ms.
void test_slowest_speed() {
    view s;
    for (int i = 0; i < 1000; ++i)
        s.frame(0.001f, 0, 1);
    assert(std::fabs(s.drawn_x() - 101) < 0.01f);
}

// A steady diagonal scroll has two missing tiles for each tile it moves, each filled in once.
void test_diagonal() {
    view s;
    for (int i = 0; i < 100; ++i) {
        s.frame(0.0121f, 0.0121f, 10);
        s.check_cover();
    }
    assert(s.x == 113 && s.y == 113 && s.missing_filled == 2 * 13);
    s.frame(0.1f, 0.1f, 45); // 4.5 tiles in one frame
    s.check_cover();
    assert(s.x == 117 && s.missing_filled == 2 * 17);
}

// Turning back again and again halfway through a tile, during a diagonal scroll, still draws the
// row that the move down took out of view.
void test_zigzag() {
    view s;
    s.frame(0.025f, 0, 20);  // the view is at 101
    s.frame(0, 0.001f, 20);  // and one down
    for (int i = 0; i < 10; ++i) {
        s.frame(-0.025f, 0.001f, 20);
        s.check_cover();
        s.frame(0.025f, 0.001f, 20);
        s.check_cover();
    }
    assert(s.y == 101 && s.g.y_axis.tiles_behind > 0.5f);
}

// Any move of the view, also past the edge of the map and of more than a view, copies the right
// tiles.
void test_border_after_any_move() {
    uint32_t seed = 1;
    const auto rnd = [&](uint32_t n) {
        seed = seed * 1103515245u + 12345u;
        return int32_t((seed >> 8) % n);
    };
    view s;
    s.x = s.y = 0;
    for (int i = 0; i < 20000; ++i) {
        const int32_t from_x = s.x, from_y = s.y, most = i % 10 ? 3 : 40;
        s.x = std::clamp(from_x + rnd(uint32_t(2 * most + 1)) - most, -60, 60);
        s.y = std::clamp(from_y + rnd(uint32_t(2 * most + 1)) - most, -60, 60);
        s.view_moved(from_x, from_y);
        for (const auto &[tile, graphics] : s.g.border.graphics) // only tiles next to the view
            assert(tile.x >= s.x - 1 && tile.x <= s.x + dim_x && tile.y >= s.y - 1 &&
                   tile.y <= s.y + dim_y && !s.g.border.in_view(df::coord2d(s.x, s.y), tile));
        for (int32_t tx = s.x - 1; tx < s.x + dim_x + 1; ++tx)
            for (int32_t ty = s.y - 1; ty < s.y + dim_y + 1; ++ty) {
                const auto in = [&](int32_t vx, int32_t vy) {
                    return tx >= vx && tx < vx + dim_x && ty >= vy && ty < vy + dim_y;
                };
                const auto found = s.g.border.graphics.find(df::coord2d(tx, ty));
                const bool known = found != s.g.border.graphics.end();
                assert(known || in(s.x, s.y) || !in(from_x, from_y));
                assert(!known || found->second == view::number(tx, ty));
            }
    }
}

// Nothing is left of a border that is reset.
void test_border_reset() {
    view s;
    s.frame(0.025f, 0, 20);
    assert(!s.g.border.graphics.empty());
    s.g.border.reset(dim_x, dim_y);
    assert(s.g.border.graphics.empty());
}

// The border is kept while the map is behind the view, and emptied when it has caught up.
void test_border_at_rest() {
    view s;
    s.frame(0.025f, 0, 20);
    s.frame(0, 0.025f, 20); // now only y is behind
    assert(s.g.x_axis.tiles_behind == 0 && s.g.y_axis.tiles_behind != 0);
    assert(!s.g.border.graphics.empty());
    s.frame(0.025f, 0, 20); // and now only x
    assert(s.g.x_axis.tiles_behind != 0 && s.g.y_axis.tiles_behind == 0);
    assert(!s.g.border.graphics.empty());
    s.frame(0, 0, 20);
    assert(s.g.border.graphics.empty());
}

// If the view position is half a tile to the right of the drawn position, the map is drawn half a
// tile to the right: 16 pixels at zoom 128.
void test_shift() {
    view s;
    s.g.x_axis.tiles_behind = 0.5f;
    s.g.y_axis.tiles_behind = -0.25f;
    const auto normal = s.g.shift_px(128), closer = s.g.shift_px(192);
    assert(normal.x == 16 && normal.y == -8 && closer.x == 24 && closer.y == -12);

    // It is rounded to the nearest pixel.
    s.g.x_axis.tiles_behind = 0.99f; // 31.68 pixels at zoom 128
    s.g.y_axis.tiles_behind = -0.01f;
    assert(s.g.shift_px(128).x == 32 && s.g.shift_px(128).y == 0);
    s.g.x_axis.tiles_behind = 0.85f; // 21.9 pixels at zoom 103, where a tile is 25.75
    assert(s.g.shift_px(103).x == 22);

    s.g.y_axis.tiles_behind = 0.5f;
    s.g.jump_to_view();
    assert(s.g.x_axis.tiles_behind == 0 && s.g.y_axis.tiles_behind == 0);
}

// The minimap is redrawn at the first move, now and then during a scroll, and once at its end.
void test_minimap() {
    minimap_redraw m;
    int n = 0;
    for (uint32_t now = 1000; now < 1960; now += 20)
        n += m.next_frame(true, true, now);
    assert(n == 5 && m.next_frame(false, false, 1960) && !m.next_frame(false, false, 2400));
    assert(m.next_frame(true, true, 3000) && !m.next_frame(false, true, 3300));
    // The view stands still at the edge of the map while the key is still held.
    assert(m.next_frame(true, true, 4000) && !m.next_frame(true, true, 4100));
    assert(m.next_frame(false, true, 4200));
}

// Keys: each direction takes the key that went down last, until that key is up.
void test_keys() {
    constexpr size_t w = 26, d = 7, v = 25, shift = 225;
    held_keys h;
    const auto set = [&](size_t code, bool is_down) {
        h.key_event(code, is_down);
        h.next_frame();
    };
    h.next_frame();
    assert(!h.start_scroll(up, false) && h.speed_factor(up, down) == 0); // a script's key
    set(v, true); // some other key is held all along
    set(w, true);
    assert(h.start_scroll(up, false) && h.start_scroll(up, false));
    assert(h.speed_factor(up, down) == -1);
    set(d, true);
    set(v, true); // SDL repeats the other key: it did not go down again
    assert(h.start_scroll(right, false) && h.speed_factor(left, right) == 1);
    assert(h.speed_factor(up, down) == -1);
    h.next_frame();
    set(w, false);
    assert(h.speed_factor(up, down) == 0 && h.speed_factor(left, right) == 1);
    set(shift, true);
    assert(h.start_scroll(right, true) && h.speed_factor(left, right) == 2);
    set(v, false);
    for (int i = 0; i < held_keys::tap_counts_for_frames; ++i)
        h.next_frame();
    assert(h.speed_factor(left, right) == 2);
    assert(!h.start_scroll(up, false)); // the one key down already scrolls right
    set(d, false);
    assert(h.speed_factor(left, right) == 0);
    for (int i = 0; i < held_keys::tap_counts_for_frames; ++i)
        h.next_frame();
    assert(!h.start_scroll(left, true)); // only Shift is down

    // A tap moves the map for one frame, also if it is over before DF handles it or
    // before the next frame.
    for (const bool late : {false, true}) {
        h = {};
        h.key_event(d, true);
        if (!late)
            assert(h.start_scroll(right, false));
        h.key_event(d, false);
        if (late) {
            h.next_frame();
            assert(h.start_scroll(right, false));
        }
        h.next_frame();
        assert(h.speed_factor(left, right) == 1);
        h.next_frame();
        assert(h.speed_factor(left, right) == 0);
    }
    h.key_event(4000, true); // no such key

    // A key SDL cannot name does not hide the scroll key.
    h = {};
    h.key_event(82, true);
    h.key_event(0, true);
    assert(h.start_scroll(up, false) && h.scroll_keys[up].code == 82 && h.learned_codes[up] == 82);

    // A script's key while two others are down tells nothing about the key for up.
    h = {};
    h.key_event(d, true);
    h.key_event(v, true);
    h.start_scroll(up, false);
    h.scroll_keys = {};
    h.key_event(w, true);
    assert(h.start_scroll(up, false) && h.scroll_keys[up].code == w);

    // Two keys down before DF handles either: each direction still gets its own key.
    for (const bool up_first : {false, true})
        for (const bool rebound : {false, true}) {
            const size_t key_up = rebound ? 82 : w, key_right = rebound ? 79 : d;
            h = {};
            if (rebound)
                for (const auto &[code, dir] : {std::pair{key_up, up}, {key_right, right}}) {
                    set(code, true); // pressed alone once, which tells the key
                    assert(h.start_scroll(dir, false));
                    h.next_frame();
                    set(code, false);
                    for (int i = 0; i < held_keys::tap_counts_for_frames; ++i)
                        h.next_frame();
                }
            h.key_event(up_first ? key_up : key_right, true);
            h.key_event(up_first ? key_right : key_up, true);
            assert(h.start_scroll(up_first ? up : right, false));
            assert(h.start_scroll(up_first ? right : up, false));
            h.next_frame();
            assert(h.speed_factor(left, right) == 1 && h.speed_factor(up, down) == -1);
            set(key_up, false);
            assert(h.speed_factor(left, right) == 1 && h.speed_factor(up, down) == 0);
        }
}

// DF's default keys are known from the start, also when another key was pressed after them.
void test_default_keys() {
    constexpr size_t w = 26, s = 22, a = 4, d = 7, b = 5;
    for (const auto &[code, dir] : {std::pair{w, up}, {s, down}, {a, left}, {d, right}}) {
        held_keys h;
        h.key_event(code, true);
        h.key_event(b, true);
        assert(h.start_scroll(dir, false) && h.scroll_keys[dir].code == code);
    }
}

// A held key scrolls for as long as it is down. It stops when a menu takes the key, and goes on
// when DF scrolls again.
void test_held_for_long() {
    constexpr size_t w = 26, s = 22;
    held_keys h;
    h.key_event(w, true);
    for (const bool fast : {true, false}) { // with Shift, then without
        assert(h.start_scroll(up, fast) && h.speed_factor(up, down) == (fast ? -2 : -1));
        for (int i = 0; i < 100; ++i)
            h.next_frame();
        assert(h.speed_factor(up, down) == (fast ? -2 : -1));
    }
    h.stop_scroll(up);
    assert(h.speed_factor(up, down) == 0);
    assert(h.start_scroll(up, false) && h.speed_factor(up, down) == -1);
    h.key_event(s, true);
    assert(h.start_scroll(down, false) && h.speed_factor(up, down) == 0); // opposite keys
}

// Keys that are not DF's default ones: the one pressed last counts, and it is learned only if it
// was the only key down.
void test_rebound_keys() {
    constexpr size_t w = 26, d = 7, v = 25, arrow_up = 82, arrow_right = 79;
    held_keys h;
    h.key_event(v, true); // some other key is held all along
    h.key_event(arrow_up, true);
    h.key_event(v, true); // SDL reports it again: that is not a press
    assert(h.start_scroll(up, false) && h.scroll_keys[up].code == arrow_up);
    assert(h.learned_codes[up] == w);

    h = {};
    h.key_event(arrow_right, true);
    h.key_event(arrow_up, true); // before DF handles the first one
    assert(h.start_scroll(right, false) && h.start_scroll(up, false));
    assert(h.learned_codes[right] == d && h.learned_codes[up] == w);
}

// A key that is let go still counts for 4 frames, but no longer. Ctrl, Shift and Alt never do.
void test_keys_that_count() {
    constexpr size_t w = 26;
    held_keys h;
    for (const int frames : {5, 4}) { // two taps: DF gets to the first one too late
        h.key_event(w, true);
        h.key_event(w, false);
        for (int i = 0; i < frames; ++i)
            h.next_frame();
        assert(h.start_scroll(up, false) == (frames == 4));
    }
    for (size_t modifier = 224; modifier <= 231; ++modifier) {
        h = {};
        h.key_event(modifier, true);
        assert(!h.start_scroll(up, false));
    }
}

} // namespace

int main() {
    test_tile_spacing();
    test_held_key_moves_the_map();
    test_turning_back();
    test_map_edge();
    test_big_step();
    test_random_scrolling();
    test_catch_up_speed();
    test_slowest_speed();
    test_diagonal();
    test_zigzag();
    test_border_after_any_move();
    test_border_reset();
    test_border_at_rest();
    test_shift();
    test_minimap();
    test_keys();
    test_default_keys();
    test_held_for_long();
    test_rebound_keys();
    test_keys_that_count();
    return 0;
}
