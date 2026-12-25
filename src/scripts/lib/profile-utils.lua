-- WirePlumber

-- Copyright © 2026 Collabora Ltd.

-- SPDX-License-Identifier: MIT

-- Script is a Lua Module of utility functions for ranking device profiles

local putils = {}

local NO_ROUTES = { yes = 0, unknown = 0 }

-- Counts, for every profile index, the output routes that profile offers,
-- split by whether they are known to be available ("yes") or merely not known
-- to be unavailable ("unknown"). Routes that do not name the profiles they
-- belong to apply to every profile, so they cannot tell profiles apart and are
-- skipped; the same goes for input routes, whose availability says nothing
-- about where playback can go.
function putils.buildOutputRouteScores (routes)
  local scores = {}

  for _, route in ipairs (routes) do
    if route.direction == "Output" and route.profiles then
      local available = route.available or "unknown"

      for _, index in ipairs (route.profiles) do
        index = tonumber (index)
        local score = scores [index]

        if not score then
          score = { yes = 0, unknown = 0 }
          scores [index] = score
        end

        if available == "yes" then
          score.yes = score.yes + 1
        elseif available ~= "no" then
          score.unknown = score.unknown + 1
        end
      end
    end
  end

  return scores
end

-- Returns true if profile 'a' should be preferred over profile 'b'.
--
-- A profile's "available" flag is set if any single one of its routes is
-- available, which on cards that bundle HDMI outputs together with the
-- speakers or the headphones is true almost all the time. Ranking on the
-- priority number alone therefore keeps selecting profiles whose analog output
-- is not plugged in.
--
-- Compare first on how many output routes the profile can actually play on,
-- which is the test that decides whether a profile is available at all,
-- applied per profile and counted instead of OR'ed. Routes of unknown
-- availability have to count here: built-in speakers get no jack detection and
-- are never reported as available, so counting only the available ones would
-- rank a profile offering a connected monitor above the one offering the
-- speakers.
--
-- The priority breaks the tie, which keeps the behaviour unchanged for devices
-- that expose no per-profile route information, and the number of routes known
-- to be available breaks it further when the priorities are equal as well.
function putils.compareProfiles (a, b, scores)
  local sa = scores [tonumber (a.index)] or NO_ROUTES
  local sb = scores [tonumber (b.index)] or NO_ROUTES
  local usable_a = sa.yes + sa.unknown
  local usable_b = sb.yes + sb.unknown
  local priority_a = a.priority or 0
  local priority_b = b.priority or 0

  if usable_a ~= usable_b then
    return usable_a > usable_b
  elseif priority_a ~= priority_b then
    return priority_a > priority_b
  else
    return sa.yes > sb.yes
  end
end

local function modemProfile (props, name)
  return name == props["device.voice-call.profile.modem"] or
      name == props["device.voice-call.profile.modem.speaker"] or
      name == props["device.voice-call.profile.modem.headset"]
end

local function ipProfile (props, name)
  return name == props["device.voice-call.profile.ip"] or
      name == props["device.voice-call.profile.ip.speaker"] or
      name == props["device.voice-call.profile.ip.headset"]
end

-- A configured call profile must not be restored as an ordinary media
-- preference after a call ends or when the session manager restarts.
function putils.isVoiceCallProfile (props, profile)
  return modemProfile (props, profile.name) or ipProfile (props, profile.name)
end

-- Never apply the IP path's calibrated volume to a modem profile, even if
-- the card configuration maps the same profile to both paths.
function putils.isIPVoiceCallProfile (props, name)
  local ip = props["device.voice-call.profile.ip"]
  return ip and ip ~= "" and ip ~= "off" and name and name ~= "" and
      name ~= "off" and ipProfile (props, name) and not modemProfile (props, name)
end

-- Only alternate modem routes opt the device into managed modem audio.
function putils.hasVoiceCallRoutes (props)
  return props["device.voice-call.profile.modem.speaker"] ~= nil or
      props["device.voice-call.profile.modem.headset"] ~= nil
end

function putils.hasIPVoiceCallProfile (props)
  return props["device.voice-call.profile.ip"] ~= nil or
      props["device.voice-call.profile.ip.speaker"] ~= nil or
      props["device.voice-call.profile.ip.headset"] ~= nil
end

