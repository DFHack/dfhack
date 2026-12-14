#include <algorithm>
#include <atomic>
#include <mutex>
#include <numeric>
#include <unordered_map>
#include <unordered_set>

#include "Internal.h"

#include "modules/DFSDL.h"
#include "modules/Textures.h"

#include "Debug.h"
#include "PluginManager.h"
#include "VTableInterpose.h"

#include "df/enabler.h"
#include "df/global_objects.h"
#include "df/graphic.h"
#include "df/renderer_2d_base.h"
#include "df/viewscreen_adopt_regionst.h"
#include "df/viewscreen_loadgamest.h"
#include "df/viewscreen_new_arenast.h"
#include "df/viewscreen_new_regionst.h"

#include <SDL_pixels.h>
#include <SDL_surface.h>

using df::global::enabler;
using df::global::gps;
using namespace DFHack;
using namespace DFHack::DFSDL;

namespace DFHack {
DBG_DECLARE(core, textures, DebugCategory::LINFO);
}

struct ReservedRange {
    void init(int32_t start) {
        this->start = start;
        this->end = start + ReservedRange::size;
        this->current = start;
        this->is_installed = true;
    }
    long get_new_texpos() {
        if (this->current == this->end)
            return -1;
        return this->current++;
    }

    static const int32_t size = 10000; // size of reserved texpos buffer
    int32_t start = -1;
    int32_t end = -1;
    long current = -1;
    bool is_installed = false;
};

static ReservedRange reserved_range{};
static std::unordered_map<TexposHandle, long> g_handle_to_texpos;
static std::unordered_map<TexposHandle, long> g_handle_to_reserved_texpos;
static std::unordered_map<TexposHandle, SDL_Surface*> g_handle_to_surface;
static std::unordered_map<std::filesystem::path, std::vector<TexposHandle>> g_tileset_to_handles;
static std::vector<TexposHandle> g_delayed_regs;

// a texture whose handle was deleted; flushDeleted() frees it
struct DeletedTexture {
    SDL_Surface* surface;
    long texpos; // -1 if the handle had no texpos
};
static std::vector<DeletedTexture> g_deleted;
static std::vector<long> g_free_texpos; // dynamic slots emptied by flushDeleted()
static std::mutex g_adding_mutex;
static std::atomic<bool> loading_state = false;
static SDL_Surface* dummy_surface = NULL;

// Converts an arbitrary Surface to something like the display format
// (32-bit RGBA), and converts magenta to transparency if convert_magenta is set
// and the source surface didn't already have an alpha channel.
// It also deletes the source surface.
//
// It uses the same pixel format (RGBA, R at lowest address) regardless of
// hardware.
SDL_Surface* canonicalize_format(SDL_Surface* src) {
    // even though we have null check after DFIMG_Load
    // in loadTileset() (the only consumer of this method)
    // it's better put nullcheck here as well
    if (!src)
        return src;

    auto fmt = DFSDL_AllocFormat(SDL_PixelFormatEnum::SDL_PIXELFORMAT_RGBA32);
    SDL_Surface* tgt = DFSDL_ConvertSurface(src, fmt, SDL_SWSURFACE);
    DFSDL_FreeSurface(src);
    for (int x = 0; x < tgt->w; ++x) {
        for (int y = 0; y < tgt->h; ++y) {
            Uint8* p = (Uint8*)tgt->pixels + y * tgt->pitch + x * 4;
            if (p[3] == 0) {
                for (int c = 0; c < 3; c++) {
                    p[c] = 0;
                }
            }
        }
    }

    return tgt;
}

// register surface in texture raws, get a texpos
static long add_texture(SDL_Surface* surface) {
    std::lock_guard<std::mutex> lg_add_texture(g_adding_mutex);
    surface->refcount++; // prevent destruct on next FreeSurface by game
    if (!g_free_texpos.empty()) {
        auto texpos = g_free_texpos.back();
        g_free_texpos.pop_back();
        enabler->textures.raws[texpos] = surface;
        return texpos;
    }
    auto texpos = enabler->textures.raws.size();
    enabler->textures.raws.push_back(surface);
    return texpos;
}

// register surface in texture raws to specific texpos
static void insert_texture(SDL_Surface* surface, long texpos) {
    std::lock_guard<std::mutex> lg_add_texture(g_adding_mutex);
    surface->refcount++; // prevent destruct on next FreeSurface by game
    enabler->textures.raws[texpos] = surface;
}

