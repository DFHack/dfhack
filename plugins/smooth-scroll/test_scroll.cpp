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

// DF's camera and the virtual camera as the plugin moves them, one call per frame. Each tile of
// the map has its own number, so that a test can tell which one is drawn.
struct cameras {
    smooth_scroll::virtual_camera virtual_camera;
    border_tiles<int32_t> border;
    int32_t df_x, df_y;
    int32_t zoom = 32;
    int tiles_filled = 0;

    cameras() { jump_to(100, 100); }

    static int32_t number(int32_t tx, int32_t ty) { return (tx + 500) * 1000 + ty + 500; }
    df::coord2d df_camera() const { return df::coord2d(df_x, df_y); }
    static df_view view_at(int32_t x, int32_t y) { return {df::coord2d(x, y), dim_x, dim_y}; }
    df_view view() const { return view_at(df_x, df_y); }
    float virtual_x() const { return virtual_camera.pos.x; }
    // Puts both cameras there, as when something else moved DF's.
    void jump_to(int32_t x, int32_t y) {
        df_x = x;
        df_y = y;
        virtual_camera.jump_to(df_camera());
    }
    void frame(float vx, float vy, uint32_t ms) {
        const int32_t px = df_x, py = df_y;
        const df::coord2d moved = virtual_camera.move(df_camera(), {vx, vy}, ms,
                                                      df::coord2d(-12, -8), df::coord2d(179, 183));
        df_x = moved.x;
        df_y = moved.y;
        if (df_x != px || df_y != py)
            update_border(px, py);
        if (virtual_camera.is_at(df_camera()))
            border.graphics.clear();
        fill_tiles_without_graphics(px, py);
    }
    // As the plugin does, after the tiles that left df_view are copied.
    void fill_tiles_without_graphics(int32_t from_x, int32_t from_y) {
        const auto tiles =
            border.tiles_without_graphics(virtual_camera.shift_px(df_camera(), zoom), view());
        assert(tiles.size() <= size_t(std::abs(df_x - from_x) + std::abs(df_y - from_y)));
        for (const auto &t : tiles)
            border.graphics[t] = number(t.x, t.y);
        tiles_filled += int(tiles.size());
    }
    void update_border(int32_t from_x, int32_t from_y) {
        const df_view old_df_view = view_at(from_x, from_y);
        border.update_graphics(old_df_view, view(), [&](df::coord2d tile) {
            // DF's arrays have no other tiles.
            assert(old_df_view.contains(tile));
            return number(tile.x, tile.y);
        });
    }

