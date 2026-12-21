/* Hardware hotkeys handled by the compositor before the window manager sees them (Phase 3, P3.1/P3.5/P3.7/P3.10).
 * Brightness, volume, mute, mic mute, airplane mode and sleep keys become IPC calls to aether-powerd / aether-audiod,
 * which decide whether the caller (this session's user) may change hardware. Super+P / the video-switch key cycle the
 * display layout (done by the compositor itself). */
#ifndef AETHER_HOTKEYS_H
#define AETHER_HOTKEYS_H

typedef enum {
    HK_NONE = 0, HK_BRIGHT_UP, HK_BRIGHT_DOWN, HK_VOL_UP, HK_VOL_DOWN, HK_MUTE, HK_MIC_MUTE, HK_AIRPLANE, HK_SLEEP, HK_DISPLAY_CYCLE
} HotkeyAction;

#define HOTKEY_STEP 5          /* percent per key press, brightness and volume */

/* Pure mapping. `super_down`: a Super/Meta key is held (Super+P = display cycle). */
HotkeyAction hotkey_map(int keycode, int super_down);
/* Does this action make sense on key repeat (value 2)? Only the level keys do. */
int hotkey_repeats(HotkeyAction a);
/* Run an action that needs a service (everything except HK_DISPLAY_CYCLE). ipc_dir NULL = default. Returns 0 on success,
 * -1 when the service is not running or refused; never blocks longer than ~400 ms. */
int hotkey_run(HotkeyAction a, const char *ipc_dir);

#endif
