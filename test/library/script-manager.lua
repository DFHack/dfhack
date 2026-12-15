config.target = 'core'

local sm = require('script-manager')

local TMP_DIR = dfhack.getConfigPath() .. '/tmp-script-manager-test'
local INFO_PATH = TMP_DIR .. '/info.txt'

function test.get_mod_info_metadata()
    dfhack.filesystem.mkdir_recursive(TMP_DIR)
    dfhack.with_finalize(
        function()
            os.remove(INFO_PATH)
            dfhack.filesystem.rmdir(TMP_DIR)
        end,
        function()
            for _, prefix in ipairs{'', '\xEF\xBB\xBF'} do
                local f = assert(io.open(INFO_PATH, 'wb'))
                f:write(prefix .. '[ID:test_mod]\r\n[NUMERIC_VERSION:12]\r\n[NAME:Test]\r\n')
                f:close()
                expect.table_eq({ID='test_mod', NUMERIC_VERSION='12'},
                    sm.get_mod_info_metadata(TMP_DIR, {'ID', 'NUMERIC_VERSION'}),
                    ('info.txt with prefix %q'):format(prefix))
            end
        end)
end
