# Touchpad, keyboard hotkeys and input configuration (`src/gui/touchpad.c`, `hotkeys.c`, `input.c`)

**Touchpad engine.** Devices with `BTN_TOOL_FINGER` plus multitouch (or single-touch) absolute axes are handled by `touchpad.c`, which emits the same events as a mouse.
One finger: motion with speed-dependent gain. Two fingers: vertical scroll (3 mm per notch). Tap = left, two-finger tap = right, three-finger tap = middle (taps need
under 220 ms and 1.8 mm). Clickpad button: left; bottom-right zone or two fingers = right; three fingers = middle; the release matches the press. Palm rejection:
kernel palm tool, contacts over 70 % of the axis range, new touches in the outer 4 % side strips while another finger is down. Disable-while-typing: ignores motion/taps for `dwt_ms`
after a keyboard key press. `/etc/aether/input.conf`: `tap`, `natural_scroll`, `click_zones`, `dwt_ms`, `speed` (read when the compositor starts).
**Not implemented:** tap-and-drag, kinetic/horizontal/edge scrolling, swipe and pinch gestures, left-handed mode, per-device settings. **This is not libinput** (see `hardware.md`, deviation 1).
**Hotkeys** (handled before applications): brightness up/down, volume up/down/mute, mic mute, rfkill/WLAN (airplane: blocks everything if any radio is on, else unblocks), sleep, video-switch and
Super+P. Level keys step 5 % and repeat; they call `powerd`/`audiod`, which check that this session is the active one.
