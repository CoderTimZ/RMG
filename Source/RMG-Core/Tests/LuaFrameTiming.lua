-- Launch a game with --lua=<path to this script>. The first 120 VIs
-- exercise the initial chunk, input polls, both event phases and a pause.
local frame = emu.framecount()
assert(frame == 0, "Start this test with the game")
local phase = "body"

local start = event.onframestart(function()
    assert(phase == "body" and emu.framecount() == frame)
    phase = "running"
end)
local poll = event.oninputpoll(function()
    assert(phase == "running")
end)
local finish = event.onframeend(function()
    assert(phase == "running" and emu.framecount() == frame + 1)
    phase = "end"
end)

for i = 1, 120 do
    emu.frameadvance()
    assert(phase == "end" and emu.framecount() == i)
    phase, frame = "body", i
    if i == 20 then
        emu.yield()
        assert(phase == "body" and emu.framecount() == i)
    elseif i == 40 then
        client.pause()
        local paused = true
        for _ = 1, 8 do
            emu.yield()
            paused = paused and client.ispaused() and emu.framecount() == i and phase == "body"
        end
        client.unpause()
        assert(paused, "A pause advanced a frame or fired a frame event")
    end
end
event.unregisterbyid(start)
event.unregisterbyid(poll)
event.unregisterbyid(finish)
print("Lua frame timing passed", client.get_approx_framerate())