// true if the slot still references our surface, i.e. the game has not cleared it
static bool slot_owns(long texpos, SDL_Surface* surface) {
    return texpos >= 0 && static_cast<size_t>(texpos) < enabler->textures.raws.size() &&
           enabler->textures.raws[texpos] == surface;
}

// null out the raws slot if it still references the surface and release the
// reference that was taken for the slot; skipped for dynamic slots when a
// post-init texture clear may be in flight, since the game consumes the slot
// reference itself. reserved slots are below init_texture_size and are never
// touched by the game's post-init clear.
static void release_texpos(long texpos, SDL_Surface* surface) {
    if (texpos < 0)
        return;
    if (texpos >= enabler->textures.init_texture_size && gps &&
        gps->do_post_init_texture_clear)
        return;
    std::lock_guard<std::mutex> lg_add_texture(g_adding_mutex);
    if (slot_owns(texpos, surface)) {
        enabler->textures.raws[texpos] = NULL;
        DFSDL_FreeSurface(surface);
    }
}

// create new surface with RGBA32 format and pixels as data
SDL_Surface* create_texture(std::vector<uint32_t>& pixels, int texture_px_w, int texture_px_h) {
    auto surface = DFSDL_CreateRGBSurfaceWithFormat(0, texture_px_w, texture_px_h, 32,
                                                    SDL_PixelFormatEnum::SDL_PIXELFORMAT_RGBA32);
    auto canvas_length = static_cast<size_t>(texture_px_w * texture_px_h);
    for (size_t i = 0; i < pixels.size() && i < canvas_length; i++) {
        uint32_t* p = (uint32_t*)surface->pixels + i;
        *p = pixels[i];
    }
    return surface;
}

// convert single surface into tiles according w/h
// register tiles in texture raws and return handles
std::vector<TexposHandle> slice_tileset(SDL_Surface* surface, int tile_px_w, int tile_px_h,
                                        bool reserved) {
    std::vector<TexposHandle> handles{};
    if (!surface)
        return handles;

    int dimx = surface->w / tile_px_w;
    int dimy = surface->h / tile_px_h;

    if (reserved && (dimx * dimy > reserved_range.end - reserved_range.current)) {
        WARN(textures).print(
            "there is not enough space in reserved range for whole tileset, using dynamic range\n");
        reserved = false;
    }

    for (int y = 0; y < dimy; y++) {
        for (int x = 0; x < dimx; x++) {
            SDL_Surface* tile = DFSDL_CreateRGBSurface(
                0, tile_px_w, tile_px_h, 32, surface->format->Rmask, surface->format->Gmask,
                surface->format->Bmask, surface->format->Amask);
            SDL_Rect vp{tile_px_w * x, tile_px_h * y, tile_px_w, tile_px_h};
            DFSDL_UpperBlit(surface, &vp, tile, NULL);
            auto handle = Textures::loadTexture(tile, reserved);
            handles.push_back(handle);
        }
    }

    DFSDL_FreeSurface(surface);
    return handles;
}

TexposHandle Textures::loadTexture(SDL_Surface* surface, bool reserved) {
    if (!surface || !enabler)
        return 0; // should be some error, i guess
    if (loading_state)
        reserved = true; // use reserved range during loading for all textures

    auto handle = reinterpret_cast<uintptr_t>(surface);
    g_handle_to_surface.emplace(handle, surface);

    if (reserved && reserved_range.is_installed) {
        auto texpos = reserved_range.get_new_texpos();
        if (texpos != -1) {
            insert_texture(surface, texpos);
            g_handle_to_reserved_texpos.emplace(handle, texpos);
            dummy_surface->refcount--;
            return handle;
        }

        if (loading_state) { // if we in loading state and reserved range is full -> error
            ERR(textures).printerr("reserved range limit has been reached, use dynamic range\n");
            g_handle_to_surface.erase(handle);
            DFSDL_FreeSurface(surface);
            return 0;
        }
    }

    // if we here in loading state = true, then it should be dynamic range -> delay reg
    if (loading_state) {
        g_delayed_regs.push_back(handle);
    } else {
        auto texpos = add_texture(surface);
        g_handle_to_texpos.emplace(handle, texpos);
    }

    return handle;
}

