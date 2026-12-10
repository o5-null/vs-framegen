-- seekleak.lua —— 定时 seek 压测：用于观察「拖动进度条」造成的显存/句柄增长。
-- 参数（--script-opts=seekleak-n=8,seekleak-interval=1.2,seekleak-warm=10）：
--   n        总共 seek 次数
--   interval 两次 seek 之间的秒数
--   warm     开始前等待秒数（等第一条滤镜链建好）
--   tail     最后一次 seek 后停留秒数再退出
local name = mp.get_script_name()

local function opt(key, def)
    -- mp.get_opt 是脚本选项的官方入口（--script-opts=seekleak-n=8 或 script-opts/seekleak.conf）
    local n = tonumber(mp.get_opt(key) or "")
    return n or def
end

local N = opt("n", 8)
local interval = opt("interval", 1.2)
local warm = opt("warm", 10)
local tail = opt("tail", 4)

local i = 0

local function duration()
    local d = mp.get_property_number("duration")
    if not d or d < 20 then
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
        -- 伪随机但可复现的落点，避开片头/片尾
        local target = ((i * 89) % math.floor(d - 10)) + 5
        mp.commandv("seek", string.format("%.2f", target), "absolute", "exact")
        mp.msg.info(string.format("seekleak: seek #%d -> %.2f", i, target))
        if i >= N then
            timer:kill()
            mp.msg.info("seekleak: done")
            mp.add_timeout(tail, function()
                mp.commandv("quit")
            end)
        end
    end)
end)
