-- WirePlumber
--
-- SPDX-License-Identifier: MIT
--
-- Connect a pair of dedicated mono streams to the active IP call profile.
-- The streams can outlive profile changes. Never use the desktop default.

local args = ...

args = args and args:parse ()
local putils = require ("profile-utils")
local mm = Plugin.find ("modem-manager")
local audio = Plugin.find ("voice-call-audio")
local log = Log.open_topic ("s-voice-call-links")

-- Applied to the mono downlink only. No amplification or change to the
-- physical sink, the microphone or the default desktop route.
local levels = args and args.levels
local gains = {}
if not mm or not audio or type (levels) ~= "table" or #levels < 2 or
    #levels ~= audio["ip-volume-steps"] or levels[#levels] ~= 0 then
  log:warning ("Missing call controller or invalid IP volume curve")
  return
end
for i, db in ipairs (levels) do
  if type (db) ~= "number" or not (db <= 0) or
      (i > 1 and not (db > levels[i - 1])) then
    log:warning ("Invalid IP volume curve")
    return
  end
  gains[i - 1] = 10 ^ (db / 20)
end
local endpoints = {}
local function add_endpoint (name, role, route)
  if type (name) ~= "string" or name == "" or endpoints[name] then
    return false
  end
  endpoints[name] = { role = role, route = route }
  return true
end
local function add_optional_route (route)
  local playback, capture = args[route .. "Playback"], args[route .. "Capture"]
  if playback == nil and capture == nil then return true end
  return add_endpoint (playback, "playback", route) and
      add_endpoint (capture, "capture", route)
end
if not add_endpoint (args.sink, "sink") or not add_endpoint (args.source, "source") or
    not add_endpoint (args.playback, "playback", "primary") or
    not add_endpoint (args.capture, "capture", "primary") or
    not add_optional_route ("speaker") or not add_optional_route ("headset") then
  log:warning ("Missing or ambiguous IP call endpoints")
  return
end

local names = {}
for name in pairs (endpoints) do table.insert (names, name) end
local nodes = ObjectManager {
  Interest {
    type = "node",
    Constraint { "node.name", "c", table.unpack (names) },
  },
}
local ports = ObjectManager { Interest { type = "port" } }
local links = ObjectManager { Interest { type = "link" } }
local function find_ports (route)
  local roles, ids, result, sink = {}, {}, {}
  for node in nodes:iterate () do
    local endpoint = endpoints[node.properties["node.name"]]
    -- Require the old profile to disappear before connecting its
    -- replacement. A pair of ports from different routes is unusable.
    if not endpoint or (endpoint.route and endpoint.route ~= route) then return end
    local role = endpoint.role
    if ids[role] then return end
    if role == "sink" then sink = node end
    ids[role] = node["bound-id"]
    roles[ids[role]] = role
  end
  local channels = {
    sink = { out_MONO = "downlink" },
    source = { in_MONO = "uplink" },
    playback = { in_FL = "left", in_FR = "right" },
    capture = { out_MONO = "mic" },
  }
  for port in ports:iterate () do
    local p = port.properties
    local role = roles[tonumber (p["node.id"])]
    if role and p["audio.channel"] and p["port.direction"] then
      local key = channels[role][p["port.direction"] .. "_" .. p["audio.channel"]]
      if key then
        if result[key] then return end
        result[key] = port["bound-id"]
      end
    end
  end
  if result.downlink and result.uplink and result.left and result.right and result.mic then
    return result, sink
  end
end

local function monitor (node)
  if (node:get_active_features () & Feature.PipewireObject.PARAM_PROPS) == 0 then
    return
  end
  for param in node:iterate_params ("Props") do
    local props = param:parse ().properties
    local volumes = props and props.monitorVolumes
    if type (volumes) == "table" and #volumes == 1 and
        type (volumes[1]) == "number" and volumes[1] >= 0 and volumes[1] <= 1 and
        type (props.monitorMute) == "boolean" then
      return volumes[1], props.monitorMute
    end
  end
end

local function set_monitor (node, gain, muted)
  node:set_param ("Props", Pod.Object {
    "Spa:Pod:Object:Param:Props", "Props",
    monitorVolumes = Pod.Array { "Spa:Float", gain },
    monitorMute = muted,
  })
end

local current, failed, restoring, update

local function report (group, state)
  if group.serial then
    audio:call ("report-ip-capture", group.serial, state)
  end
end

local function clear ()
  local old = current
  current = nil
  if not old then return end
  if old.timeout then old.timeout:destroy () end
  if old.check then old.check:destroy () end
  report (old, -1)
  if old.capture then old.capture:deactivate (Features.ALL) end
  for _, link in pairs (old.links) do
    link:deactivate (Features.ALL)
  end

  -- A disappearing device may no longer be writable. Never restore by
  -- name, as a new device may already have taken over that name.
  if old.written and (old.sink:get_active_features () & Feature.Proxy.BOUND) ~= 0 then
    restoring = true
    set_monitor (old.sink, old.gain, old.muted)
    Core.sync (function ()
      restoring = false
      update ()
    end)
  end
end

local function fail (reason)
  failed = true
  clear ()
  log:warning ("Could not establish the IP call audio path: " .. reason)
end

