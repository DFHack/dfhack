-- tests misc functions added by dfhack.lua

config.target = 'core'

function test.safe_pairs()
    for k,v in safe_pairs(nil) do
        expect.fail('nil should not be iterable')
    end
    for k,v in safe_pairs('a') do
        expect.fail('a string should not be iterable')
    end
    for k,v in safe_pairs({}) do
        expect.fail('an empty table should not be iterable')
    end
    for k,v in safe_pairs(df.item._identity) do
        expect.fail('a non-iterable light userdata var should not be iterable')
    end

    local iterated = 0
    local t = {a='hello', b='world', [1]='extra'}
    for k,v in safe_pairs(t) do
        expect.eq(t[k], v)
        iterated = iterated + 1
    end
    expect.eq(3, iterated)
end

function test.safe_pairs_ipairs()
    local t = {1, 2}
    setmetatable(t, {
        __pairs = function()
            expect.fail('pairs() should not be called')
        end,
    })

    local iterated = 0
    for k,v in safe_pairs(t, ipairs) do
        expect.eq(k, v)
        iterated = iterated + 1
    end
    expect.eq(#t, iterated)
end

function test.script_get_flags()
    local path = dfhack.getConfigPath() .. '/tmp-script-flags-test.lua'
    dfhack.with_finalize(
        function() os.remove(path) end,
        function()
            for _, prefix in ipairs{'', '\xEF\xBB\xBF'} do
                local f = assert(io.open(path, 'wb'))
                f:write(prefix .. '--@ module = true\n--@ enable = true\nreturn\n')
                f:close()
                local flags = Script(path):get_flags()
                local msg = ('script with prefix %q'):format(prefix)
                expect.true_(flags.module, msg)
                expect.true_(flags.enable, msg)
            end
        end)
end
