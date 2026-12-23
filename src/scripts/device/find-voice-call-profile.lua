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
local started = mm["voice-call-in-progress"]
local path = mm["voice-call-audio-path"]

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
        props["device.voice-call.profile.ip"] then
      source:call ("push-event", "select-profile", device, nil)
    end
  end
end

mm:connect ("notify::voice-call-in-progress", reselect)
mm:connect ("notify::voice-call-audio-path", reselect)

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

    local mapped
    selected_profile, mapped = putils.findVoiceCallProfile (
        device.properties, profiles, path)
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
