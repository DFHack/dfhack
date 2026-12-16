/*
https://github.com/peterix/dfhack
Copyright (c) 2009-2012 Petr Mrázek (peterix@gmail.com)

This software is provided 'as-is', without any express or implied
warranty. In no event will the authors be held liable for any
damages arising from the use of this software.

Permission is granted to anyone to use this software for any
purpose, including commercial applications, and to alter it and
redistribute it freely, subject to the following restrictions:

1. The origin of this software must not be misrepresented; you must
not claim that you wrote the original software. If you use this
software in a product, an acknowledgment in the product documentation
would be appreciated but is not required.

2. Altered source versions must be plainly marked as such, and
must not be misrepresented as being the original software.

3. This notice may not be removed or altered from any source
distribution.
*/

#include "PluginManager.h"

#include "ColorText.h"
#include "Core.h"
#include "CoreDefs.h"
#include "Format.h"
#include "LuaWrapper.h"
#include "LuaTools.h"
#include "MemAccess.h"
#include "MiscUtils.h"
#include "RemoteServer.h"
#include "Types.h"
#include "VersionInfo.h"

#include "modules/EventManager.h"
#include "modules/Filesystem.h"
#include "modules/Screen.h"
#include "modules/World.h"

#include <algorithm>
#include <condition_variable>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "df/viewscreen.h"

#include <lua.h>
#include <lauxlib.h>

using namespace DFHack;
using std::string;

#if defined(_LINUX)
    static const string plugin_suffix = ".plug.so";
#elif defined(_DARWIN)
    static const string plugin_suffix = ".plug.dylib";
#else
    static const string plugin_suffix = ".plug.dll";
#endif

static std::filesystem::path getPluginPath()
{
    return Core::getInstance().getHackPath() / "plugins";
}

static std::filesystem::path getPluginPath (std::string name)
{
    return getPluginPath() / (name + plugin_suffix);
}

struct Plugin::RefLock
{
    RefLock()
    {
        refcount = 0;
        wakeup = new std::condition_variable();
        mut = new std::mutex();
    }
    ~RefLock()
    {
        delete wakeup;
        delete mut;
    }
    void lock()
    {
        mut->lock();
    }
    void unlock()
    {
        mut->unlock();
    }
    void lock_add()
    {
        mut->lock();
        refcount ++;
        mut->unlock();
    }
    void lock_sub()
    {
        mut->lock();
        if (--refcount == 0)
            wakeup->notify_one();
        mut->unlock();
    }
    // caller must hold mut; it is still held on return
    void wait()
    {
        std::unique_lock<std::mutex> lock{*mut, std::adopt_lock};
        wakeup->wait(lock, [this]{ return refcount == 0; });
        lock.release();
    }
    std::condition_variable * wakeup;
    std::mutex * mut;
    int refcount;
};

struct Plugin::RefAutolock
{
    RefLock * lock;
    RefAutolock(RefLock * lck):lock(lck){ lock->lock(); };
    ~RefAutolock(){ lock->unlock(); };
};

struct Plugin::RefAutoinc
{
    RefLock * lock;
    RefAutoinc(RefLock * lck):lock(lck){ lock->lock_add(); };
    ~RefAutoinc(){ lock->lock_sub(); };
};

struct Plugin::LuaCommand {
    Plugin *owner;
    std::string name;
    int (*command)(lua_State *state);

    LuaCommand(Plugin *owner, std::string name)
      : owner(owner), name(name), command(NULL) {}
};

struct Plugin::LuaFunction {
    Plugin *owner;
    std::string name;
    function_identity_base *identity;
    bool silent;

    LuaFunction(Plugin *owner, std::string name)
      : owner(owner), name(name), identity(NULL), silent(false) {}
};

struct Plugin::LuaEvent : public Lua::Event::Owner {
    LuaFunction handler;
    Lua::Notification *event;
    bool active;
    int count;

    LuaEvent(Plugin *owner, std::string name)
      : handler(owner,name), event(NULL), active(false), count(0)
    {
        handler.silent = true;
    }

    void on_count_changed(int new_cnt, int delta) {
        RefAutoinc lock(handler.owner->access);
        count = new_cnt;
        if (event)
            event->on_count_changed(new_cnt, delta);
    }
    void on_invoked(lua_State *state, int nargs, bool from_c) {
        RefAutoinc lock(handler.owner->access);
        if (event)
            event->on_invoked(state, nargs, from_c);
    }
};

Plugin::Plugin(Core * core, const std::filesystem::path& path,
    const std::string &name, PluginManager * pm)
    :path(path),
     name(name),
     parent(pm)
{
    plugin_lib = 0;
    plugin_init = 0;
    plugin_globals = 0;
    plugin_shutdown = 0;
    plugin_status = 0;
    plugin_onupdate = 0;
    plugin_onstatechange = 0;
    plugin_rpcconnect = 0;
    plugin_enable = 0;
    plugin_is_enabled = 0;
    plugin_save_world_data = 0;
    plugin_save_site_data = 0;
    plugin_load_world_data = 0;
    plugin_load_site_data = 0;
    state = PS_UNLOADED;
    access = new RefLock();
}

