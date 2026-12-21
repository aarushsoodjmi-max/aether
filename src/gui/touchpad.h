/* Touchpad gesture engine (Phase 3, P3.2). docs/input.md.
 *
 * Pure: it consumes raw evdev events of one multitouch touchpad (Linux MT protocol B: ABS_MT_SLOT / TRACKING_ID /
 * POSITION_X / POSITION_Y / TOOL_TYPE / TOUCH_MAJOR, plus BTN_LEFT for the clickpad button) and produces the same InEvent
 * stream a mouse does, so the compositor needs no touchpad-specific code. No file access, no clock of its own: time comes
 * from the events, which makes the whole thing unit-testable on synthetic sequences.
 *
 *   one finger        -> pointer motion with a speed-dependent gain
 *   two fingers       -> scroll (vertical wheel notches), "natural" direction optional
 *   tap               -> left click;  two-finger tap -> right;  three-finger tap -> middle   (tap-to-click, can be off)
 *   physical click    -> left; in the bottom-right zone or with two fingers down -> right; three fingers -> middle
 *   palm rejection    -> kernel-reported palm tools, oversize contacts, and touches that begin in the side edge strips
 *   disable-while-typing -> motion and taps are ignored for dwt_ms after a key press
 * Not implemented: tap-and-drag, kinetic scrolling, horizontal scrolling, multi-finger swipe gestures, edge scrolling.
 */
#ifndef AETHER_TOUCHPAD_H
#define AETHER_TOUCHPAD_H

#include "input.h"

#define TP_MAX_SLOTS 10

typedef struct {
    int tap;              /* tap-to-click (default 1) */
    int natural_scroll;   /* content follows the fingers (default 0) */
    int dwt_ms;           /* disable-while-typing window; 0 = off (default 400) */
    int speed;            /* pointer speed -10..10 (default 0) */
    int click_zones;      /* physical click right zone at bottom right (default 1) */
} TouchpadConfig;

typedef struct {
    int active, palm, x, y, start_x, start_y, major;
    int has_pos, hx, hy;
    long long t_down;
} TpSlot;

typedef struct Touchpad {
    TouchpadConfig cfg;
    int xmin, xmax, ymin, ymax, res_x, res_y;      /* units per mm (>= 1) */
    int major_max;                                  /* ABS_MT_TOUCH_MAJOR range, 0 = axis absent */
    int has_mt;
    TpSlot s[TP_MAX_SLOTS];
    int cur;
    /* gesture session */
    int prev_n;                                     /* non-palm fingers at the previous frame */
    int session, max_fingers;
    long long t_start;
    double moved_mm;                                /* travel of the whole session, for tap eligibility */
    int scrolled, clicked;
    int pend_x[TP_MAX_SLOTS], pend_y[TP_MAX_SLOTS]; /* last positions used for deltas */
    double rem_x, rem_y, rem_scroll;                /* sub-pixel / sub-notch remainders */
    long long last_t;
    /* physical button */
    int btn_in, btn_out;                            /* 1 while BTN_LEFT is held; the button we reported for it */
    int dirty;
    /* single-touch fallback (no MT) */
    int st_down, st_fingers;
} Touchpad;

void touchpad_defaults(TouchpadConfig *c);
/* "tap=1\nnatural_scroll=0\ndwt_ms=400\nspeed=0\nclick_zones=1" over c; returns the number of lines accepted. */
int  touchpad_config_parse(const char *text, TouchpadConfig *c);
void touchpad_init(Touchpad *t, const TouchpadConfig *cfg, int xmin, int xmax, int ymin, int ymax, int res_x, int res_y,
                   int major_max, int has_mt);
/* Feed one kernel event (time from ev->time via `now_ms`). On SYN_REPORT returns the events of the frame in out. */
int  touchpad_feed(Touchpad *t, const struct input_event *ev, long long now_ms, long long last_key_ms, InEvent *out, int max);

#endif