std::vector<TexposHandle> Textures::loadTileset(const std::filesystem::path file, int tile_px_w,
                                                int tile_px_h, bool reserved) {
    if (g_tileset_to_handles.contains(file))
        return g_tileset_to_handles[file];
    if (!enabler)
        return std::vector<TexposHandle>{};

    SDL_Surface* surface = DFIMG_Load(file.string().c_str());
    if (!surface) {
        ERR(textures).printerr("unable to load textures from '{}'\n", file);
        return std::vector<TexposHandle>{};
    }

    surface = canonicalize_format(surface);
    auto handles = slice_tileset(surface, tile_px_w, tile_px_h, reserved);

    DEBUG(textures).print("loaded {} textures from '{}'\n", handles.size(), file);
    g_tileset_to_handles[file] = handles;

    return handles;
}

long Textures::getTexposByHandle(TexposHandle handle) {
    if (!handle || !enabler)
        return -1;

    if (g_handle_to_reserved_texpos.contains(handle))
        return g_handle_to_reserved_texpos[handle];
    if (auto it = g_handle_to_texpos.find(handle); it != g_handle_to_texpos.end()) {
        // the game clears and reuses dynamic slots during world load, so only
        // trust the cached texpos while the slot still holds our surface
        auto sit = g_handle_to_surface.find(handle);
        if (sit != g_handle_to_surface.end() && slot_owns(it->second, sit->second))
            return it->second;
        g_handle_to_texpos.erase(it);
    }
    if (std::find(g_delayed_regs.begin(), g_delayed_regs.end(), handle) != g_delayed_regs.end())
        return 0;
    if (g_handle_to_surface.contains(handle)) {
        if (loading_state) { // reinit dor dynamic range during loading -> delayed
            g_delayed_regs.push_back(handle);
            return 0;
        }
        auto texpos = add_texture(g_handle_to_surface[handle]);
        g_handle_to_texpos.emplace(handle, texpos);
        return texpos;
    }

    return -1;
}

TexposHandle Textures::createTile(std::vector<uint32_t>& pixels, int tile_px_w, int tile_px_h,
                                  bool reserved) {
    if (!enabler)
        return 0;

    auto texture = create_texture(pixels, tile_px_w, tile_px_h);
    auto handle = Textures::loadTexture(texture, reserved);
    return handle;
}

std::vector<TexposHandle> Textures::createTileset(std::vector<uint32_t>& pixels, int texture_px_w,
                                                  int texture_px_h, int tile_px_w, int tile_px_h,
                                                  bool reserved) {
    if (!enabler)
        return std::vector<TexposHandle>{};

    auto texture = create_texture(pixels, texture_px_w, texture_px_h);
    auto handles = slice_tileset(texture, tile_px_w, tile_px_h, reserved);
    return handles;
}

void Textures::deleteHandle(TexposHandle handle) {
    if (!enabler)
        return;

    long texpos = -1;
    if (auto it = g_handle_to_reserved_texpos.find(handle);
        it != g_handle_to_reserved_texpos.end()) {
        texpos = it->second;
        g_handle_to_reserved_texpos.erase(it);
    } else if (auto it = g_handle_to_texpos.find(handle);
               it != g_handle_to_texpos.end()) {
        texpos = it->second;
        g_handle_to_texpos.erase(it);
    }
    if (auto it = std::find(g_delayed_regs.begin(), g_delayed_regs.end(), handle);
        it != g_delayed_regs.end())
        g_delayed_regs.erase(it);
    if (auto it = g_handle_to_surface.find(handle); it != g_handle_to_surface.end()) {
        // the render thread may be drawing from the surface right now, so only
        // forget the handle here; flushDeleted() frees the surface
        std::lock_guard<std::mutex> lg(g_adding_mutex);
        g_deleted.push_back({it->second, texpos});
        g_handle_to_surface.erase(it);
    }
}