Plugin::~Plugin()
{
    if(state == PS_LOADED)
    {
        unload(Core::getInstance().getConsole());
    }
    // a refused unload can leave a remote client bound; it detaches once the server is blocked
    access->lock();
    access->wait();
    access->unlock();
    delete access;
}

const char *Plugin::getStateDescription (plugin_state state)
{
    switch (state)
    {
#define map(s, desc) case s: return desc; break;
        map(PS_LOADED, "loaded")
        map(PS_UNLOADED, "unloaded")
        map(PS_BROKEN, "broken")
        map(PS_LOADING, "loading")
        map(PS_UNLOADING, "unloading")
        map(PS_DELETED, "deleted")
#undef map
        default:
            return "unknown";
            break;
    }
}

bool Plugin::load(color_ostream &con)
{
    {
        RefAutolock lock(access);
        if(state == PS_LOADED)
        {
            return true;
        }
        else if(state != PS_UNLOADED && state != PS_DELETED)
        {
            if (state == PS_BROKEN)
                con.printerr("Plugin {} is broken - cannot be loaded\n", name);
            else
                con.printerr("Cannot load plugin {}: it is being loaded or unloaded\n", name);
            return false;
        }
        state = PS_LOADING;
    }
    // enter suspend
    CoreSuspender suspend;
    // open the library, etc
    fmt::print(stderr, "loading plugin {}\n", name);
    DFLibrary * plug = OpenPlugin(path);
    if(!plug)
    {
        RefAutolock lock(access);
        if (!Filesystem::isfile(path))
        {
            con.printerr("Plugin {} does not exist on disk\n", name);
            state = PS_DELETED;
            return false;
        }
        else {
            con.printerr("Can't load plugin {}\n", name);
            state = PS_UNLOADED;
            return false;
        }
    }
    #define plugin_abort_load ClosePlugin(plug); RefAutolock lock(access); state = PS_UNLOADED
    #define plugin_check_symbol(sym) \
        if (!LookupPlugin(plug, sym)) \
        { \
            con.printerr("Plugin {}: missing symbol: {}\n", name, sym); \
            plugin_abort_load; \
            return false; \
        }

    plugin_check_symbol("plugin_name")
    plugin_check_symbol("plugin_version")
    plugin_check_symbol("plugin_abi_version")
    plugin_check_symbol("plugin_self")
    plugin_check_symbol("plugin_init")
    plugin_check_symbol("plugin_globals")
    const char ** plug_name =(const char ** ) LookupPlugin(plug, "plugin_name");
    if (name != *plug_name)
    {
        con.printerr("Plugin {}: name mismatch, claims to be {}\n", name, *plug_name);
        plugin_abort_load;
        return false;
    }
    const char ** plug_version =(const char ** ) LookupPlugin(plug, "plugin_version");
    const int *plugin_abi_version = (int*) LookupPlugin(plug, "plugin_abi_version");
    const char ** plug_git_desc_ptr = (const char**) LookupPlugin(plug, "plugin_git_description");
    Plugin **plug_self = (Plugin**)LookupPlugin(plug, "plugin_self");
    const char *dfhack_version = Version::dfhack_version();
    const char *dfhack_git_desc = Version::git_description();
    const char *plug_git_desc = plug_git_desc_ptr ? *plug_git_desc_ptr : "unknown";
    if (*plugin_abi_version != Version::dfhack_abi_version())
    {
        con.printerr("Plugin {}: ABI version mismatch (Plugin: {}, DFHack: {})\n",
            *plug_name, *plugin_abi_version, Version::dfhack_abi_version());
        plugin_abort_load;
        return false;
    }
    if (strcmp(dfhack_version, *plug_version) != 0)
    {
        con.printerr("Plugin {} was not built for this version of DFHack.\n"
                     "Plugin: {}, DFHack: {}\n", *plug_name, *plug_version, dfhack_version);
        plugin_abort_load;
        return false;
    }
    if (plug_git_desc_ptr)
    {
        if (strcmp(dfhack_git_desc, plug_git_desc) != 0)
        {
            std::string msg = fmt::format("Warning: Plugin {} compiled for DFHack {}, running DFHack {}\n",
                *plug_name, plug_git_desc, dfhack_git_desc);
            con << msg << std::flush;
            std::cerr << msg << std::flush;
        }
    }
    else
        con.printerr("Warning: Plugin {} missing git information\n", *plug_name);
    bool *plug_dev = (bool*)LookupPlugin(plug, "plugin_dev");
    if (plug_dev && *plug_dev && getenv("DFHACK_NO_DEV_PLUGINS"))
    {
        con.print("Skipping dev plugin: {}\n", *plug_name);
        plugin_abort_load;
        return false;
    }
    *plug_self = this;
    plugin_init = (command_result (*)(color_ostream &, std::vector <PluginCommand> &)) LookupPlugin(plug, "plugin_init");
    std::vector<std::string>* plugin_globals = *((std::vector<std::string>**) LookupPlugin(plug, "plugin_globals"));
    if (plugin_globals->size())
    {
        std::vector<std::string> missing_globals;
        for (auto it = plugin_globals->begin(); it != plugin_globals->end(); ++it)
        {
            if (!Core::getInstance().vinfo->getAddress(it->c_str()))
                missing_globals.push_back(*it);
        }
        if (missing_globals.size())
        {
            con.printerr("Plugin {} is missing required globals: {}\n",
                *plug_name, join_strings(", ", missing_globals).c_str());
            plugin_abort_load;
            return false;
        }
    }
    plugin_status = (command_result (*)(color_ostream &, std::string &)) LookupPlugin(plug, "plugin_status");
    plugin_onupdate = (command_result (*)(color_ostream &)) LookupPlugin(plug, "plugin_onupdate");
    plugin_shutdown = (command_result (*)(color_ostream &)) LookupPlugin(plug, "plugin_shutdown");
    plugin_onstatechange = (command_result (*)(color_ostream &, state_change_event)) LookupPlugin(plug, "plugin_onstatechange");
    plugin_rpcconnect = (RPCService* (*)(color_ostream &)) LookupPlugin(plug, "plugin_rpcconnect");
    plugin_enable = (command_result (*)(color_ostream &,bool)) LookupPlugin(plug, "plugin_enable");
    plugin_is_enabled = (bool*) LookupPlugin(plug, "plugin_is_enabled");
    plugin_save_world_data = (command_result (*)(color_ostream &)) LookupPlugin(plug, "plugin_save_world_data");
    plugin_save_site_data = (command_result (*)(color_ostream &)) LookupPlugin(plug, "plugin_save_site_data");
    plugin_load_world_data = (command_result (*)(color_ostream &)) LookupPlugin(plug, "plugin_load_world_data");
    plugin_load_site_data = (command_result (*)(color_ostream &)) LookupPlugin(plug, "plugin_load_site_data");
    index_lua(plug);
    plugin_lib = plug;
    commands.clear();
    if (plugin_init(con, commands) == CR_OK)
    {
        RefAutolock lock(access);
        state = PS_LOADED;
        parent->registerCommands(this);
        if ((plugin_onupdate || plugin_enable) && !plugin_is_enabled)
            con.printerr("Plugin {} has no enabled var!\n", name);
        if (Core::getInstance().isWorldLoaded() && plugin_load_world_data && plugin_load_world_data(con) != CR_OK)
            con.printerr("Plugin {} has failed to load saved world data.\n", name);
        if (Core::getInstance().isMapLoaded() && plugin_load_site_data && World::IsSiteLoaded() && plugin_load_site_data(con) != CR_OK)
            con.printerr("Plugin {} has failed to load saved site data.\n", name);

        fmt::print(stderr, "loaded plugin {}; DFHack build {}\n", name, plug_git_desc);
        return true;
    }
    else
    {
        con.printerr("Plugin {} has failed to initialize properly.\n", name);
        plugin_is_enabled = 0;
        plugin_onupdate = 0;
        reset_lua();
        plugin_abort_load;
        return false;
    }
}

