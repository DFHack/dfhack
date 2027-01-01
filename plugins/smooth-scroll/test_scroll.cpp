#ifdef NDEBUG
#undef NDEBUG
#endif

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

#include "scroll.h"

using namespace smooth_scroll;

namespace {

// DF's camera and the virtual camera as the plugin moves them, one call per frame.
struct cameras {
    smooth_scroll::virtual_camera virtual_camera;
    int32_t window_w = 25 * 8, window_h = 17 * 8; // in pixels
    int32_t zoom = 32;

    cameras() { jump_to(100, 100); }

    int32_t df_x() const { return virtual_camera.df_camera().x; }
    int32_t df_y() const { return virtual_camera.df_camera().y; }
    float virtual_x() const { return virtual_camera.pos.x; }
    // Puts both cameras there, as when something else moved DF's.
    void jump_to(int32_t x, int32_t y) { virtual_camera.jump_to(df::coord2d(x, y)); }
    void frame(float vx, float vy, uint32_t ms) {
        virtual_camera.move({vx, vy}, ms, df::coord2d(-12, -8), df::coord2d(179, 183));
    }

    // Checks that DF's picture, with its extra tiles, covers the window, and that each tile is where the
    // virtual camera has it, to the pixel.
    void check_cover() const {
        const auto shift = virtual_camera.shift_px(zoom);
        const auto check = [&](int32_t shift_px, float pos, int32_t df_camera, int32_t window_px) {
            const int32_t tile_px = zoom / 4;                            // as DF rounds it for the number of tiles
            const int32_t dim = (window_px + tile_px - 1) / tile_px + 1; // with the extra tile that shows
            assert(shift_px <= 0 && shift_px > -(zoom + 3) / 4);
            assert(shift_px + dim * zoom / 4 >= window_px);
            assert(std::fabs(float(shift_px) - (float(df_camera) - pos) * float(zoom) / 4) < 1.01f);
        };
        check(shift.x, virtual_camera.pos.x, df_x(), window_w);
        check(shift.y, virtual_camera.pos.y, df_y(), window_h);
        // One extra tile shows, and the top of a wagon is drawn one column and two rows from the wagon's own tile.
        assert(smooth_scroll::extra_tiles.x >= 1 + 1 && smooth_scroll::extra_tiles.y >= 1 + 2);
    }
};

bool near(float a, float b) { return std::fabs(a - b) < 2e-3f; }

// Held: the virtual camera moves at the set speed from the first frame, with DF's on the tile it is in.
// Let go: it goes on at that speed to the next whole tile and no further.
void test_held_key_moves_the_map() {
    for (const float v : {0.008f, -0.008f, 0.025f, -0.025f, 0.1f})
        for (const uint32_t ms : {7u, 20u, 50u})
            for (int frames = 1; frames < 15; ++frames) {
                cameras s;
                for (int i = 1; i <= frames; ++i) {
                    s.frame(v, 0, ms);
                    assert(near(s.virtual_x(), 100 + v * float(ms) * float(i)));
                    assert(s.df_x() <= s.virtual_x() && s.virtual_x() < s.df_x() + 1);
                    s.check_cover();
                }
                const int32_t end = s.virtual_camera.target.x;
                const float from = s.virtual_x();
                assert(std::fabs(float(end) - from) < 1 && (float(end) - from) * v >= 0);
                s.frame(0, 0, 1);
                assert(near(std::fabs(s.virtual_x() - from), std::min(std::fabs(v), std::fabs(float(end) - from))));
                s.frame(0, 0, 1000);
                assert(s.virtual_camera.is_at_target() && s.df_x() == end && s.virtual_x() == float(end) && s.df_y() == 100);
            }
}

// Turning back starts from where the virtual camera is.
void test_turning_back() {
    cameras s;
    for (int i = 0; i < 5; ++i)
        s.frame(0.025f, 0, 20);
    s.frame(0.025f, 0, 8); // 2.7 tiles
    s.frame(-0.025f, 0, 8);
    assert(near(s.virtual_x(), 102.5f) && s.df_x() == 102);
    s.check_cover();
    s.frame(0.025f, 0, 0); // no time passed: the virtual camera stands still
    assert(near(s.virtual_x(), 102.5f) && s.df_x() == 102 && s.virtual_camera.target.x == 103);
}

// The virtual camera stops at DF's limit. If it is already past that, it is not pulled back,
// and stops at the next whole tile.
void test_map_edge() {
    cameras s;
    const auto &target = s.virtual_camera.target;
    for (int i = 0; i < 400; ++i)
        s.frame(0.025f, -0.025f, 20);
    assert(s.df_x() == 179 && s.df_y() == -8 && s.virtual_camera.is_at_target());
    for (int i = 0; i < 400; ++i)
        s.frame(-0.025f, 0.025f, 20);
    assert(s.df_x() == -12 && s.df_y() == 183 && s.virtual_camera.is_at_target());
    s.jump_to(185, 100);
    s.frame(0.025f, 0, 20);
    assert(target.x == 185 && s.virtual_x() == 185);
    s.frame(-0.025f, 0, 20);
    assert(target.x == 184 && near(s.virtual_x(), 184.5f));
    s.frame(0.025f, 0, 10); // turning back there goes no further out, and does not jump
    assert(target.x == 184 && near(s.virtual_x(), 184.25f));
    s.frame(0.025f, 0, 20); // and it stops on a whole tile
    assert(target.x == 184 && s.virtual_x() == 184);
    s.jump_to(-20, 100);
    s.frame(-0.025f, 0, 20);
    assert(target.x == -20 && s.virtual_x() == -20);
    s.frame(0.025f, 0, 20);
    s.frame(-0.025f, 0, 10);
    assert(target.x == -19 && near(s.virtual_x(), -19.25f) && s.df_x() == -20);
    s.frame(-0.025f, 0, 20);
    assert(target.x == -19 && s.virtual_x() == -19);
}

// A zoom or a new window size can put DF's limit one tile nearer while the virtual camera is on its way to the old one. It
// then ends at the new limit, with the key still held or not.
void test_nearer_limit() {
    for (const float v : {0.0f, 0.025f}) {
        cameras s;
        s.jump_to(178, -7);
        s.frame(0.025f, -0.025f, 20);
        assert(near(s.virtual_camera.pos.x, 178.5f) && near(s.virtual_camera.pos.y, -7.5f));
        for (int i = 0; i < 2; ++i)
            s.virtual_camera.move({v, -v}, 50, df::coord2d(-12, -7), df::coord2d(178, 183));
        assert(s.df_x() == 178 && s.df_y() == -7 && s.virtual_camera.is_at_target());
    }
}

// When something else moves DF's camera along one axis, as edgescroll does every 100 ms, a scroll along the other goes on
// from the part of a tile that it is at.
void test_moved_along_other_axis() {
    cameras s, other;
    for (int i = 1; i <= 100; ++i) {
        if (i % 5 == 0) {
            s.virtual_camera.follow(df::coord2d(s.df_x() - 2, s.df_y()));
            other.virtual_camera.follow(df::coord2d(other.df_x(), other.df_y() - 2));
        }
        s.frame(0, 0.012f, 20);
        other.frame(0.012f, 0, 20);
        s.check_cover();
        other.check_cover();
    }
    assert(s.df_x() == 60 && near(s.virtual_camera.pos.y, 124)); // 12 tiles per second for 2 s
    assert(other.df_y() == 60 && near(other.virtual_camera.pos.x, 124));

    // Along the axis that DF's camera moved on, the virtual camera is at a whole tile again and does not catch up.
    s.jump_to(100, 100);
    s.frame(0.025f, 0.025f, 20);
    s.virtual_camera.follow(df::coord2d(90, 100));
    s.frame(0, 0, 1000);
    assert(s.virtual_x() == 90 && s.df_y() == 101 && s.virtual_camera.is_at_target());
}

// The virtual camera also moves many tiles in one frame: 40 at 400 tiles per second and 100 ms.
void test_big_step() {
    cameras s;
    s.frame(0.4f, 0, 100);
    assert(s.virtual_camera.target.x == 140 && near(s.virtual_x(), 140));
    s.check_cover();
}

// Any keys at any time, straight or diagonal, leave no gap, at any zoom and size of the window. Without a key the
// virtual camera ends on a whole tile, and the picture is not shifted.
void test_random_scrolling() {
    uint32_t seed = 12345;
    const auto rnd = [&](uint32_t n) {
        seed = seed * 1103515245u + 12345u;
        return (seed >> 8) % n;
    };
    for (int32_t zoom = 16; zoom <= 768; ++zoom)
        for (const float speed : {0.005f, 0.025f, 0.2f}) {
            cameras s;
            s.zoom = zoom;
            s.window_w = 1 + int32_t(rnd(3000));
            s.window_h = 1 + int32_t(rnd(2000));
            int vx = 0, vy = 0;
            for (int i = 0; i < 150; ++i) {
                if (rnd(10) == 0) {
                    vx = int(rnd(3)) - 1;
                    vy = int(rnd(3)) - 1;
                }
                s.frame(speed * float(vx), speed * float(vy), 5 + rnd(35));
                s.check_cover();
            }
            s.frame(0, 0, 1000);
            assert(s.virtual_camera.is_at_target());
            assert(s.virtual_camera.shift_px(zoom).x == 0 && s.virtual_camera.shift_px(zoom).y == 0);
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

// A steady diagonal scroll, whichever way, moves DF's camera by the same number of tiles along x and y.
void test_diagonal() {
    for (const int right : {1, -1})
        for (const int below : {1, -1}) {
            cameras s;
            for (int i = 0; i < 100; ++i) {
                s.frame(0.0121f * float(right), 0.0121f * float(below), 10);
                s.check_cover();
            }
            const df::coord2d target = s.virtual_camera.target; // 12.1 tiles on, so it moves to the 13th
            assert(target.x == 100 + 13 * right && target.y == 100 + 13 * below);
            assert(s.df_x() == (right > 0 ? 112 : 87) && s.df_y() == (below > 0 ? 112 : 87));
            s.frame(0.1f * float(right), 0.1f * float(below), 45); // 4.5 tiles in one frame
            s.check_cover();
            assert(s.df_x() == (right > 0 ? 116 : 83) && s.df_y() == (below > 0 ? 116 : 83));
        }
}

// Turning back again and again halfway through a tile, during a slow scroll down, leaves no gap.
void test_zigzag() {
    cameras s;
    s.frame(0.025f, 0, 20); // half a tile to the right
    s.check_cover();
    for (int i = 0; i < 10; ++i) {
        s.frame(-0.025f, 0.001f, 20);
        s.check_cover();
        assert(near(s.virtual_x(), 100));
        s.frame(0.025f, 0.001f, 20);
        s.check_cover();
        assert(near(s.virtual_x(), 100.5f) && s.df_x() == 100);
    }
    assert(s.df_y() == 100 && s.virtual_camera.target.y == 101 && near(s.virtual_camera.pos.y, 100.4f));
}

// If the virtual camera is half a tile into the tile that DF's camera is on, DF's picture is drawn half a tile
// to the left: 16 pixels at zoom 128.
void test_shift() {
    virtual_camera v;
    v.pos = {10.5f, 20.25f};
    assert(v.df_camera() == df::coord2d(10, 20));
    const auto normal = v.shift_px(128), closer = v.shift_px(192);
    assert(normal.x == -16 && normal.y == -8 && closer.x == -24 && closer.y == -12);

    // It is rounded towards 0.
    v.pos = {10.99f, 20.01f}; // 31.68 and 0.32 pixels at zoom 128
    assert(v.shift_px(128).x == -31 && v.shift_px(128).y == 0);

    // West and north of the map too, DF's camera is to the left of the virtual one.
    v.pos = {-2.25f, -3};
    assert(v.df_camera() == df::coord2d(-3, -3) && v.shift_px(128).x == -24 && v.shift_px(128).y == 0);

    v.jump_to(df::coord2d(11, 20));
    assert(v.is_at_target() && v.pos.x == 11 && v.pos.y == 20 && v.shift_px(128).x == 0);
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

// DF lets about half of the window be off the map: measured in DF, for windows with odd and even numbers of tiles.
void test_camera_limits() {
    const auto limits = [](int32_t dim) {
        return std::pair(within_map(-1000, dim, 192), within_map(1000, dim, 192));
    };
    assert(limits(25) == std::pair(-12, 179));
    assert(limits(30) == std::pair(-15, 177));
    assert(within_map(-12, 25, 192) == -12 && within_map(179, 25, 192) == 179 && within_map(60, 25, 192) == 60);
    // Each axis has its own size.
    const df::coord2d far_off = within_map(df::coord2d(1000, -1000), df::coord2d(25, 30), df::coord2d(192, 96));
    assert(far_off.x == 179 && far_off.y == -15);
    const df::coord2d other_corner = within_map(df::coord2d(-1000, 1000), df::coord2d(25, 30), df::coord2d(192, 96));
    assert(other_corner.x == -12 && other_corner.y == 81);
}

// For an announcement the camera moves in steps of 10 tiles, until the place is 5 tiles from the edges.
void test_announcement() {
    assert(camera_that_shows(60, 50, 25, 192) == 50); // in view already
    assert(camera_that_shows(55, 50, 25, 192) == 50 && camera_that_shows(54, 50, 25, 192) == 40);
    assert(camera_that_shows(70, 50, 25, 192) == 50 && camera_that_shows(71, 50, 25, 192) == 60);
    assert(camera_that_shows(71, 50, 26, 192) == 50 && camera_that_shows(72, 50, 26, 192) == 60);
    assert(camera_that_shows(100, 50, 25, 192) == 80);
    // In a small window it can step back and then forward again.
    assert(camera_that_shows(60, 100, 14, 192) == 60);
    // At the ends of the map DF's limits hold.
    assert(camera_that_shows(0, 3, 25, 192) == -7 && camera_that_shows(0, 60, 25, 192) == -10);
    assert(camera_that_shows(191, 170, 25, 192) == 179);
}

} // namespace

int main() {
    test_camera_limits();
    test_announcement();
    test_held_key_moves_the_map();
    test_turning_back();
    test_map_edge();
    test_nearer_limit();
    test_moved_along_other_axis();
    test_big_step();
    test_random_scrolling();
    test_catch_up_speed();
    test_slowest_speed();
    test_diagonal();
    test_zigzag();
    test_shift();
    test_minimap();
    test_keys();
    test_default_keys();
    test_held_for_long();
    test_rebound_keys();
    test_keys_that_count();
    return 0;
}