void Textures::flushDeleted() {
    std::lock_guard<std::mutex> lg(g_adding_mutex);
    if (g_deleted.empty() || !enabler)
        return;

    std::unordered_set<long> freed_texpos;
    for (auto& deleted : g_deleted) {
        // the render thread is waiting, so neither its drawing nor the game's
        // post-init texture clear can touch the slot while we do
        if (slot_owns(deleted.texpos, deleted.surface)) {
            // most DF drawing skips empty slots (anchored tiles do not)
            enabler->textures.raws[deleted.texpos] = NULL;
            DFSDL_FreeSurface(deleted.surface); // the slot's reference
            freed_texpos.insert(deleted.texpos);
            // a dynamic slot goes to the next new texture; DF does not reuse a slot it
            // did not empty itself, and it tidies its tile cache (below) before it draws
            if (deleted.texpos >= enabler->textures.init_texture_size)
                g_free_texpos.push_back(deleted.texpos);
        }
        DFSDL_FreeSurface(deleted.surface); // the handle's reference
    }
    g_deleted.clear();

    // the renderer keeps a drawn copy of every tile; have it drop ours
    auto renderer = virtual_cast<df::renderer_2d_base>(enabler->renderer);
    if (!renderer || freed_texpos.empty())
        return;
    for (auto& cached : renderer->tile_cache.tile_cache) {
        auto& id = cached.first;
        if (freed_texpos.contains(id.texpos))
            renderer->clean_cached_tile(id.texpos, id.r, id.g, id.b, id.br, id.bg, id.bb,
                                        id.flag.whole);
    }
}

static void reset_texpos() {
    DEBUG(textures).print("resetting texture mappings\n");
    g_handle_to_texpos.clear();
}

static void reset_reserved_texpos() {
    DEBUG(textures).print("resetting reserved texture mappings\n");
    g_handle_to_reserved_texpos.clear();
}

static void reset_tilesets() {
    DEBUG(textures).print("resetting tileset to handle mappings\n");
    g_tileset_to_handles.clear();
}

static void reset_surface() {
    DEBUG(textures).print("deleting cached surfaces\n");
    for (auto& entry : g_handle_to_surface) {
        long texpos = -1;
        if (auto it = g_handle_to_reserved_texpos.find(entry.first);
            it != g_handle_to_reserved_texpos.end())
            texpos = it->second;
        else if (auto it = g_handle_to_texpos.find(entry.first);
                 it != g_handle_to_texpos.end())
            texpos = it->second;
        release_texpos(texpos, entry.second);
        DFSDL_FreeSurface(entry.second);
    }
    g_handle_to_surface.clear();
    for (auto& deleted : g_deleted) {
        release_texpos(deleted.texpos, deleted.surface);
        DFSDL_FreeSurface(deleted.surface);
    }
    g_deleted.clear();
}

static void register_delayed_handles() {
    DEBUG(textures).print("register delayed handles, size {}\n", g_delayed_regs.size());
    for (auto& handle : g_delayed_regs) {
        auto it = g_handle_to_surface.find(handle);
        if (it == g_handle_to_surface.end())
            continue; // handle was deleted before it could be registered
        auto texpos = add_texture(it->second);
        g_handle_to_texpos.emplace(handle, texpos);
    }
    g_delayed_regs.clear();
}

// reset point on New Game
struct tracking_stage_new_region : df::viewscreen_new_regionst {
    typedef df::viewscreen_new_regionst interpose_base;

    DEFINE_VMETHOD_INTERPOSE(void, logic, ()) {
        if (this->m_raw_load_stage != this->raw_load_stage) {
            TRACE(textures).print("raw_load_stage {} -> {}\n",
                this->m_raw_load_stage,
                static_cast<int>(this->raw_load_stage));
            bool tmp_state = loading_state;
            loading_state = this->raw_load_stage >= 0 && this->raw_load_stage < 3 ? true : false;
            if (tmp_state != loading_state && !loading_state)
                register_delayed_handles();
            this->m_raw_load_stage = this->raw_load_stage;
            if (this->m_raw_load_stage == 1)
                reset_texpos();
        }
        INTERPOSE_NEXT(logic)();
    }

  private:
    inline static int m_raw_load_stage = -2; // not valid state at the start
};
IMPLEMENT_VMETHOD_INTERPOSE(tracking_stage_new_region, logic);

// reset point on New Game in Existing World
struct tracking_stage_adopt_region : df::viewscreen_adopt_regionst {
    typedef df::viewscreen_adopt_regionst interpose_base;

