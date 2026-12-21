/*
 * aether-audiod - sound control daemon (ASS service "audiod"). docs/audio.md.
 *
 * Owns the ALSA mixer of the first usable card: restores (or first-run initialises) the levels, follows headphone/mic jack
 * changes (control events, with a 1 s re-check as a backstop) and applies the speaker/headphone/microphone route, and serves
 * volume/mute/tone requests over the "audiod" IPC service. Volume and mute changes are limited to root and the active-session
 * user. It is NOT a PCM mixing server (docs/audio.md, "What is not here").
 */
#define _GNU_SOURCE
#include "audio.h"
#include "../hwd/hwd_common.h"
#include "../ipc/aipc_daemon.h"
#include "../ipc/aperm.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    const char *root;
    AudioCtl    ctl;
    int         have_ctl;
    AudioCard   card;
    AudioElem   elems[AUDIO_MAX_ELEMS];
    int         nelems;
    AudioMixer  mix;
    int         hp, mic;              /* last jack state, -1 unknown */
    time_t      last_check, last_open_try;
    int         defaults_done;
} Audiod;

static Audiod A;

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    fputs("audiod: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static void state_file(char *out, size_t sz)
{
    hwd_path(out, sz, A.root, "/var/lib/aether/audio/state");
}

static void save_levels(void)
{
    char p[PATH_MAX], v[16], dir[PATH_MAX];
    int pct, mute, mp, mm;

    hwd_path(dir, sizeof(dir), A.root, "/var/lib/aether/audio");
    aperm_ensure_dir(dir, 0755, 0, 0, NULL, 0);
    state_file(p, sizeof(p));
    if (audio_get_volume(&A.ctl, &A.mix, &pct, &mute) == 0) {
        snprintf(v, sizeof(v), "%d", pct);
        hwd_state_set(p, "volume", v);
        hwd_state_set(p, "muted", mute ? "1" : "0");
    }
    if (audio_get_mic(&A.ctl, &A.mix, &mp, &mm) == 0)
        hwd_state_set(p, "mic_muted", mm ? "1" : "0");
}

static void apply_route(void)
{
    int hp, mic;
    AudioRoute r;
    int n;

    if (audio_jacks(&A.ctl, &A.mix, &hp, &mic) != 0) {
        hp = 0;                                  /* a card without jack controls: the speakers are the route */
        mic = 0;
    }
    A.hp = hp;
    A.mic = mic;
    r = audio_route_decide(hp > 0, mic > 0);
    n = audio_apply_route(&A.ctl, &A.mix, &r);
    logf_("route: headphone=%d mic=%d -> speaker=%d headphone=%d headset_mic=%d (%d control(s))", hp, mic, r.speaker_on,
          r.headphone_on, r.headset_mic, n);
}

static int open_card(void)
{
    AudioCard cards[AUDIO_MAX_CARDS];
    int n = audio_cards(A.root, cards, AUDIO_MAX_CARDS);

    for (int i = 0; i < n; i++) {
        AudioCtl c;
        int ne;

        /* skip HDMI-only cards: pick the first card with a speaker/headphone/master control */
        if (audio_ctl_open(A.root, cards[i].index, &c) != 0)
            continue;
        ne = audio_ctl_list(&c, A.elems, AUDIO_MAX_ELEMS);
        if (ne <= 0) {
            audio_ctl_close(&c);
            continue;
        }
        audio_mixer_probe(A.elems, ne, &A.mix);
        if (!A.mix.have) {
            audio_ctl_close(&c);
            continue;
        }
        A.ctl = c;
        A.nelems = ne;
        A.card = cards[i];
        A.have_ctl = 1;
        audio_ctl_subscribe(&A.ctl);
        logf_("using card %d [%s] %s (%d controls)", cards[i].index, cards[i].id, cards[i].name, ne);
        return 0;
    }
    return -1;
}

static void restore_or_init(void)
{
    char p[PATH_MAX], v[16];
    int pct = 70;

    state_file(p, sizeof(p));
    if (!A.defaults_done) {
        int n = audio_init_defaults(&A.ctl, &A.mix);

        logf_("first-run mixer defaults: %d control(s) set", n);
        A.defaults_done = 1;
    }
    if (hwd_state_get(p, "volume", v, sizeof(v)) == 0) {
        char *end;
        long x = strtol(v, &end, 10);

        if (*v && !*end && x >= 0 && x <= 100)
            pct = (int)x;
    }
    audio_set_volume(&A.ctl, &A.mix, pct);
    if (hwd_state_get(p, "muted", v, sizeof(v)) == 0 && strcmp(v, "1") == 0)
        audio_set_mute(&A.ctl, &A.mix, 1);
    if (hwd_state_get(p, "mic_muted", v, sizeof(v)) == 0 && strcmp(v, "1") == 0)
        audio_set_mic_mute(&A.ctl, &A.mix, 1);
    apply_route();
}

static void tick(void *ctx)
{
    time_t now = time(NULL);

    (void)ctx;
    if (!A.have_ctl) {
        if (now - A.last_open_try >= 5) {               /* sound cards can appear late (USB audio) */
            A.last_open_try = now;
            if (open_card() == 0)
                restore_or_init();
        }
        return;
    }
    if (now != A.last_check) {
        int hp, mic;

        A.last_check = now;
        audio_ctl_drain_events(&A.ctl);
        if (audio_jacks(&A.ctl, &A.mix, &hp, &mic) == 0 && (hp != A.hp || mic != A.mic))
            apply_route();
    }
}

static int extra_fds(void *ctx, struct pollfd *pf, int max)
{
    (void)ctx;
    if (!A.have_ctl || max < 1)
        return 0;
    pf[0].fd = A.ctl.fd;
    pf[0].events = POLLIN;
    pf[0].revents = 0;
    return 1;
}

static void extra_ready(void *ctx, const struct pollfd *pf, int n)
{
    int hp, mic;

    (void)ctx;
    if (n < 1 || !(pf[0].revents & POLLIN))
        return;
    audio_ctl_drain_events(&A.ctl);
    if (audio_jacks(&A.ctl, &A.mix, &hp, &mic) == 0 && (hp != A.hp || mic != A.mic))
        apply_route();
}

#define NEED_USER(who, r) do { if (!hwd_uid_is_active_user(A.root, (who)->uid)) \
        return aipc_fail((r), AIPC_E_DENIED, "only root or the user at the keyboard (the active session) may do this"); } while (0)
