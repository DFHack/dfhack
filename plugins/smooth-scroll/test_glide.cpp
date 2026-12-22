#ifdef NDEBUG
#undef NDEBUG
#endif

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <optional>
#include <vector>

#include "glide.h"

using namespace smooth_scroll;

namespace {

constexpr int32_t dim_x = 25, dim_y = 17;

// Copies as the plugin makes them; 1 marks a tile a past view holds.
using copies = std::array<std::vector<uint8_t>, max_past_views>;
void add_copies(copies &c, int32_t dx, int32_t dy) {
    std::rotate(c.rbegin(), c.rbegin() + 1, c.rend());
    c[0].assign(size_t(dim_x * dim_y), 0);
    copy_tiles_leaving_view(dx, dy, dim_x, dim_y, [&](size_t first, size_t count) {
        assert(count > 0 && first + count <= c[0].size());
        std::fill_n(c[0].begin() + int(first), count, uint8_t(1));
    });
}

// Checks that the map covers the viewport: every pixel drawn once, each uncovered tile from the
// newest past view that holds it and has it copied, and a stand-in only for the corners of a
// diagonal.
void check_cover(const drawn_map &g, int32_t zoom, const copies *c = nullptr) {
    const auto [sx, sy] = g.shift_px(zoom);
    const int32_t t = tile_px(zoom, 1), w = tile_px(zoom, dim_x), h = tile_px(zoom, dim_y);
    std::vector<uint8_t> drawn(size_t(w * h), 0);
    const auto mark = [&](int32_t px, int32_t py) {
        assert(px > -t && px < w && py > -t && py < h);
        for (int32_t y = std::max(py, 0); y < std::min(py + t, h); ++y)
            for (int32_t x = std::max(px, 0); x < std::min(px + t, w); ++x)
                assert(!drawn[size_t(y * w + x)]++);
    };
    const auto held = [](int32_t x, int32_t y) {
        return x >= 0 && x < dim_x && y >= 0 && y < dim_y;
    };
    for (int32_t x = 0; x < dim_x; ++x)
        for (int32_t y = 0; y < dim_y; ++y) {
            const int32_t px = sx + tile_px(zoom, x), py = sy + tile_px(zoom, y);
            if (px > -t && px < w && py > -t && py < h)
                mark(px, py);
        }
    g.each_uncovered_tile(zoom, dim_x, dim_y, sx, sy,
                          [&, sx = sx, sy = sy](std::optional<size_t> past_view, int32_t tx,
                                                int32_t ty, int32_t px, int32_t py) {
        mark(px, py);
        assert(held(tx, ty));
        // The same map tile in DF's arrays. Zooms here are multiples of 4, so tiles are even.
        const int32_t x = (px - sx) / t, y = (py - sy) / t;
        for (size_t j = 0; j < past_view.value_or(g.past_view_count); ++j)
            assert(!held(x + g.past_offset_x[j], y + g.past_offset_y[j]));
        if (past_view) {
            assert(tx == x + g.past_offset_x[*past_view] && ty == y + g.past_offset_y[*past_view]);
            assert(!c || (*c)[*past_view][size_t(tx * dim_y + ty)]);
        } else {
            // Only near a corner: no further in than the copies are off on that axis.
            int32_t far_x = 0, far_y = 0;
            for (size_t j = 0; j < g.past_view_count; ++j) {
                far_x = std::max(far_x, std::abs(g.past_offset_x[j]));
                far_y = std::max(far_y, std::abs(g.past_offset_y[j]));
            }
            assert(std::min(x, dim_x - 1 - x) < far_x && std::min(y, dim_y - 1 - y) < far_y);
            assert(tx == std::clamp(x, 0, dim_x - 1) && ty == std::clamp(y, 0, dim_y - 1));
        }
    });
    for (const auto d : drawn)
        assert(d);
}

// The camera and the map as the plugin moves them, one call per frame.
struct view {
    drawn_map g;
    int32_t x = 100, y = 100;
    float map_x() const { return float(x) - g.lag_x.tiles; }
    float map_y() const { return float(y) - g.lag_y.tiles; }
    void frame(float vx, float vy, uint32_t ms) {
        const int32_t px = x, py = y;
        if (vx != 0) x = g.lag_x.scroll(x, vx, ms, -12, 179); else g.lag_x.catch_up(ms);
        if (vy != 0) y = g.lag_y.scroll(y, vy, ms, -8, 183); else g.lag_y.catch_up(ms);
        if (x != px || y != py)
            assert(g.add_past_view(x - px, y - py, dim_x, dim_y));
    }
};

bool near(float a, float b) { return std::fabs(a - b) < 2e-3f; }

// Tile spacing as DF draws it: 32 px at zoom 128, 48 px at 192, floored below 0.
void test_tile_spacing() {
    assert(tile_px(128, 1) == 32 && tile_px(192, 1) == 48 && tile_px(192, 25) == 1200);
    assert(tile_px(100, 1) == 25 && tile_px(100, -1) == -25 && tile_px(101, -1) == -26);
}

// Held: the map moves at the set speed from the first frame, the camera under a tile ahead.
// Let go: it goes on at that speed to the next whole tile and no further.
void test_held_key_moves_the_map() {
    for (const float v : {0.008f, -0.008f, 0.025f, -0.025f, 0.1f})
        for (const uint32_t ms : {7u, 20u, 50u})
            for (int frames = 1; frames < 15; ++frames) {
                view s;
                for (int i = 1; i <= frames; ++i) {
                    s.frame(v, 0, ms);
                    assert(near(s.map_x(), 100 + v * float(ms) * float(i)));
                    assert(s.g.lag_x.tiles * (v > 0 ? 1 : -1) > -2e-3f);
                    assert(std::fabs(s.g.lag_x.tiles) < 1);
                    check_cover(s.g, 32);
                }
                const int32_t end = s.x;
                const float from = s.map_x();
                s.frame(0, 0, 1);
                assert(near(std::fabs(s.map_x() - from),
                            std::min(std::fabs(v), std::fabs(float(end) - from))));
                s.frame(0, 0, 1000);
                assert(s.x == end && s.g.lag_x.tiles == 0 && s.y == 100);
            }
}

// Turning back starts from where the map is drawn.
void test_turning_back() {
    view s;
    for (int i = 0; i < 5; ++i)
        s.frame(0.025f, 0, 20);
    s.frame(0.025f, 0, 8); // 2.7 tiles
    s.frame(-0.025f, 0, 8);
    assert(near(s.map_x(), 102.5f) && s.x == 102 && near(s.g.lag_x.tiles, -0.5f));
    check_cover(s.g, 128);
}

// The camera stops at DF's limit, and a camera already beyond it is not pulled back.
void test_map_edge() {
    view s;
    for (int i = 0; i < 400; ++i)
        s.frame(0.025f, -0.025f, 20);
    assert(s.x == 179 && s.y == -8 && s.g.lag_x.tiles == 0 && s.g.lag_y.tiles == 0);
    s.x = 185;
    s.frame(0.025f, 0, 20);
    assert(s.x == 185 && s.g.lag_x.tiles == 0);
    s.frame(-0.025f, 0, 20);
    assert(s.x == 184 && near(s.map_x(), 184.5f));
    s = {};
    s.x = -20;
    s.frame(-0.025f, 0, 20);
    assert(s.x == -20 && s.g.lag_x.tiles == 0);
}

// Any keys at any time, straight or diagonal, leave no gap.
void test_random_scrolling() {
    uint32_t seed = 12345;
    const auto rnd = [&](uint32_t n) {
        seed = seed * 1103515245u + 12345u;
        return (seed >> 8) % n;
    };
    view s;
    copies c;
    int vx = 0, vy = 0;
    for (int i = 0; i < 20000; ++i) {
        if (rnd(10) == 0) {
            vx = int(rnd(3)) - 1;
            vy = int(rnd(3)) - 1;
        }
        const int32_t px = s.x, py = s.y;
        s.frame(0.025f * float(vx), 0.025f * float(vy), 5 + rnd(35));
        assert(!s.g.lags_over_a_tile());
        if (s.x != px || s.y != py)
            add_copies(c, s.x - px, s.y - py);
        check_cover(s.g, 16 + 4 * int32_t(rnd(5)), &c);
    }
}

// A move no key made glides within max_glide_ms, or within the time since the last one.
void test_moves_no_key_made() {
    view s;
    assert(s.g.add_past_view(10, 0, dim_x, dim_y));
    s.g.glide_to_camera(10, 0, 5000);
    assert(s.g.lags_over_a_tile()); // a key pressed now lets go of this glide
    assert(s.g.lag_x.tiles == 10 && s.g.shift_px(192) == std::make_pair(480, 0));
    check_cover(s.g, 128);
    s.g.lag_x.catch_up(100);
    assert(near(s.g.lag_x.tiles, 7.5f));
    assert(s.g.add_past_view(10, 0, dim_x, dim_y));
    s.g.glide_to_camera(10, 0, 5100);
    assert(near(s.g.lag_x.tiles, 17.5f) && near(s.g.lag_x.catch_up_speed, 0.175f));
    check_cover(s.g, 128);
    assert(s.g.add_past_view(10, 0, dim_x, dim_y));
    s.g.glide_to_camera(10, 0, 5101);
    assert(near(s.g.lag_x.tiles, 27.5f) && s.g.add_past_view(10, 0, dim_x, dim_y));
    s.g.glide_to_camera(10, 0, 5102); // no further back than the copies reach
    assert(s.g.lag_x.tiles == 30);
    check_cover(s.g, 128);
    assert(s.g.add_past_view(0, -5, dim_x, dim_y));
    s.g.glide_to_camera(0, -5, 5200); // the other axis lands at once
    assert(s.g.lag_x.tiles == 0 && s.g.lag_y.tiles == -5);
    check_cover(s.g, 128);
    assert(s.g.add_past_view(3, 3, dim_x, dim_y));
    s.g.glide_to_camera(3, 3, 5300);
    assert(s.g.shift_px(128) == std::make_pair(0, 0));
    assert(s.g.add_past_view(-1, 1, dim_x, dim_y)); // a single diagonal step glides
    s.g.glide_to_camera(-1, 1, 5500);
    assert(s.g.shift_px(128) == std::make_pair(-32, 32));
    check_cover(s.g, 128);
    s.g.lag_x.catch_up(100);
    s.g.lag_y.catch_up(100);
    assert(s.g.shift_px(128) == std::make_pair(-16, 16));
    check_cover(s.g, 128);
    s.g.jump_to_camera();
    assert(s.g.add_past_view(1, 1, dim_x, dim_y));
    s.g.glide_to_camera(1, 1, 6000);
    assert(s.g.add_past_view(10, 0, dim_x, dim_y));
    s.g.glide_to_camera(10, 0, 6001); // the past view from before the diagonal step does not count
    assert(s.g.lag_x.tiles == 10 && s.g.lag_y.tiles == 0);
    assert(!s.g.add_past_view(dim_x, 0, dim_x, dim_y) && s.g.past_view_count == 0);
}

// The same for moves of any size no key made.
void test_random_moves_no_key_made() {
    uint32_t seed = 1;
    const auto rnd = [&](uint32_t n) {
        seed = seed * 1103515245u + 12345u;
        return int32_t((seed >> 8) % n);
    };
    drawn_map g;
    copies c;
    for (uint32_t i = 0; i < 20000; ++i) {
        const int32_t dx = rnd(2) ? rnd(2 * dim_x - 1) - dim_x + 1 : 0;
        const int32_t dy = !dx || !rnd(4) ? rnd(2 * dim_y - 1) - dim_y + 1 : 0;
        if (!dx && !dy)
            continue;
        assert(g.add_past_view(dx, dy, dim_x, dim_y));
        add_copies(c, dx, dy);
        g.glide_to_camera(dx, dy, i * 100);
        check_cover(g, 16 + 4 * rnd(5), &c);
        g.lag_x.catch_up(uint32_t(rnd(100)));
        g.lag_y.catch_up(uint32_t(rnd(100)));
        check_cover(g, 16 + 4 * rnd(5), &c);
    }
}

// The minimap is redrawn at the first move, now and then during a scroll, and once at its end.
void test_minimap() {
    minimap_redraw m;
    int n = 0;
    for (uint32_t now = 1000; now < 1960; now += 20)
        n += m.next_frame(true, true, now);
    assert(n == 5 && m.next_frame(false, false, 1960) && !m.next_frame(false, false, 2400));
    assert(m.next_frame(true, true, 3000) && !m.next_frame(false, true, 3300));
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

    // A key SDL cannot name does not hide the camera key.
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

} // namespace

int main() {
    test_tile_spacing();
    test_held_key_moves_the_map();
    test_turning_back();
    test_map_edge();
    test_random_scrolling();
    test_moves_no_key_made();
    test_random_moves_no_key_made();
    test_minimap();
    test_keys();
    return 0;
}
