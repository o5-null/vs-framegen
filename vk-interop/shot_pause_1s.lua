-- 暂停时截一张 VO 输出后退出；1 秒延迟在首帧就绪和计时噪声之间取平衡
mp.register_event("playback-restart", function()
    mp.add_timeout(1.0, function()
        mp.commandv("screenshot", "video")
        mp.add_timeout(0.2, function() mp.command("quit") end)
    end)
end)
