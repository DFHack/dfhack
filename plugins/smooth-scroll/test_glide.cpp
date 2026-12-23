#ifdef NDEBUG
#undef NDEBUG
#endif

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

#include "glide.h"

using namespace smooth_scroll;

namespace {

constexpr int32_t dim_x = 25, dim_y = 17;

// The camera and the map as the plugin moves them, one call per frame. Each tile of the map has its
// own number, so that a test can tell which one is drawn.
struct view {
    drawn_map g;
    int32_t x = 100, y = 100;
    std::vector<int32_t> border; // the tiles in g.border
    int32_t zoom = 32;
    int corners_filled = 0;

    view() {
        g.border.reset(dim_x, dim_y);
        border.assign(g.border.capacity(), -1);
    }
    static int32_t number(int32_t tx, int32_t ty) { return (tx + 500) * 1000 + ty + 500; }
    float map_x() const { return float(x) - g.lag_x.tiles; }
    float map_y() const { return float(y) - g.lag_y.tiles; }
    void frame(float vx, float vy, uint32_t ms) {
        const int32_t px = x, py = y;
        if (vx != 0) x = g.lag_x.scroll(x, vx, ms, -12, 179); else g.lag_x.catch_up(ms);
        if (vy != 0) y = g.lag_y.scroll(y, vy, ms, -8, 183); else g.lag_y.catch_up(ms);
        fill_corners(px, py);
        if (x != px || y != py)
            camera_moved(px, py);
    }
    // As the plugin does, before the tiles that left the view are copied.
    void fill_corners(int32_t from_x, int32_t from_y) {
        const auto unknown = g.unknown_tiles(zoom, df::coord2d(from_x, from_y), df::coord2d(x, y));
        assert(unknown.size() <= 2);
        for (const auto &t : unknown)
            border[g.border.add(t)] = number(t.x, t.y);
        corners_filled += int(unknown.size());
    }
    void camera_moved(int32_t from_x, int32_t from_y) {
        std::vector<int32_t> shown(size_t(dim_x * dim_y));
        for (int32_t i = 0; i < dim_x * dim_y; ++i)
            shown[size_t(i)] = number(from_x + i / dim_y, from_y + i % dim_y);
        const df::coord2d from(from_x, from_y), to(x, y);
        g.border.camera_moved(from, to, [&](size_t view_index, size_t border_index) {
            border.at(border_index) = shown.at(view_index);
        });
    }

    // Checks that the map covers the screen: every pixel drawn once, and each uncovered tile with
    // the right picture.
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
        g.each_uncovered_tile(shift, [&](int32_t tx, int32_t ty) {
            mark(shift.x + tile_start_px(zoom, tx), shift.y + tile_start_px(zoom, ty));
            const auto index = g.border.find(df::coord2d(x + tx, y + ty));
            assert(index && border.at(*index) == number(x + tx, y + ty));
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
                    s.check_cover();
                }
                const int32_t end = s.x;
                const float from = s.map_x();
                s.frame(0, 0, 1);
                assert(near(std::fabs(s.map_x() - from),
                            std::min(std::fabs(v), std::fabs(float(end) - from))));
                s.frame(0, 0, 1000);
                assert(s.x == end && s.g.lag_x.tiles == 0 && s.y == 100);
                assert(s.corners_filled == 0); // only a diagonal scroll needs them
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
    s.check_cover();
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

// A steady diagonal scroll has two corners filled in for each tile it moves, each of them once.
void test_diagonal() {
    view s;
    for (int i = 0; i < 100; ++i) {
        s.frame(0.012f, 0.012f, 10);
        s.check_cover();
    }
    assert(s.x == 112 && s.y == 112 && s.corners_filled == 2 * 12);
}

// Turning back again and again halfway through a tile, during a diagonal scroll, still draws the
// row that the move down took out of view.
void test_zigzag() {
    view s;
    s.frame(0.025f, 0, 20);  // the camera is at 101
    s.frame(0, 0.001f, 20);  // and one down
    for (int i = 0; i < 10; ++i) {
        s.frame(-0.025f, 0.001f, 20);
        s.check_cover();
        s.frame(0.025f, 0.001f, 20);
        s.check_cover();
    }
    assert(s.y == 101 && s.g.lag_y.tiles > 0.5f);
}

// Any camera move, also past the edge of the map and of more than a view, copies the right tiles.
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
        if (i % 5 == 0) { // the most the border can hold: every tile around the new view
            const df::coord2d camera(s.x, s.y);
            s.g.border.remove_far_tiles(camera);
            each_tile_around_view(dim_x, dim_y, [&](int32_t x, int32_t y) {
                const df::coord2d t = camera + df::coord2d(x, y);
                assert(s.g.border.find(t) || !s.g.border.free_indexes.empty());
                s.border.at(s.g.border.add(t)) = view::number(t.x, t.y);
            });
            assert(s.g.border.free_indexes.empty());
        }
        s.camera_moved(from_x, from_y);
        for (int32_t tx = s.x - 1; tx < s.x + dim_x + 1; ++tx)
            for (int32_t ty = s.y - 1; ty < s.y + dim_y + 1; ++ty) {
                const auto in = [&](int32_t vx, int32_t vy) {
                    return tx >= vx && tx < vx + dim_x && ty >= vy && ty < vy + dim_y;
                };
                const auto index = s.g.border.find(df::coord2d(tx, ty));
                assert(index || in(s.x, s.y) || !in(from_x, from_y));
                if (index)
                    assert(s.border.at(*index) == view::number(tx, ty));
            }
    }
}

// A border that is full has room for the corners of the next diagonal move, and none is left of a
// border that is reset.
void test_border_makes_room() {
    view s;
    each_tile_around_view(dim_x, dim_y, [&](int32_t x, int32_t y) {
        s.g.border.add(df::coord2d(s.x + x, s.y + y));
    });
    assert(s.g.border.free_indexes.empty());
    s.g.lag_x.tiles = s.g.lag_y.tiles = 0.5f;
    const auto corners = s.g.unknown_tiles(s.zoom, df::coord2d(s.x, s.y),
                                           df::coord2d(s.x + 5, s.y + 5));
    assert(!corners.empty() && s.g.border.free_indexes.size() >= corners.size());

    s.g.border.reset(dim_x, dim_y);
    assert(s.g.border.index_of_tile.empty());
    assert(s.g.border.free_indexes.size() == s.g.border.capacity());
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
    test_diagonal();
    test_zigzag();
    test_border_after_any_move();
    test_border_makes_room();
    test_minimap();
    test_keys();
    return 0;
}
