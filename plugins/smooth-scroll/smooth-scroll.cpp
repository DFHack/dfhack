// Scroll the map smoothly instead of jumping several tiles per camera key.
//
// While a camera key is held in fort mode, DF's own camera move is undone and the map moves at a
// steady speed instead, until the key is up. The camera stays on the next whole tile ahead of
// the map on screen, and the map is drawn shifted by the part of a tile between them. Camera
// moves from elsewhere glide to their new place the same way.
//
// DF fills the per-tile arrays of each viewport for exactly the tiles on screen, so a shifted map
// leaves a strip with no data. DF keeps the arrays it showed last as the _old twins of the ones
// it fills; when a fill follows a camera move, this plugin copies the _old arrays (a past view),
// and the strip is drawn from the past views by DF's own tile draw.
//
// What runs, in order (on_sdl_event and the feed hook only on input):
//   on_sdl_event          notes which keys go down and up
//   logic hook            shifts the mouse, so that DF names the tile drawn under it
//   feed hook             undoes DF's camera move for a held key and notes its direction
//   render hook
//     before_fill         moves the map on, and the camera with it if a key is held
//     DF's own render     fills the viewport arrays for the camera's place
//     after_fill          if the camera moved, keeps the arrays shown before as a past view
//   update_full_viewport  DF draws the arrays shifted, then the strip from the past views
//   update_all hook       puts the origin back, and DF draws the interface
// The logic, feed and render hooks run on the simulation thread, the rest on DF's main thread,
// which DFHack calls the render thread.
//
// The renderer's origin is all this plugin shares with others that draw on the map: it stays
// shifted from the main viewport's draw until DF draws the interface, so whatever is placed
// from it in between moves along with the map.

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "Core.h"
#include "MemAccess.h"
#include "PluginManager.h"
#include "VTableInterpose.h"
#include "modules/DFSDL.h"
#include "modules/Screen.h"

#include <SDL_events.h>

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
#include "df/viewscreen_dungeonmodest.h"
#include "df/viewscreen_dwarfmodest.h"
#include "df/world.h"

#include "glide.h"

using namespace DFHack;
using smooth_scroll::tile_px;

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

// If the map was not filled for this long, the next camera move jumps (a new map, a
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

// A copy of one viewport's arrays, of the tiles that left them.
struct past_viewport {
    df::graphic_viewportst vp;
    bool valid = false;
#define DECLARE(name)                                                                          \
    std::vector<std::remove_pointer_t<decltype(df::graphic_viewportst::name)>> name;
    TILE_ARRAYS(DECLARE)
#undef DECLARE

