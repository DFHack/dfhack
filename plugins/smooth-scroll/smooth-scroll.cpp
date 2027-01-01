// Scroll the map smoothly instead of jumping several tiles per key press.
//
// DF's camera can only be on a whole tile. While a scroll key is held in fort mode, DF's own move
// of its camera is undone and a virtual camera moves at a steady speed instead. DF's camera stays
// on the tile that the virtual camera is in, and DF's picture is drawn shifted by the part of a tile
// between the two. When the key is let go, the virtual camera moves on to the next whole tile and stops
// there. When anything else moves DF's camera, the virtual camera jumps there too, so the map jumps
// as it does without this plugin. If that moves it along x only, say, a scroll along y goes on.
//
// A picture that is shifted to the left or up leaves a gap on the right or at the bottom. So this plugin has
// DF make its viewports two columns and three rows larger than fit in the window, for as long as it is
// enabled in fort mode: the extra tiles. DF fills and draws those as it does all others, so everything in the ones
// that show is right. DF makes its viewports as large as its window when that or the zoom changes, so we tell it
// then that its window is that much larger. The memory of the viewports stays DF's.
//
// scroll.h explains these words (virtual camera, fill, shift and so on) and has the logic.
//
// What runs, in order (on_sdl_event and the feed hook only on input):
//   on_sdl_event          notes which keys go down and up
//   logic hook            DF finds the tile for the hover text, and centers the unit that it follows or the place
//                         of an announcement
//   feed hook             undoes DF's move of its camera for a held key and notes its direction
//   render hook           moves the virtual camera on, and DF's camera with it; then DF fills the
//                         viewports
//   clean_cached_tile     DF makes its minimap next: until the map screen is drawn, its main viewport gets the size
//                         without the extra tiles
//   update_full_viewport  DF draws them, shifted
//   update_all hook       puts DF's origin back, and DF draws the interface
// And when DF makes its viewports, because of a zoom, a new window size, or this plugin turning on or off:
//   set_viewport_zoom_factor           DF calls this just before: makes its window larger
//   resize, grid_resize, zoom          DF makes them in these, or else in its main loop, which then calls
//   tidy_tile_cache                    this: the first to run after that puts the size of the window back
// The logic, feed and render hooks and clean_cached_tile run on the simulation thread, the rest on DF's
// main thread, which DFHack calls the render thread. During logic, feed and render the mouse is shifted too, so
// that DF and DFHack's overlays take it to be over the tile that is drawn under it.
//
// DF also uses the size of its main viewport to center a place and to stop at the ends of the map. With the extra
// tiles its camera would end elsewhere, so in feed it gets the size without them where that matters
// (without_extra_tiles), and in render while it makes its minimap (making_minimap). After logic its camera is put right
// if it follows a unit (center_followed) or showed the place of an announcement (center_announced). DFHack and its tools
// get the size without the extra tiles too (window_dims), except while they draw on the map.
//
// Other plugins that draw on the map only need to use the renderer's origin: it stays shifted from
// the main viewport's draw until DF draws the interface, so whatever is placed from it in between
// moves along with the virtual camera.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "Core.h"
#include "MemAccess.h"
#include "MiscUtils.h"
#include "PluginManager.h"
#include "VTableInterpose.h"
#include "modules/DFSDL.h"
#include "modules/Gui.h"
#include "modules/Items.h"
#include "modules/Screen.h"
#include "modules/Units.h"

#include <SDL_events.h>
#include <SDL_render.h>

#include "df/announcement_type.h"
#include "df/coord.h"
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
#include "df/item.h"
#include "df/plotinfost.h"
#include "df/renderer_2d_base.h"
#include "df/report.h"
#include "df/ui_sidebar_mode.h"
#include "df/unit.h"
#include "df/viewscreen_dwarfmodest.h"
#include "df/world.h"
#include "df/zoom_commands.h"

#include "scroll.h"

using namespace DFHack;

DFHACK_PLUGIN("smooth-scroll");
DFHACK_PLUGIN_IS_ENABLED(is_enabled);

REQUIRE_GLOBAL(cur_year_tick);
REQUIRE_GLOBAL(cursor);
REQUIRE_GLOBAL(d_init);
REQUIRE_GLOBAL(enabler);
REQUIRE_GLOBAL(game);
REQUIRE_GLOBAL(gamemode);
REQUIRE_GLOBAL(gps);
REQUIRE_GLOBAL(plotinfo);
REQUIRE_GLOBAL(window_x);
REQUIRE_GLOBAL(window_y);
REQUIRE_GLOBAL(window_z);
REQUIRE_GLOBAL(world);

