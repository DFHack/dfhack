#include "LuaTools.h"
#include "PluginManager.h"
#include "PluginLua.h"

#include "modules/World.h"

using std::vector;
using std::string;

using namespace DFHack;

DFHACK_PLUGIN("stocks");

static command_result do_command(color_ostream &out, vector<string> &parameters) {
    if (!Core::getInstance().isMapLoaded() || !World::isFortressMode()) {
        out.printerr("Cannot run {} without a loaded fort.\n", plugin_name);
        return CR_FAILURE;
    }

    bool show_help = false;
    if (!Lua::CallLuaModuleFunction(out, "plugins.stocks", "parse_commandline",
            std::make_tuple(parameters), 1, [&](lua_State *L) {
                show_help = !lua_toboolean(L, -1);
            })) {
        return CR_FAILURE;
    }

    return show_help ? CR_WRONG_USAGE : CR_OK;
}

DFhackCExport command_result plugin_init (color_ostream &out, vector <PluginCommand> &commands)
{
    commands.push_back(PluginCommand(
        plugin_name,
        "Search, filter, and take action on your fort's items.",
        do_command));
    return CR_OK;
}
