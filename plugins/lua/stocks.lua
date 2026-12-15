local _ENV = mkmodule('plugins.stocks')

local gui = require('gui')
local overlay = require('plugins.overlay')
local utils = require('utils')
local widgets = require('gui.widgets')

local getval = utils.getval

local stocks = df.global.game.main_interface.stocks

local CH_MONEY = string.char(15)

local view

-- these are only safe to call while the stocks page is open; guard against
-- stray activations as the page closes
local function collapse_all()
    if not stocks.open then return end
    local num_sections = #stocks.current_type_a_expanded
    for idx=0,num_sections-1 do
        stocks.current_type_a_expanded[idx] = false
    end
    stocks.i_height = num_sections * 3
    -- the collapsed list is much shorter; reset the scroll position so the
    -- view isn't left pointing past the end of the list
    stocks.scroll_position_item = 0
end

local function expand_all()
    if not stocks.open then return end
    local num_sections = #stocks.current_type_a_expanded
    for idx=0,num_sections-1 do
        stocks.current_type_a_expanded[idx] = true
    end
    local num_items = #stocks.current_type_i_list
    stocks.i_height = (num_items + num_sections) * 3
end

local function all_collapsed()
    if not stocks.open then return true end
    for idx=0,#stocks.current_type_a_expanded-1 do
        if stocks.current_type_a_expanded[idx] then return false end
    end
    return true
end

local function toggle_all()
    if not stocks.open then return end
    if all_collapsed() then expand_all() else collapse_all() end
end

