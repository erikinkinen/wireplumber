-- WirePlumber
--
-- SPDX-License-Identifier: MIT
--
-- A managed call profile has one input and one output. Only link a complete
-- duplex conversation. Never use an application name to match its streams.

local cutils = require ("common-utils")
local communication = {}

local directions = {
  ["Stream/Output/Audio"] = "playback",
  ["Stream/Input/Audio"] = "capture",
}

local function ready (audio)
  return audio and audio["device-id"] > 0 and audio["ip-volume-steps"] > 0
end

-- Keep ownership in policy state, outside client-controlled properties.
local managed = {}

function communication.is_managed (stream)
  return managed[stream.id] ~= nil
end

function communication.reserve (props, audio, metadata, id, group)
  if not audio or props["media.role"] ~= "Communication" or
      not directions[props["media.class"]] or not props["client.id"] or
      props["target.stream"] or props["target.object"] or props["node.target"] or
      props["node.link-group"] or cutils.parseBool (props["stream.capture.sink"]) or
      cutils.parseBool (props["node.virtual"]) then
    return false
  end
  if metadata and (metadata:find (id, "target.object") or
      metadata:find (id, "target.node") or
      (group and metadata:find (id, "target.stream." .. group))) then
    return false
  end
  if cutils.parseBool (props["stream.autoconnect"] or props["node.autoconnect"]) then
    return ready (audio)
  end
  -- Manually linked streams may have another policy owner.
  return cutils.parseBool (props["stream.dont-fallback"] or props["node.dont-fallback"])
end

-- client.id is assigned by the server. An optional node.group separates
-- simultaneous conversations sharing the same client. Reject duplicate
-- directions within a group instead of relying on registry order.
function communication.select (nodes, current)
  local groups = {}
  for _, node in ipairs (nodes) do
    local props = node.properties
    local direction = directions[props["media.class"]]
    local client = props["client.id"]
    if direction and client and props["media.role"] == "Communication" then
      local key = client .. ":" .. (props["node.group"] or "")
      local group = groups[key] or {}
      if group[direction] then group.ambiguous = true end
      group[direction] = node
      groups[key] = group
    end
  end

  local selected, count = nil, 0
  for _, group in pairs (groups) do
    if group.playback and group.capture then
      if not group.ambiguous then
        if current and current.playback == group.playback and
            current.capture == group.capture then
          return current
        end
        selected = group
      end
      count = count + 1
    end
  end
  if count == 1 then return selected end
end

function communication.start (audio, callback)
  local current
  -- A session manager restart must not unmute an existing conversation.
  -- Snapshot nodes since the stream-added event can arrive later.
  local registry = ObjectManager {
    Interest {
      type = "node",
      Constraint { "media.class", "c", "Stream/Output/Audio", "Stream/Input/Audio" },
      Constraint { "media.role", "=", "Communication", type = "pw" },
    },
  }
  -- Keep it alive across async installation and later node withdrawals.
  communication.registry = registry
  local existing, initialized = {}, false
  local function serial (node)
    return node.properties["object.serial"]
  end
  local function update ()
    if not initialized then return end
    local nodes = {}
    for _, node in pairs (managed) do
      if (node:get_active_features () & Feature.Proxy.BOUND) ~= 0 then
        table.insert (nodes, node)
      end
    end
    local pair = ready (audio) and communication.select (nodes, current) or nil
    if pair ~= current then
      if current then
        current = nil
        callback (nil)
      end
      if pair then
        local out_id, in_id = serial (pair.playback), serial (pair.capture)
        pair.observed = out_id and in_id and not existing[out_id] and not existing[in_id]
        current = pair
        callback (pair)
      end
    end
    -- Streams that have already participated in another selection or an
    -- ambiguous match need an explicit unmute if selected later.
    if current or #nodes > 1 then
      for _, node in ipairs (nodes) do
        if serial (node) then existing[serial (node)] = true end
      end
    end
  end
  registry:connect ("object-added", function (_, node)
    if not initialized and serial (node) then existing[serial (node)] = true end
  end)
  registry:connect ("object-removed", function (_, node)
    if serial (node) then existing[serial (node)] = nil end
  end)
  SimpleEventHook {
    name = "voice-call/reserve-stream",
    after = "stream/restore-stream-target",
    before = { "stream/configure-ports-on-stream-added", "linking/stream-added-immediate" },
    interests = {
      EventInterest {
        Constraint { "event.type", "=", "stream-added" },
        Constraint { "kind", "=", StreamKind.SUBJECT, type = "gobject" },
        Constraint { "media.role", "=", "Communication" },
      },
    },
    execute = function (event)
      local stream = event:get_subject ()
      if not Interest { type = "AudioStream" }:matches (stream) then return end
      local node = stream:get_node ()
      if not node or (node:get_active_features () & Feature.Proxy.BOUND) == 0 then return end
      local om = event:get_source ():call ("get-object-manager", "metadata")
      local metadata = om and om:lookup { Constraint { "metadata.name", "=", "default" } }
      if communication.reserve (stream:get_properties (), audio, metadata,
          stream:get_node_bound_id (), stream:get_port_group ()) then
        managed[stream.id] = node
        update ()
      end
    end,
  }:register ()
  SimpleEventHook {
    name = "voice-call/release-stream",
    interests = {
      EventInterest { Constraint { "event.type", "=", "stream-removed" } },
    },
    execute = function (event)
      local id = event:get_subject ().id
      if managed[id] then
        managed[id] = nil
        update ()
      end
    end,
  }:register ()
  audio:connect ("notify::device-id", update)
  registry:activate (function (_, err)
    if err then return end
    initialized = true
    update ()
  end)
end

return communication
