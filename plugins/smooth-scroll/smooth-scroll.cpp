// Scroll the map smoothly instead of jumping several tiles per camera key.
//
// While a camera key is held in fort mode, DF's own camera move is undone and the map moves at a
// steady speed instead, until the key is up. The camera stays on the next whole tile ahead of
// the map on screen, and the map is drawn shifted by the part of a tile between them. When
// anything else moves the camera, the map jumps there as it does without this plugin.
//
// DF fills the per-tile arrays of each viewport for exactly the tiles on screen, so a shifted map
// leaves a strip with no data. DF keeps the arrays it showed last as the _old twins of the ones
// it fills; when a held key moves the camera, this plugin copies the tiles that leave the view from
// the _old arrays into its own (the border), and DF's own tile draw draws the strip from those.
// A diagonal scroll also shows a corner tile that never was in the view: DF fills that one when
// this plugin runs its fill once more with the camera there.
//
// What runs, in order (on_sdl_event and the feed hook only on input):
//   on_sdl_event          notes which keys go down and up
//   logic hook            shifts the mouse, so that DF names the tile drawn under it
//   feed hook             undoes DF's camera move for a held key and notes its direction
//   render hook
//     before_fill         moves the map on, and the camera with it if a key is held
//     fill_corners        has DF fill the corner tiles that were never in view, for the border
//     DF's own render     fills the viewport arrays for the camera's place
//     after_fill          keeps the tiles that a held key's move took out of the view
//   update_full_viewport  DF draws the arrays shifted, then the strip from the border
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

#include "glide.h"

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

// The pictures of the border's tiles for one viewport; map.border says at which index each is.
// To DF this is a view of one row, so the tile at index 17 is in column 17.
struct border_viewport {
    df::graphic_viewportst vp;
#define DECLARE(name)                                                                          \
    std::vector<std::remove_pointer_t<decltype(df::graphic_viewportst::name)>> name;
    TILE_ARRAYS(DECLARE)
#undef DECLARE

    // Makes room for this many tiles. What they hold does not matter: map.border says which count.
    void resize(size_t tiles) {
        if (screentexpos_background.size() == tiles)
            return;
        vp.dim_x = int32_t(tiles);
        vp.dim_y = 1;
#define RESIZE(name)                                                                           \
    name.assign(tiles, {});                                                                    \
    vp.name = name.data();
        TILE_ARRAYS(RESIZE)
#undef RESIZE
    }

    // Copies one tile that left the view from the arrays DF showed before its latest fill. If DF
    // did not draw this viewport then, or does not now (src is null), it is left empty.
    void copy_shown(const df::graphic_viewportst *src, size_t view_index, size_t border_index) {
        if (src)
            vp.flag = src->flag;
#define COPY(name) vp.name[border_index] = src ? src->name##_old[view_index] : 0;
        TILE_ARRAYS(COPY)
#undef COPY
    }

    // Copies one tile from the arrays DF just filled; null as above.
    void copy_filled(const df::graphic_viewportst *src, size_t view_index, size_t border_index) {
#define COPY(name) vp.name[border_index] = src ? src->name[view_index] : 0;
        TILE_ARRAYS(COPY)
#undef COPY
    }
};

// DF already keeps the array fill (simulation thread) and the draw (render thread) apart;
// the mutex makes that certain for this state.
std::mutex mtx;
smooth_scroll::drawn_map map;
smooth_scroll::minimap_redraw minimap;
std::mutex key_mtx; // for held: a key event can come in while the feed hook runs
smooth_scroll::held_keys held;
float speed = smooth_scroll::default_speed; // tiles per second
uint32_t frame_ms = 0; // when the map last moved on
std::array<border_viewport, slots> border_viewports;
bool scrolled = false; // a held key moved the map for the fill under way
df::coord2d camera_before_fill; // where the camera was when that fill began, after any scroll
int32_t z_before_fill = 0;      // and its level
// DF's latest fill of the viewport arrays.
struct latest_fill {
    bool valid = false;
    df::coord2d camera;
    int32_t z = 0;
    int32_t viewport_zoom_factor = 0, dim_x = 0, dim_y = 0;
    uint32_t ms = 0;                 // when
    const void *buf = nullptr;       // the main viewport's array it went into
    std::array<bool, slots> drawn{}; // the viewports DF drew

    bool on_level(int32_t level) const { return valid && z == level; }
    bool same_size(int32_t zoom_now, const df::graphic_viewportst *main) const {
        return zoom_now == viewport_zoom_factor && main->dim_x == dim_x && main->dim_y == dim_y;
    }
} fill;
// The origin as DF set it, while the renderer has the shifted one; empty when it is not shifted.
std::optional<DFHack::Coord2d<int32_t>> kept_origin;
decltype(&SDL_RenderSetClipRect) set_clip_rect = nullptr;

