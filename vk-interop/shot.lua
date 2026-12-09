-- 播放稳定后截一张 VO 输出，然后退出
mp.register_event("playback-restart", function()
    mp.add_timeout(1.0, function()
        mp.commandv("screenshot", "video")
        mp.add_timeout(0.3, function() mp.command("quit") end)
    end)
end)
