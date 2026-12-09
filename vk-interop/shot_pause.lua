-- 暂停在固定位置时截一张 VO 输出后退出：取帧确定，适合逐字节比对
mp.register_event("playback-restart", function()
    mp.add_timeout(0.2, function()
        mp.commandv("screenshot", "video")
        mp.add_timeout(0.2, function() mp.command("quit") end)
    end)
end)
