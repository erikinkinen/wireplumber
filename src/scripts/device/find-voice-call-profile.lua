-- WirePlumber
--
-- Copyright © 2022 Collabora Ltd.
-- Copyright © 2025 Richard Acayan
--
-- SPDX-License-Identifier: MIT
--
-- Find the best Voice Call profile for a device if there is an active call
-- (adapted from device/find-best-profile.lua)

cutils = require ("common-utils")
log = Log.open_topic ("s-device")
putils = require ("profile-utils")

alsa_devs_om = ObjectManager {
  Interest {
    type = "device",
    Constraint { "device.api", "=", "alsa" },
  }
}

mm = Plugin.find ("modem-manager")
local audio = Plugin.find ("voice-call-audio")
local started = mm and mm["voice-call-in-progress"]
local path = mm and mm["voice-call-audio-path"]

local function matches (device, media)
  local props = device.properties
  local name = props["device.name"]
  return audio and props["device.api"] == "alsa" and name and name ~= "" and
      name == audio["device-name"] and
      (props["device.voice-call.managed"] ~= "true" or
       device["bound-id"] == audio["device-id"]) and
      ((media == "modem" and putils.hasVoiceCallRoutes (props)) or
       (media == "ip" and putils.hasIPVoiceCallProfile (props)))
end

local function reselect ()
  local current = mm["voice-call-in-progress"]
  local media = mm["voice-call-audio-path"]
  if started == current and path == media then
    return
  end

  local state_changed = started ~= current
  started, path = current, media
  local source = Plugin.find ("standard-event-source")
  for device in alsa_devs_om:iterate () do
    local props = device.properties
    if state_changed or props["device.voice-call.profile.modem"] or
        putils.hasIPVoiceCallProfile (props) or
        putils.hasVoiceCallRoutes (props) then
      source:call ("push-event", "select-profile", device, nil)
    end
  end
end

if mm then
  mm:connect ("notify::voice-call-in-progress", reselect)
  mm:connect ("notify::voice-call-audio-path", reselect)
end

if audio then
  local function reselect_route (media)
    if media == "modem" and (not started or path ~= media) then
      return
    end
    local source = Plugin.find ("standard-event-source")
    for device in alsa_devs_om:iterate () do
      if matches (device, media) then
        source:call ("push-event", "select-profile", device, nil)
      end
    end
  end

  audio:connect ("notify::target-profile", function ()
    reselect_route ("modem")
  end)
  local function reselect_managed ()
    local source = Plugin.find ("standard-event-source")
    for device in alsa_devs_om:iterate () do
      if device.properties["device.voice-call.managed"] == "true" then
        source:call ("push-event", "select-profile", device, nil)
      end
    end
  end
  audio:connect ("notify::device-id", reselect_managed)
  audio:connect ("notify::ip-active", reselect_managed)
  -- One route change can notify several properties together.
  local ip_route = putils.ipVoiceCallRoute (audio)
  local function ip_route_changed ()
    local route = putils.ipVoiceCallRoute (audio)
    if route ~= ip_route then
      ip_route = route
      reselect_route ("ip")
    end
  end
  audio:connect ("notify::ip-speaker", ip_route_changed)
  audio:connect ("notify::ip-headset", ip_route_changed)
  audio:connect ("notify::ip-route-available", ip_route_changed)
end

SimpleEventHook {
  name = "device/find-calling-profile",
  before = "device/find-stored-profile",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "select-profile" },
    },
  },
  execute = function (event)
    local selected_profile = event:get_data ("selected-profile")
    if selected_profile then
      return
    end

    local device = event:get_subject ()
    local dev_name = device.properties["device.name"] or ""
    local media = path
    -- Standalone Communication streams affect only the opted-in card.
    -- Return it to the ordinary profile policy when the pair disappears.
    if matches (device, "ip") and audio["ip-active"] then
      media = "ip"
    elseif not started or (media == "ip" and
        device.properties["device.voice-call.managed"] == "true") then
      return
    end

    local profiles = {}
    for p in device:iterate_params ("EnumProfile") do
      local profile = cutils.parseParam (p, "EnumProfile")
      if profile then
        table.insert (profiles, profile)
      end
    end

    local target
    if matches (device, media) then
      if media == "modem" then
        target = audio["target-profile"]
      else
        local route = putils.ipVoiceCallRoute (audio)
        if not route then
          target = "off"
        elseif route ~= "primary" then
          target = device.properties["device.voice-call.profile.ip." .. route] or "off"
        end
      end
    elseif device.properties["device.voice-call.managed"] == "true" then
      target = "off"
    end
    local mapped
    selected_profile, mapped = putils.findVoiceCallProfile (
        device.properties, profiles, media, target)
    if mapped and not selected_profile then
      log:warning (device, "No matching voice or off profile for " .. dev_name)
      event:stop_processing ()
      return
    end

    if selected_profile then
      log:info (device, string.format (
          "Found calling profile '%s' (%d) for device %s",
          selected_profile.name, selected_profile.index, dev_name))
      event:set_data ("selected-profile", selected_profile)
    end
  end
}:register ()

alsa_devs_om:activate ()

if audio then
  require ("voice-call-links").start (audio)
end
