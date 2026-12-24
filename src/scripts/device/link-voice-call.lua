-- WirePlumber
--
-- SPDX-License-Identifier: MIT
--
-- Connect a pair of dedicated mono streams to the active IP call profile.
-- The streams can outlive profile changes. Never use the desktop default.

local args = ...

args = args and args:parse ()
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
for _, role in ipairs ({"playback", "capture", "sink", "source"}) do
  local name = args[role]
  if type (name) ~= "string" or name == "" or endpoints[name] then
    log:warning ("Missing or ambiguous IP call endpoints")
    return
  end
  endpoints[name] = role
end

local nodes = ObjectManager {
  Interest {
    type = "node",
    Constraint { "node.name", "c", args.playback, args.capture, args.sink, args.source },
  },
}
local ports = ObjectManager { Interest { type = "port" } }
local function find_ports ()
  local roles, ids, result, sink = {}, {}, {}
  for node in nodes:iterate () do
    local role = endpoints[node.properties["node.name"]]
    if not role or ids[role] then return end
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

local function clear ()
  local old = current
  current = nil
  if not old then return end
  if old.timeout then old.timeout:destroy () end
  for _, link in ipairs (old.links) do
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

local function fail ()
  failed = true
  clear ()
  log:warning ("Could not establish the IP call audio path")
end

local function connect_ports (group)
  local p = group.ports
  for _, pair in ipairs ({{p.downlink, p.left},
                           {p.downlink, p.right},
                           {p.mic, p.uplink}}) do
    if current ~= group then return end
    local link = Link ("link-factory", {
      ["link.output.port"] = pair[1],
      ["link.input.port"] = pair[2],
      ["object.linger"] = false,
    })
    if not link then
      fail ()
      return
    end
    table.insert (group.links, link)
    link:activate (Features.ALL, function (_, err)
      if err and current == group then
        fail ()
      end
    end)
  end
end

-- Initial playback and capture wait for a readback. Later volume changes
-- keep the same links, but any unconfirmed write closes both directions.
local function apply (group, gain, muted)
  local volume, mute = monitor (group.sink)
  if not volume then return fail () end
  if math.abs (volume - gain) < 0.000001 and mute == muted and
      (not group.timeout or (group.target == gain and group.mute == muted)) then
    if group.timeout then
      group.timeout:destroy ()
      group.timeout = nil
    end
    group.target, group.mute = gain, muted
    if #group.links == 0 then connect_ports (group) end
    return
  end
  if group.target == gain and group.mute == muted then
    if not group.timeout then fail () end
    return
  end
  group.target, group.mute, group.written = gain, muted, true
  if group.timeout then group.timeout:destroy () end
  group.timeout = Core.timeout_add (250, function ()
    group.timeout = nil
    if current == group then fail () end
    return false
  end)
  set_monitor (group.sink, gain, muted)
  Core.sync (function ()
    if current == group then update () end
  end)
end

update = function ()
  local level, muted = audio["ip-volume-level"], audio["ip-volume-muted"]
  if not mm["voice-call-in-progress"] or mm["voice-call-audio-path"] ~= "ip" or
      not audio["ip-volume-ready"] or not gains[level] or type (muted) ~= "boolean" then
    failed = false
    return clear ()
  end
  if failed or restoring then return end
  local target, sink = find_ports ()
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
    current = { sink = sink, gain = gain, muted = mute, ports = target, links = {} }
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
mm:connect ("notify::voice-call-in-progress", update)
mm:connect ("notify::voice-call-audio-path", update)
nodes:connect ("objects-changed", update)
ports:connect ("objects-changed", update)
nodes:activate ()
ports:activate ()