bool Plugin::unload(color_ostream &con)
{
    // Lock order: take the core (CoreSuspender) before access, never while
    // holding access, because the core's owner (e.g. the simulation thread
    // running overlay Lua) may be blocked waiting for access. Once
    // Core::Shutdown has started, the core is not valid and is not suspended.
    // A plugin that is not loaded has nothing to shut down, so only wait for
    // the core if it is loaded, and check again once we have it, since another
    // thread may have loaded it meanwhile.
    const bool caller_blocks_calls = Core::getInstance().isSuspended() || ServerMain::servingRequest();
    std::optional<CoreSuspender> suspend;
    access->lock();
    while (state == PS_LOADED && !suspend && Core::getInstance().isValid())
    {
        access->unlock();
        suspend.emplace();
        access->lock();
    }
    // if we are actually loaded
    if (state == PS_LOADED)
    {
        // Calls in flight must finish before unloading, and they may need the core
        // (a plugin command waiting for it) or the RPC server (a remote client's
        // binding lasts until it disconnects, and its requests wait for the lock
        // every request holds). A caller that holds either could wait for them
        // forever, so refuse. While access is held no call can start, so the count
        // cannot change until PS_UNLOADING stops new calls.
        if (caller_blocks_calls && suspend && access->refcount > 0)
        {
            con.printerr("Cannot unload plugin {}: it is in use (a call into it has not returned, or a remote client is bound to it)\n", name);
            access->unlock();
            return false;
        }
        if (Screen::hasActiveScreens(this))
        {
            con.printerr("Cannot unload plugin {}: has active viewscreens\n", name);
            access->unlock();
            return false;
        }
        EventManager::unregisterAll(this);
        // notify the plugin about an attempt to shutdown
        if (plugin_onstatechange &&
            plugin_onstatechange(con, SC_BEGIN_UNLOAD) != CR_OK)
        {
            con.printerr("Plugin {} has refused to be unloaded.\n", name);
            access->unlock();
            return false;
        }
        // no new calls from here on, except the game's state changes, loads and saves (see on_state_change)
        // and the plugin's Lua functions (until reset_lua below); wait for the calls in flight, which may
        // need the core to finish
        state = PS_UNLOADING;
        access->unlock();
        suspend.reset();
        access->lock();
        access->wait();
        access->unlock();
        if (Core::getInstance().isValid())
            suspend.emplace();
        access->lock();
        // only attempt to unload site or world data if the core is in a valid state
        if (suspend)
        {
            if (Core::getInstance().isMapLoaded() && plugin_save_site_data && World::IsSiteLoaded() && plugin_save_site_data(con) != CR_OK)
                con.printerr("Plugin {} has failed to save site data.\n", name);
            if (Core::getInstance().isWorldLoaded() && plugin_save_world_data && plugin_save_world_data(con) != CR_OK)
                con.printerr("Plugin {} has failed to save world data.\n", name);
        }
        // close every way back into the plugin before its shutdown code runs;
        // the Lua wrappers check these pointers, not state
        plugin_is_enabled = 0;
        plugin_onupdate = 0;
        plugin_onstatechange = 0;
        plugin_save_world_data = 0;
        plugin_save_site_data = 0;
        plugin_load_world_data = 0;
        plugin_load_site_data = 0;
        reset_lua();
        parent->unregisterCommands(this);
        commands.clear();
        // after the Lua functions are gone: they could register handlers while the core was released
        EventManager::unregisterAll(this);
        access->unlock();

        // the core is held, as for plugin_init and the plugin's own disable path, so
        // shutdown may touch DF state; access is not, so nothing can block on it
        command_result cr = CR_OK;
        if(plugin_shutdown)
            cr = plugin_shutdown(con);

        // dlclose runs static destructors, which remove any interposes still applied
        bool closed_safely = (cr == CR_OK) && ClosePlugin(plugin_lib);
        suspend.reset();

        access->lock();
        if (closed_safely) {
            state = PS_UNLOADED;
        }
        else
        {
            con.printerr("Plugin {} has failed to shutdown!\n",name);
            state = PS_BROKEN;
        }
        access->unlock();
        return closed_safely;
    }
    else if(state == PS_UNLOADED || state == PS_DELETED)
    {
        access->unlock();
        return true;
    }
    else if (state == PS_BROKEN)
        con.printerr("Plugin {} is broken - cannot be unloaded\n", name);
    else
        con.printerr("Cannot unload plugin {}: it is being loaded or unloaded\n", name);
    access->unlock();
    return false;
}