#define NEED_CARD(r) do { if (!A.have_ctl) return aipc_fail((r), AIPC_E_NOT_FOUND, "no usable sound card"); } while (0)

static int parse_int(const char *s, int lo, int hi, int *out)
{
    char *end;
    long v = strtol(s, &end, 10);

    if (!*s || *end || v < lo || v > hi)
        return -1;
    *out = (int)v;
    return 0;
}

static int h_status(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    int pct, mute, mp, mm;

    (void)c; (void)w; (void)argc; (void)argv;
    NEED_CARD(r);
    if (audio_get_volume(&A.ctl, &A.mix, &pct, &mute) == 0)
        aipc_reply_line(r, "volume %d muted %d", pct, mute);
    if (audio_get_mic(&A.ctl, &A.mix, &mp, &mm) == 0)
        aipc_reply_line(r, "mic %d muted %d", mp, mm);
    aipc_reply_line(r, "card %d %s", A.card.index, A.card.name);
    aipc_reply_line(r, "headphone %d mic_jack %d", A.hp, A.mic);
    return 0;
}

static int h_volume(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    int p;

    (void)c; (void)argc;
    NEED_USER(w, r);
    NEED_CARD(r);
    if (parse_int(argv[0], 0, 100, &p) != 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "volume 0..100");
    if (audio_set_volume(&A.ctl, &A.mix, p) != 0)
        return aipc_fail(r, AIPC_E_FAILED, "this card has no volume control");
    save_levels();
    aipc_reply_line(r, "volume %d", p);
    return 0;
}

