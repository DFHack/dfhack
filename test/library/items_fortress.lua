config.mode = 'fortress'
config.target = 'core'

-- NOTE: fixtures are discovered at runtime rather than pinned to specific
-- item ids, since item ids vary across generated saves (including the CI
-- dreamfort).

local _container, _children
local function find_item_with_children(min_children)
    if _container and #_children >= min_children then
        return _container, _children
    end
    local items = df.global.world.items.all
    for i = 0, #items - 1 do
        local it = items[i]
        local children = dfhack.items.getContainedItems(it)
        if #children >= min_children then
            _container, _children = it, children
            return it, children
        end
    end
end

local function find_non_container_item()
    local items = df.global.world.items.all
    for i = 0, #items - 1 do
        local it = items[i]
        if #dfhack.items.getContainedItems(it) == 0 then
            return it
        end
    end
end

local function find_largest_container()
    local best, best_children
    local items = df.global.world.items.all
    for i = 0, #items - 1 do
        local it = items[i]
        local children = dfhack.items.getContainedItems(it)
        if not best_children or #children > #best_children then
            best, best_children = it, children
        end
    end
    return best, best_children
end

function test.getContainedItems_empty()
    local item = find_non_container_item()
    expect.ne(item, nil, 'no non-container item found')
    if not item then return end
    expect.table_eq(dfhack.items.getContainedItems(item), {})
end

function test.getContainedItems_baseline()
    local container, children = find_item_with_children(2)
    expect.ne(container, nil, 'no container with >=2 children found')
    if not container then return end
    -- result is stable across calls
    expect.eq(#dfhack.items.getContainedItems(container), #children)
    for i, child in ipairs(children) do
        expect.eq(type(child), 'userdata', ('child %d'):format(i))
        -- every child resolves to a concrete item subclass
        expect.ne(child._type, df.item, ('child %d'):format(i))
        expect.eq(type(child.id), 'number', ('child %d'):format(i))
    end
end

function test.getContainedItems_large()
    local container, children = find_largest_container()
    expect.ne(container, nil, 'no containers found')
    if not container then return end
    expect.gt(#children, 0)
    expect.eq(#dfhack.items.getContainedItems(container), #children)
end

-- Returned element refs are canonical: identical across calls and equal to
-- df.item.find() lookups.
function test.getContainedItems_ref_identity()
    local container, a = find_item_with_children(1)
    expect.ne(container, nil, 'no containers found')
    if not container then return end
    local b = dfhack.items.getContainedItems(container)
    expect.eq(#a, #b)
    for i = 1, #a do
        expect.true_(rawequal(a[i], b[i]), ('child %d'):format(i))
        expect.true_(rawequal(a[i], df.item.find(a[i].id)), ('child %d'):format(i))
    end
end

function test.getOuterContainerRef()
    local container, children = find_item_with_children(1)
    expect.ne(container, nil, 'no container found')
    if not container then return end
    -- the container may itself be held by a unit or another item
    local outer = dfhack.items.getOuterContainerRef(container)
    local ref = dfhack.items.getOuterContainerRef(children[1])
    expect.eq('number', type(ref.type))
    expect.eq(outer.type, ref.type)
    expect.eq(outer.object, ref.object)
    -- an item that nothing holds is its own outer container
    local items = df.global.world.items.all
    for i = 0, #items - 1 do
        if not items[i].flags.in_inventory and not items[i].flags.removed then
            expect.eq(df.specific_ref_type.ITEM_GENERAL, dfhack.items.getOuterContainerRef(items[i]).type)
            return
        end
    end
    expect.fail('no loose item found')
end

-- getGeneralRef returns the child-side contained_in_item ref pointing back
-- at the container.
function test.getGeneralRef()
    local container, children = find_item_with_children(1)
    expect.ne(container, nil, 'no containers found')
    if not container then return end
    local r = dfhack.items.getGeneralRef(children[1],
                                         df.general_ref_type.CONTAINED_IN_ITEM)
    expect.eq(r._type, df.general_ref_contained_in_itemst)
    expect.eq(r.item_id, container.id)
end

function test.getGeneralRef_identity()
    local container, children = find_item_with_children(1)
    expect.ne(container, nil, 'no containers found')
    if not container then return end
    local a = dfhack.items.getGeneralRef(children[1],
                                         df.general_ref_type.CONTAINED_IN_ITEM)
    local b = dfhack.items.getGeneralRef(children[1],
                                         df.general_ref_type.CONTAINED_IN_ITEM)
    expect.true_(rawequal(a, b))
end

-- The container's own general_refs carry the contains_item direction, one
-- per contained child.
function test.general_refs_baseline()
    local container, children = find_item_with_children(1)
    expect.ne(container, nil, 'no containers found')
    if not container then return end
    local contains = {}
    for i = 0, #container.general_refs - 1 do
        local r = container.general_refs[i]
        if r._type == df.general_ref_contains_itemst then
            contains[r.item_id] = true
        end
    end
    for _, child in ipairs(children) do
        expect.true_(contains[child.id],
                     ('missing contains_item ref for child %d'):format(child.id))
    end
end

function test.general_refs_identity()
    local container = find_item_with_children(1)
    expect.ne(container, nil, 'no containers found')
    if not container then return end
    expect.true_(rawequal(container.general_refs[0], container.general_refs[0]))
end

-- The child-side ref and the container-side ref are different objects and
-- must NOT collapse into one canonical ref.
function test.different_refs_not_identical()
    local container, children = find_item_with_children(1)
    expect.ne(container, nil, 'no containers found')
    if not container then return end
    local child_ref = dfhack.items.getGeneralRef(
        children[1], df.general_ref_type.CONTAINED_IN_ITEM)
    local container_ref = container.general_refs[0]
    expect.false_(rawequal(child_ref, container_ref))
end

function test.item_find_bogus()
    expect.nil_(df.item.find(-1))
    expect.nil_(df.item.find(99999999))
end
