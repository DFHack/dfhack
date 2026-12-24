// Scroll the map smoothly instead of jumping several tiles per key press.
//
// While a scroll key is held in fort mode, DF's own move of the view is undone and the map moves at
// a steady speed instead, until the key is up. The view stays on the next whole tile ahead of
// the map on screen, and the map is drawn shifted by the part of a tile between them. When
// anything else moves the view, the map jumps there as it does without this plugin.
//
// DF fills the per-tile arrays of each viewport for exactly the tiles in the view, so a shifted map
// uncovers tiles that are not in them. DF keeps the arrays it showed last as the _old twins of the
// ones it fills. When a held key moves the view, this plugin copies the graphics of each tile
// that leaves the view from the _old arrays. These copies are the border, and DF's own tile draw
// draws the uncovered tiles from them.
// A diagonal scroll also uncovers corner tiles that were not in the view before. Those are missing
// from the border: DF fills them when this plugin runs its fill once more with the view there.
//
// scroll.h explains these words (view, border, uncovered and so on) and has the logic.
//
// What runs, in order (on_sdl_event and the feed hook only on input):
//   on_sdl_event          notes which keys go down and up
//   logic hook            shifts the mouse, so that DF names the tile drawn under it
//   feed hook             undoes DF's move of the view for a held key and notes its direction
//   render hook
//     before_fill         moves the map on, and the view with it if a key is held
//     fill_missing_tiles  has DF fill the tiles that are missing from the border
//     DF's own render     fills the viewport arrays for the tiles in the view
//     after_fill          copies tiles that a held key's move took out of the view to the border
//   update_full_viewport  DF draws the arrays shifted, then the uncovered tiles
//   update_all hook       puts the origin back, and DF draws the interface
// The logic, feed and render hooks run on the simulation thread, the rest on DF's main thread,
// which DFHack calls the render thread.
//
// The renderer's origin is all this plugin shares with others that draw on the map: it stays
// shifted from the main viewport's draw until DF draws the interface, so whatever is placed
// from it in between moves along with the map.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "Core.h"
#include "MemAccess.h"
#include "MiscUtils.h"
#include "PluginManager.h"
#include "VTableInterpose.h"
#include "modules/DFSDL.h"
#include "modules/Screen.h"

#include <SDL_events.h>
#include <SDL_render.h>

#include "df/coord2d.h"
#include "df/d_init.h"
#include "df/enabler.h"
#include "df/game_mode.h"
#include "df/gamest.h"
#include "df/global_objects.h"
#include "df/graphic.h"
#include "df/graphic_map_portst.h"
#include "df/graphic_viewportst.h"
#include "df/interface_key.h"
#include "df/renderer_2d_base.h"
#include "df/viewport_spatter_flag.h"
#include "df/viewscreen_dwarfmodest.h"
#include "df/world.h"

#include "scroll.h"

using namespace DFHack;
using smooth_scroll::tile_start_px;

DFHACK_PLUGIN("smooth-scroll");
DFHACK_PLUGIN_IS_ENABLED(is_enabled);

REQUIRE_GLOBAL(d_init);
REQUIRE_GLOBAL(enabler);
REQUIRE_GLOBAL(game);
REQUIRE_GLOBAL(gamemode);
REQUIRE_GLOBAL(gps);
REQUIRE_GLOBAL(window_x);
REQUIRE_GLOBAL(window_y);
REQUIRE_GLOBAL(window_z);
REQUIRE_GLOBAL(world);