bool Plugin::reload(color_ostream &out)
{
    if(state != PS_LOADED)
        return false;
    if(!unload(out))
        return false;
    if(!load(out))
        return false;
    return true;
}

command_result Plugin::invoke(color_ostream &out, const std::string & command, std::vector <std::string> & parameters)
{
    command_result cr = CR_NOT_IMPLEMENTED;
    access->lock_add();
    if (state == PS_LOADED) {
        if (auto cmdIt = std::ranges::find_if(commands, [&](const PluginCommand &cmd) { return cmd.name == command; });
            commands.end() != cmdIt)
        {
            // an uncaught exception from a plugin command would propagate
            // through runCommand and terminate the game; report it instead
            auto call = [&]() -> command_result {
                try {
                    return cmdIt->function(out, parameters);
                } catch (const std::exception &e) {
                    out.printerr("Exception in {} command '{}': {}\n", name, command, e.what());
                    return CR_FAILURE;
                } catch (...) {
                    out.printerr("Exception in {} command '{}'\n", name, command);
                    return CR_FAILURE;
                }
            };
            // running interactive things from some other source than the console would break it
            if (!out.is_console() && cmdIt->interactive)
                cr = CR_NEEDS_CONSOLE;
            else if (cmdIt->guard) {
                CoreSuspender suspend;
                if (!cmdIt->guard(Core::getInstance().getTopViewscreen())) {
                    out.printerr("Could not invoke {}: unsuitable UI state.\n", command);
                    cr = CR_WRONG_USAGE;
                }
                else {
                    cr = call();
                }
            }
            else if (cmdIt->unlocked) {
                cr = call();
            }
            else {
                CoreSuspender suspend;
                cr = call();
            }
        }
    }
    access->lock_sub();
    return cr;
}

