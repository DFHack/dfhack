config.target = 'core'

local function translate(first_name)
    local name = df.language_name:new()
    for i = 0, 6 do name.words[i] = -1 end
    name.has_name = true
    name.first_name = dfhack.utf2df(first_name)
    local out = dfhack.df2utf(dfhack.translation.translateName(name))
    name:delete()
    return out
end

function test.translateName_capitalizes_cp437_letters()
    expect.eq('Urist', translate('urist'))
    expect.eq('Édem', translate('édem'))
    expect.eq('Ölmok', translate('ölmok'))
    expect.eq('ëbir', translate('ëbir')) -- CP437 has no capital Ë, so DF keeps it
end