-- Only acknowledge the actual graph. A request to remove a link can be
-- queued while the previous proxy is still visible to other clients.
local function verify (group)
  if current ~= group or not group.serial then return end
  local p, count = group.ports, 0
  local expected = { [p.left] = group.links[1], [p.right] = group.links[2],
                     [p.uplink] = group.capture }
  for link in links:iterate () do
    local port = tonumber (link.properties["link.input.port"])
    if port == p.left or port == p.right or port == p.uplink then
      local owned = expected[port]
      if not owned or (owned:get_active_features () & Feature.Proxy.BOUND) == 0
          or owned["bound-id"] ~= link["bound-id"] then
        if not group.check then fail ("unexpected link") end
        return
      end
      count = count + 1
    end
  end
  if count ~= (group.capture and 3 or 2) then
    if not group.check then fail ("link disappeared") end
    return
  end
  if group.check then
    group.check:destroy ()
    group.check = nil
    report (group, group.capture and 1 or 0)
  end
end

local function link_ports (group, output, input)
  local link = Link ("link-factory", {
    ["link.output.port"] = output,
    ["link.input.port"] = input,
    ["object.linger"] = false,
  })
  if not link then return end
  link:activate (Features.ALL, function (_, err)
    if current ~= group then return end
    if err and (input ~= group.ports.uplink or group.capture == link) then
      fail ("link activation")
    else
      verify (group)
    end
  end)
  return link
end

local function connect_ports (group)
  local p = group.ports
  local serial = audio["ip-capture-serial"]
  if group.serial == serial then return end
  group.serial = serial
  if group.check then group.check:destroy () end
  group.check = Core.timeout_add (500, function ()
    group.check = nil
    if current == group then fail ("link verification timed out") end
    return false
  end)
  if #group.links == 0 then
    group.links[1] = link_ports (group, p.downlink, p.left)
    group.links[2] = link_ports (group, p.downlink, p.right)
    if not group.links[1] or not group.links[2] then return fail ("playback link creation") end
  end
  -- The virtual source remains clocked and delivers silence when the
  -- physical microphone is disconnected. Keep both playback links.
  if audio["ip-capture-enabled"] then
    if not group.capture then
      group.capture = link_ports (group, p.mic, p.uplink)
      if not group.capture then return fail ("microphone link creation") end
    end
  elseif group.capture then
    local old = group.capture
    group.capture = nil
    old:deactivate (Features.ALL)
  end
  Core.sync (function () verify (group) end)
end

-- Initial playback and capture wait for a readback. Later volume changes
-- keep the same links, but any unconfirmed write closes both directions.
local function apply (group, gain, muted)
  local volume, mute = monitor (group.sink)
  if not volume then return fail ("monitor properties") end
  if math.abs (volume - gain) < 0.000001 and mute == muted and
      (not group.timeout or (group.target == gain and group.mute == muted)) then
    if group.timeout then
      group.timeout:destroy ()
      group.timeout = nil
    end
    group.target, group.mute = gain, muted
    connect_ports (group)
    return
  end
  if group.target == gain and group.mute == muted then
    if not group.timeout then fail ("unexpected monitor gain") end
    return
  end
  group.target, group.mute, group.written = gain, muted, true
  if group.timeout then group.timeout:destroy () end
  group.timeout = Core.timeout_add (250, function ()
    group.timeout = nil
    if current == group then fail ("monitor timeout") end
    return false
  end)
  set_monitor (group.sink, gain, muted)
  Core.sync (function ()
    if current == group then update () end
  end)
end

update = function ()
  local level, muted = audio["ip-volume-level"], audio["ip-volume-muted"]
  local route = putils.ipVoiceCallRoute (audio)
  if not mm["voice-call-in-progress"] or mm["voice-call-audio-path"] ~= "ip" or
      not route or not audio["ip-volume-ready"] or not gains[level] or
      type (muted) ~= "boolean" then
    failed = false
    return clear ()
  end
  if failed or restoring then return end
  local target, sink = find_ports (route)
  if not target then return clear () end
  if current then
    for name, id in pairs (target) do
      if current.ports[name] ~= id or current.sink ~= sink then
        clear ()
        if restoring then return end
        break
      end
    end
  end
  if not current then
    local gain, mute = monitor (sink)
    if not gain then return end
    current = { sink = sink, gain = gain, muted = mute, ports = target, links = {},
                route = route }
  end
  apply (current, gains[level], muted)
end

nodes:connect ("object-added", function (_, node)
  if node.properties["node.name"] == args.sink then
    node:connect ("params-changed", function (_, id)
      if id == "Props" then update () end
    end)
  end
end)
audio:connect ("notify::ip-volume-level", update)
audio:connect ("notify::ip-volume-muted", update)
audio:connect ("notify::ip-volume-ready", update)
audio:connect ("notify::ip-capture-serial", function ()
  if not current or current.route ~= putils.ipVoiceCallRoute (audio) then
    failed = false
    clear ()
    update ()
  elseif #current.links > 0 then
    connect_ports (current)
  end
end)
links:connect ("objects-changed", function ()
  local group = current
  if group then
    -- Removing a device can withdraw its links before its ports. Give
    -- the port manager the same registry snapshot before comparing IDs.
    Core.sync (function () verify (group) end)
  end
end)
mm:connect ("notify::voice-call-in-progress", update)
mm:connect ("notify::voice-call-audio-path", update)
nodes:connect ("objects-changed", update)
ports:connect ("objects-changed", update)
links:activate ()
nodes:activate ()
ports:activate ()
