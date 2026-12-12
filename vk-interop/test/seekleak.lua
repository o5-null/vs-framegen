-- seekleak.lua —— 定时 seek 压测：用于观察「拖动进度条」造成的显存/句柄增长。
-- 参数（--script-opts=seekleak-n=8,seekleak-interval=1.2,seekleak-warm=10）：
--   n        总共 seek 次数
--   interval 两次 seek 之间的秒数
--   warm     开始前等待秒数（等第一条滤镜链建好）
--   tail     最后一次 seek 后停留秒数再退出
local name = mp.get_script_name()
if tonumber(mp.get_opt("warm")) then mp.msg.info("opts warm=" .. tostring(mp.get_opt("warm"))) end

local function opt(key, def)
    -- mp.get_opt 是脚本选项的官方入口（--script-opts=seekleak-n=8 或 script-opts/seekleak.conf）
    -- 两种键名都认：带脚本名前缀的（--script-opts=seekleak-n=8）和不带的（--script-opts=n=8）。
    local n = tonumber(mp.get_opt(name .. "-" .. key) or "") or
              tonumber(mp.get_opt(key) or "")
    return n or def
end

local N = opt("n", 8)
local interval = opt("interval", 1.2)
local warm = opt("warm", 10)
local tail = opt("tail", 4)

local i = 0

local function duration()
    local d = mp.get_property_number("duration")
    if not d or d <= 0 then
        return 60
    end
    return d
end

mp.msg.info(string.format("seekleak: n=%d interval=%.2f warm=%.1f", N, interval, warm))

mp.add_timeout(warm, function()
    local timer
    timer = mp.add_periodic_timer(interval, function()
        i = i + 1
        local d = duration()
        -- 伪随机但可复现的落点，避开片头/片尾（短片也要落在片内：d 小时跨度至少 1 s）
        local span = math.max(1, math.floor(d - 2))
        local tgt = ((i * 89) % span) + 1
        if tgt > d - 0.2 then tgt = d - 0.2 end
        -- 局部变量不能叫 target：mpv 的 Lua 里有同名的全局函数，遮蔽后 seek 命令静默失效。
        mp.commandv("seek", string.format("%.2f", tgt), "absolute", "exact")
        mp.msg.info(string.format("seekleak: seek #%d -> %.2f (t=%s, idle=%s, eof=%s)",
            i, tgt, tostring(mp.get_property_number("time-pos")),
            tostring(mp.get_property("idle-active")), tostring(mp.get_property("eof-reached"))))
        if i >= N then
            timer:kill()
            mp.msg.info("seekleak: done")
            mp.add_timeout(tail, function()
                mp.commandv("quit")
            end)
        end
    end)
end)