bool Plugin::can_invoke_hotkey(const std::string & command, df::viewscreen *top )
{
    bool cr = false;
    access->lock_add();
    if(state == PS_LOADED)
    {
        for (size_t i = 0; i < commands.size();i++)
        {
            PluginCommand &cmd = commands[i];
            if(cmd.name == command)
            {
                if (cmd.interactive)
                    cr = false;
                else if (cmd.guard)
                    cr = cmd.guard(top);
                else
                    cr = Gui::default_hotkey(top);
                break;
            }
        }
    }
    access->lock_sub();
    return cr;
}

command_result Plugin::on_update(color_ostream &out)
{
    // Check things that are implicitly protected by the suspend lock
    if (!plugin_onupdate)
        return CR_NOT_IMPLEMENTED;
    if (plugin_is_enabled && !*plugin_is_enabled)
        return CR_OK;
    // Grab mutex and call the thing
    command_result cr = CR_NOT_IMPLEMENTED;
    access->lock_add();
    if(state == PS_LOADED && plugin_onupdate)
    {
        cr = plugin_onupdate(out);
        Lua::Core::Reset(out, "plugin_onupdate");
    }
    access->lock_sub();
    return cr;
}

command_result Plugin::set_enabled(color_ostream &out, bool enable)
{
    command_result cr = CR_NOT_IMPLEMENTED;
    access->lock_add();
    if(state == PS_LOADED && plugin_is_enabled && plugin_enable)
    {
        cr = plugin_enable(out, enable);

        if (cr == CR_OK && enable != is_enabled())
            cr = CR_FAILURE;
    }
    access->lock_sub();
    return cr;
}

// While an unload waits for calls to finish (PS_UNLOADING), the plugin still gets the game's state changes, loads
// and saves, as it did before the wait released the core: otherwise, if a world is unloaded or loaded meanwhile, it
// would save the old world's data into the new one.
command_result Plugin::on_state_change(color_ostream &out, state_change_event event)
{
    command_result cr = CR_NOT_IMPLEMENTED;
    access->lock_add();
    if((state == PS_LOADED || state == PS_UNLOADING) && plugin_onstatechange)
    {
        cr = plugin_onstatechange(out, event);
        Lua::Core::Reset(out, "plugin_onstatechange");
    }
    access->lock_sub();
    return cr;
}

command_result Plugin::save_world_data(color_ostream &out)
{
    command_result cr = CR_NOT_IMPLEMENTED;
    access->lock_add();
    if((state == PS_LOADED || state == PS_UNLOADING) && plugin_save_world_data)
    {
        cr = plugin_save_world_data(out);
        Lua::Core::Reset(out, "plugin_save_world_data");
    }
    access->lock_sub();
    return cr;
}

command_result Plugin::save_site_data(color_ostream &out)
{
    command_result cr = CR_NOT_IMPLEMENTED;
    access->lock_add();
    if((state == PS_LOADED || state == PS_UNLOADING) && plugin_save_site_data)
    {
        cr = plugin_save_site_data(out);
        Lua::Core::Reset(out, "plugin_save_site_data");
    }
    access->lock_sub();
    return cr;
}

command_result Plugin::load_world_data(color_ostream &out)
{
    command_result cr = CR_NOT_IMPLEMENTED;
    access->lock_add();
    if((state == PS_LOADED || state == PS_UNLOADING) && plugin_load_world_data)
    {
        cr = plugin_load_world_data(out);
        Lua::Core::Reset(out, "plugin_load_world_data");
    }
    access->lock_sub();
    return cr;
}

command_result Plugin::load_site_data(color_ostream &out)
{
    command_result cr = CR_NOT_IMPLEMENTED;
    access->lock_add();
    if((state == PS_LOADED || state == PS_UNLOADING) && plugin_load_site_data)
    {
        cr = plugin_load_site_data(out);
        Lua::Core::Reset(out, "plugin_load_site_data");
    }
    access->lock_sub();
    return cr;
}

RPCService *Plugin::rpc_connect(color_ostream &out)
{
    RPCService *rv = NULL;

    access->lock_add();

    if(state == PS_LOADED && plugin_rpcconnect)
    {
        rv = plugin_rpcconnect(out);
    }

    if (rv)
    {
        // Retain the access reference
        assert(!rv->holder);
        rv->holder = this;
        return rv;
    }
    else
    {
        access->lock_sub();
        return NULL;
    }
}

void Plugin::detach_connection(RPCService *svc)
{
    assert(svc->holder == this);
    access->lock_sub();
}

Plugin::plugin_state Plugin::getState() const
{
    return state;
}

