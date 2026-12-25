-- WirePlumber
--
-- SPDX-License-Identifier: MIT
--
-- Route a selected duplex Communication pair to the active UCM call PCMs.
-- Keep application volume, mute and targets independent of the call slider.

local putils = require ("profile-utils")
local communication = require ("communication")
local log = Log.open_topic ("s-voice-call-links")
local audio, pair
local gains = {}

local function load_curve ()
  gains = {}
  if audio["device-id"] == 0 then return end
  local levels = {}
  for step in (audio["ip-volume-levels"] or ""):gmatch ("%S+") do
    local db = tonumber (step)
    if not db or not (db <= 0) or (#levels > 0 and db <= levels[#levels]) then
      return
    end
    table.insert (levels, db)
  end
  if #levels < 2 or #levels ~= audio["ip-volume-steps"] or levels[#levels] ~= 0 then
    return
  end
  for i, db in ipairs (levels) do gains[i - 1] = 10 ^ (db / 20) end
end

local nodes = ObjectManager {
  Interest {
    type = "node",
    Constraint { "node.voice-call.route", "+", type = "pw" },
  },
}
local ports = ObjectManager { Interest { type = "port" } }
local links = ObjectManager { Interest { type = "link" } }

local function find_ports (route)
  if not pair then return end
  local roles, ids, sink = {}, {}
  local function add (node, role)
    if not node or (node:get_active_features () & Feature.Proxy.BOUND) == 0 then
      return false
    end
    local id = node["bound-id"]
    if ids[role] or roles[id] then return false end
    roles[id], ids[role] = role, id
    return true
  end
  if not add (pair.playback, "downlink") or not add (pair.capture, "uplink") then
    return
  end
  for node in nodes:iterate () do
    local endpoint = putils.ipVoiceCallEndpoint (node.properties, audio["device-id"])
    if endpoint then
      -- Wait for the old profile to disappear before connecting its replacement.
      if endpoint.route ~= route or not add (node, endpoint.role) then return end
      if endpoint.role == "playback" then sink = node end
    end
  end
  if not ids.playback or not ids.capture then return end

  local direction = { downlink = "out", uplink = "in", playback = "in", capture = "out" }
  local channels = { downlink = {}, uplink = {}, playback = {}, capture = {} }
  for port in ports:iterate () do
    local p = port.properties
    local role = roles[tonumber (p["node.id"])]
    if role and p["audio.channel"] and p["port.direction"] == direction[role] then
      local map, channel = channels[role], p["audio.channel"]
      if map[channel] then return end
      map[channel] = port["bound-id"]
    end
  end
  return putils.ipVoiceCallPorts (channels), sink
end

-- UCM sets the analog reference gain. Apply only attenuation to the private
-- stereo output. Read both channels back before permitting either direction.
local function output (node)
  if (node:get_active_features () & Feature.PipewireObject.PARAM_PROPS) == 0 then return end
  for param in node:iterate_params ("Props") do
    local props = param:parse ().properties
    local v = props and props.channelVolumes
    if type (v) == "table" and #v == 2 and type (v[1]) == "number" and
        type (v[2]) == "number" and v[1] >= 0 and v[2] >= 0 and
        type (props.mute) == "boolean" then
      return v, props.mute
    end
  end
end

local function set_output (node, volumes, muted)
  node:set_param ("Props", Pod.Object {
    "Spa:Pod:Object:Param:Props", "Props",
    channelVolumes = Pod.Array { "Spa:Float", volumes[1], volumes[2] },
    mute = muted,
  })
end

local current, failed, restoring, pending, update, fail

local function report (group, state)
  if group.serial then
    audio:call ("report-ip-capture", group.serial, state)
  end
end

local function cancel_wait ()
  if pending then pending:destroy () end
  pending = nil
end

local function clear ()
  local old = current
  current = nil
  if not old then return end
  restoring = old
  if old.timeout then old.timeout:destroy () end
  if old.check then old.check:destroy () end
  report (old, -1)
  for _, link in pairs (old.links) do
    link:deactivate (Features.ALL)
  end

  -- The server can acknowledge a sync before an adapter's new Props have
  -- reached us. A waiting pair must not save the previous call's gain as its
  -- own baseline or link before the restore actually takes effect.
  if old.written and (old.sink:get_active_features () & Feature.Proxy.BOUND) ~= 0 then
    set_output (old.sink, old.volumes, old.muted)
  end
  old.restore_timeout = Core.timeout_add (500, function ()
    if restoring == old then
      restoring = nil
      if pair then fail ("output restore timeout") end
    end
    return false
  end)
  Core.sync (function ()
    old.synced = true
    update ()
  end)
end

local function restored ()
  local old = restoring
  if not old.synced then return false end
  if old.written and (old.sink:get_active_features () & Feature.Proxy.BOUND) ~= 0 then
    local v, muted = output (old.sink)
    if not v or muted ~= old.muted or
        math.abs (v[1] - old.volumes[1]) > 0.000001 or
        math.abs (v[2] - old.volumes[2]) > 0.000001 then
      return false
    end
  end
  old.restore_timeout:destroy ()
  restoring = nil
  return true
end

fail = function (reason)
  failed = true
  cancel_wait ()
  clear ()
  audio:call ("set-communication", false, false)
  log:warning ("Could not establish the IP call audio path: " .. reason)
end

local function touches_call (ports, link)
  local source = tonumber (link.properties["link.output.port"])
  local target = tonumber (link.properties["link.input.port"])
  return (source and (source == ports.down_left or source == ports.down_right or
      source == ports.mic)) or (target and (target == ports.left or
      target == ports.right or target == ports.up_left or target == ports.up_right))
end

-- A request to remove a link can be queued while other clients still see
-- the proxy. Acknowledge capture only after verifying the actual graph.
local function verify (group)
  if current ~= group or not group.serial then return end
  local count = 0
  for link in links:iterate () do
    if touches_call (group.ports, link) then
      local port = tonumber (link.properties["link.input.port"])
      local owned = group.links[port]
      if not owned or (owned:get_active_features () & Feature.Proxy.BOUND) == 0
          or owned["bound-id"] ~= link["bound-id"] then
        if not group.check then fail ("unexpected link") end
        return
      end
      count = count + 1
    end
  end
  if count ~= group.count then
    if not group.check then fail ("link disappeared") end
    return
  end
  if group.check then
    group.check:destroy ()
    group.check = nil
    report (group, group.capture and 1 or 0)
  end
end

local function connect_ports (group)
  local serial = audio["ip-capture-serial"]
  if group.serial == serial then return end
  group.serial = serial
  if group.check then group.check:destroy () end
  group.check = Core.timeout_add (500, function ()
    group.check = nil
    if current == group then fail ("link verification timed out") end
    return false
  end)

  local p = group.ports
  local wanted = { [p.left] = p.down_left, [p.right] = p.down_right }
  group.capture = audio["ip-capture-enabled"]
  if group.capture then
    wanted[p.up_left] = p.mic
    if p.up_right then wanted[p.up_right] = p.mic end
  end
  -- Muting removes every microphone link while retaining downlink.
  for input, link in pairs (group.links) do
    if not wanted[input] then
      group.links[input] = nil
      link:deactivate (Features.ALL)
    end
  end
  group.count = 0
  for input in pairs (wanted) do group.count = group.count + 1 end
  for input, from in pairs (wanted) do
    if not group.links[input] then
      local link = Link ("link-factory", {
        ["link.output.port"] = from,
        ["link.input.port"] = input,
        ["object.linger"] = false,
      })
      if not link then return fail ("link creation") end
      group.links[input] = link
      link:activate (Features.ALL, function (_, err)
        if current ~= group or group.links[input] ~= link then return end
        if err then return fail ("link activation") end
        verify (group)
      end)
    end
  end
  Core.sync (function () verify (group) end)
end

local function apply (group, gain, muted)
  local v, mute = output (group.sink)
  if not v then return fail ("output properties") end
  if math.abs (v[1] - gain) < 0.000001 and math.abs (v[2] - gain) < 0.000001 and
      mute == muted and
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
    if not group.timeout then fail ("unexpected output gain") end
    return
  end
  group.target, group.mute, group.written = gain, muted, true
  if group.timeout then group.timeout:destroy () end
  group.timeout = Core.timeout_add (250, function ()
    group.timeout = nil
    if current == group then fail ("output gain timeout") end
    return false
  end)
  set_output (group.sink, { gain, gain }, muted)
  Core.sync (function ()
    if current == group then update () end
  end)
end

update = function ()
  if restoring and not restored () then return end
  local level, muted = audio["ip-volume-level"], audio["ip-volume-muted"]
  local route = putils.ipVoiceCallRoute (audio)
  if not pair or not audio["ip-active"] or not route or failed then
    cancel_wait ()
    return clear ()
  end
  local target, sink = find_ports (route)
  if not target or not audio["ip-volume-ready"] or not gains[level] or
      type (muted) ~= "boolean" or not output (sink) then
    clear ()
    if not pending then
      pending = Core.timeout_add (3000, function ()
        pending = nil
        fail ("missing ports or volume controls")
        return false
      end)
    end
    return
  end
  cancel_wait ()
  if current then
    for name, id in pairs (target) do
      if current.ports[name] ~= id or current.sink ~= sink then return clear () end
    end
    if current.ports.up_right ~= target.up_right then return clear () end
  else
    for link in links:iterate () do
      if touches_call (target, link) then return fail ("ports already in use") end
    end
    local v, mute = output (sink)
    current = { sink = sink, volumes = v, muted = mute, ports = target,
                links = {}, route = route }
  end
  apply (current, gains[level], muted)
end

local function select_pair (next_pair)
  if pair and next_pair and pair.playback == next_pair.playback and
      pair.capture == next_pair.capture then return end
  cancel_wait ()
  clear ()
  if pair then audio:call ("set-communication", false, false) end
  pair, failed = next_pair, false
  if pair then
    audio:call ("set-communication", true, pair.observed == true)
  end
  update ()
end

local watching = false
local function watch_graph ()
  if watching or audio["device-id"] == 0 or audio["ip-volume-steps"] == 0 then return end
  watching = true
  links:activate ()
  nodes:activate ()
  ports:activate ()
end

local function start (controller)
  audio = controller
  nodes:connect ("object-added", function (_, node)
    node:connect ("params-changed", function (_, id)
      if id == "Props" then update () end
    end)
  end)
  audio:connect ("notify::ip-active", update)
  audio:connect ("notify::ip-volume-level", update)
  audio:connect ("notify::ip-volume-muted", update)
  audio:connect ("notify::ip-volume-ready", update)
  audio:connect ("notify::device-id", function ()
    clear ()
    load_curve ()
    watch_graph ()
    update ()
  end)
  audio:connect ("notify::ip-capture-serial", function ()
    if not current or current.route ~= putils.ipVoiceCallRoute (audio) then
      clear ()
      update ()
    elseif current.serial then
      connect_ports (current)
    end
  end)
  links:connect ("objects-changed", function ()
    local group = current
    if group then Core.sync (function () verify (group) end) end
  end)
  nodes:connect ("objects-changed", update)
  ports:connect ("objects-changed", update)
  load_curve ()
  watch_graph ()
  communication.start (audio, select_pair)
end

return { start = start }