    DEFINE_VMETHOD_INTERPOSE(void, logic, ()) {
        if (this->m_cur_step != this->cur_step) {
            TRACE(textures).print("step {} -> {}\n",
                this->m_cur_step,
                static_cast<int>(this->cur_step));
            bool tmp_state = loading_state;
            loading_state = this->cur_step >= 0 && this->cur_step < 3 ? true : false;
            if (tmp_state != loading_state && !loading_state)
                register_delayed_handles();
            this->m_cur_step = this->cur_step;
            if (this->m_cur_step == 1)
                reset_texpos();
        }
        INTERPOSE_NEXT(logic)();
    }

  private:
    inline static int m_cur_step = -2; // not valid state at the start
};
IMPLEMENT_VMETHOD_INTERPOSE(tracking_stage_adopt_region, logic);

// reset point on Load Game
struct tracking_stage_load_region : df::viewscreen_loadgamest {
    typedef df::viewscreen_loadgamest interpose_base;

    DEFINE_VMETHOD_INTERPOSE(void, logic, ()) {
        if (this->m_cur_step != this->cur_step) {
            TRACE(textures).print("step {} -> {}\n",
                this->m_cur_step,
                static_cast<int>(this->cur_step));
            bool tmp_state = loading_state;
            loading_state = this->cur_step >= 0 && this->cur_step < 3 ? true : false;
            if (tmp_state != loading_state && !loading_state)
                register_delayed_handles();
            this->m_cur_step = this->cur_step;
            if (this->m_cur_step == 1)
                reset_texpos();
        }
        INTERPOSE_NEXT(logic)();
    }

  private:
    inline static int m_cur_step = -2; // not valid state at the start
};
IMPLEMENT_VMETHOD_INTERPOSE(tracking_stage_load_region, logic);

// reset point on New Arena
struct tracking_stage_new_arena : df::viewscreen_new_arenast {
    typedef df::viewscreen_new_arenast interpose_base;

    DEFINE_VMETHOD_INTERPOSE(void, logic, ()) {
        if (this->m_cur_step != this->cur_step) {
            TRACE(textures).print("step {} -> {}\n",
                this->m_cur_step,
                static_cast<int>(this->cur_step));
            bool tmp_state = loading_state;
            loading_state = this->cur_step >= 0 && this->cur_step < 3 ? true : false;
            if (tmp_state != loading_state && !loading_state)
                register_delayed_handles();
            this->m_cur_step = this->cur_step;
            if (this->m_cur_step == 0)
                reset_texpos();
        }
        INTERPOSE_NEXT(logic)();
    }

  private:
    inline static int m_cur_step = -2; // not valid state at the start
};
IMPLEMENT_VMETHOD_INTERPOSE(tracking_stage_new_arena, logic);

static void install_reset_point() {
    INTERPOSE_HOOK(tracking_stage_new_region, logic).apply();
    INTERPOSE_HOOK(tracking_stage_adopt_region, logic).apply();
    INTERPOSE_HOOK(tracking_stage_load_region, logic).apply();
    INTERPOSE_HOOK(tracking_stage_new_arena, logic).apply();
}

static void uninstall_reset_point() {
    INTERPOSE_HOOK(tracking_stage_new_region, logic).remove();
    INTERPOSE_HOOK(tracking_stage_adopt_region, logic).remove();
    INTERPOSE_HOOK(tracking_stage_load_region, logic).remove();
    INTERPOSE_HOOK(tracking_stage_new_arena, logic).remove();
}

static void reserve_static_range() {
    if (static_cast<size_t>(enabler->textures.init_texture_size) != enabler->textures.raws.size()) {
        WARN(textures).print(
            "reserved range can't be installed! all textures will be loaded to dynamic range!");
        return;
    }
    reserved_range.init(enabler->textures.init_texture_size);
    dummy_surface =
        DFSDL_CreateRGBSurfaceWithFormat(0, 0, 0, 32, SDL_PixelFormatEnum::SDL_PIXELFORMAT_RGBA32);
    for (int32_t i = 0; i < ReservedRange::size; i++) {
        add_texture(dummy_surface);
    }
    enabler->textures.init_texture_size += ReservedRange::size;
}

void Textures::init(color_ostream& out) {
    if (!enabler)
        return;

    reserve_static_range();
    install_reset_point();
    DEBUG(textures, out)
        .print("dynamic texture loading ready, reserved range {}-{}\n", reserved_range.start,
               reserved_range.end);
}

void Textures::cleanup() {
    if (!enabler)
        return;

    reset_surface();
    reset_texpos();
    reset_reserved_texpos();
    reset_tilesets();
    uninstall_reset_point();
}