namespace {

// If the map was not filled for this long, what is known of it is out of date (a new map, a
// screen that hid the map).
constexpr uint32_t stale_ms = 500;
// Slot 0 is the main viewport, the others are the lower ones.
constexpr size_t slots = 1 + std::tuple_size<decltype(df::graphic::lower_viewport)>::value;

// The per-tile arrays renderer_2d_base::update_viewport_tile reads.
#define TILE_ARRAYS(X)                                                                         \
    X(screentexpos) X(screentexpos_background) X(screentexpos_background_two)                  \
    X(screentexpos_floor_flag) X(screentexpos_spatter_flag) X(screentexpos_spatter)            \
    X(screentexpos_liquid_flag) X(screentexpos_ramp_flag) X(screentexpos_shadow_flag)          \
    X(screentexpos_building_one) X(screentexpos_building_two) X(screentexpos_top_shadow)       \
    X(screentexpos_item) X(screentexpos_vehicle) X(screentexpos_projectile)                    \
    X(screentexpos_high_flow) X(screentexpos_vermin) X(screentexpos_signpost)                  \
    X(screentexpos_left_creature) X(screentexpos_right_creature)                               \
    X(screentexpos_upleft_creature) X(screentexpos_up_creature)                                \
    X(screentexpos_upright_creature) X(screentexpos_designation) X(screentexpos_interface)

// One map tile in one viewport: its value in each of those arrays.
struct viewport_tile {
#define DECLARE(name) std::remove_pointer_t<decltype(df::graphic_viewportst::name)> name{};
    TILE_ARRAYS(DECLARE)
#undef DECLARE
};
// The graphics of one map tile in each viewport; all 0 for a viewport that DF does not draw.
using tile_graphics = std::array<viewport_tile, slots>;

// Where a tile is in those arrays, for its place in the view: (0, 0) is the top left tile. They go
// column by column, each from top to bottom: in a view of 20 by 20 tiles, (2, 3) is at
// 2 * 20 + 3 = 43.
size_t array_index(const df::graphic_viewportst *vp, df::coord2d place) {
    return size_t(place.x * vp->dim_y + place.y);
}

// Reads a tile from the arrays that DF just filled.
viewport_tile read_tile(const df::graphic_viewportst *vp, df::coord2d place) {
    const size_t index = array_index(vp, place);
    viewport_tile tile;
#define COPY(name) tile.name = vp->name[index];
    TILE_ARRAYS(COPY)
#undef COPY
    return tile;
}

// Reads a tile from the _old arrays, which DF showed before its latest fill.
viewport_tile read_old_tile(const df::graphic_viewportst *vp, df::coord2d place) {
    const size_t index = array_index(vp, place);
    viewport_tile tile;
#define COPY(name) tile.name = vp->name##_old[index];
    TILE_ARRAYS(COPY)
#undef COPY
    return tile;
}

// Makes vp a viewport of one tile, this one.
void point_viewport_at(viewport_tile &tile, df::graphic_viewportst &vp) {
    vp.dim_x = vp.dim_y = 1;
#define POINT(name) vp.name = &tile.name;
    TILE_ARRAYS(POINT)
#undef POINT
}

// DF already keeps the array fill (simulation thread) and the draw (render thread) apart;
// the mutex makes that certain for this state.
std::mutex mtx;
smooth_scroll::drawn_map<tile_graphics> drawn_map;
smooth_scroll::minimap_redraw minimap;
std::mutex key_mtx; // for held: a key event can come in while the feed hook runs
smooth_scroll::held_keys held;
float speed = smooth_scroll::default_speed; // tiles per second
uint32_t frame_ms = 0; // when the map last moved on
bool scrolled = false; // a held key moved the map for the fill under way
df::coord2d view_pos_before_fill; // the view position when that fill began, after any scroll
int32_t z_before_fill = 0;      // and its level
// DF's latest fill of the viewport arrays.
struct latest_fill {
    bool valid = false;
    df::coord2d view_pos;
    int32_t z = 0;
    int32_t viewport_zoom_factor = 0, dim_x = 0, dim_y = 0;
    uint32_t ms = 0;                 // when
    const void *buf = nullptr;       // the main viewport's array it went into
    std::array<bool, slots> drawn{}; // the viewports DF drew