static int h_volume_step(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    int d, pct, mute, np;

    (void)c; (void)argc;
    NEED_USER(w, r);
    NEED_CARD(r);
    if (parse_int(argv[0], -100, 100, &d) != 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "delta -100..100");
    if (audio_get_volume(&A.ctl, &A.mix, &pct, &mute) != 0)
        return aipc_fail(r, AIPC_E_FAILED, "this card has no volume control");
    np = pct + d < 0 ? 0 : (pct + d > 100 ? 100 : pct + d);
    if (audio_set_volume(&A.ctl, &A.mix, np) != 0)
        return aipc_fail(r, AIPC_E_FAILED, "volume write refused");
    save_levels();
    aipc_reply_line(r, "volume %d", np);
    return 0;
}

static int h_mute(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    int pct, mute, want;

    (void)c; (void)argc;
    NEED_USER(w, r);
    NEED_CARD(r);
    if (strcmp(argv[0], "on") == 0) want = 1;
    else if (strcmp(argv[0], "off") == 0) want = 0;
    else if (strcmp(argv[0], "toggle") == 0) want = audio_get_volume(&A.ctl, &A.mix, &pct, &mute) == 0 ? !mute : 1;
    else return aipc_fail(r, AIPC_E_INVALID_ARG, "mute on|off|toggle");
    if (audio_set_mute(&A.ctl, &A.mix, want) != 0)
        return aipc_fail(r, AIPC_E_FAILED, "this card has no mute switch");
    save_levels();
    aipc_reply_line(r, "muted %d", want);
    return 0;
}

static int h_mic_mute(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    int pct, mute, want;

    (void)c; (void)argc;
    NEED_USER(w, r);
    NEED_CARD(r);
    if (strcmp(argv[0], "on") == 0) want = 1;
    else if (strcmp(argv[0], "off") == 0) want = 0;
    else if (strcmp(argv[0], "toggle") == 0) want = audio_get_mic(&A.ctl, &A.mix, &pct, &mute) == 0 ? !mute : 1;
    else return aipc_fail(r, AIPC_E_INVALID_ARG, "mic-mute on|off|toggle");
    if (audio_set_mic_mute(&A.ctl, &A.mix, want) != 0)
        return aipc_fail(r, AIPC_E_FAILED, "this card has no capture switch");
    save_levels();
    aipc_reply_line(r, "mic_muted %d", want);
    return 0;
}

static int h_route(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    (void)c; (void)w; (void)argc; (void)argv;
    NEED_CARD(r);
    aipc_reply_line(r, "headphone %d", A.hp);
    aipc_reply_line(r, "mic_jack %d", A.mic);
    aipc_reply_line(r, "speaker_switch %s", A.mix.f_speaker_sw ? "yes" : "no");
    aipc_reply_line(r, "headphone_switch %s", A.mix.f_hp_sw ? "yes" : "no");
    aipc_reply_line(r, "auto_mute %s", A.mix.f_automute ? "yes" : "no");
    aipc_reply_line(r, "capture_source %s", A.mix.f_cap_source ? "yes" : "no");
    return 0;
}

static int h_controls(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    (void)c; (void)w; (void)argc; (void)argv;
    NEED_CARD(r);
    for (int i = 0; i < A.nelems; i++) {
        const AudioElem *e = &A.elems[i];
        long v[4] = { 0, 0, 0, 0 };

        audio_ctl_read(&A.ctl, e, v, 4);
        aipc_reply_line(r, "%u iface=%d type=%d count=%d range=%ld..%ld rw=%d v=%ld,%ld '%s'", e->numid, e->iface, (int)e->type,
                        e->count, e->min, e->max, e->writable, v[0], v[1], e->name);
    }
    return 0;
}

static int h_cards(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    AudioCard cards[AUDIO_MAX_CARDS];
    int n = audio_cards(A.root, cards, AUDIO_MAX_CARDS);

    (void)c; (void)w; (void)argc; (void)argv;
    for (int i = 0; i < n; i++)
        aipc_reply_line(r, "card%d id=%s name=%s%s", cards[i].index, cards[i].id, cards[i].name,
                        A.have_ctl && A.card.index == cards[i].index ? " (mixer)" : "");
    return 0;
}