// GetTickCount, behind Core's getTickCount on Windows, moves in 15.6 ms steps: too coarse
// to move the map evenly.
uint32_t now_ms() {
    return uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Only fort mode has camera keys to hold, and text mode cannot draw part of a tile. In other modes
// everything is left to DF.
bool active() {
    return is_enabled && *gamemode == df::game_mode::DWARF && Screen::inGraphicsMode();
}

// Where DF's camera is: the top left tile of the view.
df::coord2d camera_now() { return df::coord2d(*window_x, *window_y); }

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
// the top of the window: nothing is drawn in that strip, so that it stays black. Call with mtx
// held.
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
    return fill.same_size(viewport_zoom_factor, gps->main_viewport)
               ? map.shift_px(viewport_zoom_factor)
               : DFHack::Coord2d<int32_t>(0, 0);
}

// Runs on the simulation thread just before fort mode fills the viewport arrays. DF draws
// each frame right after its fill, so moving the map here once a frame is enough.
void before_fill() {
    std::lock_guard<std::mutex> lock(mtx);
    const uint32_t now = now_ms();
    const uint32_t ms = std::min(now - frame_ms, smooth_scroll::max_frame_ms);
    frame_ms = now;
    const float v = speed / 1000;
    const df::coord2d camera = camera_now();
    int push_x = 0, push_y = 0;
    if (!fill.on_level(*window_z) || camera != fill.camera) {
        // Something else moved the camera: show that place first. The keys wait a frame.
        map.jump_to_camera();
    } else {
        std::lock_guard<std::mutex> keys(key_mtx);
        held.next_frame();
        push_x = held.speed_factor(smooth_scroll::left, smooth_scroll::right);
        push_y = held.speed_factor(smooth_scroll::up, smooth_scroll::down);
    }
    const df::graphic_viewportst *main = gps->main_viewport;
    scrolled = main && (push_x || push_y);
    // DF's own limits for the camera: half a view past the edge of the map.
    if (scrolled && push_x)
        *window_x = map.lag_x.scroll(*window_x, v * float(push_x), ms, -(main->dim_x / 2),
                                     world->map.x_count - main->dim_x / 2 - 1);
    else
        map.lag_x.catch_up(ms);
    if (scrolled && push_y)
        *window_y = map.lag_y.scroll(*window_y, v * float(push_y), ms, -(main->dim_y / 2),
                                     world->map.y_count - main->dim_y / 2 - 1);
    else
        map.lag_y.catch_up(ms);
    camera_before_fill = camera_now();
    z_before_fill = *window_z;
    if (minimap.next_frame(camera_before_fill != camera, scrolled, now)) {
        game->minimap.update = 1;
        game->minimap.mustmake = 1;
    }
}

// Has DF fill map tile (x, y), which is not in the view, and puts it in the border. For that the
// view is made 3 by 3 tiles with this one in the middle; at 1 by 1, DF gets the edges of some tiles
// wrong. DF's normal fill has to follow: it clears and redraws all that this leaves behind.
template <class DfFill> void fill_outside_view(int32_t x, int32_t y, DfFill df_fill) {
    const int32_t camera_x = *window_x, camera_y = *window_y;
    const auto update = game->minimap.update, mustmake = game->minimap.mustmake;
    std::array<df::coord2d, slots> dims;
    for (size_t s = 0; s < slots; ++s)
        if (auto *vp = vp_in(s)) {
            dims[s] = df::coord2d(vp->dim_x, vp->dim_y);
            vp->dim_x = vp->dim_y = 3;
        }
    *window_x = x - 1;
    *window_y = y - 1;
    game->minimap.update = game->minimap.mustmake = 0; // it would show the camera here

    df_fill();

    {
        std::lock_guard<std::mutex> lock(mtx);
        const size_t middle = 4, border_index = map.border.add(df::coord2d(x, y));
        for (size_t s = 0; s < slots; ++s)
            border_viewports[s].copy_filled(drawn_vp(s), middle, border_index);
    }
    for (size_t s = 0; s < slots; ++s)
        if (auto *vp = vp_in(s)) {
            vp->dim_x = dims[s].x;
            vp->dim_y = dims[s].y;
        }
    *window_x = camera_x;
    *window_y = camera_y;
    game->minimap.update = update;
    game->minimap.mustmake = mustmake;
}

// Runs between before_fill and DF's normal fill: gets the corner tiles that a diagonal scroll shows
// but that were never in the view. Also once the keys are up: a corner can come into view in
// the last bit of the glide.
template <class DfFill> void fill_corners(DfFill df_fill) {
    std::vector<df::coord2d> corners;
    {
        std::lock_guard<std::mutex> lock(mtx);
        if (!gps->main_viewport || !fill.same_size(fill.viewport_zoom_factor, gps->main_viewport))
            return;
        corners = map.unknown_tiles(fill.viewport_zoom_factor, fill.camera, camera_now());
    }
    for (const auto &tile : corners)
        fill_outside_view(tile.x, tile.y, df_fill);
}

