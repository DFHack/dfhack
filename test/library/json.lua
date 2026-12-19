config.target = 'core'

local json = require('json')

function test.decode_file_bom()
    local path = dfhack.getConfigPath() .. '/tmp-json-test.json'
    dfhack.with_finalize(
        function() os.remove(path) end,
        function()
            for _, prefix in ipairs{'', '\xEF\xBB\xBF'} do
                local f = assert(io.open(path, 'wb'))
                f:write(prefix .. '{"a": 1}')
                f:close()
                expect.table_eq({a=1}, json.decode_file(path), ('prefix %q'):format(prefix))
                expect.table_eq({a=1}, json.open(path, true).data, ('prefix %q'):format(prefix))
            end
        end)
end

function test.encode_numbers_in_comma_locale()
    local saved = os.setlocale(nil, 'numeric')
    -- every Windows has the first name; Linux has the second only if that locale is installed
    if not (os.setlocale('de-DE', 'numeric') or os.setlocale('de_DE.UTF-8', 'numeric')) then
        expect.ne('windows', dfhack.getOSType(), 'no comma locale to test with')
        return
    end
    dfhack.with_finalize(
        function() os.setlocale(saved, 'numeric') end,
        function()
            expect.eq('0,5', tostring(0.5)) -- the comma locale is in effect
            local text = json.encode({0.5, 10/2, -2, 1e300}, {pretty=false})
            expect.eq('[0.5,5.0,-2,1e+300]', text)
            expect.table_eq({0.5, 5, -2, 1e300}, json.decode(text))
        end)
end
