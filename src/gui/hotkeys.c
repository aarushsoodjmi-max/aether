#define _GNU_SOURCE
#include "hotkeys.h"
#include "../ipc/aipc.h"
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <string.h>

HotkeyAction hotkey_map(int k, int super_down)
{
    switch (k) {
    case KEY_BRIGHTNESSUP: return HK_BRIGHT_UP;
    case KEY_BRIGHTNESSDOWN: return HK_BRIGHT_DOWN;
    case KEY_VOLUMEUP: return HK_VOL_UP;
    case KEY_VOLUMEDOWN: return HK_VOL_DOWN;
    case KEY_MUTE: return HK_MUTE;
    case KEY_MICMUTE: return HK_MIC_MUTE;
    case KEY_RFKILL: case KEY_WLAN:  return HK_AIRPLANE;
    case KEY_SLEEP: case KEY_SUSPEND: return HK_SLEEP;
    case KEY_SWITCHVIDEOMODE: return HK_DISPLAY_CYCLE;
    case KEY_P: return super_down ? HK_DISPLAY_CYCLE : HK_NONE;
    default: return HK_NONE;
    }
}

int hotkey_repeats(HotkeyAction a)
{
    return a == HK_BRIGHT_UP || a == HK_BRIGHT_DOWN || a == HK_VOL_UP || a == HK_VOL_DOWN;
}

static int call(const char *ipc_dir, const char *service, const char *method, const char *a0, const char *a1, char *out, size_t osz)
{
    char sock[200];
    const char *args[2] = { a0, a1 };
    int n = a1 ? 2 : (a0 ? 1 : 0);
    AipcResult res;

    if (aipc_socket_path(sock, sizeof sock, ipc_dir, service) != 0) return -1;
    return aipc_call(sock, method, args, n, 400, out, osz, &res) == AIPC_OK ? 0 : -1;
}

int hotkey_run(HotkeyAction a, const char *dir)
{
    char step[16], out[1024];

    switch (a) {
    case HK_BRIGHT_UP: case HK_BRIGHT_DOWN:
        snprintf(step, sizeof step, "%d", a == HK_BRIGHT_UP ? HOTKEY_STEP : -HOTKEY_STEP);
        return call(dir, "powerd", "brightness-step", step, NULL, NULL, 0);
    case HK_VOL_UP: case HK_VOL_DOWN:
        snprintf(step, sizeof step, "%d", a == HK_VOL_UP ? HOTKEY_STEP : -HOTKEY_STEP);
        return call(dir, "audiod", "volume-step", step, NULL, NULL, 0);
    case HK_MUTE: return call(dir, "audiod", "mute", "toggle", NULL, NULL, 0);
    case HK_MIC_MUTE: return call(dir, "audiod", "mic-mute", "toggle", NULL, NULL, 0);
    case HK_SLEEP: return call(dir, "powerd", "suspend", NULL, NULL, NULL, 0);
    case HK_AIRPLANE: {
        /* any radio unblocked -> block them all; everything blocked -> unblock */
        int any_on = 0;
        char *save = NULL, *ln;

        if (call(dir, "powerd", "rfkill", NULL, NULL, out, sizeof out) != 0) return -1;
        for (ln = strtok_r(out, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save))
            if (strstr(ln, "soft=0") && strstr(ln, "hard=0")) any_on = 1;
        return call(dir, "powerd", "rfkill-set", "all", any_on ? "block" : "unblock", NULL, 0);
    }
    default: return -1;
    }
}
