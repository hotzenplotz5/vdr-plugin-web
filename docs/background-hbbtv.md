# HbbTV on an independent VDR receiver

Build the integrated checkout (vdrsuite8 or later) with the matching
SuiteBridge HbbtvReceiver-v1 support. The historical quilt patch series
does not contain this implementation. No new CEF or transcoder method is
required. Live TV can still stream without the optional web plugin.

Each receiver registers its VDR device and channel. PAT, PMT and AIT
sections are read on that device, with no background OSD hint, native
stream-event mapping or channel switch. Discovery retains the station
until the last local, background or media reference ends. External playback
releases the live tuner but retains the application descriptor through close. Only a validated
launch publishes the station and applications to CEF. Local programme
updates must not trigger CEF's channel-switch handler during that session.
Native HbbTV and a second remote application compete for one browser.
An occupied application returns busy. No parallel CEF support is implied.

Run make test-vdrsuite-hbbtv. Then test local ARD with web ZDF on a free
tuner, the same multiplex and a busy tuner. Check Red Button, library
playback, pause, resume, close and a local zap during web playback. Verify
unchanged TV geometry and sound, no remote overlay after close and normal
native launch afterwards. Repeat with native HbbTV already active and
with a browser disconnect. CI cannot certify RF, CEF or physical output.
