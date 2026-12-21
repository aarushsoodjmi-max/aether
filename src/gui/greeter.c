/* aether-greeter: the sign-in screen AND the screen locker (one UI, two jobs; docs/screenlock.md, docs/greeter.md).
 *
 *   aether-greeter            sign-in: user name + password are sent to aether-dm over its socket. Runs as the unprivileged
 *                             system user "aether-greeter" in the greeter's own compositor; it never sees a hash and holds no
 *                             privilege: the dm authenticates through src/auth and decides.
 *   aether-lock [--resume]    lock the current session: tells sessiond (session-lock), shows a WK_LOCK surface, and only a
 *                             successful `session-unlock` (password checked by src/auth, service "screenlock") ends it.
 *                             --resume: re-attach after the previous locker died (the compositor starts it; the session is
 *                             already locked).
 * Both use a WK_LOCK window: the compositor routes ALL input to it and draws nothing else. On a failure to talk to the
 * session manager the screen stays LOCKED (fail closed); the only exit paths that destroy the window are a successful unlock
 * and a successful sign-in hand-off - every other path just closes the socket, which leaves the compositor locked. */
#define _GNU_SOURCE
#include "../ipc/aipc.h"
#include "../login/logincommon.h"
#include "ui.h"

#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define KEY_TAB_CODE 15

static int lock_mode, user_w = -1, pw_w = -1, msg_w = -1, btn_w = -1, busy;
static char who[64], sid[64];
static UiWindow *g_w;

static void say(const char *t, uint32_t col) { ui_set_text(g_w, msg_w, t); ui_set_colors(g_w, msg_w, col, 0); ui_redraw(g_w); }

static int dm_call(const char *user, const char *pw, char *out, size_t outsz)
{
    char path[300]; AipcResult res; const char *a[2] = { user, pw };
    if (aipc_socket_path(path, sizeof path, "/run/aether/dm", "greeter") < 0) return -1;
    AipcCode c = aipc_call(path, "login", a, 2, 30000, out, outsz, &res);
    if (c != AIPC_OK) { snprintf(out, outsz, "%s", res.message); return (int)c ? (int)c : -1; }
    return 0;
}

static void submit(void)
{
    char out[256] = "";
    if (busy) return;
    busy = 1;
    const char *pw = g_w->wid[pw_w].text;
    if (!pw[0]) { say("Enter your password.", TH_WARN); busy = 0; return; }
    say(lock_mode ? "Checking..." : "Signing in...", TH_TEXT2);
    int rc;
    if (lock_mode) {
        char a1[80], a2[340]; snprintf(a1, sizeof a1, "%s", sid); snprintf(a2, sizeof a2, "password=%s", pw);
        const char *a[2] = { a1, a2 };
        rc = sessiond_call("session-unlock", a, 2, out, sizeof out);
        memset(a2, 0, sizeof a2);
    } else {
        const char *u = g_w->wid[user_w].text;
        rc = u[0] ? dm_call(u, pw, out, sizeof out) : -2;
        if (rc == -2) snprintf(out, sizeof out, "Enter a user name.");
    }
    ui_wipe_entry(g_w, pw_w);
    if (rc == 0) {
        if (lock_mode) { ui_destroy(g_w); _exit(0); }   /* the ONLY path that releases the lock */
        say("Starting your session...", TH_OK);
        _exit(0);                                          /* no ui_destroy: the greeter stays black until the dm replaces it */
    }
    /* one generic text for a refusal; the framework already logged the detail */
    say(lock_mode ? "Incorrect password." : "Login incorrect.", TH_ERR);
    if (rc != 0 && out[0] && strstr(out, "locked")) say("This account is temporarily locked.", TH_ERR);
    busy = 0;
}

static void on_btn(UiWindow *w, int widget, void *u) { (void)w; (void)widget; (void)u; submit(); }
static void on_key(UiWindow *w, int key, int ascii, int pressed)
{
    if (!pressed) return;
    if (ascii == '\n' || ascii == '\r') {
        /* Enter in the username field advances to the password field.
         * Enter in the password field submits the credentials. */
        if (!lock_mode && w->focus == user_w) {
            w->focus = pw_w;
            ui_redraw(w);
        } else {
            submit();
        }
        return;
    }
    if (key == KEY_TAB_CODE && !lock_mode) {
        w->focus = (w->focus == user_w) ? pw_w : user_w;
        ui_redraw(w);
    }
}
static void draw_card(UiWindow *w, int i, Surface *s)
{
    const UiWidget *x = &w->wid[i];
    gfx_rrect(s, x->r, TH_R_MENU, TH_BORDER);
    gfx_rrect(s, rect_make(x->r.x + 1, x->r.y + 1, x->r.w - 2, x->r.h - 2), TH_R_MENU - 1, TH_WINDOW);
}

