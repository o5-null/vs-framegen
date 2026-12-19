-- seek 测量：file-loaded 后 3 秒采样；4 秒 seek 回去；8 秒 seek 远点；12 秒退出（由外参控制）
local function cmd(s) mp.commandv("osd-msg", s) end
local seq = os.getenv("SEEK_SEQ") or "4:-1|8:-1"
mp.register_event("file-loaded", function()
  local items = {}
  for part in seq:gmatch("[^|]+") do
    local t, d = part:match("^([%d%.]+):(.*)$")
    if t then table.insert(items, {tonumber(t), d}) end
  end
  local done = 0
  for _, it in ipairs(items) do
    mp.add_timeout(it[1], function()
      if it[2] == "back" then
        local cur = mp.get_property_number("time-pos") or 0
        mp.commandv("seek", math.max(0, cur - 1.5), "absolute")
      elseif it[2] == "far" then
        mp.commandv("seek", 30, "absolute")
      elseif it[2] == "quit" then
        mp.commandv("quit")
      end
    end)
  end
end)