void Plugin::index_lua(DFLibrary *lib)
{
    if (auto cmdlist = (CommandReg*)LookupPlugin(lib, "plugin_lua_commands"))
    {
        for (; cmdlist->name; ++cmdlist)
        {
            auto &cmd = lua_commands[cmdlist->name];
            if (!cmd) cmd = new LuaCommand(this,cmdlist->name);
            cmd->command = cmdlist->command;
        }
    }
    if (auto funlist = (FunctionReg*)LookupPlugin(lib, "plugin_lua_functions"))
    {
        for (; funlist->name; ++funlist)
        {
            auto &cmd = lua_functions[funlist->name];
            if (!cmd) cmd = new LuaFunction(this,funlist->name);
            cmd->identity = funlist->identity;
        }
    }
    if (auto evlist = (EventReg*)LookupPlugin(lib, "plugin_lua_events"))
    {
        for (; evlist->name; ++evlist)
        {
            auto &cmd = lua_events[evlist->name];
            if (!cmd) cmd = new LuaEvent(this,evlist->name);
            cmd->handler.identity = evlist->event->get_handler();
            cmd->event = evlist->event;
            if (cmd->active)
            {
                cmd->event->bind(DFHack::Core::getInstance().getLuaState(), cmd);
                if (cmd->count > 0)
                    cmd->event->on_count_changed(cmd->count, 0);
            }
        }
    }
}

void Plugin::reset_lua()
{
    for (auto it = lua_commands.begin(); it != lua_commands.end(); ++it)
        it->second->command = NULL;
    for (auto it = lua_functions.begin(); it != lua_functions.end(); ++it)
        it->second->identity = NULL;
    for (auto it = lua_events.begin(); it != lua_events.end(); ++it)
    {
        it->second->handler.identity = NULL;
        it->second->event = NULL;
    }
}

int Plugin::lua_is_enabled(lua_State *state)
{
    auto obj = (Plugin*)lua_touserdata(state, lua_upvalueindex(1));

    RefAutoinc lock(obj->access);
    if (obj->state == PS_LOADED && obj->plugin_is_enabled)
        lua_pushboolean(state, obj->is_enabled());
    else
        lua_pushnil(state);

    return 1;
}

int Plugin::lua_set_enabled(lua_State *state)
{
    lua_settop(state, 1);
    bool val = lua_toboolean(state, 1);

    auto obj = (Plugin*)lua_touserdata(state, lua_upvalueindex(1));
    RefAutoinc lock(obj->access);

    color_ostream *out = Lua::GetOutput(state);

    if (obj->state == PS_LOADED && obj->plugin_enable)
        lua_pushboolean(state, obj->set_enabled(*out, val) == CR_OK);
    else
        luaL_error(state, "plugin %s unloaded, cannot enable or disable", obj->name.c_str());

    return 1;
}

int Plugin::lua_cmd_wrapper(lua_State *state)
{
    auto cmd = (LuaCommand*)lua_touserdata(state, lua_upvalueindex(1));

    RefAutoinc lock(cmd->owner->access);

    if (!cmd->command)
        luaL_error(state, "plugin command %s() has been unloaded",
                   (cmd->owner->name+"."+cmd->name).c_str());

    return Lua::CallWithCatch(state, cmd->command, cmd->name.c_str());
}

int Plugin::lua_fun_wrapper(lua_State *state)
{
    using DFHack::LuaWrapper::UPVAL_CONTAINER_ID;
    auto cmd = (LuaFunction*)lua_touserdata(state, UPVAL_CONTAINER_ID);

    RefAutoinc lock(cmd->owner->access);

    if (!cmd->identity)
    {
        if (cmd->silent)
            return 0;

        luaL_error(state, "plugin function %s() has been unloaded",
                   (cmd->owner->name+"."+cmd->name).c_str());
    }

    return LuaWrapper::method_wrapper_core(state, cmd->identity);
}

void Plugin::open_lua(lua_State *state, int table)
{
    table = lua_absindex(state, table);

    RefAutolock lock(access);

    if (plugin_is_enabled)
    {
        lua_pushlightuserdata(state, this);
        lua_pushcclosure(state, lua_is_enabled, 1);
        lua_setfield(state, table, "isEnabled");
    }
    if (plugin_enable)
    {
        lua_pushlightuserdata(state, this);
        lua_pushcclosure(state, lua_set_enabled, 1);
        lua_setfield(state, table, "setEnabled");
    }

    for (auto it = lua_commands.begin(); it != lua_commands.end(); ++it)
    {
        lua_pushlightuserdata(state, it->second);
        lua_pushcclosure(state, lua_cmd_wrapper, 1);
        lua_setfield(state, table, it->first.c_str());
    }

    for (auto it = lua_functions.begin(); it != lua_functions.end(); ++it)
    {
        push_function(state, it->second);
        lua_setfield(state, table, it->first.c_str());
    }

    if (Lua::IsCoreContext(state))
    {
        for (auto it = lua_events.begin(); it != lua_events.end(); ++it)
        {
            Lua::Event::Make(state, it->second, it->second);

            push_function(state, &it->second->handler);
            Lua::Event::SetPrivateCallback(state, -2);

            it->second->active = true;
            if (it->second->event)
                it->second->event->bind(DFHack::Core::getInstance().getLuaState(), it->second);

            lua_setfield(state, table, it->first.c_str());
        }
    }
}