    bool on_level(int32_t level) const { return valid && z == level; }
    bool same_size(int32_t zoom_now, const df::graphic_viewportst *main) const {
        return zoom_now == viewport_zoom_factor && main->dim_x == dim_x && main->dim_y == dim_y;
    }
} last_fill;
// The origin as DF set it, while the renderer has the shifted one; empty when it is not shifted.
std::optional<DFHack::Coord2d<int32_t>> kept_origin;
decltype(&SDL_RenderSetClipRect) set_clip_rect = nullptr;

// GetTickCount, behind Core's getTickCount on Windows, moves in 15.6 ms steps: too coarse
// to move the map evenly.
uint32_t now_ms() {
    return uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Only fort mode has scroll keys to hold, and text mode cannot draw part of a tile. In other modes
// everything is left to DF.
bool active() {
    return is_enabled && *gamemode == df::game_mode::DWARF && Screen::inGraphicsMode();
}

// Where the view is now: its top left tile.
df::coord2d view_pos_now() { return df::coord2d(*window_x, *window_y); }

df::graphic_viewportst *vp_in(size_t s) {
    return s == 0 ? gps->main_viewport : gps->lower_viewport[s - 1];
}

// The viewport in slot s if DF draws it the size of the main one, else null.
const df::graphic_viewportst *drawn_vp(size_t s) {
    const df::graphic_viewportst *main = gps->main_viewport;
    const df::graphic_viewportst *vp = vp_in(s);
    if (s == 0)
        return vp;
    if (!vp || !vp->flag.bits.active || vp->dim_x != main->dim_x || vp->dim_y != main->dim_y)
        return nullptr;
    return vp;
}

// Shifts what is drawn from the origin by this many pixels. The map can start a few pixels below
// the top of the window: nothing is drawn there, so that it stays black. Call with mtx held.
void shift_origin(df::renderer_2d_base *r, DFHack::Coord2d<int32_t> shift) {
    // Direct3D 9 does not take an area that goes past the window, as the map's last tiles do.
    const SDL_Rect area = {r->origin_x, r->origin_y, r->cur_w - r->origin_x,
                           r->cur_h - r->origin_y};
    kept_origin.emplace(r->origin_x, r->origin_y);
    r->origin_x += shift.x;
    r->origin_y += shift.y;
    if (set_clip_rect)
        set_clip_rect(static_cast<SDL_Renderer *>(r->sdl_renderer), &area);
}

// Call with mtx held.
void restore_origin(df::renderer_2d_base *r) {
    if (!kept_origin)
        return;
    if (set_clip_rect)
        set_clip_rect(static_cast<SDL_Renderer *>(r->sdl_renderer), nullptr);
    r->origin_x = kept_origin->x;
    r->origin_y = kept_origin->y;
    kept_origin.reset();
}

int slot_of(const df::graphic_viewportst *vp) {
    for (size_t s = 0; s < slots; ++s)
        if (vp == vp_in(s))
            return int(s);
    return -1;
}

// How far the map is drawn from its place now, in pixels. DF applies a zoom or resize after the
// fill: until the next fill the map is drawn as is. Call with mtx held.
DFHack::Coord2d<int32_t> shift_now(int32_t viewport_zoom_factor) {
    return last_fill.same_size(viewport_zoom_factor, gps->main_viewport)
               ? drawn_map.shift_px(viewport_zoom_factor)
               : DFHack::Coord2d<int32_t>(0, 0);
}

// Runs on the simulation thread just before fort mode fills the viewport arrays. DF draws
// each frame right after its fill, so moving the map here once a frame is enough.
void before_fill() {
    std::lock_guard<std::mutex> lock(mtx);
    const uint32_t now = now_ms();
    const uint32_t ms = std::min(now - frame_ms, smooth_scroll::max_frame_ms);
    frame_ms = now;
    const float tiles_per_ms = speed / 1000;
    const df::coord2d view_pos = view_pos_now();
    int factor_x = 0, factor_y = 0;
    if (!last_fill.on_level(*window_z) || view_pos != last_fill.view_pos) {
        // Something else moved the view: show that place first. The keys wait a frame.
        drawn_map.jump_to_view();
    } else {
        std::lock_guard<std::mutex> keys(key_mtx);
        held.next_frame();
        factor_x = held.speed_factor(smooth_scroll::left, smooth_scroll::right);
        factor_y = held.speed_factor(smooth_scroll::up, smooth_scroll::down);
    }
    const df::graphic_viewportst *main = gps->main_viewport;
    scrolled = main && (factor_x || factor_y);
    // DF's own limits for the view position: half a view past the edge of the map.
    if (scrolled && factor_x)
        *window_x = drawn_map.x_axis.scroll(*window_x, tiles_per_ms * float(factor_x), ms,
                                            -(main->dim_x / 2),
                                            world->map.x_count - main->dim_x / 2 - 1);
    else
        drawn_map.x_axis.catch_up(ms);
    if (scrolled && factor_y)
        *window_y = drawn_map.y_axis.scroll(*window_y, tiles_per_ms * float(factor_y), ms,
                                            -(main->dim_y / 2),
                                            world->map.y_count - main->dim_y / 2 - 1);
    else
        drawn_map.y_axis.catch_up(ms);
    view_pos_before_fill = view_pos_now();
    z_before_fill = *window_z;
    if (minimap.next_frame(view_pos_before_fill != view_pos, scrolled, now)) {
        game->minimap.update = 1;
        game->minimap.mustmake = 1;
    }
}

// Has DF fill map tile (x, y), which is not in the view, and puts it in the border. For that the
// view is made 3 by 3 tiles with this one in the middle; at 1 by 1, DF gets the edges of some tiles
// wrong. DF's normal fill has to follow: it clears and redraws all that this leaves behind.
template <class DfFill> void fill_missing_tile(int32_t x, int32_t y, DfFill df_fill) {
    const int32_t view_x = *window_x, view_y = *window_y;
    const auto update = game->minimap.update, mustmake = game->minimap.mustmake;
    std::array<df::coord2d, slots> dims;
    for (size_t s = 0; s < slots; ++s)
        if (auto *vp = vp_in(s)) {
            dims[s] = df::coord2d(vp->dim_x, vp->dim_y);
            vp->dim_x = vp->dim_y = 3;
        }
    *window_x = x - 1;
    *window_y = y - 1;
    game->minimap.update = game->minimap.mustmake = 0; // it would show the view here

    df_fill();

    {
        std::lock_guard<std::mutex> lock(mtx);
        const df::coord2d middle(1, 1);
        auto &graphics = drawn_map.border.graphics[df::coord2d(x, y)];
        for (size_t s = 0; s < slots; ++s)
            if (const auto *vp = drawn_vp(s))
                graphics[s] = read_tile(vp, middle);
    }
    for (size_t s = 0; s < slots; ++s)
        if (auto *vp = vp_in(s)) {
            vp->dim_x = dims[s].x;
            vp->dim_y = dims[s].y;
        }
    *window_x = view_x;
    *window_y = view_y;
    game->minimap.update = update;
    game->minimap.mustmake = mustmake;
}

// Runs between before_fill and DF's normal fill: puts the missing tiles in the border.
// missing_tiles in scroll.h says when there are any.
template <class DfFill> void fill_missing_tiles(DfFill df_fill) {
    std::vector<df::coord2d> missing;
    {
        std::lock_guard<std::mutex> lock(mtx);
        if (!gps->main_viewport ||
            !last_fill.same_size(last_fill.viewport_zoom_factor, gps->main_viewport))
            return;
        missing = drawn_map.missing_tiles(last_fill.viewport_zoom_factor, last_fill.view_pos,
                                          view_pos_now());
    }
    for (const auto &tile : missing)
        fill_missing_tile(tile.x, tile.y, df_fill);
}

// Runs on the simulation thread just after fort mode filled the viewport arrays.
void after_fill() {
    auto *r = virtual_cast<df::renderer_2d_base>(enabler->renderer);
    df::graphic_viewportst *main = gps->main_viewport;
    if (!r || !main)
        return;

    std::lock_guard<std::mutex> lock(mtx);
    const uint32_t now = now_ms();
    const df::coord2d view_pos = view_pos_now();
    const bool moved_during_fill = view_pos != view_pos_before_fill || *window_z != z_before_fill;
    // The _old arrays hold the previous fill only if DF swapped once since then.
    const bool same_view = last_fill.on_level(*window_z) &&
                           last_fill.same_size(r->viewport_zoom_factor, main) &&
                           main->screentexpos_old == last_fill.buf && now - last_fill.ms < stale_ms;
    if (!same_view) {
        drawn_map.jump_to_view();
        drawn_map.border.reset(main->dim_x, main->dim_y);
    } else if (moved_during_fill) {
        // Something else moved the view during the fill, so how far behind the map is and its
        // border are for another place. Once the map is at the view the border is emptied below.
        drawn_map.jump_to_view();
    } else if (scrolled && view_pos != last_fill.view_pos) {
        drawn_map.border.view_moved(last_fill.view_pos, view_pos, [](df::coord2d tile) {
            tile_graphics graphics;
            for (size_t s = 0; s < slots; ++s)
                if (last_fill.drawn[s] && drawn_vp(s)) // else its _old arrays hold some other view
                    graphics[s] = read_old_tile(drawn_vp(s), tile - last_fill.view_pos);
            return graphics;
        });
    }
    drawn_map.empty_border_if_caught_up();
    for (size_t s = 0; s < slots; ++s)
        last_fill.drawn[s] = drawn_vp(s) != nullptr;
    last_fill.valid = !moved_during_fill; // DF may have filled the arrays before or after that move
    last_fill.view_pos = view_pos;
    last_fill.z = *window_z;
    last_fill.viewport_zoom_factor = r->viewport_zoom_factor;
    last_fill.dim_x = main->dim_x;
    last_fill.dim_y = main->dim_y;
    last_fill.ms = now;
    last_fill.buf = main->screentexpos;
}

// DF takes the mouse to be over the tile at its place in the arrays. While the map is drawn
// shifted, that is not the tile the player sees there, so DF gets the mouse shifted back.
// Not while the middle button drags the map: DF then moves the view by the mouse, and the
// shift, which follows from the view, would keep it moving. Nor over the minimap (the 24 by
// 16 text cells at the top right), which does not move with the map.
class mouse_on_map {
    int32_t x = gps->precise_mouse_x, y = gps->precise_mouse_y;
    int32_t to_x = x, to_y = y;

public:
    mouse_on_map() {
        const auto *main = gps->main_viewport;
        if (!active() || x < 0 || y < 0 || !main || enabler->mouse_mbut_down)
            return;
        if (gps->mouse_x >= gps->dimx - 24 && gps->mouse_y < 16)
            return;
        std::lock_guard<std::mutex> lock(mtx);
        const int32_t viewport_zoom_factor = gps->viewport_zoom_factor;
        const auto shift = shift_now(viewport_zoom_factor);
        const int32_t width = tile_start_px(viewport_zoom_factor, main->dim_x);
        const int32_t height = tile_start_px(viewport_zoom_factor, main->dim_y);
        // Kept over the arrays: a negative place means no mouse.
        if (shift.x)
            to_x = std::clamp(x - shift.x, 0, std::max(width - 1, x));
        if (shift.y)
            to_y = std::clamp(y - shift.y, 0, std::max(height - 1, y));
        gps->precise_mouse_x = to_x;
        gps->precise_mouse_y = to_y;
    }
    ~mouse_on_map() {
        if (gps->precise_mouse_x == to_x && gps->precise_mouse_y == to_y) {
            gps->precise_mouse_x = x;
            gps->precise_mouse_y = y;
        }
    }
    mouse_on_map(const mouse_on_map &) = delete;
    mouse_on_map &operator=(const mouse_on_map &) = delete;
};

// The keys DF scrolls fort mode's view with (the keyboard cursor has its own). DF does not say
// which key on the keyboard was pressed: held_keys in scroll.h finds that out.
struct df_scroll_key {
    df::interface_key key;
    smooth_scroll::direction dir;
    bool fast;

    bool along_x() const { return dir == smooth_scroll::left || dir == smooth_scroll::right; }
};
constexpr df_scroll_key df_scroll_keys[] = {
    {df::interface_key::CURSOR_UP, smooth_scroll::up, false},
    {df::interface_key::CURSOR_DOWN, smooth_scroll::down, false},
    {df::interface_key::CURSOR_LEFT, smooth_scroll::left, false},
    {df::interface_key::CURSOR_RIGHT, smooth_scroll::right, false},
    {df::interface_key::CURSOR_UP_FAST, smooth_scroll::up, true},
    {df::interface_key::CURSOR_DOWN_FAST, smooth_scroll::down, true},
    {df::interface_key::CURSOR_LEFT_FAST, smooth_scroll::left, true},
    {df::interface_key::CURSOR_RIGHT_FAST, smooth_scroll::right, true},
};

// Called by SDL for every event. DF's own key queue does not say which
// physical key it came from or when that key is let go.
int SDLCALL on_sdl_event(void *, SDL_Event *ev) {
    if (ev->type == SDL_KEYDOWN || ev->type == SDL_KEYUP) {
        std::lock_guard<std::mutex> lock(key_mtx);
        held.key_event(size_t(ev->key.keysym.scancode), ev->type == SDL_KEYDOWN);
    }
    return 0;
}

// How far DF moves the view for a key, a setting of the player's. A longer move in the same
// feed is a click that took the view somewhere.
int32_t key_step(const df_scroll_key &k) {
    const auto &d = d_init->dwarf;
    if (k.along_x())
        return k.fast ? d.horizontal_scroll_speed_fast : d.horizontal_scroll_speed;
    return k.fast ? d.vertical_scroll_speed_fast : d.vertical_scroll_speed;
}

// DF got key k and moved the view by `moved` tiles along its axis. Notes whether k is held, and
// returns whether to undo that move, so that before_fill moves the map instead. Call with
// key_mtx held.
bool take_over_key(const df_scroll_key &k, int32_t moved) {
    if (!moved) { // a menu took the key, or the map ends here: the map stops too
        held.stop_scroll(k.dir);
        return false;
    }
    return held.start_scroll(k.dir, k.fast) && std::abs(moved) <= key_step(k);
}

struct dwarfmode_hook : df::viewscreen_dwarfmodest {
    typedef df::viewscreen_dwarfmodest interpose_base;
    DEFINE_VMETHOD_INTERPOSE(void, feed, (std::set<df::interface_key> * input)) {
        const std::set<df::interface_key> keys = *input;
        const int32_t x = *window_x, y = *window_y;
        const auto update = game->minimap.update, mustmake = game->minimap.mustmake;
        {
            mouse_on_map mouse;
            INTERPOSE_NEXT(feed)(input);
        }
        if (!active())
            return;
        const int32_t dx = *window_x - x, dy = *window_y - y;
        std::lock_guard<std::mutex> lock(key_mtx);
        for (const auto &k : df_scroll_keys) {
            if (!keys.count(k.key))
                continue;
            if (k.along_x()) {
                if (take_over_key(k, dx))
                    *window_x = x;
            } else {
                if (take_over_key(k, dy))
                    *window_y = y;
            }
        }
        if ((dx || dy) && *window_x == x && *window_y == y) { // all undone: same minimap
            game->minimap.update = update;
            game->minimap.mustmake = mustmake;
        }
    }
    DEFINE_VMETHOD_INTERPOSE(void, logic, ()) { // DF finds the tile for the hover text here
        mouse_on_map mouse;
        INTERPOSE_NEXT(logic)();
    }
    DEFINE_VMETHOD_INTERPOSE(void, render, (uint32_t curtick)) {
        if (active())
            before_fill();
        {
            mouse_on_map mouse;
            if (active())
                fill_missing_tiles([&] { INTERPOSE_NEXT(render)(curtick); });
            INTERPOSE_NEXT(render)(curtick);
        }
        if (active())
            after_fill();
    }
};
IMPLEMENT_VMETHOD_INTERPOSE(dwarfmode_hook, render);
IMPLEMENT_VMETHOD_INTERPOSE(dwarfmode_hook, logic);
IMPLEMENT_VMETHOD_INTERPOSE(dwarfmode_hook, feed);

struct renderer_hook : df::renderer_2d_base {
    typedef df::renderer_2d_base interpose_base;

    DEFINE_VMETHOD_INTERPOSE(void, update_full_viewport, (df::graphic_viewportst * vp)) {
        std::lock_guard<std::mutex> lock(mtx); // held while DF draws: plugin_shutdown waits for it
        restore_origin(this); // only if update_all did not run since the last map draw
        const int slot = active() ? slot_of(vp) : -1;
        const auto shift =
            slot < 0 ? DFHack::Coord2d<int32_t>(0, 0) : shift_now(viewport_zoom_factor);
        if (shift.x == 0 && shift.y == 0)
            return INTERPOSE_NEXT(update_full_viewport)(vp);

        shift_origin(this, shift);
        const int32_t shifted_x = origin_x, shifted_y = origin_y;
        INTERPOSE_NEXT(update_full_viewport)(vp);
        df::graphic_viewportst one_tile;
        one_tile.flag = vp->flag; // whether DF shows water and magma depths as numbers
        drawn_map.each_uncovered_tile(last_fill.view_pos, shift, [&](df::coord2d tile) {
            const auto found = drawn_map.border.graphics.find(tile);
            if (found == drawn_map.border.graphics.end())
                return;
            point_viewport_at(found->second[size_t(slot)], one_tile);
            const df::coord2d place = tile - last_fill.view_pos;
            origin_x = shifted_x + tile_start_px(viewport_zoom_factor, place.x);
            origin_y = shifted_y + tile_start_px(viewport_zoom_factor, place.y);
            update_viewport_tile(&one_tile, 0, 0);
        });
        origin_x = shifted_x;
        origin_y = shifted_y;
        // DF draws the main viewport after the lower ones, then the world map if shown.
        const auto *map_port = gps->main_map_port;
        if (slot != 0 || (map_port && map_port->flag.bits.active))
            restore_origin(this);
    }

    DEFINE_VMETHOD_INTERPOSE(void, update_all, ()) {
        {
            std::lock_guard<std::mutex> lock(mtx);
            restore_origin(this);
        }
        INTERPOSE_NEXT(update_all)();
    }
};
IMPLEMENT_VMETHOD_INTERPOSE(renderer_hook, update_full_viewport);
// This hook puts the origin back, so it must run after those of plugins that draw on the map
// (priority 0, the default): they need the shifted one.
IMPLEMENT_VMETHOD_INTERPOSE_PRIO(renderer_hook, update_all, -100);

template <class Function> Function sdl_function(const char *name) {
    return reinterpret_cast<Function>(LookupPlugin(DFSDL::obtain_library_handle(), name));
}
using watch_call = void (*)(SDL_EventFilter, void *);

bool hooks_applied = false;

void remove_hooks() {
    INTERPOSE_HOOK(dwarfmode_hook, render).remove();
    INTERPOSE_HOOK(dwarfmode_hook, logic).remove();
    INTERPOSE_HOOK(dwarfmode_hook, feed).remove();
    INTERPOSE_HOOK(renderer_hook, update_full_viewport).remove();
    INTERPOSE_HOOK(renderer_hook, update_all).remove();
    hooks_applied = false;
}

command_result smooth_scroll_command(color_ostream &out, std::vector<std::string> &params) {
    std::lock_guard<std::mutex> lock(mtx);
    if (params.size() == 2 && params[0] == "speed") {
        const int tiles = string_to_int(params[1]);
        if (tiles < 1 || tiles > 200)
            return CR_WRONG_USAGE;
        speed = float(tiles);
    } else if (!params.empty()) {
        return CR_WRONG_USAGE;
    }
    out.print("smooth-scroll is {}: a held key moves the map {} tiles per second\n",
              is_enabled ? "enabled" : "disabled", speed);
    return CR_OK;
}

} // namespace

DFhackCExport command_result plugin_init(color_ostream &, std::vector<PluginCommand> &commands) {
    // Without the watch no key counts as held, and the map jumps as it does without this plugin.
    if (auto add = sdl_function<watch_call>("SDL_AddEventWatch"))
        add(on_sdl_event, nullptr);
    set_clip_rect = sdl_function<decltype(set_clip_rect)>("SDL_RenderSetClipRect");
    commands.emplace_back("smooth-scroll", "Scroll the map smoothly instead of jumping.",
                          smooth_scroll_command);
    return CR_OK;
}

DFhackCExport command_result plugin_enable(color_ostream &out, bool enable) {
    if (is_enabled == enable)
        return CR_OK;
    if (enable && !hooks_applied) {
        // The hooks stay in place while disabled and only pass through, so turning the
        // plugin off never patches a vtable the render thread may be running.
        if (!INTERPOSE_HOOK(dwarfmode_hook, render).apply() ||
            !INTERPOSE_HOOK(dwarfmode_hook, logic).apply() ||
            !INTERPOSE_HOOK(dwarfmode_hook, feed).apply() ||
            !INTERPOSE_HOOK(renderer_hook, update_full_viewport).apply() ||
            !INTERPOSE_HOOK(renderer_hook, update_all).apply()) {
            out.printerr("smooth-scroll: could not hook the map screen and the 2D renderer\n");
            remove_hooks();
            return CR_FAILURE;
        }
        hooks_applied = true;
    }
    {
        std::lock_guard<std::mutex> lock(mtx);
        last_fill.valid = false;
        std::lock_guard<std::mutex> keys(key_mtx);
        held.scroll_keys = {};
        drawn_map.jump_to_view();
    }
    is_enabled = enable;
    return CR_OK;
}

DFhackCExport command_result plugin_shutdown(color_ostream &) {
    is_enabled = false;
    if (auto del = sdl_function<watch_call>("SDL_DelEventWatch"))
        del(on_sdl_event, nullptr);
    // A frame that is being drawn still needs the update_all hook to put the origin back.
    const auto frame_under_way = [] {
        std::lock_guard<std::mutex> lock(mtx);
        return kept_origin.has_value();
    };
    while (frame_under_way())
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    remove_hooks();
    // No new map draw comes here now, but one that already did must finish before the code is gone.
    std::lock_guard<std::mutex> lock(mtx);
    return CR_OK;
}