/* tone CHANNEL: plays in a child so the daemon keeps serving; 1.2 s, 440 Hz, level 25 */
static int h_tone(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    int ch = 0;
    pid_t pid;

    (void)c;
    NEED_USER(w, r);
    NEED_CARD(r);
    if (argc > 0) {
        if (strcmp(argv[0], "left") == 0) ch = 1;
        else if (strcmp(argv[0], "right") == 0) ch = 2;
        else if (strcmp(argv[0], "both") != 0) return aipc_fail(r, AIPC_E_INVALID_ARG, "tone [left|right|both]");
    }
    pid = fork();
    if (pid == 0) {
        signal(SIGTERM, SIG_DFL);
        _exit(audio_play_tone(A.root, A.card.index, 0, 440, 1200, ch, 25) == 0 ? 0 : 1);
    }
    if (pid < 0)
        return aipc_fail(r, AIPC_E_FAILED, "cannot start the tone");
    aipc_reply_line(r, "playing 440 Hz on card %d device 0 (%s)", A.card.index, ch == 1 ? "left" : ch == 2 ? "right" : "both");
    return 0;
}

static const AipcMethod kMethods[] = {
    { "status",      AIPC_ACL_ANY, 0, 0, h_status,      "volume, mute, jacks" },
    { "cards",       AIPC_ACL_ANY, 0, 0, h_cards,       "sound cards" },
    { "route",       AIPC_ACL_ANY, 0, 0, h_route,       "jack state and routing capabilities" },
    { "controls",    AIPC_ACL_ANY, 0, 0, h_controls,    "all mixer controls of the card" },
    { "volume",      AIPC_ACL_ANY, 1, 1, h_volume,      "volume PERCENT (active user or root)" },
    { "volume-step", AIPC_ACL_ANY, 1, 1, h_volume_step, "volume-step DELTA (active user or root)" },
    { "mute",        AIPC_ACL_ANY, 1, 1, h_mute,        "mute on|off|toggle (active user or root)" },
    { "mic-mute",    AIPC_ACL_ANY, 1, 1, h_mic_mute,    "mic-mute on|off|toggle (active user or root)" },
    { "tone",        AIPC_ACL_ANY, 0, 1, h_tone,        "tone [left|right|both]: 1.2 s test tone (active user or root)" },
};
static const AipcService kService = { "audiod", kMethods, sizeof(kMethods) / sizeof(kMethods[0]), 0 };

static void started(void *ctx)
{
    (void)ctx;
    A.hp = A.mic = -1;
    signal(SIGCHLD, SIG_IGN);                                       /* tone children are never waited for */
    if (open_card() == 0)
        restore_or_init();
    else
        logf_("no sound card with a mixer yet; will retry");
}

static void stopping(void *ctx)
{
    (void)ctx;
    if (A.have_ctl) {
        save_levels();
        audio_ctl_close(&A.ctl);
    }
}

int main(int argc, char **argv)
{
    const char *ipc = NULL;
    AipcDaemon d;

    A.root = "";
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc)
            A.root = argv[++i];
        else if (strcmp(argv[i], "--ipc-dir") == 0 && i + 1 < argc)
            ipc = argv[++i];
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            puts("usage: aether-audiod [--root DIR] [--ipc-dir DIR]\n  ALSA mixer, jack routing and tone service \"audiod\" (docs/audio.md).");
            return 0;
        } else {
            fprintf(stderr, "aether-audiod: unknown argument '%s'\n", argv[i]);
            return 2;
        }
    }
    memset(&d, 0, sizeof(d));
    d.name = "audiod";
    d.svc = &kService;
    d.sock_mode = 0666;
    d.tick_ms = 1000;
    d.tick = tick;
    d.started = started;
    d.extra_fds = extra_fds;
    d.extra_ready = extra_ready;
    d.stopping = stopping;
    return aipc_daemon_run(&d, ipc);
}
