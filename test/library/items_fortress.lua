config.mode = 'fortress'
config.target = 'core'

-- Dreamfort baselines (see devel/items-call-cost.lua for perf measurements)
local BARREL_ID = 695 -- item_barrelst
local BARREL_CHILD_IDS = {32088, 32126, 32178, 34230} -- all item_foodst
local BAG_ID = 679 -- item_bagst
local BAG_CHILD_IDS = {35257, 35352} -- item_seedsst
local PLANTS_BARREL_ID = 701 -- item_barrelst
local PLANTS_BARREL_CHILD_COUNT = 11 -- all item_plantst
local BIG_BAG_ID = 13733 -- item_bagst
local BIG_BAG_CHILD_COUNT = 80 -- item_seedsst

function test.getContainedItems_empty()
    local non_container = df.item.find(BARREL_CHILD_IDS[1])
    expect.table_eq(dfhack.items.getContainedItems(non_container), {})
end

function test.getContainedItems_baseline()
    local barrel = df.item.find(BARREL_ID)
    expect.eq(barrel._type, df.item_barrelst)
    local children = dfhack.items.getContainedItems(barrel)
    expect.eq(#children, #BARREL_CHILD_IDS)
    for i, id in ipairs(BARREL_CHILD_IDS) do
        expect.eq(children[i].id, id, ('child %d'):format(i))
        expect.eq(children[i]._type, df.item_foodst, ('child %d'):format(i))
    end
end

function test.getContainedItems_bag_baseline()
    local children = dfhack.items.getContainedItems(df.item.find(BAG_ID))
    expect.eq(#children, #BAG_CHILD_IDS)
    for i, id in ipairs(BAG_CHILD_IDS) do
        expect.eq(children[i].id, id, ('child %d'):format(i))
        expect.eq(children[i]._type, df.item_seedsst, ('child %d'):format(i))
    end
end

function test.getContainedItems_sizes()
    local cases = {
        {PLANTS_BARREL_ID, PLANTS_BARREL_CHILD_COUNT, df.item_plantst},
        {BIG_BAG_ID, BIG_BAG_CHILD_COUNT, df.item_seedsst},
    }
    for _, case in ipairs(cases) do
        local children = dfhack.items.getContainedItems(df.item.find(case[1]))
        expect.eq(#children, case[2], ('container %d'):format(case[1]))
        for i, child in ipairs(children) do
            expect.eq(child._type, case[3],
                      ('container %d child %d'):format(case[1], i))
        end
    end
end

-- Returned element refs are canonical: identical across calls and equal to
-- df.item.find() lookups.
function test.getContainedItems_ref_identity()
    local a = dfhack.items.getContainedItems(df.item.find(BARREL_ID))
    local b = dfhack.items.getContainedItems(df.item.find(BARREL_ID))
    expect.eq(#a, #b)
    for i = 1, #a do
        expect.true_(rawequal(a[i], b[i]), ('child %d'):format(i))
        expect.true_(rawequal(a[i], df.item.find(a[i].id)), ('child %d'):format(i))
    end
end

-- getGeneralRef returns the child-side contained_in_item ref; the container's
-- own general_refs elements are the container-side contains_item direction.
function test.getGeneralRef()
    local r = dfhack.items.getGeneralRef(df.item.find(BARREL_CHILD_IDS[1]),
                                         df.general_ref_type.CONTAINED_IN_ITEM)
    expect.eq(r._type, df.general_ref_contained_in_itemst)
    expect.eq(r.item_id, BARREL_ID)
end

function test.getGeneralRef_identity()
    local child = df.item.find(BARREL_CHILD_IDS[1])
    local a = dfhack.items.getGeneralRef(child, df.general_ref_type.CONTAINED_IN_ITEM)
    local b = dfhack.items.getGeneralRef(child, df.general_ref_type.CONTAINED_IN_ITEM)
    expect.true_(rawequal(a, b))
end

function test.general_refs_baseline()
    local barrel = df.item.find(BARREL_ID)
    expect.eq(#barrel.general_refs, #BARREL_CHILD_IDS)
    for i = 0, #BARREL_CHILD_IDS - 1 do
        local r = barrel.general_refs[i]
        expect.eq(r._type, df.general_ref_contains_itemst, ('ref %d'):format(i))
        expect.eq(r.item_id, BARREL_CHILD_IDS[i + 1], ('ref %d'):format(i))
    end
end

function test.general_refs_identity()
    local barrel = df.item.find(BARREL_ID)
    expect.true_(rawequal(barrel.general_refs[0], barrel.general_refs[0]))
end

-- The child-side ref and the container-side ref are different objects and
-- must NOT collapse into one canonical ref.
function test.different_refs_not_identical()
    local child_ref = dfhack.items.getGeneralRef(
        df.item.find(BARREL_CHILD_IDS[1]), df.general_ref_type.CONTAINED_IN_ITEM)
    local container_ref = df.item.find(BARREL_ID).general_refs[0]
    expect.false_(rawequal(child_ref, container_ref))
end

function test.item_find_bogus()
    expect.nil_(df.item.find(-1))
    expect.nil_(df.item.find(99999999))
end