void Plugin::push_function(lua_State *state, LuaFunction *fn)
{
    lua_rawgetp(state, LUA_REGISTRYINDEX, &LuaWrapper::DFHACK_TYPETABLE_TOKEN);
    lua_pushlightuserdata(state, NULL);
    lua_pushfstring(state, "%s.%s()", name.c_str(), fn->name.c_str());
    lua_pushlightuserdata(state, fn);
    lua_pushcclosure(state, lua_fun_wrapper, 4);
}

PluginManager::PluginManager(Core * core) : core(core)
{
    plugin_mutex = new std::recursive_mutex();
    cmdlist_mutex = new std::mutex();
}

PluginManager::~PluginManager()
{
    for (auto it = begin(); it != end(); ++it)
    {
        Plugin *p = it->second;
        delete p;
    }
    all_plugins.clear();
    delete plugin_mutex;
    delete cmdlist_mutex;
}

void PluginManager::init()
{
    loadAll();

    bool any_loaded = false;
    for (auto& p : all_plugins)
    {
        if (p.second->getState() == Plugin::PS_LOADED)
        {
            any_loaded = true;
            break;
        }
    }
    if (!any_loaded && !listPlugins().empty())
    {
        Core::printerr("\n"
"All plugins present failed to load.\n"
"If you are using Windows XP, this is probably due to a Visual Studio 2015 bug.\n"
"Windows XP is unsupported by Microsoft as of 2014, so we do not support it.\n\n"
"If this was unexpected and you are not using Windows XP, please report this.\n\n"
        );
    }
}

bool PluginManager::addPlugin(string name)
{
    if (all_plugins.find(name) != all_plugins.end())
    {
        Core::printerr("Plugin already exists: {}\n", name);
        return false;
    }
    std::filesystem::path path = getPluginPath(name);
    if (!Filesystem::isfile(path))
    {
        Core::printerr("Plugin does not exist: {}\n", name);
        return false;
    }
    Plugin * p = new Plugin(core, path, name, this);
    all_plugins[name] = p;
    return true;
}

std::vector<string> PluginManager::listPlugins()
{
    std::vector<string> results;
    std::vector<std::filesystem::path> files;
    Filesystem::listdir(getPluginPath(), files);
    for (auto file = files.begin(); file != files.end(); ++file)
    {
        string fname = file->filename().string();
        if (hasEnding(file->filename().string(), plugin_suffix))
        {
            string shortname = fname.substr(0, fname.find(plugin_suffix));
            results.push_back(shortname);
        }
    }
    return results;
}

void PluginManager::refresh()
{
    std::lock_guard<std::recursive_mutex> lock{*plugin_mutex};
    auto files = listPlugins();
    for (auto f = files.begin(); f != files.end(); ++f)
    {
        if (!(*this)[*f])
            addPlugin(*f);
    }
}

// load, unload and reload hold plugin_mutex only to find the plugin, never while
// Plugin::load or Plugin::unload takes the core: threads that hold the core take
// plugin_mutex (e.g. Commands::enable). Each plugin's state keeps a load and an
// unload of the same plugin from overlapping.

bool PluginManager::load (const string &name)
{
    Plugin *p;
    {
        std::lock_guard<std::recursive_mutex> lock{*plugin_mutex};
        if (!(*this)[name] && !addPlugin(name))
            return false;
        p = (*this)[name];
    }
    if (!p)
    {
        Core::printerr("Plugin failed to register: {}\n", name);
        return false;
    }
    return p->load(core->getConsole());
}

bool PluginManager::loadAll()
{
    auto files = listPlugins();
    bool ok = true;
    // load all plugins in hack/plugins
    for (auto f = files.begin(); f != files.end(); ++f)
    {
        if (!load(*f))
            ok = false;
    }
    return ok;
}

bool PluginManager::unload (const string &name)
{
    Plugin *p = (*this)[name];
    if (!p)
    {
        Core::printerr("Plugin does not exist: {}\n", name);
        return false;
    }
    return p->unload(core->getConsole());
}

bool PluginManager::unloadAll()
{
    // only try to unload plugins that are in all_plugins
    std::vector<string> names;
    {
        std::lock_guard<std::recursive_mutex> lock{*plugin_mutex};
        for (auto it = begin(); it != end(); ++it)
            names.push_back(it->first);
    }
    bool ok = true;
    for (auto &name : names)
    {
        if (!unload(name))
            ok = false;
    }
    return ok;
}

bool PluginManager::reload (const string &name)
{
    // equivalent to "unload(name); load(name);" if plugin is recognized,
    // "load(name);" otherwise
    if (!(*this)[name])
        return load(name);
    if (!unload(name))
        return false;
    return load(name);
}

