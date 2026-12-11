config.mode = 'fortress'
config.target = 'core'

local utils = require('utils')

-- Element refs from container access, static find() lookups, and repeated
-- pushes all resolve to the same canonical ref for a given (pointer, type).
function test.item_identity()
    local items = df.global.world.items.all
    expect.gt(#items, 0)
    local a, b = items[0], items[0]
    expect.true_(rawequal(a, b))
    expect.eq(a, b)
    expect.true_(rawequal(a, df.item.find(a.id)))
end

function test.item_table_key()
    local it = df.global.world.items.all[0]
    local t = {[it] = 'marker'}
    expect.eq(t[df.global.world.items.all[0]], 'marker')
    expect.eq(t[df.item.find(it.id)], 'marker')
end

function test.item_distinct()
    local items = df.global.world.items.all
    expect.gt(#items, 1)
    expect.false_(rawequal(items[0], items[1]))
    expect.ne(items[0], items[1])
end

-- Every element of the polymorphic items.all vector resolves to its concrete
-- subclass via vtable -> virtual_identity resolution.
function test.item_concrete_types()
    local items = df.global.world.items.all
    for i = 0, #items - 1, 500 do
        local it = items[i]
        expect.ne(it._type, df.item,
                  ('items.all[%d] did not resolve a concrete type'):format(i))
        expect.true_(df.item:is_instance(it),
                     ('items.all[%d] not an item instance'):format(i))
    end
end

-- Element refs stay canonical across separate container accesses.
function test.item_vector_canonicalization()
    local items1 = df.global.world.items.all
    local items2 = df.global.world.items.all
    expect.true_(rawequal(items1[0], items2[0]))
end

-- unit.actions elements are plain struct refs and are shared; the tagged
-- union .data field read is a private ref carrying the active tag.
function test.unit_action_refs()
    local unit
    for _, u in ipairs(df.global.world.units.active) do
        if #u.actions > 0 then
            unit = u
            break
        end
    end
    expect.ne(unit, nil, 'no unit with actions found')
    if not unit then return end

    local a1, a2 = unit.actions[0], unit.actions[0]
    expect.true_(rawequal(a1, a2))
    expect.eq(utils.addressof(a1), utils.addressof(a2))
    expect.eq(a1.type, a2.type)

    local d1, d2 = a1.data, a1.data
    expect.false_(rawequal(d1, d2))
    expect.eq(utils.addressof(d1), utils.addressof(d2))

    -- The active union member still tracks .type.
    local name = df.unit_action_type[a1.type]
    if name then
        local tag = df.unit_action_type.attrs[name].tag
        if tag then
            expect.pairs_contains(a1.data, tag)
        end
    end
end

-- _field() refs on real objects stay private per call.
function test.field_refs_are_private()
    local it = df.global.world.items.all[0]
    local a, b = it:_field('id'), it:_field('id')
    expect.false_(rawequal(a, b))
    expect.eq(utils.addressof(a), utils.addressof(b))
    expect.eq(a.value, b.value)
end

-- Shared refs must remain valid and canonical across garbage collection.
function test.ref_identity_across_gc()
    local a = df.global.world.items.all[0]
    collectgarbage('collect')
    expect.true_(rawequal(a, df.global.world.items.all[0]))
    expect.true_(rawequal(a, df.item.find(a.id)))
end
