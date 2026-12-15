/*
    fastsaveload: bypass the FPS limiter while the game performs staged
    save/load work.

    DF drives the simulation thread with per-tick "credits" dispensed by the
    render thread at init.fps_cap ticks per second. The save and load
    viewscreens (and the inline autosave / unit-offload paths inside
    viewscreen_dwarfmodest) perform exactly one stage of work per logic()
    call and deliberately clear enabler_flag::MAXFPS on entry, so a save
    takes ~54 + units_offloaded credited frames and a load takes ~53 +
    2 * mod_entries + dialog waits credited frames no matter how fast the
    stage itself could run.

    While this plugin reports that such staging is active, Core::onUpdate
    re-asserts enabler.flag.bits.maxfps after each mainloop() call (the
    screens clear it again on the next logic() call, which is fine -- the
    flag only has to be set at the tick-budget check at the top of the
    async_loop iteration). We deliberately do NOT boost interactive
    screens (title, embark setup, legends, normal play): uncapping them
    would just spinloop the UI or fast-forward the game.
*/

#include "Core.h"
#include "Debug.h"
#include "PluginManager.h"

#include "df/enabler.h"
#include "df/global_objects.h"
#include "df/plotinfost.h"
#include "df/viewscreen_adopt_regionst.h"
#include "df/viewscreen_dwarfmodest.h"
#include "df/viewscreen_game_cleanerst.h"
#include "df/viewscreen_loadgamest.h"
#include "df/viewscreen_savegamest.h"

using std::string;
using std::vector;
using namespace DFHack;

DFHACK_PLUGIN("fastsaveload");
DFHACK_PLUGIN_IS_ENABLED(is_enabled);

REQUIRE_GLOBAL(enabler);
REQUIRE_GLOBAL(plotinfo);
REQUIRE_GLOBAL(gametype);

namespace DFHack {
    // for configuration-related logging
    DBG_DECLARE(fastsaveload, control, DebugCategory::LINFO);
    // for logging during the update cycle
    DBG_DECLARE(fastsaveload, cycle, DebugCategory::LINFO);
}

static command_result do_command(color_ostream &out, vector<string> & parameters);

DFhackCExport command_result plugin_init(color_ostream &out, std::vector<PluginCommand> & commands) {
    DEBUG(control,out).print("initializing {}\n", plugin_name);

    commands.push_back(PluginCommand(
        "fastsaveload",
        "Uncap the frame limiter while the game saves or loads.",
        do_command));

    return CR_OK;
}

// screens whose logic() performs exactly one stage of batched work per call
// and clears MAXFPS on entry; none of them take user input, so bypassing
// the limiter only compresses the batch, it can't fast-forward gameplay
static bool is_staged_screen(df::viewscreen *top) {
    return strict_virtual_cast<df::viewscreen_loadgamest>(top) ||
           strict_virtual_cast<df::viewscreen_savegamest>(top) ||
           strict_virtual_cast<df::viewscreen_adopt_regionst>(top) ||
           strict_virtual_cast<df::viewscreen_game_cleanerst>(top);
}

static bool wants_boost() {
    df::viewscreen *top = Core::getTopViewscreen();
    if (is_staged_screen(top))
        return true;

    // the seasonal autosave and the post-save unit offload run inline in
    // dwarfmodest::logic at one stage per call; both branches return before
    // the tick gate, so no simulation ticks run while they are active
    // (dwarfmodest skips both branches in arena mode, so mirror that guard)
    if (plotinfo && gametype && *gametype != df::game_type::DWARF_ARENA &&
        strict_virtual_cast<df::viewscreen_dwarfmodest>(top) &&
        (plotinfo->main.autosave_request || plotinfo->main.do_unit_offload))
        return true;

    return false;
}

static void clear_boost() {
    Core::getInstance().setMaxfpsOverride(false);
    // each mainloop() decrements async_frames unconditionally, so it can
    // wrap to ~UINT32_MAX while the maxfps gate was being bypassed; without
    // this reset the sim would stay unthrottled for ~4 billion ticks
    if (enabler)
        enabler->async_frames = 0;
}

DFhackCExport command_result plugin_onupdate(color_ostream &out) {
    static bool was_boosting = false;
    bool boost = wants_boost();
    if (boost != was_boosting) {
        DEBUG(cycle,out).print("maxfps override {}\n", boost ? "on" : "off");
    }
    Core::getInstance().setMaxfpsOverride(boost);
    if (!boost && was_boosting)
        clear_boost();
    was_boosting = boost;
    return CR_OK;
}

DFhackCExport command_result plugin_enable(color_ostream &out, bool state) {
    if (state == is_enabled)
        return CR_OK;

    is_enabled = state;
    DEBUG(control,out).print("{} {}\n", plugin_name, is_enabled ? "enabled" : "disabled");
    if (!is_enabled)
        clear_boost();
    return CR_OK;
}

DFhackCExport command_result plugin_shutdown(color_ostream &out) {
    DEBUG(control,out).print("shutting down {}\n", plugin_name);
    return plugin_enable(out, false);
}

static command_result do_command(color_ostream &out, vector<string> & parameters) {
    if (!parameters.empty()) {
        out.printerr("Usage: {} takes no arguments; control it with 'enable {}'/'disable {}'\n",
            plugin_name, plugin_name, plugin_name);
        return CR_WRONG_USAGE;
    }
    out.print("{} is {}\n", plugin_name, is_enabled ? "enabled" : "disabled");
    return CR_OK;
}
