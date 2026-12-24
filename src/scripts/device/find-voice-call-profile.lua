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
local started = mm["voice-call-in-progress"]
local path = mm["voice-call-audio-path"]

local function matches (props, media)
  local name = props["device.name"]
  return audio and props["device.api"] == "alsa" and name and name ~= "" and
      name == audio["device-name"] and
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

mm:connect ("notify::voice-call-in-progress", reselect)
mm:connect ("notify::voice-call-audio-path", reselect)

if audio then
  local function reselect_route (media)
    if not started or path ~= media then
      return
    end
    local source = Plugin.find ("standard-event-source")
    for device in alsa_devs_om:iterate () do
      if matches (device.properties, media) then
        source:call ("push-event", "select-profile", device, nil)
      end
    end
  end

  audio:connect ("notify::target-profile", function ()
    reselect_route ("modem")
  end)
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

    if not started then
      return
    end

    local device = event:get_subject ()
    local dev_name = device.properties["device.name"] or ""

    local profiles = {}
    for p in device:iterate_params ("EnumProfile") do
      local profile = cutils.parseParam (p, "EnumProfile")
      if profile then
        table.insert (profiles, profile)
      end
    end

    local target
    if matches (device.properties, path) then
      if path == "modem" then
        target = audio["target-profile"]
      else
        local route = putils.ipVoiceCallRoute (audio)
        if not route then
          target = "off"
        elseif route ~= "primary" then
          target = device.properties["device.voice-call.profile.ip." .. route] or "off"
        end
      end
    end
    local mapped
    selected_profile, mapped = putils.findVoiceCallProfile (
        device.properties, profiles, path, target)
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