    // Copies from the arrays DF showed before its latest fill, which moved by (dx, dy).
    void copy_shown(const df::graphic_viewportst *src, int32_t dx, int32_t dy) {
        const size_t n = size_t(src->dim_x) * size_t(src->dim_y);
        vp.flag = src->flag;
        vp.dim_x = src->dim_x;
        vp.dim_y = src->dim_y;
#define COPY(name)                                                                             \
    name.resize(n);                                                                            \
    vp.name = name.data();                                                                     \
    smooth_scroll::copy_tiles_leaving_view(dx, dy, src->dim_x, src->dim_y,                     \
                                           [&](size_t first, size_t count) {                   \
        std::copy_n(src->name##_old + first, count, vp.name + first);                          \
    });
        TILE_ARRAYS(COPY)
#undef COPY
        valid = true;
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
// For each viewport, newest first.
std::array<std::array<past_viewport, smooth_scroll::max_past_views>, slots> past_views;
bool scrolled = false; // a held key moved the map for the fill under way
// DF's latest fill of the viewport arrays.
struct latest_fill {
    bool valid = false;
    int32_t x = 0, y = 0, z = 0; // the camera's corner
    int32_t zoom = 0, dim_x = 0, dim_y = 0;
    uint32_t ms = 0;                 // when
    const void *buf = nullptr;       // the main viewport's array it went into
    std::array<bool, slots> drawn{}; // the viewports DF drew

    bool on_level(int32_t level) const { return valid && z == level; }
    bool same_size(int32_t zoom_now, const df::graphic_viewportst *main) const {
        return zoom_now == zoom && main->dim_x == dim_x && main->dim_y == dim_y;
    }
} fill;
// The origin as DF set it, while the shifted one is kept for update_all's draws over the map.
bool origin_kept = false;
int32_t kept_x = 0, kept_y = 0;

// GetTickCount, behind Core's getTickCount on Windows, moves in 15.6 ms steps: too coarse
// to move the map evenly.
uint32_t now_ms() {
    return uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Text mode cannot draw part of a tile, so there everything is left to DF.
bool active() {
    return is_enabled && Screen::inGraphicsMode();
}

// The viewport in slot s if DF draws it the size of the main one, else null.
const df::graphic_viewportst *drawn_vp(size_t s) {
    const df::graphic_viewportst *main = gps->main_viewport;
    if (s == 0)
        return main;
    const df::graphic_viewportst *vp = gps->lower_viewport[s - 1];
    if (!vp || !vp->flag.bits.active || vp->dim_x != main->dim_x || vp->dim_y != main->dim_y)
        return nullptr;
    return vp;
}

// Call with mtx held.
void restore_origin(df::renderer_2d_base *r) {
    if (!origin_kept)
        return;
    r->origin_x = kept_x;
    r->origin_y = kept_y;
    origin_kept = false;
}

int slot_of(const df::graphic_viewportst *vp) {
    if (vp == gps->main_viewport)
        return 0;
    for (size_t i = 0; i + 1 < slots; ++i)
        if (vp == gps->lower_viewport[i])
            return int(i + 1);
    return -1;
}

// How far the map is drawn from its place now, in pixels. DF applies a zoom or resize after the
// fill: until the next fill the map is drawn as is. Call with mtx held.
std::pair<int32_t, int32_t> shift_now(int32_t zoom) {
    return fill.same_size(zoom, gps->main_viewport) ? map.shift_px(zoom) : std::make_pair(0, 0);
}

// Runs on the simulation thread just before a map screen fills the viewport arrays. DF draws
// each frame right after its fill, so moving the map here once a frame is enough.
void before_fill() {
    std::lock_guard<std::mutex> lock(mtx);
    const uint32_t now = now_ms();
    const uint32_t ms = std::min(now - frame_ms, smooth_scroll::max_frame_ms);
    frame_ms = now;
    const float v = speed / 1000;
    int push_x, push_y;
    {
        std::lock_guard<std::mutex> keys(key_mtx);
        held.next_frame();
        push_x = held.speed_factor(smooth_scroll::left, smooth_scroll::right);
        push_y = held.speed_factor(smooth_scroll::up, smooth_scroll::down);
    }
    const df::graphic_viewportst *main = gps->main_viewport;
    scrolled = main && (push_x || push_y);
    if (!push_x)
        map.lag_x.catch_up(ms);
    if (!push_y)
        map.lag_y.catch_up(ms);
    const int32_t x = *window_x, y = *window_y;
    if (scrolled &&
        (!fill.on_level(*window_z) || x != fill.x || y != fill.y || map.lags_over_a_tile()))
        map.jump_to_camera(); // something else moved the camera: go on from there
    // DF's own limits for the camera: half a view past the edge of the map.
    if (scrolled && push_x)
        *window_x = map.lag_x.scroll(*window_x, v * float(push_x), ms, -(main->dim_x / 2),
                                     world->map.x_count - main->dim_x / 2 - 1);
    if (scrolled && push_y)
        *window_y = map.lag_y.scroll(*window_y, v * float(push_y), ms, -(main->dim_y / 2),
                                     world->map.y_count - main->dim_y / 2 - 1);
    if (minimap.next_frame(*window_x != x || *window_y != y, scrolled, now)) {
        game->minimap.update = 1;
        game->minimap.mustmake = 1;
    }
}

// Runs on the simulation thread just after a map screen filled the viewport arrays.
void after_fill() {
    auto *r = virtual_cast<df::renderer_2d_base>(enabler->renderer);
    df::graphic_viewportst *main = gps->main_viewport;
    if (!r || !main)
        return;

    std::lock_guard<std::mutex> lock(mtx);
    const uint32_t now = now_ms();
    const int32_t x = *window_x, y = *window_y;
    // The _old arrays hold the previous fill only if DF swapped once since then.
    const bool same_view = fill.on_level(*window_z) &&
                           fill.same_size(r->viewport_zoom_factor, main) &&
                           main->screentexpos_old == fill.buf && now - fill.ms < stale_ms;
    const int32_t dx = x - fill.x, dy = y - fill.y;
    if (!same_view) {
        map.jump_to_camera();
    } else if ((dx || dy) && map.add_past_view(dx, dy, main->dim_x, main->dim_y)) {
        for (size_t s = 0; s < slots; ++s) {
            auto &g = past_views[s];
            std::rotate(g.rbegin(), g.rbegin() + 1, g.rend()); // reuse the oldest for the new one
            const df::graphic_viewportst *vp = drawn_vp(s);
            // _old of a viewport DF did not draw last time holds some other view.
            if (vp && fill.drawn[s])
                g[0].copy_shown(vp, dx, dy);
            else
                g[0].valid = false;
        }
        if (!scrolled)
            map.glide_to_camera(dx, dy, now);
    }
    for (size_t s = 0; s < slots; ++s)
        fill.drawn[s] = drawn_vp(s) != nullptr;
    fill.valid = true;
    fill.x = x;
    fill.y = y;
    fill.z = *window_z;
    fill.zoom = r->viewport_zoom_factor;
    fill.dim_x = main->dim_x;
    fill.dim_y = main->dim_y;
    fill.ms = now;
    fill.buf = main->screentexpos;
}

// DF takes the mouse to be over the tile at its place in the arrays. While the map is drawn
// shifted, that is not the tile the player sees there, so DF gets the mouse shifted back.
// Not while the middle button drags the map: DF then moves the camera by the mouse, and the
// shift, which follows from the camera, would keep it moving. Nor over fort mode's minimap (the
// 24 by 16 text cells at the top right), which does not move with the map.
class mouse_on_map {
    int32_t x = gps->precise_mouse_x, y = gps->precise_mouse_y;
    int32_t to_x = x, to_y = y;

public:
    mouse_on_map() {
        const auto *main = gps->main_viewport;
        if (!active() || x < 0 || y < 0 || !main || enabler->mouse_mbut_down)
            return;
        if (*gamemode == df::game_mode::DWARF && gps->mouse_x >= gps->dimx - 24 &&
            gps->mouse_y < 16)
            return;
        std::lock_guard<std::mutex> lock(mtx);
        const int32_t zoom = gps->viewport_zoom_factor;
        const auto [sx, sy] = shift_now(zoom);
        // Kept over the arrays: a negative place means no mouse.
        if (sx)
            to_x = std::clamp(x - sx, 0, std::max(tile_px(zoom, main->dim_x) - 1, x));
        if (sy)
            to_y = std::clamp(y - sy, 0, std::max(tile_px(zoom, main->dim_y) - 1, y));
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

// The render hook of both map screens; df_render is DF's own.
template <class Render> void render_map_screen(Render df_render) {
    if (active())
        before_fill();
    {
        mouse_on_map mouse;
        df_render();
    }
    if (active())
        after_fill();
}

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
        render_map_screen([&] { INTERPOSE_NEXT(render)(curtick); });
    }
};
IMPLEMENT_VMETHOD_INTERPOSE(dwarfmode_hook, render);
IMPLEMENT_VMETHOD_INTERPOSE(dwarfmode_hook, logic);
IMPLEMENT_VMETHOD_INTERPOSE(dwarfmode_hook, feed);

struct dungeonmode_hook : df::viewscreen_dungeonmodest {
    typedef df::viewscreen_dungeonmodest interpose_base;
    DEFINE_VMETHOD_INTERPOSE(void, feed, (std::set<df::interface_key> * input)) {
        mouse_on_map mouse;
        INTERPOSE_NEXT(feed)(input);
    }
    DEFINE_VMETHOD_INTERPOSE(void, logic, ()) { // DF finds the tile for the hover text here
        mouse_on_map mouse;
        INTERPOSE_NEXT(logic)();
    }
    DEFINE_VMETHOD_INTERPOSE(void, render, (uint32_t curtick)) {
        render_map_screen([&] { INTERPOSE_NEXT(render)(curtick); });
    }
};
IMPLEMENT_VMETHOD_INTERPOSE(dungeonmode_hook, feed);
IMPLEMENT_VMETHOD_INTERPOSE(dungeonmode_hook, render);
IMPLEMENT_VMETHOD_INTERPOSE(dungeonmode_hook, logic);

struct renderer_hook : df::renderer_2d_base {
    typedef df::renderer_2d_base interpose_base;

    DEFINE_VMETHOD_INTERPOSE(void, update_full_viewport, (df::graphic_viewportst * vp)) {
        std::unique_lock<std::mutex> lock(mtx);
        restore_origin(this); // only if update_all did not run since the last map draw
        const int slot = active() ? slot_of(vp) : -1;
        if (slot < 0) {
            lock.unlock();
            return INTERPOSE_NEXT(update_full_viewport)(vp);
        }

        const auto [sx, sy] = shift_now(viewport_zoom_factor);
        if (sx == 0 && sy == 0)
            return INTERPOSE_NEXT(update_full_viewport)(vp);

        const int32_t base_x = origin_x, base_y = origin_y;
        origin_x = base_x + sx;
        origin_y = base_y + sy;
        INTERPOSE_NEXT(update_full_viewport)(vp);
        const int32_t zoom = viewport_zoom_factor;
        map.each_uncovered_tile(zoom, vp->dim_x, vp->dim_y, sx, sy,
                                [&](std::optional<size_t> past_view, int32_t tx, int32_t ty,
                                    int32_t px, int32_t py) {
            past_viewport *past = past_view ? &past_views[slot][*past_view] : nullptr;
            if (past && (!past->valid || past->vp.dim_x != vp->dim_x ||
                         past->vp.dim_y != vp->dim_y))
                return;
            // update_viewport_tile draws tile n at origin + tile_px(n).
            origin_x = base_x + px - tile_px(zoom, tx);
            origin_y = base_y + py - tile_px(zoom, ty);
            update_viewport_tile(past ? &past->vp : vp, tx, ty);
        });
        origin_x = base_x + sx;
        origin_y = base_y + sy;
        // DF draws the main viewport after the lower ones, then the world map if shown.
        const auto *map_port = gps->main_map_port;
        if (slot == 0 && !(map_port && map_port->flag.bits.active)) {
            origin_kept = true;
            kept_x = base_x;
            kept_y = base_y;
        } else {
            origin_x = base_x;
            origin_y = base_y;
        }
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

using watch_call = void (*)(SDL_EventFilter, void *);
watch_call sdl_watch_call(const char *name) {
    return reinterpret_cast<watch_call>(LookupPlugin(DFSDL::obtain_library_handle(), name));
}

bool hooks_applied = false;

void remove_hooks() {
    INTERPOSE_HOOK(dwarfmode_hook, render).remove();
    INTERPOSE_HOOK(dwarfmode_hook, logic).remove();
    INTERPOSE_HOOK(dwarfmode_hook, feed).remove();
    INTERPOSE_HOOK(dungeonmode_hook, feed).remove();
    INTERPOSE_HOOK(dungeonmode_hook, render).remove();
    INTERPOSE_HOOK(dungeonmode_hook, logic).remove();
    INTERPOSE_HOOK(renderer_hook, update_full_viewport).remove();
    INTERPOSE_HOOK(renderer_hook, update_all).remove();
    hooks_applied = false;
}

command_result smooth_scroll_command(color_ostream &out, std::vector<std::string> &params) {
    std::lock_guard<std::mutex> lock(mtx);
    if (params.size() == 2 && params[0] == "speed") {
        const std::string &s = params[1];
        uint32_t tiles = 0;
        const auto [end, err] = std::from_chars(s.data(), s.data() + s.size(), tiles);
        if (err != std::errc() || end != s.data() + s.size() || tiles < 1 || tiles > 200)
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
    // Without the watch no key counts as held, and every camera move just glides.
    if (auto add = sdl_watch_call("SDL_AddEventWatch"))
        add(on_sdl_event, nullptr);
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
            !INTERPOSE_HOOK(dungeonmode_hook, feed).apply() ||
            !INTERPOSE_HOOK(dungeonmode_hook, render).apply() ||
            !INTERPOSE_HOOK(dungeonmode_hook, logic).apply() ||
            !INTERPOSE_HOOK(renderer_hook, update_full_viewport).apply() ||
            !INTERPOSE_HOOK(renderer_hook, update_all).apply()) {
            out.printerr("smooth-scroll: could not hook the map screens and the 2D renderer\n");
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
    if (auto del = sdl_watch_call("SDL_DelEventWatch"))
        del(on_sdl_event, nullptr);
    remove_hooks();
    // A frame between the map's draw and update_all would leave the shifted origin for good.
    std::lock_guard<std::mutex> lock(mtx);
    if (auto *r = virtual_cast<df::renderer_2d_base>(enabler->renderer))
        restore_origin(r);
    return CR_OK;
}
