-- WirePlumber
--
-- SPDX-License-Identifier: MIT

local communication = require ("communication")
local audio = { ["device-id"] = 4, ["ip-volume-steps"] = 7 }
local function stream (client, direction, group)
  return { properties = {
    ["media.class"] = "Stream/" .. direction .. "/Audio",
    ["media.role"] = "Communication",
    ["client.id"] = client,
    ["node.group"] = group,
    ["node.autoconnect"] = "true",
  } }
end
local function reserved (props, card, metadata)
  return communication.reserve (props, card, metadata, 19, "main")
end

local function ordinary () return stream ("25", "Output").properties end
assert (reserved (ordinary (), audio))
assert (not reserved (ordinary (), nil))
assert (not reserved (ordinary (), { ["device-id"] = 0 }))
assert (not reserved (ordinary (), { ["device-id"] = 1, ["ip-volume-steps"] = 0 }))
for key, value in pairs ({
    ["media.role"] = "Music", ["media.class"] = "Audio/Sink",
    ["target.stream"] = "explicit", ["stream.autoconnect"] = "false",
    ["target.object"] = "speakers", ["node.target"] = "41",
    ["node.link-group"] = "filter", ["stream.capture.sink"] = "true",
    ["node.virtual"] = "true", ["node.autoconnect"] = "false",
}) do
  local props = ordinary ()
  props[key] = value
  assert (not reserved (props, audio))
end
assert (not reserved (ordinary (), audio, { find = function () return "42" end }))
assert (not reserved (ordinary (), audio, { find = function (_, id, key)
  if id == 19 and key == "target.stream.main" then return "explicit" end
end }))
local late = ordinary ()
late["node.autoconnect"] = "false"
late["node.dont-fallback"] = "true"
assert (reserved (late, { ["device-id"] = 0 }))

local pick = communication.select
local out1, in1 = stream ("12", "Output"), stream ("12", "Input")
local out2, in2 = stream ("23", "Output"), stream ("23", "Input")
assert (not pick ({}))
assert (not pick ({ out1 }))
assert (not pick ({ out1, in2 }))
local pair = pick ({ in1, out1 })
assert (pair.playback == out1 and pair.capture == in1)
assert (not pick ({ out1, in1, out2, in2 }))
assert (pick ({ in2, out2, out1, in1 }, pair) == pair)
assert (not pick ({ in1, out1, stream ("12", "Input") }, pair))
out1.properties["node.group"] = "a"
assert (not pick ({ out1, in1 }))
in1.properties["node.group"] = "a"
assert (pick ({ in1, out1 }).capture == in1)
assert (not pick ({ out1, stream ("23", "Input", "a") }))
assert (not pick ({ out1, in1, stream ("12", "Output", "b"),
    stream ("12", "Input", "b") }))