bool PluginManager::reloadAll()
{
    bool ok = true;
    if (!unloadAll())
        ok = false;
    if (!loadAll())
        ok = false;
    return ok;
}

Plugin *PluginManager::getPluginByCommand(const std::string &command)
{
    std::lock_guard<std::mutex> lock{*cmdlist_mutex};
    std::map <string, Plugin *>::iterator iter = command_map.find(command);
    if (iter != command_map.end())
        return iter->second;
    else
        return NULL;
}

// FIXME: handle name collisions...
command_result PluginManager::InvokeCommand(color_ostream &out, const std::string & command, std::vector <std::string> & parameters)
{
    Plugin *plugin = getPluginByCommand(command);
    return plugin ? plugin->invoke(out, command, parameters) : CR_NOT_IMPLEMENTED;
}

bool PluginManager::CanInvokeHotkey(const std::string &command, df::viewscreen *top)
{
    Plugin *plugin = getPluginByCommand(command);
    return plugin ? plugin->can_invoke_hotkey(command, top) : true;
}

void PluginManager::OnUpdate(color_ostream &out)
{
    auto &core = Core::getInstance();
    auto &counters = core.perf_counters;
    for (auto it = begin(); it != end(); ++it) {
        auto & plugin_name = it->first;
        auto & plugin = it->second;
        uint32_t start_ms = core.p->getTickCount();
        plugin->on_update(out);
        counters.incCounter(counters.update_per_plugin[plugin_name], start_ms);
    }
}

void PluginManager::OnStateChange(color_ostream &out, state_change_event event)
{
    auto &core = Core::getInstance();
    auto &counters = core.perf_counters;
    for (auto it = begin(); it != end(); ++it) {
        auto & plugin_name = it->first;
        auto & plugin = it->second;
        uint32_t start_ms = core.p->getTickCount();
        plugin->on_state_change(out, event);
        counters.incCounter(counters.state_change_per_plugin[plugin_name], start_ms);
    }
}

void PluginManager::registerCommands( Plugin * p )
{
    std::lock_guard<std::mutex> lock{*cmdlist_mutex};
    std::vector <PluginCommand> & cmds = p->commands;
    for (size_t i = 0; i < cmds.size();i++)
    {
        std::string name = cmds[i].name;
        if (command_map.find(name) != command_map.end())
        {
            core->printerr("Plugin {} re-implements command \"{}\" (from plugin {})\n",
                p->getName(), name, command_map[name]->getName());
            continue;
        }
        command_map[name] = p;
    }
}

void PluginManager::unregisterCommands( Plugin * p )
{
    std::lock_guard<std::mutex> lock{*cmdlist_mutex};
    std::vector <PluginCommand> & cmds = p->commands;
    for(size_t i = 0; i < cmds.size();i++)
    {
        command_map.erase(cmds[i].name);
    }
}

void PluginManager::doSaveData(color_ostream &out)
{
    for (auto it = begin(); it != end(); ++it)
    {
        command_result cr = CR_NOT_IMPLEMENTED;

        if (World::IsSiteLoaded()) {
            cr = it->second->save_site_data(out);
            if (cr != CR_OK && cr != CR_NOT_IMPLEMENTED)
                out.printerr("Plugin {} has failed to save site data.\n", it->first);
        }

        cr = it->second->save_world_data(out);
        if (cr != CR_OK && cr != CR_NOT_IMPLEMENTED)
            out.printerr("Plugin {} has failed to save world data.\n", it->first);
    }
}

void PluginManager::doLoadWorldData(color_ostream &out)
{
    for (auto it = begin(); it != end(); ++it)
    {
        command_result cr = it->second->load_world_data(out);

        if (cr != CR_OK && cr != CR_NOT_IMPLEMENTED)
            out.printerr("Plugin {} has failed to load saved world data.\n", it->first);
    }
}

void PluginManager::doLoadSiteData(color_ostream &out)
{
    for (auto it = begin(); it != end(); ++it)
    {
        command_result cr = it->second->load_site_data(out);

        if (cr != CR_OK && cr != CR_NOT_IMPLEMENTED)
            out.printerr("Plugin {} has failed to load saved site data.\n", it->first);
    }
}

Plugin *PluginManager::operator[] (std::string name)
{
    std::lock_guard<std::recursive_mutex> lock{*plugin_mutex};
    if (all_plugins.find(name) == all_plugins.end())
    {
        if (Filesystem::isfile(getPluginPath(name)))
            addPlugin(name);
    }
    return (all_plugins.find(name) != all_plugins.end()) ? all_plugins[name] : NULL;
}

size_t PluginManager::size()
{
    return all_plugins.size();
}

std::map<std::string, Plugin*>::iterator PluginManager::begin()
{
    return all_plugins.begin();
}

std::map<std::string, Plugin*>::iterator PluginManager::end()
{
    return all_plugins.end();
}
