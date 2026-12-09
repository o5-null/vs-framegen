-- 暂停在固定位置时截一张 VO 输出后退出；等久一点，给 GPU 路径留出首帧时间
mp.register_event("playback-restart", function()
    mp.add_timeout(3.0, function()
        mp.commandv("screenshot", "video")
        mp.add_timeout(0.2, function() mp.command("quit") end)
    end)
end)
