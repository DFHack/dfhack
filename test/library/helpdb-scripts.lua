-- reads real script files from disk (test/library/helpdb.lua mocks the filesystem)
config.target = 'core'

local helpdb = require('helpdb')

local TMP_DIR = dfhack.getConfigPath() .. '/tmp-helpdb-test'
local BOM = '\xEF\xBB\xBF'
local DOC = '--[====[\n%s\n====\n\nTags: dev\n\nShort help from doc block.\n]====]\n'

-- script name -> {file contents, expected short help}
local SCRIPTS = {
    ['tmp-helpdb-bom'] = {BOM .. '-- Short help from first line\n' .. DOC, 'Short help from first line.'},
    ['tmp-helpdb-doc'] = {DOC, 'Short help from doc block.'},
    ['tmp-helpdb-bom-doc'] = {BOM .. DOC, 'Short help from doc block.'},
    ['tmp-helpdb-annot'] = {'--@ module = true\n' .. DOC, 'Short help from doc block.'},
    ['tmp-helpdb-bom-annot'] = {BOM .. '--@ module = true\n' .. DOC, 'Short help from doc block.'},
    ['tmp-helpdb-luals'] = {'---@diagnostic disable: missing-fields\n' .. DOC, 'Short help from doc block.'},
    -- '-- @' with a space is a description, not an annotation
    ['tmp-helpdb-at-desc'] = {"-- @user's tool for things\n" .. DOC, "@user's tool for things."},
    ['tmp-helpdb-annot-desc'] = {BOM .. '--@ module = true\n---@diagnostic disable: x\n-- Short help from first line\n' .. DOC, 'Short help from first line.'},
    -- io.lines keeps the CR of a CRLF line outside Windows
    ['tmp-helpdb-crlf-doc'] = {(DOC:gsub('\n', '\r\n')), 'Short help from doc block.'},
    ['tmp-helpdb-crlf'] = {(('-- Short help from first line\n' .. DOC):gsub('\n', '\r\n')), 'Short help from first line.'},
}

function test.script_short_help()
    dfhack.filesystem.mkdir_recursive(TMP_DIR)
    dfhack.with_finalize(
        function()
            dfhack.internal.removeScriptPath(TMP_DIR)
            helpdb.refresh()
            -- helpdb stops reading at the end of the help block; close those files so Windows can delete them
            collectgarbage()
            for name in pairs(SCRIPTS) do os.remove(TMP_DIR .. '/' .. name .. '.lua') end
            dfhack.filesystem.rmdir(TMP_DIR)
        end,
        function()
            for name, data in pairs(SCRIPTS) do
                local f = assert(io.open(TMP_DIR .. '/' .. name .. '.lua', 'wb'))
                f:write(data[1]:format(name))
                f:close()
            end
            dfhack.internal.addScriptPath(TMP_DIR)
            helpdb.refresh()
            for name, data in pairs(SCRIPTS) do
                expect.true_(helpdb.is_entry(name), name)
                if helpdb.is_entry(name) then
                    expect.eq(data[2], helpdb.get_entry_short_help(name), name)
                    expect.true_(helpdb.get_entry_tags(name).dev, name)
                    expect.true_(helpdb.get_entry_long_help(name):find('Short help from doc block.', 1, true), name)
                end
            end
        end)
end