namespace {

// DF already keeps the array fill (simulation thread) and the draw (render thread) apart;
// the mutex makes that certain for this state.
std::mutex mtx;
smooth_scroll::virtual_camera virtual_camera;
smooth_scroll::minimap_redraw minimap;
std::mutex key_mtx; // for held: a key event can come in while the feed hook runs
smooth_scroll::held_keys held;
float tiles_per_second = smooth_scroll::default_speed; // while a key is held
uint32_t frame_ms = 0; // when the virtual camera last moved on
// How far DF's picture is drawn from its normal place, in pixels; decided before each fill.
DFHack::Coord2d<int32_t> shift(0, 0);
// Whether DF's viewports have the extra tiles, or get them now.
std::atomic<bool> has_extra_tiles = false;
// The size of DF's window in pixels, while DF takes it to be larger.
std::optional<DFHack::Coord2d<int32_t>> window_px;
// The origin as DF set it, while the renderer has the shifted one; empty when it is not shifted.
std::optional<DFHack::Coord2d<int32_t>> df_origin;
decltype(&SDL_RenderSetClipRect) set_clip_rect = nullptr;

// GetTickCount, behind Core's getTickCount on Windows, moves in 15.6 ms steps: too coarse
// to move the virtual camera evenly.
uint32_t now_ms() {
    return uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Only fort mode has scroll keys to hold, and text mode cannot draw part of a tile. In other modes
// everything is left to DF.
bool needs_extra_tiles() {
    return is_enabled && *gamemode == df::game_mode::DWARF && Screen::inGraphicsMode();
}

bool active() { return has_extra_tiles && needs_extra_tiles(); }

df::coord2d df_camera_now() { return df::coord2d(*window_x, *window_y); }

df::coord2d map_size() { return df::coord2d(world->map.x_count, world->map.y_count); }

// How many tiles DF's viewports have without the extra tiles; only for viewports that have them. Not from the main
// viewport: that can already be without them (without_extra_tiles).
df::coord2d dim_without_extra_tiles() {
    return df::coord2d(gps->lower_viewport[0]->dim_x, gps->lower_viewport[0]->dim_y) - smooth_scroll::extra_tiles;
}

// Puts the size of DF's window back, once DF made its viewports. Call with mtx held.
void restore_window_px() {
    if (!window_px)
        return;
    gps->screen_pixel_x = window_px->x;
    gps->screen_pixel_y = window_px->y;
    window_px.reset();
    // The world map needs no extra tiles. DF made its port at the same time: give that the size and place that
    // DF would have. Its tiles are 16 pixels wide, and if it does not fill the window it is on the right, a tile
    // from the edge. Its arrays stay a bit larger.
    if (auto *port = gps->main_map_port) {
        port->dim_x = (port->pixel_perc_x * gps->screen_pixel_x / 100 + 15) / 16;
        port->dim_y = (port->pixel_perc_y * gps->screen_pixel_y / 100 + 15) / 16;
        port->clipx[1] = port->dim_x - 1;
        port->clipy[1] = port->dim_y - 1;
        port->top_left_corner_x = port->pixel_perc_x == 100 ? 0 : gps->screen_pixel_x - (port->dim_x + 1) * 16;
    }
}

// Makes DF take its window to be larger by the extra tiles, just before it makes its viewports. Call with mtx held.
void add_extra_tiles(int32_t viewport_zoom_factor) {
    restore_window_px(); // DF can make its viewports twice in a row
    shift = {0, 0}; // for the next fill to decide: the new viewports are empty
    has_extra_tiles = needs_extra_tiles();
    if (!has_extra_tiles)
        return;
    window_px.emplace(gps->screen_pixel_x, gps->screen_pixel_y);
    const int32_t tile_px = viewport_zoom_factor / 4; // as DF rounds it here
    gps->screen_pixel_x += smooth_scroll::extra_tiles.x * tile_px;
    gps->screen_pixel_y += smooth_scroll::extra_tiles.y * tile_px;
}

// Call often: DF does not tell when it has made its viewports. Puts the size of DF's window back then. And if the viewports
// should have the extra tiles and do not, or the other way around, has DF make them again, as it does for a zoom.
// In fort mode only the map screen's render hook may ask for that, and only without a window above the map: DF clears its
// viewports when it makes the map screen and when such a window closes, and would crash if the main thread makes them again
// just then.
// Returns whether DF's viewports are ready to use.
bool finish_viewports(bool only_map_screen_renders = false) {
    std::lock_guard<std::mutex> lock(mtx);
    if (gps->main_thread_requesting_reshape)
        return false; // DF still has to make them, or does so now
    restore_window_px();
    if (has_extra_tiles == needs_extra_tiles() || (*gamemode == df::game_mode::DWARF && !only_map_screen_renders))
        return true;
    // The new viewports are empty: DF does not draw until it has filled them.
    enabler->must_do_render_things_before_display = true;
    gps->main_thread_requesting_reshape = true;
    return false;
}

// Takes the extra tiles away without new viewports, for when no hook is left to ask for those at a safe time. The arrays
// stay a bit larger. Call with mtx held.
void cut_extra_tiles() {
    const df::coord2d dim = dim_without_extra_tiles();
    for (auto *vp : gps->viewport) {
        vp->dim_x = dim.x;
        vp->dim_y = dim.y;
        vp->clipx[1] = dim.x - 1;
        vp->clipy[1] = dim.y - 1;
    }
    has_extra_tiles = false;
    // Each tile now has another place in the arrays: DF does not draw until it has filled them.
    enabler->must_do_render_things_before_display = true;
}

// Shifts what is drawn from the origin. The map can start a few pixels below
// the top of the window: nothing is drawn there, so that it stays black. Call with mtx held.
void shift_origin(df::renderer_2d_base *r) {
    // Direct3D 9 does not take an area that goes past the window, as the map's last tiles do.
    const SDL_Rect area = {r->origin_x, r->origin_y, r->cur_w - r->origin_x, r->cur_h - r->origin_y};
    df_origin.emplace(r->origin_x, r->origin_y);
    r->origin_x += shift.x;
    r->origin_y += shift.y;
    if (set_clip_rect)
        set_clip_rect(static_cast<SDL_Renderer *>(r->sdl_renderer), &area);
}

// Call with mtx held.
void restore_df_origin(df::renderer_2d_base *r) {
    if (!df_origin)
        return;
    if (set_clip_rect)
        set_clip_rect(static_cast<SDL_Renderer *>(r->sdl_renderer), nullptr);
    r->origin_x = df_origin->x;
    r->origin_y = df_origin->y;
    df_origin.reset();
}

// Runs on the simulation thread just before fort mode fills the viewports. DF draws each frame right after
// its fill, so moving the cameras here once a frame is enough.
void before_fill() {
    auto *r = virtual_cast<df::renderer_2d_base>(enabler->renderer);
    if (!r)
        return;

    std::lock_guard<std::mutex> lock(mtx);
    const uint32_t now = now_ms();
    const uint32_t ms = std::min(now - frame_ms, smooth_scroll::max_frame_ms);
    frame_ms = now;
    const float tiles_per_ms = tiles_per_second / 1000;
    const df::coord2d old_df_camera = df_camera_now();
    virtual_camera.follow(old_df_camera);
    DFHack::Coord2d<float> new_speed; // how fast the held keys scroll, in tiles per ms
    {
        std::lock_guard<std::mutex> keys(key_mtx);
        held.forget_released_keys();
        new_speed = {
            tiles_per_ms * float(held.speed_factor(smooth_scroll::left, smooth_scroll::right)),
            tiles_per_ms * float(held.speed_factor(smooth_scroll::up, smooth_scroll::down))};
    }
    // Far off the map on both sides: gives the limits.
    const auto dim = dim_without_extra_tiles();
    const auto min_df_camera = smooth_scroll::within_map(df::coord2d(-30000, -30000), dim, map_size());
    const auto max_df_camera = smooth_scroll::within_map(df::coord2d(30000, 30000), dim, map_size());
    virtual_camera.move(new_speed, ms, min_df_camera, max_df_camera);
    const df::coord2d new_df_camera = virtual_camera.df_camera();
    *window_x = new_df_camera.x;
    *window_y = new_df_camera.y;
    shift = virtual_camera.shift_px(r->viewport_zoom_factor);

    const bool scrolling = new_speed.x != 0 || new_speed.y != 0 || !virtual_camera.is_at_target();
    if (minimap.should_redraw(new_df_camera != old_df_camera, scrolling, now)) {
        game->minimap.update = 1;
        game->minimap.mustmake = 1;
    }
}

// Runs on the simulation thread just after that fill.
void after_fill() {
    std::lock_guard<std::mutex> lock(mtx);
    // If something else moved DF's camera meanwhile, before_fill follows it in the next frame.
    const df::coord2d moved = df_camera_now() - virtual_camera.df_camera();
    if (moved.x)
        shift.x = 0;
    if (moved.y)
        shift.y = 0;
}

// DF, and DFHack's overlays, take the mouse to be over the tile at its place in the arrays. While
// the picture is drawn shifted, that is not the tile the player sees there, so they get a virtual
// mouse: DF's own one, shifted back.
// Not while the middle button drags the map: DF then moves its camera by the mouse, and the
// shift, which follows from that camera, would keep it moving. Nor over the minimap (the 24 by
// 16 text cells at the top right), which does not move with the virtual camera. Nor a second time,
// when an overlay gets a key and passes it on to DF.
class mouse_on_map {
    static inline bool in_use = false;
    const bool nested = std::exchange(in_use, true);
    int32_t df_mouse_x = gps->precise_mouse_x, df_mouse_y = gps->precise_mouse_y;
    int32_t virtual_mouse_x = df_mouse_x, virtual_mouse_y = df_mouse_y;

public:
    mouse_on_map() {
        if (nested || !active() || df_mouse_x < 0 || df_mouse_y < 0 || enabler->mouse_mbut_down)
            return;
        if (gps->mouse_x >= gps->dimx - 24 && gps->mouse_y < 16)
            return;
        std::lock_guard<std::mutex> lock(mtx);
        virtual_mouse_x -= shift.x;
        virtual_mouse_y -= shift.y;
        gps->precise_mouse_x = virtual_mouse_x;
        gps->precise_mouse_y = virtual_mouse_y;
    }
    ~mouse_on_map() {
        in_use = nested;
        if (gps->precise_mouse_x == virtual_mouse_x && gps->precise_mouse_y == virtual_mouse_y) {
            gps->precise_mouse_x = df_mouse_x;
            gps->precise_mouse_y = df_mouse_y;
        }
    }
    mouse_on_map(const mouse_on_map &) = delete;
    mouse_on_map &operator=(const mouse_on_map &) = delete;
};

// The keys DF moves its camera with in fort mode (the keyboard cursor has its own). DF does not say
// which key on the keyboard was pressed: held_keys in scroll.h finds that out.
struct df_scroll_key {
    df::interface_key key;
    smooth_scroll::direction dir;
    bool fast;

    bool along_x() const { return dir == smooth_scroll::left || dir == smooth_scroll::right; }
};
constexpr df_scroll_key df_scroll_keys[] = {
    {df::interface_key::CURSOR_LEFT, smooth_scroll::left, false},
    {df::interface_key::CURSOR_RIGHT, smooth_scroll::right, false},
    {df::interface_key::CURSOR_UP, smooth_scroll::up, false},
    {df::interface_key::CURSOR_DOWN, smooth_scroll::down, false},
    {df::interface_key::CURSOR_LEFT_FAST, smooth_scroll::left, true},
    {df::interface_key::CURSOR_RIGHT_FAST, smooth_scroll::right, true},
    {df::interface_key::CURSOR_UP_FAST, smooth_scroll::up, true},
    {df::interface_key::CURSOR_DOWN_FAST, smooth_scroll::down, true},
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

// How far DF moves its camera for these keys, a setting of the player's. If one feed has more than one, DF takes only the
// last one in df_scroll_keys.
df::coord2d df_key_step(const std::set<df::interface_key> &keys) {
    const auto &d = d_init->dwarf;
    df::coord2d step(0, 0);
    for (const auto &k : df_scroll_keys) {
        if (!keys.count(k.key))
            continue;
        const int32_t sign = k.dir == smooth_scroll::left || k.dir == smooth_scroll::up ? -1 : 1;
        if (k.along_x())
            step = df::coord2d(sign * (k.fast ? d.horizontal_scroll_speed_fast : d.horizontal_scroll_speed), 0);
        else
            step = df::coord2d(0, sign * (k.fast ? d.vertical_scroll_speed_fast : d.vertical_scroll_speed));
    }
    return step;
}

// DF got key k and moved its camera by `df_moved` tiles along its axis. Notes whether k is held. Returns false if DF's move
// stays: nobody holds k.
// before_fill then moves the virtual camera instead. Call with key_mtx held.
bool take_over_key(const df_scroll_key &k, int32_t df_moved) {
    if (!df_moved) { // a menu took the key, or the map ends here: the virtual camera stops too
        held.stop_scroll(k.dir);
        return true;
    }
    return held.start_scroll(k.dir, k.fast);
}

// Whether DF draws the map screen now, and DFHack its overlays on it.
bool drawing_map_screen = false;

// Whether the main thread is not drawing, and cannot start to while the simulation thread is in this call or stopped by
// DFHack. To draw a frame it first sends a render command and waits until the simulation thread has done that; only after
// the draw it takes the frame off outstanding_gframes.
bool main_thread_waits() {
    if (drawing_map_screen) // that command is being done, and an overlay passes a key on to DF
        return true;
    if (std::atomic_ref<float>(enabler->outstanding_gframes) < 1)
        return true;
    auto &to_simulation = enabler->async_tobox;
    std::lock_guard<std::mutex> lock(to_simulation.mtx);
    return std::any_of(to_simulation.vals.begin(), to_simulation.vals.end(), [](const auto &command) {
        using commands = std::decay_t<decltype(command.cmd)>;
        return command.cmd == commands::render || command.cmd == commands::pause;
    });
}

// While this exists, DF's main viewport has the size that it has without the extra tiles. The main thread draws with that
// size too, so this first waits until it is done with that. It never waits for us while it draws.
class without_extra_tiles {
    df::graphic_viewportst *main = nullptr;

public:
    explicit without_extra_tiles(bool wanted) {
        if (!wanted)
            return;
        while (!main_thread_waits())
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        main = gps->main_viewport;
        main->dim_x -= smooth_scroll::extra_tiles.x;
        main->dim_y -= smooth_scroll::extra_tiles.y;
    }
    ~without_extra_tiles() {
        if (!main)
            return;
        // As the lower ones, which kept the extra tiles: DF can have made new viewports in between.
        main->dim_x = gps->lower_viewport[0]->dim_x;
        main->dim_y = gps->lower_viewport[0]->dim_y;
    }
    without_extra_tiles(const without_extra_tiles &) = delete;
    without_extra_tiles &operator=(const without_extra_tiles &) = delete;
};

// Whether these keys only repeat a scroll that goes on. DF's own move is undone then, so the size of the viewport does not
// matter, and waiting for the main thread at each repeat would slow the game down. At the last columns or rows it does
// matter: DF would stop one or two tiles too early there, and that would end the scroll. With the middle of the view on
// the first column or row, or before it, it does too: DF would move the camera one or two tiles too far off the map.
// And with a mouse button or another key: DF can center a place for a click or a hotkey, and keeps the middle of the view
// for a zoom.
bool only_repeats_scroll(const std::set<df::interface_key> &keys) {
    if (enabler->mouse_lbut || enabler->mouse_rbut)
        return false;
    const df::coord2d dim = dim_without_extra_tiles();
    const df::coord2d middle = df_camera_now() + df::coord2d(dim.x / 2, dim.y / 2);
    if (middle.x <= 0 || middle.y <= 0 || middle.x >= world->map.x_count - smooth_scroll::extra_tiles.x ||
            middle.y >= world->map.y_count - smooth_scroll::extra_tiles.y)
        return false;
    std::lock_guard<std::mutex> lock(key_mtx);
    return !keys.empty() && std::all_of(keys.begin(), keys.end(), [](df::interface_key key) {
        const auto *k = std::find_if(std::begin(df_scroll_keys), std::end(df_scroll_keys),
            [&](const df_scroll_key &scroll_key) { return scroll_key.key == key; });
        return k != std::end(df_scroll_keys) && held.scroll_keys[k->dir].code;
    });
}

// Whether a mouse button was clicked on an extra tile, which only shows during a scroll. DF ignores the click if its
// viewport does not have that tile. Call while DF has the virtual mouse.
bool clicked_extra_tile() {
    if (!enabler->mouse_lbut && !enabler->mouse_rbut)
        return false;
    const int32_t tile_px = gps->viewport_zoom_factor / 4;
    return gps->precise_mouse_x / tile_px >= gps->main_viewport->dim_x - smooth_scroll::extra_tiles.x ||
           gps->precise_mouse_y / tile_px >= gps->main_viewport->dim_y - smooth_scroll::extra_tiles.y;
}

// DF centers the unit or item that it follows at the end of each tick, for a viewport with the extra tiles. Its
// camera then ends one or two tiles too far left or up. This puts it where it is without the extra tiles. Call
// after a tick. It only moves a camera that is where DF puts it.
void center_followed() {
    if (!active())
        return;
    df::coord place;
    if (auto *item = plotinfo->follow_item == -1 ? nullptr : df::item::find(plotinfo->follow_item)) // DF does this one last
        place = Items::getPosition(item);
    else if (auto *unit = plotinfo->follow_unit == -1 ? nullptr : df::unit::find(plotinfo->follow_unit))
        place = Units::getPosition(unit);
    if (!place.isValid())
        return;
    // DF leaves room on the right for a sheet of 46 text squares.
    int32_t square_x = 0, square_y = 0;
    enabler->renderer->get_current_interface_tile_dims(&square_x, &square_y);
    const int32_t sheet = 46 * square_x / (gps->viewport_zoom_factor / 4);
    const auto put_right = [](int32_t &camera, int32_t middle, int32_t dim, int32_t extra, int32_t map_size) {
        if (camera == smooth_scroll::within_map(middle - dim / 2, dim, map_size))
            camera = smooth_scroll::within_map(middle - (dim - extra) / 2, dim - extra, map_size);
    };
    put_right(*window_x, place.x + sheet, gps->main_viewport->dim_x, smooth_scroll::extra_tiles.x, world->map.x_count);
    put_right(*window_y, place.y, gps->main_viewport->dim_y, smooth_scroll::extra_tiles.y, world->map.y_count);
}

// DF shows the place of some announcements during a tick, for a viewport with the extra tiles. Its camera can then end
// about 10 tiles from where it is without them. This does the same moves again from the old camera, for the size without them.
// It only moves a camera that is where those moves put it with the extra tiles.
void center_announced(df::coord2d old_df_camera, int32_t first_new_report) {
    const int32_t dim_x = gps->main_viewport->dim_x, dim_y = gps->main_viewport->dim_y;
    const auto &map = world->map;
    df::coord2d with_extra_tiles = old_df_camera, without = old_df_camera;
    df::coord last_place;
    const auto show = [&](df::coord place) {
        with_extra_tiles.x = smooth_scroll::camera_that_shows(place.x, with_extra_tiles.x, dim_x, map.x_count);
        with_extra_tiles.y = smooth_scroll::camera_that_shows(place.y, with_extra_tiles.y, dim_y, map.y_count);
        without.x = smooth_scroll::camera_that_shows(place.x, without.x, dim_x - smooth_scroll::extra_tiles.x, map.x_count);
        without.y = smooth_scroll::camera_that_shows(place.y, without.y, dim_y - smooth_scroll::extra_tiles.y, map.y_count);
        last_place = place;
    };
    for (const auto *report : world->status.reports)
        if (report->id >= first_new_report && report->pos.isValid() &&
                (report->type == df::announcement_type::UNDEAD_ATTACK || // DF always shows this one
                 d_init->announcements.flags[report->type].bits.RECENTER))
            show(report->pos);
    if (last_place.y != cursor->y || last_place.z != cursor->z) {
        // DF makes no new report if there is one with the same text: it counts a repeat there, and the x of the place is lost.
        // The place is mostly that of a unit, or else that of the first report.
        df::coord repeated(-30000, cursor->y, cursor->z);
        const auto check = [&](df::coord pos) {
            if (pos.y == cursor->y && pos.z == cursor->z &&
                    smooth_scroll::camera_that_shows(pos.x, with_extra_tiles.x, dim_x, map.x_count) == *window_x)
                repeated = pos;
        };
        for (const auto *report : world->status.reports)
            if (report->id < first_new_report)
                check(report->pos);
        for (const auto *unit : world->units.active)
            check(unit->pos);
        show(repeated);
    }
    if (*window_x == with_extra_tiles.x)
        *window_x = without.x;
    if (*window_y == with_extra_tiles.y)
        *window_y = without.y;
}

// What DFHack's getDwarfmodeViewDims returns: it is used both to draw on the map and to center a place.
Gui::DwarfmodeDims window_dims();
GUI_HOOK_CALLBACK(Gui::Hooks::dwarfmode_view_dims, view_dims_hook, window_dims);
Gui::DwarfmodeDims window_dims() {
    Gui::DwarfmodeDims dims = view_dims_hook.next()();
    if (active() && !drawing_map_screen) {
        dims.map_x2 = dim_without_extra_tiles().x - 1;
        dims.map_y2 = dim_without_extra_tiles().y - 1;
    }
    return dims;
}

// From when DF starts to make its minimap until it has drawn the map screen: the box on the minimap is as large as DF's
// main viewport.
std::optional<without_extra_tiles> making_minimap;

// Around the hooks of DFHack's overlays, which have priority 100.
struct map_screen_hook : df::viewscreen_dwarfmodest {
    typedef df::viewscreen_dwarfmodest interpose_base;
    DEFINE_VMETHOD_INTERPOSE(void, feed, (std::set<df::interface_key> * input)) {
        mouse_on_map mouse;
        INTERPOSE_NEXT(feed)(input);
    }
    DEFINE_VMETHOD_INTERPOSE(void, logic, ()) { // DF finds the tile for the hover text here
        mouse_on_map mouse;
        INTERPOSE_NEXT(logic)();
    }
    DEFINE_VMETHOD_INTERPOSE(void, render, (uint32_t curtick)) {
        // After a zoom, DF's camera is for its next viewports, but the camera limits are for the old ones until DF has made
        // them. DF does not draw this frame, so the virtual camera waits for the next one.
        if (finish_viewports(!child) && active())
            before_fill();
        mouse_on_map mouse; // after before_fill, which changes the shift
        drawing_map_screen = true;
        INTERPOSE_NEXT(render)(curtick);
        drawing_map_screen = false;
    }
};
IMPLEMENT_VMETHOD_INTERPOSE_PRIO(map_screen_hook, feed, 200);
IMPLEMENT_VMETHOD_INTERPOSE_PRIO(map_screen_hook, logic, 200);
IMPLEMENT_VMETHOD_INTERPOSE_PRIO(map_screen_hook, render, 200);

struct dwarfmode_hook : df::viewscreen_dwarfmodest {
    typedef df::viewscreen_dwarfmodest interpose_base;
    DEFINE_VMETHOD_INTERPOSE(void, feed, (std::set<df::interface_key> * input)) {
        if (!finish_viewports())
            return; // DF takes no input either until it has its new viewports
        const std::set<df::interface_key> keys = *input;
        const df::coord2d old_df_camera = df_camera_now();
        const df::coord2d key_step = df_key_step(keys);
        const df::coord2d old_within_map = smooth_scroll::within_map(old_df_camera, dim_without_extra_tiles(), map_size());
        df::coord2d key_camera; // where the scroll keys take DF's camera
        const auto update = game->minimap.update, mustmake = game->minimap.mustmake;
        {
            without_extra_tiles normal_size(active() && !only_repeats_scroll(keys) && !clicked_extra_tile());
            const df::coord2d dim(gps->main_viewport->dim_x, gps->main_viewport->dim_y);
            key_camera = smooth_scroll::within_map(old_df_camera + key_step, dim, map_size());
            INTERPOSE_NEXT(feed)(input);
        }
        if (!active() || (!key_step.x && !key_step.y))
            return;
        const bool df_camera_moved = df_camera_now() != old_df_camera;
        const df::coord2d df_moved = df_camera_now() - old_df_camera;
        // If DF's camera is anywhere else, a click or a hotkey in the same feed centered a place, or it was a zoom: that
        // stays.
        const bool at_key_camera = df_camera_now() == key_camera;
        // With a move, DF also puts a camera that was too far off the map back, along both axes: the move starts there. Along an
        // axis without a key, the camera was only put back.
        bool undo_x = !key_step.x, undo_y = !key_step.y;
        std::lock_guard<std::mutex> lock(key_mtx);
        for (const auto &k : df_scroll_keys) {
            if (!keys.count(k.key))
                continue;
            if (k.along_x())
                undo_x |= take_over_key(k, df_moved.x);
            else
                undo_y |= take_over_key(k, df_moved.y);
        }
        if (at_key_camera && undo_x)
            *window_x = old_within_map.x;
        if (at_key_camera && undo_y)
            *window_y = old_within_map.y;
        // The minimap shows where the camera is. If DF's move is all undone, it stays as it was.
        if (df_camera_now() != old_df_camera) {
            game->minimap.update = 1;
            game->minimap.mustmake = 1;
        } else if (df_camera_moved) {
            game->minimap.update = update;
            game->minimap.mustmake = mustmake;
        }
    }
    DEFINE_VMETHOD_INTERPOSE(void, logic, ()) {
        const bool was_active = active(); // the main thread can make viewports with the extra tiles during logic
        const int32_t old_tick = *cur_year_tick;
        const df::coord2d old_df_camera = df_camera_now();
        const int32_t first_new_report = world->status.next_report_id;
        // DF puts the place of an announcement that it shows in its cursor, and then clears only x. So z tells whether it did.
        if (was_active && cursor->x == -30000)
            cursor->z = -30000;
        INTERPOSE_NEXT(logic)();
        if (was_active && active() && cursor->x == -30000 && cursor->z != -30000)
            center_announced(old_df_camera, first_new_report);
        // DF does not follow while paused or in another mode, such as squads. Something else can move the camera then.
        if (*cur_year_tick != old_tick && plotinfo->main.mode == df::ui_sidebar_mode::Default)
            center_followed();
    }
    DEFINE_VMETHOD_INTERPOSE(void, render, (uint32_t curtick)) {
        const bool first_minimap = !game->minimap.texpos;
        INTERPOSE_NEXT(render)(curtick);
        making_minimap.reset();
        if (!active())
            return;
        if (first_minimap) // DF did not clean its texture, so the box has the extra tiles
            game->minimap.mustmake = 1;
        after_fill();
    }
};
IMPLEMENT_VMETHOD_INTERPOSE(dwarfmode_hook, render);
IMPLEMENT_VMETHOD_INTERPOSE(dwarfmode_hook, logic);
IMPLEMENT_VMETHOD_INTERPOSE(dwarfmode_hook, feed);

// DF draws one row and one column of text squares too many, and never sets their size: it takes whatever was left in that
// memory. Without this plugin that is a height of 0, but what our own calls leave there showed as a black line under the
// toolbar. This puts zeros there. It must be a real call: then its memory is the same that DF's functions use next. And it
// must be a loop over volatile values: the compiler leaves out `leftovers[512] = {}`, as nothing reads it.
#ifdef _MSC_VER
__declspec(noinline)
#else
__attribute__((noinline))
#endif
void clear_our_leftovers() {
    volatile char leftovers[512];
    for (auto &leftover : leftovers)
        leftover = 0;
}

// DF's window has its own size before and after a call in which DF makes its viewports.
class making_viewports {
    static void restore() {
        std::lock_guard<std::mutex> state_lock(mtx);
        restore_window_px();
    }

public:
    making_viewports() { restore(); }
    ~making_viewports() { restore(); }
};

struct renderer_hook : df::renderer_2d_base {
    typedef df::renderer_2d_base interpose_base;

    DEFINE_VMETHOD_INTERPOSE(void, update_full_viewport, (df::graphic_viewportst * vp)) {
        std::lock_guard<std::mutex> lock(mtx); // held while DF draws
        restore_df_origin(this); // only if update_all did not run since the last map draw
        const bool is_main = vp == gps->main_viewport;
        const auto &lower = gps->lower_viewport;
        const bool shows_map = is_main || std::find(std::begin(lower), std::end(lower), vp) != std::end(lower);
        if (!active() || !shows_map || (shift.x == 0 && shift.y == 0))
            return INTERPOSE_NEXT(update_full_viewport)(vp);

        shift_origin(this);
        INTERPOSE_NEXT(update_full_viewport)(vp);
        // DF draws the main viewport after the lower ones, then the world map if shown.
        const auto *map_port = gps->main_map_port;
        if (!is_main || (map_port && map_port->flag.bits.active))
            restore_df_origin(this);
    }

    DEFINE_VMETHOD_INTERPOSE(void, update_all, ()) {
        {
            std::lock_guard<std::mutex> lock(mtx);
            restore_df_origin(this);
        }
        clear_our_leftovers();
        INTERPOSE_NEXT(update_all)();
    }

    // DF makes its viewports right after this call: in one of the three after it, or in its main loop. The main loop
    // calls tidy_tile_cache before each draw.
    DEFINE_VMETHOD_INTERPOSE(void, set_viewport_zoom_factor, (int32_t nfactor)) {
        {
            std::lock_guard<std::mutex> lock(mtx);
            add_extra_tiles(nfactor);
        }
        INTERPOSE_NEXT(set_viewport_zoom_factor)(nfactor);
    }
    DEFINE_VMETHOD_INTERPOSE(void, resize, (int32_t w, int32_t h)) {
        making_viewports in_here;
        INTERPOSE_NEXT(resize)(w, h);
    }
    DEFINE_VMETHOD_INTERPOSE(void, grid_resize, (int32_t w, int32_t h)) {
        making_viewports in_here;
        INTERPOSE_NEXT(grid_resize)(w, h);
    }
    DEFINE_VMETHOD_INTERPOSE(void, zoom, (df::zoom_commands command)) {
        making_viewports in_here;
        INTERPOSE_NEXT(zoom)(command);
    }
    // DF cleans the texture of its minimap right before it makes the minimap again. The map is filled by then.
    DEFINE_VMETHOD_INTERPOSE(void, clean_cached_tile,
                             (int32_t texpos, float r, float g, float b, float br, float bg, float bb, uint32_t flag)) {
        if (drawing_map_screen && texpos == game->minimap.texpos)
            making_minimap.emplace(active());
        INTERPOSE_NEXT(clean_cached_tile)(texpos, r, g, b, br, bg, bb, flag);
    }
    DEFINE_VMETHOD_INTERPOSE(void, tidy_tile_cache, ()) {
        finish_viewports();
        INTERPOSE_NEXT(tidy_tile_cache)();
    }
};
IMPLEMENT_VMETHOD_INTERPOSE(renderer_hook, update_full_viewport);
// This hook puts DF's origin back, so it must run after those of plugins that draw on the map
// (priority 0, the default): they need the shifted one.
IMPLEMENT_VMETHOD_INTERPOSE_PRIO(renderer_hook, update_all, -100);
IMPLEMENT_VMETHOD_INTERPOSE(renderer_hook, set_viewport_zoom_factor);
IMPLEMENT_VMETHOD_INTERPOSE(renderer_hook, resize);
IMPLEMENT_VMETHOD_INTERPOSE(renderer_hook, grid_resize);
IMPLEMENT_VMETHOD_INTERPOSE(renderer_hook, zoom);
IMPLEMENT_VMETHOD_INTERPOSE(renderer_hook, tidy_tile_cache);
IMPLEMENT_VMETHOD_INTERPOSE(renderer_hook, clean_cached_tile);

template <class Function> Function sdl_function(const char *name) {
    return reinterpret_cast<Function>(LookupPlugin(DFSDL::obtain_library_handle(), name));
}
using watch_call = void (*)(SDL_EventFilter, void *);

bool hooks_applied = false;

// Returns whether all hooks are on or off now, as asked.
bool set_hooks(bool on) {
    hooks_applied = on;
    if (on)
        view_dims_hook.enable();
    else
        view_dims_hook.disable();
    return INTERPOSE_HOOK(map_screen_hook, feed).apply(on) &&
           INTERPOSE_HOOK(map_screen_hook, logic).apply(on) &&
           INTERPOSE_HOOK(map_screen_hook, render).apply(on) &&
           INTERPOSE_HOOK(dwarfmode_hook, render).apply(on) &&
           INTERPOSE_HOOK(dwarfmode_hook, logic).apply(on) &&
           INTERPOSE_HOOK(dwarfmode_hook, feed).apply(on) &&
           INTERPOSE_HOOK(renderer_hook, update_full_viewport).apply(on) &&
           INTERPOSE_HOOK(renderer_hook, update_all).apply(on) &&
           INTERPOSE_HOOK(renderer_hook, set_viewport_zoom_factor).apply(on) &&
           INTERPOSE_HOOK(renderer_hook, resize).apply(on) &&
           INTERPOSE_HOOK(renderer_hook, grid_resize).apply(on) &&
           INTERPOSE_HOOK(renderer_hook, zoom).apply(on) &&
           INTERPOSE_HOOK(renderer_hook, tidy_tile_cache).apply(on) &&
           INTERPOSE_HOOK(renderer_hook, clean_cached_tile).apply(on);
}

command_result smooth_scroll_command(color_ostream &out, std::vector<std::string> &params) {
    std::lock_guard<std::mutex> lock(mtx);
    if (params.size() == 2 && params[0] == "speed") {
        const int tiles = string_to_int(params[1]);
        if (tiles < 1 || tiles > 200)
            return CR_WRONG_USAGE;
        tiles_per_second = float(tiles);
    } else if (!params.empty()) {
        return CR_WRONG_USAGE;
    }
    out.print("smooth-scroll is {}: a held key moves the map {} tiles per second\n",
              is_enabled ? "enabled" : "disabled", tiles_per_second);
    return CR_OK;
}

} // namespace

DFhackCExport command_result plugin_init(color_ostream &, std::vector<PluginCommand> &commands) {
    // Without the watch no key counts as held, and the map jumps as it does without this plugin.
    if (auto add = sdl_function<watch_call>("SDL_AddEventWatch"))
        add(on_sdl_event, nullptr);
    set_clip_rect = sdl_function<decltype(set_clip_rect)>("SDL_RenderSetClipRect");
    commands.emplace_back("smooth-scroll", "Scroll the map smoothly instead of jumping.", smooth_scroll_command);
    return CR_OK;
}

DFhackCExport command_result plugin_enable(color_ostream &out, bool enable) {
    if (is_enabled == enable)
        return CR_OK;
    if (enable && !hooks_applied) {
        // The hooks stay in place while disabled and only pass through, so turning the
        // plugin off never patches a vtable the render thread may be running.
        if (!set_hooks(true)) {
            out.printerr("smooth-scroll: could not hook the map screen and the 2D renderer\n");
            set_hooks(false);
            return CR_FAILURE;
        }
    }
    {
        std::lock_guard<std::mutex> lock(mtx);
        std::lock_guard<std::mutex> keys(key_mtx);
        held.scroll_keys = {};
        virtual_camera.jump_to(df_camera_now());
        is_enabled = enable; // finish_viewports has DF make its viewports again
    }
    return CR_OK;
}

DFhackCExport command_result plugin_shutdown(color_ostream &out) {
    plugin_enable(out, false);
    if (auto del = sdl_function<watch_call>("SDL_DelEventWatch"))
        del(on_sdl_event, nullptr);
    // Then the main thread is in none of the hooks, and does not use the viewports until this returns. When the game exits,
    // it is the main thread that calls this.
    while (Core::getInstance().isValid() && !main_thread_waits())
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    set_hooks(false);
    std::lock_guard<std::mutex> lock(mtx);
    restore_window_px();
    if (has_extra_tiles)
        cut_extra_tiles();
    return CR_OK;
}
