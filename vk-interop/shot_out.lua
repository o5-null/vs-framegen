-- 在固定时间点截 VO 输出后退出；路径由 --script-opts=out=... 传入
local out = mp.get_opt("out") or "shot.png"
local done = false
local function shot()
    if done then return end
    done = true
    mp.msg.warn("shot -> " .. out)
    local ok, err = pcall(function()
        mp.commandv("screenshot-to-file", out, "video")
    end)
    mp.msg.warn("screenshot ok=" .. tostring(ok) .. " err=" .. tostring(err))
    mp.add_timeout(0.3, function() mp.command("quit") end)
end
mp.register_event("file-loaded", function() mp.add_timeout(0.8, shot) end)
mp.register_event("playback-restart", function() mp.add_timeout(0.2, shot) end)
