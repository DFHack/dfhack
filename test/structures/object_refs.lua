config.target = 'core'

local utils = require('utils')

-- Object refs to the same underlying pointer and type are canonical:
-- repeated pushes return the identical Lua userdata, so they can be used
-- reliably as table keys and compared with rawequal().
function test.global_ref_identity()
    local a = df.global.gps
    local b = df.global.gps
    expect.eq(a, b)
    expect.true_(rawequal(a, b))
end

function test.global_ref_table_key()
    local t = {[df.global.gps] = 'marker'}
    expect.eq(t[df.global.gps], 'marker')
end

function test.global_ref_distinct()
    expect.ne(df.global.gps, df.global.enabler)
    expect.false_(rawequal(df.global.gps, df.global.enabler))
end

-- _field() refs carry private field metadata in their header, so they are
-- deliberately NOT shared: each call returns a fresh ref aliasing the same
-- memory.
function test.field_refs_are_private()
    local a = df.global:_field('gps')
    local b = df.global:_field('gps')
    -- __eq compares the pointed-to field, so the refs compare equal
    expect.eq(a, b)
    -- but each call still returns distinct userdata (the refs are private)
    expect.false_(rawequal(a, b))
    expect.eq(utils.addressof(a), utils.addressof(b))
end

function test.field_refs_different_fields()
    expect.ne(utils.addressof(df.global:_field('gps')),
              utils.addressof(df.global:_field('enabler')))
end

-- Reading a union-typed field produces a private ref that carries the active
-- tag; repeated reads are distinct userdata aliasing the same memory.
function test.tagged_union_field_refs_are_private()
    dfhack.with_temp_object(df.unit_action:new(), function(action)
        action.type = df.unit_action_type.SuckBlood
        local a, b = action.data, action.data
        expect.false_(rawequal(a, b))
        expect.eq(utils.addressof(a), utils.addressof(b))
    end)
end

-- Union member reads produce ordinary shared refs; members carry no tag
-- state of their own.
function test.union_member_refs_are_shared()
    dfhack.with_temp_object(df.unit_action:new(), function(action)
        action.type = df.unit_action_type.SuckBlood
        local a = action.data.suckblood
        local b = action.data.suckblood
        expect.true_(rawequal(a, b))
        expect.eq(utils.addressof(a), utils.addressof(b))
    end)
end

-- Shared refs must remain valid and canonical across garbage collection.
function test.ref_identity_across_gc()
    local a = df.global.gps
    collectgarbage('collect')
    expect.true_(rawequal(a, df.global.gps))
end