// Runs on the simulation thread just after fort mode filled the viewport arrays.
void after_fill() {
    auto *r = virtual_cast<df::renderer_2d_base>(enabler->renderer);
    df::graphic_viewportst *main = gps->main_viewport;
    if (!r || !main)
        return;

    std::lock_guard<std::mutex> lock(mtx);
    const uint32_t now = now_ms();
    const df::coord2d camera = camera_now();
    const bool moved_during_fill = camera != camera_before_fill || *window_z != z_before_fill;
    // The _old arrays hold the previous fill only if DF swapped once since then.
    const bool same_view = fill.on_level(*window_z) &&
                           fill.same_size(r->viewport_zoom_factor, main) &&
                           main->screentexpos_old == fill.buf && now - fill.ms < stale_ms;
    if (!same_view) {
        map.jump_to_camera();
        map.border.reset(main->dim_x, main->dim_y);
        for (auto &b : border_viewports)
            b.resize(map.border.capacity());
    } else if (moved_during_fill) {
        // Something else moved the camera during the fill, so the lag and the border are for another
        // place. Without a lag the border does not show.
        map.jump_to_camera();
    } else if (scrolled && camera != fill.camera) {
        std::array<const df::graphic_viewportst *, slots> shown;
        for (size_t s = 0; s < slots; ++s) // _old of a viewport not drawn holds some other view
            shown[s] = fill.drawn[s] ? drawn_vp(s) : nullptr;
        map.border.camera_moved(fill.camera, camera, [&](size_t view_index, size_t border_index) {
            for (size_t s = 0; s < slots; ++s)
                border_viewports[s].copy_shown(shown[s], view_index, border_index);
        });
    }
    for (size_t s = 0; s < slots; ++s)
        fill.drawn[s] = drawn_vp(s) != nullptr;
    fill.valid = !moved_during_fill; // DF may have filled the arrays before or after that move
    fill.camera = camera;
    fill.z = *window_z;
    fill.viewport_zoom_factor = r->viewport_zoom_factor;
    fill.dim_x = main->dim_x;
    fill.dim_y = main->dim_y;
    fill.ms = now;
    fill.buf = main->screentexpos;
}

// DF takes the mouse to be over the tile at its place in the arrays. While the map is drawn
// shifted, that is not the tile the player sees there, so DF gets the mouse shifted back.
// Not while the middle button drags the map: DF then moves the camera by the mouse, and the
// shift, which follows from the camera, would keep it moving. Nor over the minimap (the 24 by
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

// The keys that move fort mode's camera along one axis (the keyboard cursor has its own).
struct camera_key {
    df::interface_key key;
    smooth_scroll::direction dir;
    bool fast;

    bool along_x() const { return dir == smooth_scroll::left || dir == smooth_scroll::right; }
};
constexpr camera_key camera_keys[] = {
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

// How far DF moves the camera for a key, a setting of the player's. A longer move in the same
// feed is a click that zoomed the camera somewhere.
int32_t key_step(const camera_key &k) {
    const auto &d = d_init->dwarf;
    if (k.along_x())
        return k.fast ? d.horizontal_scroll_speed_fast : d.horizontal_scroll_speed;
    return k.fast ? d.vertical_scroll_speed_fast : d.vertical_scroll_speed;
}

// DF got key k and moved the camera by `moved` tiles along its axis. Notes whether k is held, and
// returns whether to undo that move, so that before_fill moves the map instead. Call with
// key_mtx held.
bool take_over_key(const camera_key &k, int32_t moved) {
    if (!moved) { // DF ignored the key (a menu took it): the map stops too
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
        for (const auto &k : camera_keys) {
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
                fill_corners([&] { INTERPOSE_NEXT(render)(curtick); });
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
        auto &border_vp = border_viewports[size_t(slot)].vp;
        const auto tile_px = [this](int32_t n) { return tile_start_px(viewport_zoom_factor, n); };
        map.each_uncovered_tile(shift, [&](int32_t x, int32_t y) {
            const auto index = map.border.find(fill.camera + df::coord2d(x, y));
            if (!index)
                return;
            // update_viewport_tile draws column n at origin_x + tile_px(n), and row 0 at origin_y.
            const int32_t column = int32_t(*index);
            origin_x = shifted_x + tile_px(x) - tile_px(column);
            origin_y = shifted_y + tile_px(y);
            update_viewport_tile(&border_vp, column, 0);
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
        fill.valid = false;
        std::lock_guard<std::mutex> keys(key_mtx);
        held.scroll_keys = {};
        map.jump_to_camera();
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
