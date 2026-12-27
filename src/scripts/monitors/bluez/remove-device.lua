-- WirePlumber
--
-- Copyright © 2026 Collabora Ltd.
--    @author Julian Bouzas <julian.bouzas@collabora.com>
--
-- SPDX-License-Identifier: MIT

log = Log.open_topic ("s-monitors-bluez")

SimpleEventHook {
  name = "monitor/bluez/remove-device",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "remove-bluez-device" },
    },
  },
  execute = function(event)
    local id = event:get_data ("device-sub-id")
    local reconnect = Plugin.find ("bluez-reconnect")
    if reconnect and not event:get_data ("bluez-device-refresh") then
      reconnect:call ("set-device", id, "")
    end

    log:debug("Remove device: " .. tostring (id))
  end
}:register ()