int main(int argc, char **argv)
{
    const char *me = strrchr(argv[0], '/'); me = me ? me + 1 : argv[0];
    lock_mode = strstr(me, "lock") != NULL;
    int resume = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--resume")) resume = 1;
        else if (!strcmp(argv[i], "--lock")) lock_mode = 1;
        else { fprintf(stderr, "usage: aether-greeter | aether-lock [--resume]\n"); return 2; }
    }
    if (geteuid() == 0 && !getenv("AETHER_ALLOW_ROOT_UI")) { fprintf(stderr, "%s: refusing to run as root\n", me); return 1; }

    if (lock_mode) {
        const char *s = getenv("AETHER_SESSION");
        if (!s || !*s || strlen(s) >= sizeof sid || strspn(s, "s0123456789") != strlen(s)) { fprintf(stderr, "aether-lock: no session (AETHER_SESSION)\n"); return 1; }
        snprintf(sid, sizeof sid, "%s", s);
        struct passwd *pw = getpwuid(getuid());                 /* display name only; authentication never uses this */
        snprintf(who, sizeof who, "%s", pw ? pw->pw_name : "user");
    }
    static UiWindow w; char err[160];
    g_w = &w;
    if (ui_connect(&w, err, sizeof err) != 0) { fprintf(stderr, "%s: %s\n", me, err); return 1; }
    w.bg = TH_VOID;
    if (ui_create(&w, lock_mode ? "lock" : "sign-in", WK_LOCK, w.screen_w, w.screen_h, 0, 0, err, sizeof err) != 0) { fprintf(stderr, "%s: %s\n", me, err); return 1; }
    /* From here the screen is locked. Tell sessiond (not on --resume: it already knows). A failure is shown, never ignored,
     * and never unlocks. */
    int cw = 380, ch = lock_mode ? 230 : 290, cx = (w.screen_w - cw) / 2, cy = (w.screen_h - ch) / 2;
    ui_custom(&w, rect_make(cx, cy, cw, ch), draw_card, NULL, NULL, 0, UI_ALL_PAGES);
    ui_label_ex(&w, cx + 28, cy + 24, lock_mode ? "Screen locked" : "Welcome to Aether", TH_TEXT, FW_MEDIUM, TY_BODY_PX, UI_ALL_PAGES);
    int y = cy + 62;
    if (lock_mode) {
        char l[96]; snprintf(l, sizeof l, "%s", who);
        ui_label(&w, cx + 28, y, l, TH_TEXT2, UI_ALL_PAGES); y += 34;
    } else {
        user_w = ui_entry(&w, rect_make(cx + 28, y, cw - 56, 36), "User name", NULL, NULL, UI_ALL_PAGES); y += 50;
    }
    pw_w = ui_entry_secret(&w, rect_make(cx + 28, y, cw - 56, 36), "Password", NULL, NULL, UI_ALL_PAGES); y += 50;
    msg_w = ui_label(&w, cx + 28, y, "", TH_TEXT2, UI_ALL_PAGES); y += 30;
    btn_w = ui_button_primary(&w, rect_make(cx + 28, y, cw - 56, 36), lock_mode ? "Unlock" : "Sign in", on_btn, NULL, UI_ALL_PAGES);
    (void)btn_w;
    w.focus = lock_mode ? pw_w : user_w;
    w.on_key = on_key;
    ui_redraw(&w);
    if (lock_mode && !resume) {
        char out[200]; const char *a[1] = { sid };
        if (sessiond_call("session-lock", a, 1, out, sizeof out) != 0) say("The session manager is not answering; the screen stays locked.", TH_WARN);
    }
    ui_run(&w);
    /* ui_run returns when the window was closed (compositor gone) or the socket died: leave the screen locked */
    _exit(1);
}
