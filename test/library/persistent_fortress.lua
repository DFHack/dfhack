config.target = 'core'
config.mode = 'fortress'

function test.save_site_data_in_fort()
    -- with a site loaded, saving still works
    dfhack.persistent.saveSiteDataString('test/fort', 'x')
    expect.eq('x', dfhack.persistent.getSiteDataString('test/fort'))
    dfhack.persistent.deleteSiteData('test/fort')
end

function test.save_site_data_in_arena()
    -- the arena has a world but no site: in a fort, the game type alone makes that so
    mock.patch(df.global, 'gametype', df.game_type.DWARF_ARENA, function()
        expect.false_(dfhack.isSiteLoaded())
        dfhack.persistent.saveSiteDataString('test/arena', 'x')
    end)
    expect.nil_(dfhack.persistent.getSiteDataString('test/arena'))
    dfhack.persistent.deleteSiteData('test/arena') -- in case the save landed in the fort
end
