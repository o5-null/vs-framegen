-- Probe: dump output fps / frame timing every 3 s, to see whether the
-- VapourSynth output timing changes after playback starts (interpolation on).
local t0 = mp.get_time()
local function num(name)
  local v = mp.get_property_number(name)
  if v == nil then return -1 end
  return v
end
local function line(tag)
  mp.msg.warn(string.format(
    "[probe] %s t=%.2f vf=%s disp=%s vsync=%s time=%s dur=%s",
    tag, mp.get_time() - t0,
    tostring(num("estimated-vf-fps")), tostring(num("display-fps")),
    tostring(num("mistimed-frame-count")), tostring(num("time-pos")), tostring(num("duration"))))
end
for i = 1, 6 do
  mp.add_timeout(i * 3, function() line("t" .. i) end)
end
