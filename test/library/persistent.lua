config.target = 'core'
config.mode = 'title' -- needs no site loaded

function test.save_site_data_without_site()
    -- nothing to save to, so saving is a no-op instead of an error
    dfhack.persistent.saveSiteDataString('test/no-site', 'x')
    dfhack.persistent.saveSiteData('test/no-site', {a=1})
    expect.nil_(dfhack.persistent.getSiteDataString('test/no-site'))
    -- bad arguments still raise
    expect.error_match('no key specified', function() dfhack.persistent.saveSiteDataString(nil, 'x') end)
    expect.error_match('no data string specified', function() dfhack.persistent.saveSiteDataString('test/no-site') end)
end
