#define _GNU_SOURCE
#include "touchpad.h"
#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define TAP_MAX_MS     220
#define TAP_MAX_MM     1.8
#define SCROLL_MM_NOTCH 3.0          /* finger travel per wheel notch */
#define EDGE_FRAC      0.04          /* side strips where a new touch is a palm */
#define MM_TO_COUNTS   7.0           /* base pointer gain: 1 mm of finger = 7 counts */

void touchpad_defaults(TouchpadConfig *c)
{
    c->tap = 1;
    c->natural_scroll = 0;
    c->dwt_ms = 400;
    c->speed = 0;
    c->click_zones = 1;
}

int touchpad_config_parse(const char *text, TouchpadConfig *c)
{
    char *copy = strdup(text ? text : ""), *save = NULL, *ln;
    int n = 0;

    if (!copy)
        return 0;
    for (ln = strtok_r(copy, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
        char *eq, *end;
        long v;

        while (isspace((unsigned char)*ln))
            ln++;
        if (*ln == '#' || !(eq = strchr(ln, '=')))
            continue;
        *eq = '\0';
        for (size_t l = strlen(ln); l > 0 && isspace((unsigned char)ln[l - 1]); l--)
            ln[l - 1] = '\0';
        v = strtol(eq + 1, &end, 10);
        if (end == eq + 1)
            continue;
        if (strcmp(ln, "tap") == 0 && (v == 0 || v == 1)) { c->tap = (int)v; n++; }
        else if (strcmp(ln, "natural_scroll") == 0 && (v == 0 || v == 1)) { c->natural_scroll = (int)v; n++; }
        else if (strcmp(ln, "click_zones") == 0 && (v == 0 || v == 1)) { c->click_zones = (int)v; n++; }
        else if (strcmp(ln, "dwt_ms") == 0 && v >= 0 && v <= 2000) { c->dwt_ms = (int)v; n++; }
        else if (strcmp(ln, "speed") == 0 && v >= -10 && v <= 10) { c->speed = (int)v; n++; }
    }
    free(copy);
    return n;
}

void touchpad_init(Touchpad *t, const TouchpadConfig *cfg, int xmin, int xmax, int ymin, int ymax, int res_x, int res_y,
                   int major_max, int has_mt)
{
    memset(t, 0, sizeof(*t));
    if (cfg)
        t->cfg = *cfg;
    else
        touchpad_defaults(&t->cfg);
    t->xmin = xmin; t->xmax = xmax; t->ymin = ymin; t->ymax = ymax;
    /* a pad that reports no resolution is assumed 100 mm wide and 60 mm tall (typical for a 13"-14" laptop) */
    t->res_x = res_x > 0 ? res_x : (xmax - xmin) / 100 > 0 ? (xmax - xmin) / 100 : 1;
    t->res_y = res_y > 0 ? res_y : (ymax - ymin) / 60 > 0 ? (ymax - ymin) / 60 : 1;
    t->major_max = major_max;
    t->has_mt = has_mt;
}

static int emit(InEvent *out, int *n, int max, InKind k, int code, int value, int dx, int dy)
{
    InEvent o;

    if (*n >= max)
        return 0;
    memset(&o, 0, sizeof(o));
    o.kind = k; o.code = code; o.value = value; o.dx = dx; o.dy = dy;
    out[(*n)++] = o;
    return 1;
}

static void classify_palm(Touchpad *t, TpSlot *s)
{
    int w = t->xmax - t->xmin;

    if (s->palm)
        return;
    if (t->major_max > 0 && s->major > (t->major_max * 7) / 10)
        s->palm = 1;
    if (w > 0 && s->has_pos) {
        double fx = (double)(s->start_x - t->xmin) / (double)w;

        if ((fx < EDGE_FRAC || fx > 1.0 - EDGE_FRAC) && t->prev_n >= 1)
            s->palm = 1;                          /* a new touch in a side strip while another finger is already down */
    }
}

static int count_fingers(const Touchpad *t)
{
    int n = 0;

    for (int i = 0; i < TP_MAX_SLOTS; i++)
        if (t->s[i].active && !t->s[i].palm)
            n++;
    return n;
}

/* Re-base the delta origin of every finger (finger count changed: a lifted or added finger must not cause a jump). */
static void rebase(Touchpad *t)
{
    for (int i = 0; i < TP_MAX_SLOTS; i++) {
        t->pend_x[i] = t->s[i].x;
        t->pend_y[i] = t->s[i].y;
    }
    t->rem_x = t->rem_y = 0;
}

static int right_zone(const Touchpad *t)
{
    for (int i = 0; i < TP_MAX_SLOTS; i++)
        if (t->s[i].active && !t->s[i].palm && t->cfg.click_zones) {
            double fx = (double)(t->s[i].x - t->xmin) / (double)(t->xmax - t->xmin > 0 ? t->xmax - t->xmin : 1);
            double fy = (double)(t->s[i].y - t->ymin) / (double)(t->ymax - t->ymin > 0 ? t->ymax - t->ymin : 1);

            if (fy > 0.80 && fx > 0.60)
                return 1;
        }
    return 0;
}

static int frame(Touchpad *t, long long now, long long last_key, InEvent *out, int max)
{
    int n = 0, fingers, typing;

    /* palm classification of fresh touches */
    for (int i = 0; i < TP_MAX_SLOTS; i++)
        if (t->s[i].active)
            classify_palm(t, &t->s[i]);
    fingers = count_fingers(t);
    typing = t->cfg.dwt_ms > 0 && last_key > 0 && now >= last_key && now - last_key < t->cfg.dwt_ms;

    if (fingers != t->prev_n) {
        if (fingers > 0 && t->prev_n == 0) {
            t->session = 1;
            t->t_start = now;
            t->max_fingers = fingers;
            t->moved_mm = 0;
            t->scrolled = 0;
            t->clicked = 0;
        }
        if (fingers > t->max_fingers)
            t->max_fingers = fingers;
        rebase(t);
    }

    if (fingers > 0 && !typing) {
        double dxs = 0, dys = 0;
        int used = 0;

        for (int i = 0; i < TP_MAX_SLOTS; i++) {
            if (!t->s[i].active || t->s[i].palm || !t->s[i].has_pos)
                continue;
            dxs += (double)(t->s[i].x - t->pend_x[i]) / (double)t->res_x;
            dys += (double)(t->s[i].y - t->pend_y[i]) / (double)t->res_y;
            used++;
        }
        if (used > 0) {
            dxs /= used;                           /* mean finger travel in mm this frame */
            dys /= used;
            t->moved_mm += sqrt(dxs * dxs + dys * dys);
        }
        if (fingers == 1 && used == 1 && !t->btn_in) {
            double dt = (double)(now - t->last_t > 0 ? now - t->last_t : 8);
            double speed = sqrt(dxs * dxs + dys * dys) * 1000.0 / dt;                  /* mm/s */
            double gain = 1.0 + (speed / 300.0 > 1.4 ? 1.4 : speed / 300.0) + (double)t->cfg.speed * 0.08;
            double mx, my;
            int ix, iy;

            if (gain < 0.4)
                gain = 0.4;
            mx = dxs * MM_TO_COUNTS * gain + t->rem_x;
            my = dys * MM_TO_COUNTS * gain + t->rem_y;
            ix = (int)mx;
            iy = (int)my;
            t->rem_x = mx - ix;
            t->rem_y = my - iy;
            if ((ix || iy) && t->moved_mm > 0.3)  /* below 0.3 mm total the finger is resting, not moving: sensor noise */
                emit(out, &n, max, IN_MOTION, 0, 0, ix, iy);
        } else if (fingers == 2 && used >= 2 && !t->btn_in) {
            double sc = dys * (t->cfg.natural_scroll ? 1.0 : -1.0);   /* wheel +: away from the user = content moves down */

            t->rem_scroll += sc / SCROLL_MM_NOTCH;
            while (t->rem_scroll >= 1.0) {
                emit(out, &n, max, IN_WHEEL, 0, 0, 0, 1);
                t->rem_scroll -= 1.0;
                t->scrolled = 1;
            }
            while (t->rem_scroll <= -1.0) {
                emit(out, &n, max, IN_WHEEL, 0, 0, 0, -1);
                t->rem_scroll += 1.0;
                t->scrolled = 1;
            }
            if (t->moved_mm > TAP_MAX_MM)
                t->scrolled = 1;
        }
    }
    for (int i = 0; i < TP_MAX_SLOTS; i++) {
        t->pend_x[i] = t->s[i].x;
        t->pend_y[i] = t->s[i].y;
    }

    /* physical click */
    if (t->dirty & 1) {                             /* BTN_LEFT changed in this frame */
        if (t->btn_in && t->btn_out == 0) {
            int b = BTN_LEFT;

            if (fingers >= 3)
                b = BTN_MIDDLE;
            else if (fingers == 2 || right_zone(t))
                b = BTN_RIGHT;
            t->btn_out = b;
            t->clicked = 1;
            emit(out, &n, max, IN_BUTTON, b, 1, 0, 0);
        } else if (!t->btn_in && t->btn_out) {
            emit(out, &n, max, IN_BUTTON, t->btn_out, 0, 0, 0);
            t->btn_out = 0;
        }
    }

    /* end of a gesture: tap? */
    if (fingers == 0 && t->prev_n > 0 && t->session) {
        long long dur = now - t->t_start;

        if (t->cfg.tap && !t->clicked && !t->scrolled && !typing && dur <= TAP_MAX_MS && t->moved_mm <= TAP_MAX_MM &&
            t->max_fingers >= 1 && t->max_fingers <= 3) {
            int b = t->max_fingers == 1 ? BTN_LEFT : t->max_fingers == 2 ? BTN_RIGHT : BTN_MIDDLE;

            emit(out, &n, max, IN_BUTTON, b, 1, 0, 0);
            emit(out, &n, max, IN_BUTTON, b, 0, 0, 0);
        }
        t->session = 0;
        t->rem_scroll = 0;
    }
    t->prev_n = fingers;
    t->last_t = now;
    t->dirty = 0;
    return n;
}

int touchpad_feed(Touchpad *t, const struct input_event *ev, long long now_ms, long long last_key_ms, InEvent *out, int max)
{
    TpSlot *s = &t->s[t->cur >= 0 && t->cur < TP_MAX_SLOTS ? t->cur : 0];

    switch (ev->type) {
    case EV_ABS:
        switch (ev->code) {
        case ABS_MT_SLOT:
            t->cur = ev->value >= 0 && ev->value < TP_MAX_SLOTS ? ev->value : TP_MAX_SLOTS - 1;
            break;
        case ABS_MT_TRACKING_ID:
            if (ev->value < 0) {
                s->active = 0;
                s->palm = 0;
                s->has_pos = s->hx = s->hy = 0;
            } else {
                memset(s, 0, sizeof(*s));
                s->active = 1;
                s->t_down = now_ms;
            }
            break;
        case ABS_MT_POSITION_X:
        case ABS_X:
            if (ev->code == ABS_X && t->has_mt)
                break;
            if (ev->code == ABS_X)
                s = &t->s[0];
            s->x = ev->value;
            if (!s->hx) {
                s->hx = 1;
                s->start_x = ev->value;
                t->pend_x[s - t->s] = ev->value;      /* the first sample is the origin of the deltas, never a jump */
            }
            s->has_pos = s->hx && s->hy;
            break;
        case ABS_MT_POSITION_Y:
        case ABS_Y:
            if (ev->code == ABS_Y && t->has_mt)
                break;
            if (ev->code == ABS_Y)
                s = &t->s[0];
            s->y = ev->value;
            if (!s->hy) {
                s->hy = 1;
                s->start_y = ev->value;
                t->pend_y[s - t->s] = ev->value;
            }
            s->has_pos = s->hx && s->hy;
            break;
        case ABS_MT_TOOL_TYPE:
            if (ev->value == 2 /* MT_TOOL_PALM */)
                s->palm = 1;
            break;
        case ABS_MT_TOUCH_MAJOR:
            s->major = ev->value;
            break;
        default:
            break;
        }
        break;
    case EV_KEY:
        if (ev->code == BTN_LEFT) {
            t->btn_in = ev->value != 0;
            t->dirty |= 1;
        } else if (!t->has_mt) {
            /* single-touch pads: BTN_TOUCH is the finger; BTN_TOOL_DOUBLETAP / TRIPLETAP only count fingers (no second position) */
            if (ev->code == BTN_TOUCH || ev->code == BTN_TOOL_FINGER) {
                t->st_down = ev->value != 0;
                t->s[0].active = t->st_down;
                if (!t->st_down) {
                    t->s[0].has_pos = t->s[0].hx = t->s[0].hy = 0;
                    t->s[0].palm = 0;
                } else {
                    t->s[0].t_down = now_ms;
                }
            }
        }
        break;
    case EV_SYN:
        if (ev->code == SYN_REPORT)
            return frame(t, now_ms, last_key_ms, out, max);
        if (ev->code == SYN_DROPPED) {
            int n = 0;

            memset(t->s, 0, sizeof(t->s));
            t->prev_n = 0;
            t->session = 0;
            if (t->btn_out) {
                emit(out, &n, max, IN_BUTTON, t->btn_out, 0, 0, 0);
                t->btn_out = 0;
                t->btn_in = 0;
            }
            return n;
        }
        break;
    default:
        break;
    }
    return 0;
}