local function remove_empty()
    if not stocks.open then return end
    local empties = {}
    for itype,v in ipairs(stocks.storeamount) do
        if v == 0 and stocks.badamount[itype] == 0 then
            empties[itype] = true
        end
    end
    for idx=#stocks.type_list-1,0,-1 do
        if empties[stocks.type_list[idx]] then stocks.type_list:erase(idx) end
    end
    for idx=#stocks.filtered_type_list-1,0,-1 do
        if empties[stocks.filtered_type_list[idx]] then stocks.filtered_type_list:erase(idx) end
    end
    -- removing types shortens the type list; keep the scroll position in bounds
    if stocks.scroll_position_type >= #stocks.filtered_type_list then
        stocks.scroll_position_type = math.max(0, #stocks.filtered_type_list - 1)
    end
end

-- -------------------
-- item helpers
--

local function get_container(item)
    return dfhack.items.getContainer(item) or item
end

-- the outermost container is what actually gets carried, dumped or traded
-- (Items.getContainer only resolves one level of CONTAINED_IN_ITEM)
local function get_outermost_container(item)
    local current, depth = item, 0
    while depth < 10 do
        local parent = dfhack.items.getContainer(current)
        if not parent or parent == current then break end
        current, depth = parent, depth + 1
    end
    return current
end

-- returns the first usable trade depot, or nil
function find_depot()
    for _, bld in ipairs(df.global.world.buildings.all) do
        if df.building_tradedepotst:is_instance(bld) and
                bld:getBuildStage() >= bld:getMaxBuildStage() and
                (#bld.jobs == 0 or
                 bld.jobs[0].job_type ~= df.job_type.DestroyBuilding) then
            return bld
        end
    end
end

function is_marked_for_trade(item, container)
    container = container or get_outermost_container(item)
    local spec_ref = dfhack.items.getSpecificRef(container, df.specific_ref_type.JOB)
    return spec_ref ~= nil and spec_ref.data.job ~= nil and
        spec_ref.data.job.job_type == df.job_type.BringItemToDepot
end

-- ids of units that are held in built cage buildings
function get_caged_unit_ids()
    local caged = {}
    for _, bld in ipairs(df.global.world.buildings.all) do
        if df.building_cagest:is_instance(bld) then
            for _, unit_id in ipairs(bld.assigned_units) do
                caged[unit_id] = true
            end
        end
    end
    return caged
end

-- ids of all items held in any stockpile, including contents of containers
-- two levels deep (item in bag in bin, like scripts/item.lua)
function get_stockpile_item_ids()
    local sp_items = {}
    for _, bld in ipairs(df.global.world.buildings.other.STOCKPILE) do
        for _, item in ipairs(dfhack.buildings.getStockpileContents(bld)) do
            sp_items[item.id] = true
            for _, inner in ipairs(dfhack.items.getContainedItems(item)) do
                sp_items[inner.id] = true
                for _, innermost in ipairs(dfhack.items.getContainedItems(inner)) do
                    sp_items[innermost.id] = true
                end
            end
        end
    end
    return sp_items
end

-- flags shown in the item list, in display order
FLAG_SPECS = {
    {id='in_job',       char='J', pen=COLOR_LIGHTBLUE,    keywords='job'},
    {id='rotten',       char='X', pen=COLOR_CYAN,         keywords='rotten'},
    {id='owned',        char='O', pen=COLOR_GREEN,        keywords='owned'},
    {id='forbidden',    char='F', pen=COLOR_RED,          keywords='forbidden forbid'},
    {id='dump',         char='D', pen=COLOR_LIGHTMAGENTA, keywords='dump'},
    {id='on_fire',      char='R', pen=COLOR_LIGHTRED,     keywords='fire burning'},
    {id='melt',         char='M', pen=COLOR_BLUE,         keywords='melt'},
    {id='hidden',       char='H', pen=COLOR_YELLOW,       keywords='hidden'},
    {id='in_inventory', char='I', pen=COLOR_WHITE,        keywords='inventory carried'},
    {id='caged',        char='C', pen=COLOR_LIGHTRED,     keywords='caged cage'},
    {id='trade',        char='T', pen=COLOR_LIGHTGREEN,   keywords='trade depot'},
    {id='in_stockpile', char='S', pen=COLOR_BROWN,        keywords='stockpile'},
}

-- the sidebar "hide items" toggles
FILTER_SPECS = {
    {id='in_job',       label='In jobs',    key='CUSTOM_CTRL_J'},
    {id='rotten',       label='Rotten',     key='CUSTOM_CTRL_X'},
    {id='owned',        label='Owned',      key='CUSTOM_CTRL_O'},
    {id='forbidden',    label='Forbidden',  key='CUSTOM_CTRL_F'},
    {id='dump',         label='Dump',       key='CUSTOM_CTRL_D'},
    {id='on_fire',      label='On fire',    key='CUSTOM_CTRL_E'},
    {id='melt',         label='Melt',       key='CUSTOM_CTRL_M'},
    {id='hidden',       label='Hidden',     key='CUSTOM_CTRL_H'},
    {id='in_inventory', label='Inventory',  key='CUSTOM_CTRL_I'},
    {id='caged',        label='Caged',      key='CUSTOM_CTRL_C'},
    {id='trade',        label='Trade',      key='CUSTOM_CTRL_T'},
}

-- flags that make an item "flagged" for the "only flagged" filter
local CHECKED_FLAGS = {
    'in_job', 'rotten', 'owned', 'forbidden', 'dump', 'on_fire', 'melt',
    'hidden', 'in_inventory', 'caged', 'trade',
}

-- keys bound in this tool that must be ignored by the search EditField so
-- they propagate to the hotkey labels. without this, a focused search box
-- eats Shift+letters as typed text and Ctrl-K/W/X/C as editing operations.
local SEARCH_IGNORED_KEYS = {}
for _, spec in ipairs(FILTER_SPECS) do
    table.insert(SEARCH_IGNORED_KEYS, spec.key)
end
for _, key in ipairs{
    'CUSTOM_CTRL_N', 'CUSTOM_CTRL_K', 'CUSTOM_CTRL_B', 'CUSTOM_CTRL_W',
    'CUSTOM_SHIFT_Q', 'CUSTOM_SHIFT_E', 'CUSTOM_SHIFT_W',
    'CUSTOM_SHIFT_R', 'CUSTOM_SHIFT_G', 'CUSTOM_SHIFT_A',
    'CUSTOM_SHIFT_Z', 'CUSTOM_SHIFT_F', 'CUSTOM_SHIFT_D',
    'CUSTOM_SHIFT_M', 'CUSTOM_SHIFT_T', 'CUSTOM_SHIFT_H',
} do
    table.insert(SEARCH_IGNORED_KEYS, key)
end

-- item scanning runs incrementally in a coroutine so the UI stays responsive
-- on forts with a large number of items; this is the per-frame time budget
-- (same approach as internal/caravan/movegoods.lua)
local SCAN_TIME_BUDGET_MS = 10
local SCAN_TIME_CHECK = math.tointeger(2^10 - 1)  -- *must* be one less than a power of 2

-- search text changes are debounced and then applied incrementally so that
-- typing does not trigger a full-list refilter per keystroke
local FILTER_DEBOUNCE_MS = 250

-- compute the set of flags relevant to this item; ctx should contain
-- sp_items (set of item ids in stockpiles) and cage_units (set of unit ids
-- in cage buildings) if those flags are to be detected. the returned
-- container is the item's immediate container (or the item itself)
function get_flag_summary(item, ctx)
    ctx = ctx or {}
    local container = get_container(item)
    local summary = {}
    for _, spec in ipairs(FLAG_SPECS) do
        summary[spec.id] = false
    end
    summary.in_job = item.flags.in_job
    summary.rotten = item.flags.rotten
    summary.owned = item.flags.owned
    summary.forbidden = item.flags.forbid
    summary.dump = item.flags.dump
    summary.on_fire = item.flags.on_fire
    summary.melt = item.flags.melt
    summary.hidden = item.flags.hidden
    summary.in_container = container ~= item
    summary.in_inventory = container.flags.in_inventory
    summary.trade = is_marked_for_trade(item)
    if ctx.sp_items then
        local outermost = get_outermost_container(item)
        summary.in_stockpile =
            ctx.sp_items[item.id] or ctx.sp_items[container.id] or
            ctx.sp_items[outermost.id] or false
    end
    if ctx.has_cages then
        local unit = dfhack.items.getHolderUnit(container)
        summary.caged = (unit ~= nil and ctx.cage_units[unit.id] == true) or
            (container ~= item and container:getType() == df.item_type.CAGE)
    end
    return summary, container
end

local function get_flag_signature(summary)
    local parts = {}
    for _, spec in ipairs(FLAG_SPECS) do
        if summary[spec.id] then
            table.insert(parts, spec.id)
        end
    end
    return table.concat(parts, ',')
end

local function is_flagged(summary)
    for _, id in ipairs(CHECKED_FLAGS) do
        if summary[id] then return true end
    end
    return false
end

-- -------------------
-- StocksWindow
--

local SORT_FNS = {
    type=function(a, b)
        return a.item_type < b.item_type or
            (a.item_type == b.item_type and a.item_subtype < b.item_subtype) or
            (a.item_type == b.item_type and a.item_subtype == b.item_subtype and
                a.desc < b.desc)
    end,
    quantity=function(a, b)
        return a.quantity > b.quantity or
            (a.quantity == b.quantity and a.desc < b.desc)
    end,
    value=function(a, b)
        return a.value > b.value or
            (a.value == b.value and a.desc < b.desc)
    end,
    name=function(a, b)
        return a.desc < b.desc
    end,
    quality=function(a, b)
        return a.quality > b.quality or
            (a.quality == b.quality and a.desc < b.desc)
    end,
}

local QUALITY_OPTIONS = {
    {label='Ordinary', value=df.item_quality.Ordinary},
    {label='Well-crafted', value=df.item_quality.WellCrafted},
    {label='Finely-crafted', value=df.item_quality.FinelyCrafted},
    {label='Superior', value=df.item_quality.Superior},
    {label='Exceptional', value=df.item_quality.Exceptional},
    {label='Masterful', value=df.item_quality.Masterful},
    {label='Artifact', value=df.item_quality.Artifact},
}

local CONTAINMENT_OPTIONS = {
    {label='anywhere', value='any'},
    {label='contained', value='only'},
    {label='not contained', value='not'},
}

local STOCKPILE_OPTIONS = {
    {label='anywhere', value='any'},
    {label='in piles', value='only'},
    {label='not in piles', value='not'},
}

local WEAR_OPTIONS = {
    {label='any wear', value=0},
    {label='x or worse', value=1},
    {label='X or worse', value=2},
    {label='XX only', value=3},
}

local LEGEND_TEXT =
    'J:in job  X:rotten  O:owned  F:forbidden  D:dump  R:on fire  M:melt  ' ..
    'H:hidden  I:inventory  C:caged  T:trade  S:stockpile'

-- items in these states are never relevant to stock management
local function has_bad_flags(item)
    return item.flags.hostile or item.flags.trader or item.flags.in_building or
        item.flags.garbage_collect or item.flags.removed or
        item.flags.dead_dwarf or item.flags.murder or item.flags.construction or
        item.flags.spider_web
end

StocksWindow = defclass(StocksWindow, widgets.Window)
StocksWindow.ATTRS{
    frame_title='Stocks',
    -- fill the screen like the vanilla stocks page it overlays
    frame={l=0, t=0, r=0, b=0},
    resizable=false,
    stockpile=DEFAULT_NIL, -- restrict the view to a single stockpile building
}

function StocksWindow:get_sidebar_views()
    local views = {
        widgets.Label{text='Filters (Ctrl+Key toggles)', text_pen=COLOR_CYAN},
    }
    for _, spec in ipairs(FILTER_SPECS) do
        table.insert(views, widgets.ToggleHotkeyLabel{
            view_id='hide_' .. spec.id,
            label=spec.label,
            key=spec.key,
            label_width=11,
            initial_option=false,
            on_change=self:callback('refresh_list'),
        })
    end
    table.insert(views, widgets.ToggleHotkeyLabel{
        view_id='only_flagged',
        label='No flags',
        key='CUSTOM_CTRL_N',
        label_width=11,
        initial_option=false,
        on_change=self:callback('refresh_list'),
    })
    table.insert(views, widgets.Divider{frame={h=1}})
    table.insert(views, widgets.CycleHotkeyLabel{
        view_id='stockpile_mode',
        label='Stockpile:',
        key='CUSTOM_CTRL_K',
        label_width=11,
        options=STOCKPILE_OPTIONS,
        initial_option='any',
        on_change=self:callback('refresh_list'),
        visible=function() return not self.stockpile end,
    })
    table.insert(views, widgets.CycleHotkeyLabel{
        view_id='container_mode',
        label='Container:',
        key='CUSTOM_CTRL_B',
        label_width=11,
        options=CONTAINMENT_OPTIONS,
        initial_option='any',
        on_change=self:callback('refresh_list'),
    })
    table.insert(views, widgets.CycleHotkeyLabel{
        view_id='min_quality',
        label='Min Qual:',
        key='CUSTOM_SHIFT_Q',
        label_width=11,
        options=QUALITY_OPTIONS,
        initial_option=df.item_quality.Ordinary,
        on_change=self:callback('refresh_list'),
    })
    table.insert(views, widgets.CycleHotkeyLabel{
        view_id='max_quality',
        label='Max Qual:',
        key='CUSTOM_SHIFT_E',
        label_width=11,
        options=QUALITY_OPTIONS,
        initial_option=df.item_quality.Artifact,
        on_change=self:callback('refresh_list'),
    })
    table.insert(views, widgets.CycleHotkeyLabel{
        view_id='min_wear',
        label='Min wear:',
        key='CUSTOM_SHIFT_W',
        label_width=11,
        options=WEAR_OPTIONS,
        initial_option=0,
        on_change=self:callback('refresh_list'),
    })
    table.insert(views, widgets.Divider{frame={h=1}})
    table.insert(views, widgets.WrappedLabel{
        text_to_wrap=LEGEND_TEXT,
        text_pen=COLOR_DARKGREY,
    })
    return views
end

function StocksWindow:init()
    if self.stockpile then
        local name = self.stockpile.name
        if #name == 0 then
            name = ('#%d'):format(self.stockpile.id)
        end
        self.frame_title = ('Stocks - %s'):format(name)
    end
    self.item_cache = {} -- item id -> static item info

    self:addviews{
        widgets.Panel{
            frame={t=0, l=0, r=0, h=2},
            subviews={
                widgets.EditField{
                    view_id='search',
                    frame={l=0, t=0, r=30},
                    label_text='Search: ',
                    on_char=function(ch) return ch:match('[%w%p ]') end,
                    -- let the tool hotkeys work while the search box has
                    -- keyboard focus; otherwise Shift+letters get typed as
                    -- text and Ctrl-K/W/X/C get eaten as edit operations
                    ignore_keys=SEARCH_IGNORED_KEYS,
                },
                widgets.CycleHotkeyLabel{
                    view_id='sort',
                    frame={r=0, w=28, t=0},
                    key='CUSTOM_SHIFT_R',
                    label='Sort by:',
                    options={
                        {label='Amount', value='quantity'},
                        {label='Value', value='value'},
                        {label='Name', value='name'},
                        {label='Type', value='type'},
                        {label='Quality', value='quality'},
                    },
                    initial_option='quantity',
                    on_change=self:callback('refresh_list'),
                },
                widgets.ToggleHotkeyLabel{
                    view_id='grouped',
                    frame={l=0, t=1, w=30},
                    key='CUSTOM_SHIFT_G',
                    label='Group identical items',
                    on_change=self:callback('refresh_list'),
                },
                widgets.ToggleHotkeyLabel{
                    view_id='apply_to_all',
                    frame={r=0, w=30, t=1},
                    key='CUSTOM_SHIFT_A',
                    label='Apply actions to all',
                    initial_option=false,
                },
            },
        },
        widgets.Panel{
            frame={t=2, b=4, l=0, r=0},
            subviews={
                widgets.Panel{
                    frame={l=0, t=0, b=0, r=36},
                    frame_style=gui.FRAME_INTERIOR,
                    subviews={
                        widgets.FilteredList{
                            view_id='flist',
                            frame={t=0, b=0},
                            choices={},
                            -- no on_submit: List fires submit on every row
                            -- click, which would dismiss the screen via zoom
                            -- on a single click. zoom stays on double-click
                            -- and the Shift-Z hotkey.
                            on_double_click=function(_, choice)
                                self:zoom_to_item(choice)
                            end,
                        },
                        -- centered banner so it's obvious the list is being
                        -- rebuilt and keys aren't being ignored
                        widgets.Panel{
                            view_id='scan_banner',
                            frame={w=36, h=5},
                            frame_style=gui.MEDIUM_FRAME,
                            frame_background=gui.CLEAR_PEN,
                            visible=function()
                                return self.scan ~= nil or
                                    self.filter_scan ~= nil
                            end,
                            subviews={
                                widgets.Label{
                                    frame={l=1, t=1},
                                    text={{text=function()
                                        local job = self.scan or
                                            self.filter_scan
                                        return job and
                                            ('%s... %d/%d'):format(
                                                job.stage, job.cursor,
                                                job.total) or ''
                                    end}},
                                },
                                widgets.Label{
                                    frame={l=1, t=2},
                                    text='Please wait',
                                    text_pen=COLOR_DARKGREY,
                                },
                            },
                        },
                    },
                },
                widgets.Panel{
                    view_id='sidebar',
                    frame={w=35, r=0, t=0, b=0},
                    autoarrange_subviews=true,
                    autoarrange_gap=0,
                    subviews=self:get_sidebar_views(),
                },
            },
        },
        widgets.Panel{
            frame={b=0, l=0, r=0, h=4},
            subviews={
                widgets.HotkeyLabel{
                    frame={l=0, t=0, w=26},
                    key='CUSTOM_SHIFT_Z',
                    label='Zoom to item',
                    on_activate=function()
                        local _, choice = self.subviews.flist:getSelected()
                        self:zoom_to_item(choice)
                    end,
                },
                widgets.HotkeyLabel{
                    frame={l=26, t=0, w=26},
                    key='CUSTOM_SHIFT_F',
                    label='Forbid/reclaim',
                    on_activate=function() self:toggle_flag('forbid') end,
                },
                widgets.HotkeyLabel{
                    frame={l=52, t=0, w=26},
                    key='CUSTOM_SHIFT_D',
                    label='Dump/reclaim',
                    on_activate=function() self:toggle_flag('dump') end,
                },
                widgets.HotkeyLabel{
                    frame={l=0, t=1, w=26},
                    key='CUSTOM_SHIFT_M',
                    label='Melt/unmelt',
                    on_activate=self:callback('toggle_melt'),
                },
                widgets.HotkeyLabel{
                    frame={l=26, t=1, w=26},
                    key='CUSTOM_SHIFT_T',
                    label=function()
                        local item = self:get_first_target()
                        return item ~= nil and is_marked_for_trade(item) and
                            'Unmark for trade' or 'Mark for trade'
                    end,
                    on_activate=self:callback('toggle_trade'),
                    enabled=function() return self.depot ~= nil end,
                },
                widgets.HotkeyLabel{
                    frame={l=52, t=1, w=26},
                    key='CUSTOM_SHIFT_H',
                    label='Hide/unhide',
                    on_activate=function() self:toggle_flag('hidden') end,
                },
                widgets.HotkeyLabel{
                    frame={l=0, t=2, w=26},
                    key='CUSTOM_CTRL_W',
                    label='Refresh list',
                    on_activate=self:callback('refresh_list'),
                },
                widgets.Label{
                    frame={r=0, t=2},
                    text={{text=function()
                        local job = self.scan or self.filter_scan
                        if job then
                            return ('%s... %d/%d'):format(
                                job.stage, job.cursor, job.total)
                        end
                        local groups = self.subviews.flist:getVisibleChoices()
                        local items = 0
                        for _, choice in ipairs(groups) do
                            items = items + choice.data.quantity
                        end
                        return ('%d groups, %d items'):format(#groups, items)
                    end}},
                },
                widgets.HotkeyLabel{
                    frame={r=0, t=0, w=12},
                    key='LEAVESCREEN',
                    label='Back',
                    on_activate=function() self.parent_view:dismiss() end,
                },
            },
        },
    }

    -- replace the FilteredList's internal edit field with our own so the
    -- search box sits in the toolbar instead of above the list
    self.subviews.flist.list.frame.t = 0
    self.subviews.flist.not_found.frame.t = 0
    self.subviews.flist.edit.visible = false
    self.subviews.flist.edit = self.subviews.search
    -- debounce search changes; the actual refilter happens incrementally in
    -- pump() after FILTER_DEBOUNCE_MS of no keystrokes
    self.subviews.search.on_change = function(text)
        self.pending_filter = text
        self.last_key_ms = dfhack.getTickCount()
    end

    self:refresh_list()
end

-- item scanning and filtering run incrementally in coroutines so the UI
-- stays responsive; the coroutines yield after each time slice and are
-- resumed once per rendered frame by pump().
function StocksWindow:refresh_list()
    -- a rescan supersedes any in-flight scan or filter
    self.scan = nil
    self.filter_scan = nil
    self.pending_rescan = true
end

function StocksWindow:pump()
    if not self.scan and not self.filter_scan then
        if self.pending_rescan then
            self.pending_rescan = false
            local scan = {
                cursor=0,
                total=#df.global.world.items.other.IN_PLAY,
                stage='Rescanning items',
            }
            scan.coro = coroutine.create(function()
                local groups = self:collect_groups(scan)
                scan.stage = 'Building list'
                scan.total = #groups
                scan.cursor = 0
                local choices = self:build_choices(groups, scan)
                scan.stage = 'Filtering items'
                scan.total = #choices
                scan.cursor = 0
                local filtered, cidx = self:filter_choices(
                    choices, self.subviews.search.text, scan)
                return {choices=choices, filtered=filtered, cidx=cidx}
            end)
            self.scan = scan
        elseif self.pending_filter ~= nil and
                dfhack.getTickCount() - (self.last_key_ms or 0) >=
                FILTER_DEBOUNCE_MS then
            local text = self.pending_filter
            self.pending_filter = nil
            local flist = self.subviews.flist
            local scan = {
                cursor=0,
                total=#flist.choices,
                stage='Filtering items',
            }
            scan.coro = coroutine.create(function()
                local filtered, cidx =
                    self:filter_choices(flist.choices, text, scan)
                return {filtered=filtered, cidx=cidx}
            end)
            self.filter_scan = scan
        end
    end

    local job = self.scan or self.filter_scan
    if not job then return end
    -- the choice list is still being built; don't show 'No matches'
    self.subviews.flist.not_found.visible = false
    local ok, ret = coroutine.resume(job.coro)
    if not ok then
        self.scan = nil
        self.filter_scan = nil
        error(ret, 0)
    end
    if coroutine.status(job.coro) == 'dead' then
        if job == self.scan then
            self.scan = nil
            self:finish_scan(ret)
        else
            self.filter_scan = nil
            self:finish_filter(ret)
        end
    end
end

function StocksWindow:init_context()
    self.depot = find_depot()
    local cage_units = get_caged_unit_ids()
    self.ctx = {
        sp_items=get_stockpile_item_ids(),
        cage_units=cage_units,
        has_cages=next(cage_units) ~= nil,
    }
    if self.stockpile then
        self.stockpile_ids = {}
        for _, item in
                ipairs(dfhack.buildings.getStockpileContents(self.stockpile)) do
            self.stockpile_ids[item.id] = true
            for _, inner in ipairs(dfhack.items.getContainedItems(item)) do
                self.stockpile_ids[inner.id] = true
            end
        end
    end
end

local function get_item_info(item, cache)
    local info = cache[item.id]
    if info then return info end
    info = {
        desc=dfhack.items.getReadableDescription(item),
        quality=item:getQuality(),
        wear=item:getWear(),
        value=dfhack.items.getValue(item),
        item_type=item:getType(),
        item_subtype=item:getSubtype() or -1,
        base_key=('%s %s'):format(
            dfhack.items.getReadableDescription(item),
            string.lower(df.item_type[item:getType()] or '')),
    }
    cache[item.id] = info
    return info
end

local function make_group_search_key(info, summary)
    local words = {info.base_key}
    for _, spec in ipairs(FLAG_SPECS) do
        if summary[spec.id] then
            table.insert(words, spec.keywords)
        end
    end
    if summary.in_container then
        table.insert(words, 'contained container')
    end
    table.insert(words, string.lower(df.item_quality[info.quality] or ''))
    if info.wear > 0 then
        table.insert(words, 'wear' .. info.wear)
    end
    return table.concat(words, ' ')
end

-- returns whether the item passes the current filter settings, along with
-- the item's flag summary and outermost container
function StocksWindow:filter_item(item)
    if has_bad_flags(item) then return false end
    local container = get_container(item)
    if has_bad_flags(container) then return false end

    local x, y, z = dfhack.items.getPosition(item)
    if not x or not dfhack.maps.isTileVisible(x, y, z) then return false end

    if self.stockpile_ids and not self.stockpile_ids[item.id] and
            not self.stockpile_ids[container.id] and
            not self.stockpile_ids[get_outermost_container(item).id] then
        return false
    end

    local summary = get_flag_summary(item, self.ctx)

    for _, spec in ipairs(FILTER_SPECS) do
        if summary[spec.id] and
                self.subviews['hide_' .. spec.id]:getOptionValue() then
            return false
        end
    end
    if self.subviews.only_flagged:getOptionValue() and not is_flagged(summary) then
        return false
    end

    if not self.stockpile then
        local sp_mode = self.subviews.stockpile_mode:getOptionValue()
        if sp_mode == 'only' and not summary.in_stockpile then return false end
        if sp_mode == 'not' and summary.in_stockpile then return false end
    end

    local cont_mode = self.subviews.container_mode:getOptionValue()
    if cont_mode == 'only' and not summary.in_container then return false end
    if cont_mode == 'not' and summary.in_container then return false end

    local quality = item:getQuality()
    if quality < self.subviews.min_quality:getOptionValue() or
            quality > self.subviews.max_quality:getOptionValue() then
        return false
    end

    if item:getWear() < self.subviews.min_wear:getOptionValue() then
        return false
    end

    return true, summary, container
end

local function make_choice_text(group)
    local tokens = {}
    for _, spec in ipairs(FLAG_SPECS) do
        table.insert(tokens, {
            width=1,
            text=group.flags[spec.id] and spec.char or ' ',
            pen=spec.pen,
        })
    end
    table.insert(tokens, {
        gap=1, width=9, rjustify=true,
        text=('%s%d'):format(CH_MONEY, group.value),
        pen=COLOR_YELLOW,
    })
    table.insert(tokens, {gap=1, text=group.desc})
    if group.quantity > 1 then
        table.insert(tokens, {
            text=(' (%d)'):format(group.quantity),
            pen=COLOR_CYAN,
        })
    end
    return tokens
end

-- runs inside a coroutine and yields after each time slice so the UI does
-- not stall while the list is being built; returns the finished group list
function StocksWindow:collect_groups(scan)
    self:init_context()
    local grouped = self.subviews.grouped:getOptionValue()
    local groups, group_list = {}, {}
    local seen = {}
    local items = df.global.world.items.other.IN_PLAY
    local deadline = dfhack.getTickCount() + SCAN_TIME_BUDGET_MS
    for i = 0, #items - 1 do
        local item = items[i]
        if (i & SCAN_TIME_CHECK) == 0 and dfhack.getTickCount() >= deadline then
            scan.cursor = i
            coroutine.yield()
            deadline = dfhack.getTickCount() + SCAN_TIME_BUDGET_MS
        end
        seen[item.id] = true
        local ok, summary = self:filter_item(item)
        if ok then
            local info = get_item_info(item, self.item_cache)
            local key = grouped and ('%s|%d|%d|%s'):format(
                    info.desc, info.quality, info.wear,
                    get_flag_signature(summary)) or
                tostring(item.id)
            local group = groups[key]
            if not group then
                group = {
                    key=key,
                    items={},
                    desc=info.desc,
                    quality=info.quality,
                    item_type=info.item_type,
                    item_subtype=info.item_subtype,
                    quantity=0,
                    value=0,
                    flags=summary,
                    search_key=make_group_search_key(info, summary),
                }
                groups[key] = group
                table.insert(group_list, group)
            end
            table.insert(group.items, item)
            group.quantity = group.quantity + 1
            group.value = group.value + info.value
        end
    end
    -- purge cached info for items that no longer exist
    for id in pairs(self.item_cache) do
        if not seen[id] then self.item_cache[id] = nil end
    end
    scan.cursor = #items
    return group_list
end

-- sorts the group list and builds the choice objects; runs inside the scan
-- coroutine
function StocksWindow:build_choices(groups, scan)
    local sort_fn = SORT_FNS[self.subviews.sort:getOptionValue()]
    table.sort(groups, sort_fn)
    local choices = {}
    local deadline = dfhack.getTickCount() + SCAN_TIME_BUDGET_MS
    for i, group in ipairs(groups) do
        choices[i] = {
            text=make_choice_text(group),
            search_key=group.search_key,
            data=group,
        }
        if (i & SCAN_TIME_CHECK) == 0 and dfhack.getTickCount() >= deadline then
            scan.cursor = i
            coroutine.yield()
            deadline = dfhack.getTickCount() + SCAN_TIME_BUDGET_MS
        end
    end
    scan.cursor = #groups
    return choices
end

-- incremental replacement for FilteredList:setFilter; runs inside a
-- coroutine. returns the matching choices plus a visible->unfiltered index
-- map (the shape choice_index has)
function StocksWindow:filter_choices(choices, text, scan)
    if text == '' then return choices, nil end
    local tokens = text:split()
    local filtered, cidx = {}, {}
    local deadline = dfhack.getTickCount() + SCAN_TIME_BUDGET_MS
    for i, choice in ipairs(choices) do
        local search_key = getval(choice.search_key)
        if not search_key then
            if type(choice.text) ~= 'table' then
                search_key = choice.text
            else
                local texts = {}
                for _, token in ipairs(choice.text) do
                    table.insert(texts, type(token) == 'string' and
                        token or getval(token.text) or '')
                end
                search_key = table.concat(texts, ' ')
            end
        end
        if utils.search_text(search_key, tokens) then
            filtered[#filtered+1] = choice
            cidx[#filtered] = i
        end
        if (i & SCAN_TIME_CHECK) == 0 and dfhack.getTickCount() >= deadline then
            scan.cursor = i
            coroutine.yield()
            deadline = dfhack.getTickCount() + SCAN_TIME_BUDGET_MS
        end
    end
    scan.cursor = #choices
    return filtered, cidx
end

-- applies a completed scan's result to the filtered list, preserving the
-- current selection
function StocksWindow:finish_scan(result)
    if not next(self.subviews) then return end
    local flist = self.subviews.flist
    local _, selected = flist:getSelected()
    local selected_key = selected and selected.data.key

    flist.choices = result.choices
    self:finish_filter(result)

    if selected_key then
        for idx, choice in ipairs(flist:getVisibleChoices()) do
            if choice.data.key == selected_key then
                flist.list:setSelected(idx)
                break
            end
        end
    end
end

-- applies a completed filter job's result to the visible list
function StocksWindow:finish_filter(result)
    if not next(self.subviews) then return end
    local flist = self.subviews.flist
    flist.list:setChoices(result.filtered)
    flist.choice_index = result.cidx
    flist.not_found.visible = (#result.filtered == 0)
end

-- the items that actions apply to: the selected group, or all currently
-- filtered groups if "apply actions to all" is set
function StocksWindow:get_targets()
    if self.subviews.apply_to_all:getOptionValue() then
        local items = {}
        for _, choice in ipairs(self.subviews.flist:getVisibleChoices()) do
            for _, item in ipairs(choice.data.items) do
                table.insert(items, item)
            end
        end
        return items
    end
    local _, choice = self.subviews.flist:getSelected()
    return choice and choice.data.items or {}
end

function StocksWindow:toggle_flag(flag)
    local items = self:get_targets()
    if #items == 0 then return end
    local state = not items[1].flags[flag]
    for _, item in ipairs(items) do
        item.flags[flag] = state
    end
    self:refresh_list()
end

function StocksWindow:toggle_melt()
    local items = self:get_targets()
    if #items == 0 then return end
    local melt = not items[1].flags.melt
    for _, item in ipairs(items) do
        if melt then
            if not item.flags.melt and dfhack.items.canMelt(item, true) then
                dfhack.items.markForMelting(item)
            end
        elseif item.flags.melt then
            dfhack.items.cancelMelting(item)
        end
    end
    self:refresh_list()
end

function StocksWindow:get_first_target()
    local _, choice = self.subviews.flist:getSelected()
    return choice and choice.data.items[1] or nil
end

function StocksWindow:get_trade_containers()
    -- trade designations are attached to the outermost container
    local containers, seen = {}, {}
    for _, item in ipairs(self:get_targets()) do
        local container = get_outermost_container(item)
        if not seen[container.id] then
            seen[container.id] = true
            table.insert(containers, container)
        end
    end
    return containers
end

function StocksWindow:toggle_trade()
    -- look up the depot again in case it was destroyed since the last refresh
    local depot = find_depot()
    if not depot then return end
    local item = self:get_first_target()
    if not item then return end
    local containers = self:get_trade_containers()
    local mark = not is_marked_for_trade(item)
    for _, container in ipairs(containers) do
        if mark then
            if not is_marked_for_trade(container) and
                    dfhack.items.canTradeWithContents(container) then
                dfhack.items.markForTrade(container, depot)
            end
        else
            local spec_ref = dfhack.items.getSpecificRef(container,
                df.specific_ref_type.JOB)
            if spec_ref and spec_ref.data.job and
                    spec_ref.data.job.job_type == df.job_type.BringItemToDepot then
                dfhack.job.removeJob(spec_ref.data.job)
            end
        end
    end
    self:refresh_list()
end

function StocksWindow:zoom_to_item(choice)
    if not choice or #choice.data.items == 0 then return end
    local x, y, z = dfhack.items.getPosition(choice.data.items[1])
    if not x then return end
    self.parent_view:dismiss()
    dfhack.gui.revealInDwarfmodeMap(x, y, z, true, true)
end

-- pump the item-scan coroutine once per frame and queue periodic rescans so
-- the list tracks the fort while the screen is open. the screen pauses the
-- game while it's up, but if the user unpauses we still want the list to
-- follow the action
function StocksWindow:onRenderFrame(dc, rect)
    StocksWindow.super.onRenderFrame(self, dc, rect)
    self:pump()
    if df.global.pause_state then return end
    local now_ms = dfhack.getTickCount()
    if now_ms - (self.last_refresh_ms or 0) > 2000 then
        self.last_refresh_ms = now_ms
        self:refresh_list()
    end
end

-- -------------------
-- StocksScreen
--

StocksScreen = defclass(StocksScreen, gui.ZScreen)
StocksScreen.ATTRS{
    focus_path='stocks',
    stockpile=DEFAULT_NIL,
    defocusable=false,
    pass_mouse_clicks=false,
}

function StocksScreen:init()
    self:addviews{
        StocksWindow{stockpile=self.stockpile},
    }
end

function StocksScreen:onDismiss()
    view = nil
end

function show(opts)
    if view then
        view:raise()
    else
        view = StocksScreen{stockpile=opts and opts.stockpile}:show()
    end
end

function parse_commandline(args)
    local command = args[1]
    if command == 'help' or command == '--help' or command == '-h' then
        return false
    end
    if command and command ~= 'show' then
        return false
    end
    if not dfhack.isMapLoaded() or df.global.gamemode ~= df.game_mode.DWARF then
        dfhack.printerr('stocks: requires a fortress mode map\n')
        return true
    end
    show()
    return true
end

-- -------------------
-- StocksOverlay
--

StocksOverlay = defclass(StocksOverlay, overlay.OverlayWidget)
StocksOverlay.ATTRS{
    desc='Adds productivity actions and a button to open the DFHack stocks screen to the stocks page.',
    default_pos={x=-3, y=-20},
    default_enabled=true,
    viewscreens='dwarfmode/Stocks',
    frame={w=27, h=8},
    frame_style=gui.MEDIUM_FRAME,
    frame_background=gui.CLEAR_PEN,
}

function StocksOverlay:init()
    self:addviews{
        widgets.HotkeyLabel{
            frame={t=0, l=0},
            label=function()
                return all_collapsed() and 'expand all' or 'collapse all'
            end,
            key='CUSTOM_CTRL_X',
            on_activate=toggle_all,
        },
        widgets.HotkeyLabel{
            frame={t=1, l=0},
            label='expand all',
            key='CUSTOM_CTRL_Z',
            on_activate=expand_all,
        },
        widgets.HotkeyLabel{
            frame={t=2, l=0},
            label='remove empties',
            key='CUSTOM_CTRL_E',
            on_activate=remove_empty,
        },
        widgets.HotkeyLabel{
            frame={t=3, l=0},
            label='DFHack stocks',
            key='CUSTOM_SHIFT_S',
            on_activate=function() show() end,
        },
        widgets.Label{
            frame={b=0, l=0},
            text='Shift+Scroll',
            text_pen=COLOR_LIGHTGREEN,
        },
        widgets.Label{
            frame={b=0, l=12},
            text=': fast scroll',
        },
    }
end

-- -------------------
-- StockpileOverlay
--

StockpileOverlay = defclass(StockpileOverlay, overlay.OverlayWidget)
StockpileOverlay.ATTRS{
    desc='Adds a button to open the stocks screen filtered to the selected stockpile.',
    default_pos={x=5, y=36},
    default_enabled=true,
    viewscreens='dwarfmode/Stockpile/Some',
    frame={w=20, h=3},
    frame_style=gui.MEDIUM_FRAME,
    frame_background=gui.CLEAR_PEN,
}

function StockpileOverlay:init()
    self:addviews{
        widgets.HotkeyLabel{
            frame={t=0, l=0},
            label='Show inventory',
            key='CUSTOM_I',
            on_activate=function()
                local sp = dfhack.gui.getSelectedStockpile(true)
                if sp then show{stockpile=sp} end
            end,
            enabled=function()
                return dfhack.gui.getSelectedStockpile(true) ~= nil
            end,
        },
    }
end

OVERLAY_WIDGETS = {
    overlay=StocksOverlay,
    stockpile=StockpileOverlay,
}

return _ENV
