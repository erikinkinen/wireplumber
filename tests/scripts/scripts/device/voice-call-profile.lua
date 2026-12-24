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

-- A speaker request belongs to exactly one path. A stale modem request
-- must not enable the IP speaker when an IP call starts.
local ip_speaker = { name = "VoiceCallIP (Speaker)", priority = 103 }
table.insert (profiles, ip_speaker)
props["device.voice-call.profile.ip.speaker"] = ip_speaker.name
assert (putils.isVoiceCallProfile (props, ip_speaker))
assert (putils.isIPVoiceCallProfile (props, ip.name))
assert (putils.isIPVoiceCallProfile (props, ip_speaker.name))
assert (not putils.isIPVoiceCallProfile (props, speaker.name))
assert (pick (props, profiles, "ip") == ip)
assert (pick (props, profiles, "ip", speaker.name) == ip)
assert (pick (props, profiles, "ip", ip_speaker.name) == ip_speaker)
assert (pick (props, profiles, "ip") == ip)
assert (pick (props, profiles, "modem", ip_speaker.name) == off)
assert (pick (props, profiles, "modem", speaker.name) == speaker)
ip_speaker.available = "no"
assert (pick (props, profiles, "ip", ip_speaker.name) == off)
selected, mapped = pick (props, { ip, speaker, ip_speaker }, "ip", ip_speaker.name)
assert (mapped and not selected)
ip_speaker.available = "yes"

-- Unverified jack readings must close both directions even when the
-- previous route remains available in the server's current snapshot.
local audio = {}
local route = putils.ipVoiceCallRoute
assert (route (audio) == "primary")
audio["ip-route-available"] = false
assert (not route (audio))
assert (pick (props, profiles, "ip", "off") == off)
audio["ip-headset"] = true
assert (not route (audio))
audio["ip-route-available"] = true
assert (route (audio) == "headset")
audio["ip-speaker"] = true
assert (not route (audio))
audio["ip-headset"] = false
assert (route (audio) == "speaker")

local ip_headset = { name = "VoiceCallIP (Headset)", priority = 104 }
table.insert (profiles, ip_headset)
props["device.voice-call.profile.ip.headset"] = ip_headset.name
assert (putils.isVoiceCallProfile (props, ip_headset))
assert (putils.isIPVoiceCallProfile (props, ip_headset.name))
assert (pick (props, profiles, "ip", ip_headset.name) == ip_headset)
assert (pick (props, profiles, "ip", ip_speaker.name) == ip_speaker)
assert (pick (props, profiles, "ip") == ip)
assert (pick (props, profiles, "modem", ip_headset.name) == off)
ip_headset.available = "no"
assert (pick (props, profiles, "ip", ip_headset.name) == off)
selected, mapped = pick (props, { ip, ip_speaker }, "ip", ip_headset.name)
assert (mapped and not selected)
ip_headset.available = "yes"
headset.available = "yes"
props["device.voice-call.profile.ip.headset"] = headset.name
assert (not putils.isIPVoiceCallProfile (props, headset.name))
assert (pick (props, profiles, "ip", headset.name) == off)
assert (pick (props, profiles, "modem", headset.name) == off)

-- Aliasing any IP endpoint to a modem profile is unsafe in both
-- directions, including on cards with no managed modem routes.
props["device.voice-call.profile.ip.speaker"] = speaker.name
assert (not putils.isIPVoiceCallProfile (props, speaker.name))
assert (pick (props, profiles, "ip", speaker.name) == off)
assert (pick (props, profiles, "modem", speaker.name) == off)
props["device.voice-call.profile.ip"] = modem.name
assert (pick (props, profiles, "ip") == off)
assert (pick (props, profiles, "modem", modem.name) == off)
props["device.voice-call.profile.modem"] = nil
props["device.voice-call.profile.ip"] = nil
assert (pick (props, profiles, "modem", speaker.name) == off)

-- The alternate IP route needs a primary IP profile and does not opt
-- the modem into managed audio.
local simple = { ["device.voice-call.profile.ip.speaker"] = ip_speaker.name }
assert (not putils.hasVoiceCallRoutes (simple))
assert (pick (simple, profiles, "ip", ip_speaker.name) == off)
simple["device.voice-call.profile.ip"] = ip.name
simple["device.voice-call.profile.modem"] = modem.name
assert (pick (simple, profiles, "modem") == modem)
assert (pick (simple, profiles, "ip", ip_speaker.name) == ip_speaker)
simple["device.voice-call.profile.ip.speaker"] = modem.name
assert (pick (simple, profiles, "modem") == off)
assert (pick (simple, profiles, "ip", modem.name) == off)

-- A card with just a wired alternate needs no speaker mapping.
local wired = { ["device.voice-call.profile.ip.headset"] = ip_headset.name }
assert (putils.hasIPVoiceCallProfile (wired))
assert (not putils.hasVoiceCallRoutes (wired))
assert (pick (wired, profiles, "ip", ip_headset.name) == off)
wired["device.voice-call.profile.ip"] = ip.name
assert (pick (wired, profiles, "ip", ip_headset.name) == ip_headset)
