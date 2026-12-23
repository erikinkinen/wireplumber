-- WirePlumber
--
-- SPDX-License-Identifier: MIT

local putils = require ("profile-utils")
local pick = putils.findVoiceCallProfile
local modem = { name = "VoiceCall (Handset)", priority = 1 }
local ip = { name = "VoiceCallIP (Handset)", priority = 2 }
local other = { name = "Voice Call Speaker", priority = 100 }
local off = { name = "off", priority = 0 }
local profiles = { off, other, modem, ip }
local props = {
  ["device.voice-call.profile.modem"] = modem.name,
  ["device.voice-call.profile.ip"] = ip.name,
}

assert (pick (props, profiles, "modem") == modem)
assert (pick (props, profiles, "ip") == ip)
assert (pick (props, profiles, nil) == off)
assert (pick (props, profiles, "unknown") == off)
ip.available = "no"
assert (pick (props, profiles, "ip") == off)
local selected, mapped = pick (props, { modem, other }, "ip")
assert (mapped and not selected)
assert (putils.isVoiceCallProfile (props, modem))
assert (putils.isVoiceCallProfile (props, ip))
assert (not putils.isVoiceCallProfile (props, other))
assert (not putils.isVoiceCallProfile ({}, modem))

-- No mapping on this card, including with a stock ModemManager.
local lower = { name = "Voice Call", priority = 1 }
assert (pick ({}, { lower, other, modem }, nil) == other)
assert (pick ({}, profiles, "ip") == other)
other.available = "no"
assert (pick ({}, { lower, other }, nil) == lower)
assert (pick ({}, profiles, nil) == nil)

-- A managed card requires its primary modem mapping and an exact target.
local speaker = { name = "VoiceCall (Speaker)", priority = 101 }
local headset = { name = "VoiceCall (Headset)", priority = 102 }
ip.available = "yes"
table.insert (profiles, speaker)
table.insert (profiles, headset)
props["device.voice-call.profile.modem.speaker"] = speaker.name
assert (putils.isVoiceCallProfile (props, speaker))
assert (pick (props, profiles, "modem") == off)
assert (pick (props, profiles, "modem", "off") == off)
assert (pick (props, profiles, "modem", modem.name) == modem)
assert (pick (props, profiles, "modem", speaker.name) == speaker)
assert (pick (props, profiles, "modem", headset.name) == off)
assert (pick (props, profiles, "modem", ip.name) == off)
assert (pick (props, profiles, "ip", speaker.name) == ip)
props["device.voice-call.profile.modem.headset"] = headset.name
assert (putils.isVoiceCallProfile (props, headset))
assert (pick (props, profiles, "modem", headset.name) == headset)
headset.available = "no"
assert (pick (props, profiles, "modem", headset.name) == off)
props["device.voice-call.profile.modem"] = nil
props["device.voice-call.profile.ip"] = nil
assert (pick (props, profiles, "modem", speaker.name) == off)
