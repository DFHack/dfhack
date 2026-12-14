config.target = 'core'
config.mode = 'title' -- DF draws no frames, so frees nothing, until a screen is up

local raws = df.global.enabler.textures.raws

function test.deleteHandle()
    local pixels = {}
    for i = 1, 8 * 12 do
        pixels[i] = 0xff0000ff
    end

    local ours = {} -- every texpos this test was given; it deletes them all

    for _ = 1, 20 do
        local handles, texposes = {}, {}
        for i = 1, 10 do
            handles[i] = dfhack.textures.createTile(pixels, 8, 12)
            texposes[i] = dfhack.textures.getTexposByHandle(handles[i])
            ours[texposes[i]] = true
            expect.lt(0, texposes[i])
            expect.true_(raws[texposes[i]], 'the texture should be in the raws')
        end

        dfhack.textures.deleteHandle(handles)
        for i = 1, 10 do
            expect.nil_(dfhack.textures.getTexposByHandle(handles[i]),
                'a deleted handle should be invalid at once')
        end
        dfhack.textures.deleteHandle(handles) -- a second delete does nothing

        -- until the frame frees them, the deleted textures keep their texpos
        local early = dfhack.textures.createTile(pixels, 8, 12)
        local early_texpos = dfhack.textures.getTexposByHandle(early)
        ours[early_texpos] = true
        for i = 1, 10 do
            expect.ne(texposes[i], early_texpos, 'a texpos should not be reused before it is freed')
        end
        dfhack.textures.deleteHandle(early)

        -- the textures are freed when DF next draws a frame; ask it to draw one.
        -- a time limit, not a frame limit: DF can run 1000+ frames without drawing,
        -- e.g. just after it starts
        local deadline = dfhack.getTickCount() + 10000
        repeat
            dfhack.screen.invalidate()
            delay()
        until not raws[texposes[10]] or dfhack.getTickCount() > deadline
        for i = 1, 10 do
            expect.false_(raws[texposes[i]], 'the texpos should be empty')
        end
        expect.false_(raws[early_texpos], 'the texpos should be empty')

        local size = #raws
        local again = dfhack.textures.createTile(pixels, 8, 12)
        expect.true_(ours[dfhack.textures.getTexposByHandle(again)],
            'a new texture should get a texpos this test emptied')
        expect.eq(size, #raws, 'the raws should not grow')
        dfhack.textures.deleteHandle(again)
    end
end