-- ACP names the PCM mapping after its UCM profile and direction. Classify
-- it before the node is published, independent of bus paths, node naming
-- rules and deduplication. Never expose a managed call PCM to desktop apps.
function putils.configureCallNode (card, props, profile, stream)
  if card["device.voice-call.managed"] ~= "true" then return end
  if not profile:match ("^VoiceCall") then return end
  local suffix = stream == "capture" and "source" or "sink"
  local device, direction = profile:match ("^VoiceCallIP: (.+): (%w+)$")
  local name = device and ("VoiceCallIP (" .. device .. ")")
  for _, route in ipairs ({ "primary", "headset", "speaker" }) do
    local key = "device.voice-call.profile.ip" ..
        (route == "primary" and "" or "." .. route)
    local ip = card[key]
    if name == ip and putils.isIPVoiceCallProfile (card, ip) and
        direction == suffix and not props["api.alsa.split.position"] and
        (stream == "capture" or stream == "playback") then
      props["media.class"] = stream == "capture" and
          "Audio/Source/Internal" or "Audio/Sink/Internal"
      props["node.voice-call.route"] = route
      return
    end
  end
  -- The modem owns the converters for hostless calls. Also reject unknown
  -- call mappings or incomplete profile information on a managed device.
  props["node.disabled"] = true
end

-- Only private nodes belonging to the currently bound card may participate.
function putils.ipVoiceCallEndpoint (props, id)
  if not id or id == 0 or tonumber (props["device.id"]) ~= id then return end
  local route = props["node.voice-call.route"]
  local stream = props["api.alsa.pcm.stream"]
  if route and ((stream == "playback" and props["media.class"] == "Audio/Sink/Internal") or
      (stream == "capture" and props["media.class"] == "Audio/Source/Internal")) then
    return { role = stream, route = route }
  end
end

-- Duplicate a mono downlink to the two outputs and a mono microphone to
-- both inputs of a stereo communication stream. Never guess a channel map.
function putils.ipVoiceCallPorts (channels)
  local function layout (map)
    if not map then return end
    for channel in pairs (map) do
      if channel ~= "MONO" and channel ~= "FL" and channel ~= "FR" then return end
    end
    if map.MONO and not map.FL and not map.FR then return map.MONO end
    if not map.MONO and map.FL and map.FR then return map.FL, map.FR end
  end
  local dl, dr = layout (channels.downlink)
  local ul, ur = layout (channels.uplink)
  local left, right = layout (channels.playback)
  local mic, extra = layout (channels.capture)
  if dl and ul and left and right and mic and not extra then
    return { down_left = dl, down_right = dr or dl, up_left = ul, up_right = ur,
        left = left, right = right, mic = mic }
  end
end

-- The profile hook and link policy must agree even while the two jack
-- sensors disagree. No route means that neither direction may run.
function putils.ipVoiceCallRoute (audio)
  if audio["ip-route-available"] == false or
      (audio["ip-headset"] and audio["ip-speaker"]) then
    return nil
  end
  if audio["ip-headset"] then return "headset" end
  if audio["ip-speaker"] then return "speaker" end
  return "primary"
end

-- Devices without mappings retain the usual priority-based selection.
-- On a mapped device never substitute the other path, even if it has
-- higher priority or the requested profile is unavailable.
function putils.findVoiceCallProfile (props, profiles, path, requested)
  local modem = props["device.voice-call.profile.modem"]
  local ip = props["device.voice-call.profile.ip"]
  local managed = putils.hasVoiceCallRoutes (props)
  local mapped = modem ~= nil or managed or putils.hasIPVoiceCallProfile (props)
  local target = "off"
  local best, off

  if path == "ip" then
    local name = ip
    if requested and (requested == "off" or ipProfile (props, requested)) then
      name = requested
    end
    if putils.isIPVoiceCallProfile (props, name) then
      target = name
    end
  elseif path == "modem" and modem and modem ~= "" and modem ~= "off" then
    -- No automatic microphone when the plugin is missing or still preparing.
    local name = modem
    if managed then name = requested end
    if name and name ~= "" and modemProfile (props, name) and
        not ipProfile (props, name) then
      target = name
    end
  end

  for _, profile in ipairs (profiles) do
    if profile.available ~= "no" then
      if mapped then
        if profile.name == target then
          return profile, mapped
        elseif profile.name == "off" then
          off = profile
        end
      elseif string.find (profile.name, "^Voice Call") and
          (not best or best.priority < profile.priority) then
        best = profile
      end
    end
  end
  return best or off, mapped
end

return putils
