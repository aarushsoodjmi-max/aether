# Audio (`aether-audiod`, `src/audio`)

**What exists:** kernel ALSA drivers (HD-audio with Realtek/IDT-Sigmatel/Conexant/HDMI codecs, USB audio) in the fragment; `audio.c` talks to `/dev/snd/controlC*` and
`pcmC*D*p` with the kernel ioctls (no alsa-lib); `aether-audiod` owns the mixer of the first card that has playback controls.
- Mixer roles are found by control name (Master/Speaker/Headphone/PCM playback volume and switch, Capture volume/switch, Auto-Mute Mode, Input/Capture Source, Headphone/Mic Jack).
- First run initialises the playback path (HD-audio codecs power up muted): master 70 %, outputs 100 %, capture on at 60 %; afterwards volume, mute and mic mute are
  persisted in `/var/lib/aether/audio/state` and restored.
- Jack detection from the card's jack controls (control events, plus a 1 s re-check). Route: headphones plugged -> speaker off, headphone on; a headset mic selects the
  external capture source, otherwise the internal one. The codec's own auto-mute is switched on as well.
- `aether audio status|cards|controls|route|volume N|+N|-N|mute|mic-mute|tone`. Changes: root or active-session user. `tone` plays 1.2 s of 440 Hz (left/right/both, capped level) so
  speaker, headphones and channel mapping can be heard.
**What is not here:** a PCM mixing sound server. Two programs cannot play at the same time through this; Phase 5 (PipeWire or ALSA dmix) must provide it. Bluetooth audio, HDMI audio routing policy,
per-application volume, and any verification on real codecs (control names differ between codecs; unknown ones are simply not used) are open.