    // Checks that the map covers virtual_view: every pixel drawn once, and each border tile in it
    // with the right graphics.
    void check_cover() {
        const auto shift = virtual_camera.shift_px(df_camera(), zoom);
        const int32_t t = tile_start_px(zoom, 1);
        const int32_t w = tile_start_px(zoom, dim_x), h = tile_start_px(zoom, dim_y);
        std::vector<uint8_t> drawn(size_t(w * h), 0);
        const auto mark = [&](int32_t px, int32_t py) {
            assert(px >= -t && px <= w && py >= -t && py <= h); // at most just outside virtual_view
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
        view().each_border_tile_in_virtual_view(shift, [&](df::coord2d tile) {
            mark(shift.x + tile_start_px(zoom, tile.x - df_x),
                 shift.y + tile_start_px(zoom, tile.y - df_y));
            assert(border.graphics.at(tile) == number(tile.x, tile.y));
        });
        for (const auto d : drawn)
            assert(d);
    }
};

bool near(float a, float b) { return std::fabs(a - b) < 2e-3f; }

// Tiles start where DF draws them, and the tile before df_view ends where df_view starts.
void test_tile_spacing() {
    assert(tile_start_px(128, 1) == 32 && tile_start_px(192, 1) == 48);
    assert(tile_start_px(192, 2) == 96 && tile_start_px(192, -1) == -48);
    assert(tile_start_px(101, 1) == 25 && tile_start_px(101, 4) == 101);
    for (int32_t zoom = 4; zoom < 1000; ++zoom)
        assert(tile_start_px(zoom, -1) + tile_start_px(zoom, 1) == 0);
}

// Held: the virtual camera moves at the set speed from the first frame, DF's under a tile ahead.
// Let go: it goes on at that speed to the next whole tile and no further.
void test_held_key_moves_the_map() {
    for (const float v : {0.008f, -0.008f, 0.025f, -0.025f, 0.1f})
        for (const uint32_t ms : {7u, 20u, 50u})
            for (int frames = 1; frames < 15; ++frames) {
                cameras s;
                for (int i = 1; i <= frames; ++i) {
                    s.frame(v, 0, ms);
                    assert(near(s.virtual_x(), 100 + v * float(ms) * float(i)));
                    assert((float(s.df_x) - s.virtual_x()) * (v > 0 ? 1 : -1) >= 0);
                    assert(std::fabs(float(s.df_x) - s.virtual_x()) < 1);
                    s.check_cover();
                }
                const int32_t end = s.df_x;
                const float from = s.virtual_x();
                s.frame(0, 0, 1);
                assert(near(std::fabs(s.virtual_x() - from),
                            std::min(std::fabs(v), std::fabs(float(end) - from))));
                s.frame(0, 0, 1000);
                assert(s.df_x == end && s.virtual_x() == float(end) && s.df_y == 100);
                assert(s.tiles_filled == 0); // only a diagonal scroll has them
            }
}

// Turning back starts from where the virtual camera is.
void test_turning_back() {
    cameras s;
    for (int i = 0; i < 5; ++i)
        s.frame(0.025f, 0, 20);
    s.frame(0.025f, 0, 8); // 2.7 tiles
    s.frame(-0.025f, 0, 8);
    assert(near(s.virtual_x(), 102.5f) && s.df_x == 102);
    s.check_cover();
    s.frame(0.025f, 0, 0); // no time passed: the virtual camera stands still
    assert(near(s.virtual_x(), 102.5f) && s.df_x == 103);
}

// The virtual camera stops at DF's limit. If it is already past that, it is not pulled back,
// and stops at the next whole tile.
void test_map_edge() {
    cameras s;
    for (int i = 0; i < 400; ++i)
        s.frame(0.025f, -0.025f, 20);
    assert(s.df_x == 179 && s.df_y == -8 && s.virtual_camera.is_at(s.df_camera()));
    for (int i = 0; i < 400; ++i)
        s.frame(-0.025f, 0.025f, 20);
    assert(s.df_x == -12 && s.df_y == 183 && s.virtual_camera.is_at(s.df_camera()));
    s.jump_to(185, 100);
    s.frame(0.025f, 0, 20);
    assert(s.df_x == 185 && s.virtual_x() == 185);
    s.frame(-0.025f, 0, 20);
    assert(s.df_x == 184 && near(s.virtual_x(), 184.5f));
    s.frame(0.025f, 0, 10); // turning back there goes no further out, and does not jump
    assert(s.df_x == 184 && near(s.virtual_x(), 184.25f));
    s.frame(0.025f, 0, 20); // and it stops on a whole tile
    assert(s.df_x == 184 && s.virtual_x() == 184);
    s.jump_to(-20, 100);
    s.frame(-0.025f, 0, 20);
    assert(s.df_x == -20 && s.virtual_x() == -20);
    s.frame(0.025f, 0, 20);
    s.frame(-0.025f, 0, 10);
    assert(s.df_x == -19 && near(s.virtual_x(), -19.25f));
    s.frame(-0.025f, 0, 20);
    assert(s.df_x == -19 && s.virtual_x() == -19);
}

// The virtual camera also moves many tiles in one frame: 40 at 400 tiles per second and 100 ms.
void test_big_step() {
    cameras s;
    s.frame(0.4f, 0, 100);
    assert(s.df_x == 140 && near(s.virtual_x(), 140));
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
        cameras s;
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

// After the key is let go the virtual camera catches up at the speed it had last, not at an earlier
// one.
void test_catch_up_speed() {
    cameras s;
    s.frame(0.024f, 0, 10); // fast, with Shift
    s.frame(0.012f, 0, 10); // Shift is let go
    s.frame(0, 0, 10);      // and the other key too
    assert(std::fabs(s.virtual_x() - 100.48f) < 0.001f);

    s.jump_to(100, 100);
    s.frame(0.012f, 0.024f, 10); // each axis has its own speed
    s.frame(0, 0, 10);
    assert(near(s.virtual_camera.pos.x, 100.24f) && near(s.virtual_camera.pos.y, 100.48f));
}

// The slowest speed, 1 tile per second, also moves the virtual camera when a frame takes 1 ms.
void test_slowest_speed() {
    cameras s;
    for (int i = 0; i < 1000; ++i)
        s.frame(0.001f, 0, 1);
    assert(std::fabs(s.virtual_x() - 101) < 0.01f);
}

// A steady diagonal scroll has two border tiles without graphics for each tile it moves, each
// filled once.
void test_diagonal() {
    cameras s;
    for (int i = 0; i < 100; ++i) {
        s.frame(0.0121f, 0.0121f, 10);
        s.check_cover();
    }
    assert(s.df_x == 113 && s.df_y == 113 && s.tiles_filled == 2 * 13);
    s.frame(0.1f, 0.1f, 45); // 4.5 tiles in one frame
    s.check_cover();
    assert(s.df_x == 117 && s.tiles_filled == 2 * 17);
}

// Turning back again and again halfway through a tile, during a diagonal scroll, still draws the
// row that the move down took out of df_view.
void test_zigzag() {
    cameras s;
    s.frame(0.025f, 0, 20);  // DF's camera is at 101
    s.frame(0, 0.001f, 20);  // and one down
    for (int i = 0; i < 10; ++i) {
        s.frame(-0.025f, 0.001f, 20);
        s.check_cover();
        s.frame(0.025f, 0.001f, 20);
        s.check_cover();
    }
    assert(s.df_y == 101 && s.virtual_camera.pos.y < 100.5f);
}

// Any move of DF's camera, also past the edge of the map and of more than a df_view, copies the
// right tiles.
void test_border_after_any_move() {
    uint32_t seed = 1;
    const auto rnd = [&](uint32_t n) {
        seed = seed * 1103515245u + 12345u;
        return int32_t((seed >> 8) % n);
    };
    cameras s;
    s.df_x = s.df_y = 0;
    for (int i = 0; i < 20000; ++i) {
        const int32_t from_x = s.df_x, from_y = s.df_y, most = i % 10 ? 3 : 40;
        s.df_x = std::clamp(from_x + rnd(uint32_t(2 * most + 1)) - most, -60, 60);
        s.df_y = std::clamp(from_y + rnd(uint32_t(2 * most + 1)) - most, -60, 60);
        s.update_border(from_x, from_y);
        // Only tiles next to df_view.
        for (const auto &[tile, graphics] : s.border.graphics)
            assert(tile.x >= s.df_x - 1 && tile.x <= s.df_x + dim_x && tile.y >= s.df_y - 1 &&
                   tile.y <= s.df_y + dim_y && !s.view().contains(tile));
        for (int32_t tx = s.df_x - 1; tx < s.df_x + dim_x + 1; ++tx)
            for (int32_t ty = s.df_y - 1; ty < s.df_y + dim_y + 1; ++ty) {
                const auto in = [&](int32_t vx, int32_t vy) {
                    return tx >= vx && tx < vx + dim_x && ty >= vy && ty < vy + dim_y;
                };
                const auto found = s.border.graphics.find(df::coord2d(tx, ty));
                const bool known = found != s.border.graphics.end();
                assert(known || in(s.df_x, s.df_y) || !in(from_x, from_y));
                assert(!known || found->second == cameras::number(tx, ty));
            }
    }
}

// The border is kept while the virtual camera is behind, and emptied when it has caught up.
void test_border_at_rest() {
    cameras s;
    s.frame(0.025f, 0, 20);
    s.frame(0, 0.025f, 20); // now only y is behind
    assert(s.virtual_x() == float(s.df_x) && s.virtual_camera.pos.y != float(s.df_y));
    assert(!s.border.graphics.empty());
    s.frame(0.025f, 0, 20); // and now only x
    assert(s.virtual_x() != float(s.df_x) && s.virtual_camera.pos.y == float(s.df_y));
    assert(!s.border.graphics.empty());
    s.frame(0, 0, 20);
    assert(s.border.graphics.empty());
}

// If DF's camera is half a tile to the right of the virtual camera, DF's picture is drawn half a
// tile to the right: 16 pixels at zoom 128.
void test_shift() {
    virtual_camera v;
    const df::coord2d df_camera(11, 20);
    v.pos.x = 10.5f;
    v.pos.y = 20.25f;
    const auto normal = v.shift_px(df_camera, 128), closer = v.shift_px(df_camera, 192);
    assert(normal.x == 16 && normal.y == -8 && closer.x == 24 && closer.y == -12);

    // It is rounded down.
    v.pos.x = 10.01f; // 31.68 pixels at zoom 128
    v.pos.y = 20.01f;
    assert(v.shift_px(df_camera, 128).x == 31 && v.shift_px(df_camera, 128).y == 0);
    v.pos.x = 10.15f; // 21.9 pixels at zoom 103, where a tile is 25.75
    assert(v.shift_px(df_camera, 103).x == 21);

    // One tile behind, the most there is, the border tiles still reach the edges of virtual_view,
    // also at zooms where a tile is not a whole number of pixels.
    v.pos.x = 10;
    v.pos.y = 21;
    for (int32_t zoom = 16; zoom <= 768; ++zoom) {
        const auto shift = v.shift_px(df_camera, zoom);
        assert(shift.x + tile_start_px(zoom, -1) <= 0);
        assert(shift.y + tile_start_px(zoom, dim_y + 1) >= tile_start_px(zoom, dim_y));
    }

    v.jump_to(df_camera);
    assert(v.is_at(df_camera) && v.pos.x == 11 && v.pos.y == 20);
}

// The minimap is redrawn at the first move, now and then during a scroll, and once at its end.
void test_minimap() {
    minimap_redraw m;
    int n = 0;
    for (uint32_t now = 1000; now < 1960; now += 20)
        n += m.should_redraw(true, true, now);
    assert(n == 5 && m.should_redraw(false, false, 1960) && !m.should_redraw(false, false, 2400));
    assert(m.should_redraw(true, true, 3000) && !m.should_redraw(false, true, 3300));
    // DF's camera stands still at the edge of the map while the key is still held.
    assert(m.should_redraw(true, true, 4000) && !m.should_redraw(true, true, 4100));
    assert(m.should_redraw(false, true, 4200));
}

// Keys: each direction takes the key that went down last, until that key is up.
void test_keys() {
    constexpr size_t w = 26, d = 7, v = 25, shift = 225;
    held_keys h;
    const auto set = [&](size_t code, bool is_down) {
        h.key_event(code, is_down);
        h.forget_released_keys();
    };
    h.forget_released_keys();
    assert(!h.start_scroll(up, false) && h.speed_factor(up, down) == 0); // a script's key
    set(v, true); // some other key is held all along
    set(w, true);
    assert(h.start_scroll(up, false) && h.start_scroll(up, false));
    assert(h.speed_factor(up, down) == -1);
    set(d, true);
    set(v, true); // SDL repeats the other key: it did not go down again
    assert(h.start_scroll(right, false) && h.speed_factor(left, right) == 1);
    assert(h.speed_factor(up, down) == -1);
    h.forget_released_keys();
    set(w, false);
    assert(h.speed_factor(up, down) == 0 && h.speed_factor(left, right) == 1);
    set(shift, true);
    assert(h.start_scroll(right, true) && h.speed_factor(left, right) == 2);
    set(v, false);
    for (int i = 0; i < held_keys::tap_counts_for_frames; ++i)
        h.forget_released_keys();
    assert(h.speed_factor(left, right) == 2);
    assert(!h.start_scroll(up, false)); // the one key down already scrolls right
    set(d, false);
    assert(h.speed_factor(left, right) == 0);
    for (int i = 0; i < held_keys::tap_counts_for_frames; ++i)
        h.forget_released_keys();
    assert(!h.start_scroll(left, true)); // only Shift is down

    // A tap moves the virtual camera for one frame, also if it is over before DF handles it or
    // before the next frame.
    for (const bool late : {false, true}) {
        h = {};
        h.key_event(d, true);
        if (!late)
            assert(h.start_scroll(right, false));
        h.key_event(d, false);
        if (late) {
            h.forget_released_keys();
            assert(h.start_scroll(right, false));
        }
        h.forget_released_keys();
        assert(h.speed_factor(left, right) == 1);
        h.forget_released_keys();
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
                    h.forget_released_keys();
                    set(code, false);
                    for (int i = 0; i < held_keys::tap_counts_for_frames; ++i)
                        h.forget_released_keys();
                }
            h.key_event(up_first ? key_up : key_right, true);
            h.key_event(up_first ? key_right : key_up, true);
            assert(h.start_scroll(up_first ? up : right, false));
            assert(h.start_scroll(up_first ? right : up, false));
            h.forget_released_keys();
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
            h.forget_released_keys();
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
            h.forget_released_keys();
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
