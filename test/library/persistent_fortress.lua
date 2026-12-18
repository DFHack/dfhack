config.target = 'core'
config.mode = 'fortress'

function test.save_site_data_in_arena()
    -- the arena has a world but no site: in a fort, the game type alone makes that so
    mock.patch(df.global, 'gametype', df.game_type.DWARF_ARENA, function()
        expect.false_(dfhack.isSiteLoaded())
        dfhack.persistent.saveSiteDataString('test/arena', 'x')
    end)
    expect.nil_(dfhack.persistent.getSiteDataString('test/arena'))
    dfhack.persistent.deleteSiteData('test/arena') -- in case the save landed in the fort
end
