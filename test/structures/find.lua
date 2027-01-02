config.mode = 'title' -- not safe to run when a world is loaded
config.target = 'core'

local function clean_vec(vec)
    while #vec > 0 do
        if vec[0] then
            expect.true_(vec[0]:delete())
        end
        vec:erase(0)
    end
end

local function with_clean_vec(cls, callback)
    local vec = cls.get_vector()
    dfhack.call_with_finalizer(1, true, clean_vec, vec, callback, vec)
end

function test.image_set()
    -- todo: expand to other types?
    with_clean_vec(df.image_set, function(vec)
        vec:insert('#', {new = df.image_set, id = 1})
        vec:insert('#', {new = df.image_set, id = 2})
        vec:insert('#', {new = df.image_set, id = 4})
        expect.eq(df.image_set.find(1).id, 1)
        expect.eq(df.image_set.find(2).id, 2)
        expect.eq(df.image_set.find(4).id, 4)
        expect.nil_(df.image_set.find(3))
        expect.nil_(df.image_set.find(5))
        expect.nil_(df.image_set.find(-1))
    end)
end

-- link_type: the type of the list's links; new_cls: the type of the objects to put in the list
local function check_find_in_list(cls, list, link_type, new_cls)
    -- there are no jobs or projectiles on the title screen; stop here if there are, so the test never drops real ones
    assert(not list.next, 'the list is not empty')
    expect.nil_(cls.find(1), 'empty list')
    local objs, links = {}, {}
    dfhack.with_finalize(function()
        list.next = nil
        for _, link in ipairs(links) do link:delete() end
        for _, obj in ipairs(objs) do obj:delete() end
    end, function()
        local prev = list
        for i, id in ipairs{4, 1, 2} do -- not sorted by id
            objs[i] = new_cls:new()
            objs[i].id = id
            links[i] = link_type:new()
            links[i].item = objs[i]
            prev.next = links[i]
            prev = links[i]
        end
        for _, obj in ipairs(objs) do
            expect.eq(cls.find(obj.id), obj)
        end
        expect.nil_(cls.find(3))
        expect.nil_(cls.find(5))
        expect.nil_(cls.find(-1))
    end)
end

function test.job()
    check_find_in_list(df.job, df.global.world.jobs.list, df.job_list_link, df.job)
end

function test.projectile()
    check_find_in_list(df.projectile, df.global.world.projectiles.all, df.proj_list_link, df.proj_itemst)
end
