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
