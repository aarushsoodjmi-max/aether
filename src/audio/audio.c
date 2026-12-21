#define _GNU_SOURCE
#include "audio.h"
#include "../hwd/hwd_common.h"
#include "../ipc/aperm.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <sound/asound.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* ---------------------------------------------------------------------------------------------- cards */

int audio_cards(const char *root, AudioCard *out, int max)
{
    char path[PATH_MAX], *txt, *save = NULL, *ln;
    int n = 0;

    if (hwd_path(path, sizeof(path), root, "/proc/asound/cards") != 0 || !(txt = hwd_read_text(path, 8192)))
        return 0;
    for (ln = strtok_r(txt, "\n", &save); ln && n < max; ln = strtok_r(NULL, "\n", &save)) {
        int idx;
        char id[24], drv[24], name[64];

        if (sscanf(ln, " %d [%23[^]]]: %23s - %63[^\n]", &idx, id, drv, name) != 4)
            continue;
        out[n].index = idx;
        for (size_t i = strlen(id); i > 0 && id[i - 1] == ' '; i--)
            id[i - 1] = '\0';
        snprintf(out[n].id, sizeof(out[n].id), "%s", id);
        snprintf(out[n].name, sizeof(out[n].name), "%s", name);
        n++;
    }
    free(txt);
    return n;
}

/* --------------------------------------------------------------------------------------- control access */

int audio_ctl_open(const char *root, int card, AudioCtl *c)
{
    char path[PATH_MAX];

    if (card < 0 || card > 31 || hwd_path(path, sizeof(path), root, "/dev/snd/controlC%d", card) != 0) {
        errno = EINVAL;
        return -1;
    }
    c->fd = open(path, O_RDWR | O_CLOEXEC | O_NONBLOCK);
    c->card = card;
    return c->fd < 0 ? -1 : 0;
}

void audio_ctl_close(AudioCtl *c)
{
    if (c->fd >= 0)
        close(c->fd);
    c->fd = -1;
}

static AudioElemType map_type(int t)
{
    switch (t) {
    case SNDRV_CTL_ELEM_TYPE_BOOLEAN: return AE_BOOL;
    case SNDRV_CTL_ELEM_TYPE_INTEGER: return AE_INT;
    case SNDRV_CTL_ELEM_TYPE_ENUMERATED: return AE_ENUM;
    case SNDRV_CTL_ELEM_TYPE_BYTES: return AE_BYTES;
    default: return AE_OTHER;
    }
}

int audio_ctl_list(AudioCtl *c, AudioElem *out, int max)
{
    struct snd_ctl_elem_list l;
    struct snd_ctl_elem_id *ids;
    int n = 0;

    memset(&l, 0, sizeof(l));
    if (ioctl(c->fd, SNDRV_CTL_IOCTL_ELEM_LIST, &l) < 0)
        return -1;
    if (l.count == 0)
        return 0;
    if (l.count > AUDIO_MAX_ELEMS)
        l.count = AUDIO_MAX_ELEMS;
    ids = calloc(l.count, sizeof(*ids));
    if (!ids)
        return -1;
    l.space = l.count;
    l.pids = ids;
    if (ioctl(c->fd, SNDRV_CTL_IOCTL_ELEM_LIST, &l) < 0) {
        free(ids);
        return -1;
    }
    for (unsigned i = 0; i < l.used && n < max; i++) {
        struct snd_ctl_elem_info info;
        AudioElem *e = &out[n];

        memset(&info, 0, sizeof(info));
        info.id.numid = ids[i].numid;
        if (ioctl(c->fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) < 0)
            continue;
        memset(e, 0, sizeof(*e));
        e->numid = ids[i].numid;
        snprintf(e->name, sizeof(e->name), "%.47s", (const char *)ids[i].name);
        e->iface = (int)ids[i].iface;
        e->type = map_type((int)info.type);
        e->count = (int)info.count;
        e->writable = (info.access & SNDRV_CTL_ELEM_ACCESS_WRITE) != 0;
        if (e->type == AE_INT) {
            e->min = (long)info.value.integer.min;
            e->max = (long)info.value.integer.max;
            e->step = (long)info.value.integer.step;
        }
        if (e->type == AE_BOOL || e->type == AE_INT || e->type == AE_ENUM) {
            long v[4] = { 0, 0, 0, 0 };

            if (audio_ctl_read(c, e, v, 4) == 0)
                memcpy(e->value, v, sizeof(v));
        }
        n++;
    }
    free(ids);
    return n;
}

int audio_ctl_read(AudioCtl *c, const AudioElem *e, long *vals, int n)
{
    struct snd_ctl_elem_value v;
    int cnt = n < e->count ? n : e->count;

    memset(&v, 0, sizeof(v));
    v.id.numid = e->numid;
    if (ioctl(c->fd, SNDRV_CTL_IOCTL_ELEM_READ, &v) < 0)
        return -1;
    for (int i = 0; i < cnt && i < 128; i++)
        vals[i] = e->type == AE_ENUM ? (long)v.value.enumerated.item[i] : (long)v.value.integer.value[i];
    return 0;
}

int audio_ctl_write(AudioCtl *c, const AudioElem *e, const long *vals, int n)
{
    struct snd_ctl_elem_value v;

    memset(&v, 0, sizeof(v));
    v.id.numid = e->numid;
    if (ioctl(c->fd, SNDRV_CTL_IOCTL_ELEM_READ, &v) < 0)      /* start from the current state so untouched channels keep their value */
        return -1;
    for (int i = 0; i < e->count && i < 128; i++) {
        long x = vals[i < n ? i : n - 1];

        if (e->type == AE_ENUM)
            v.value.enumerated.item[i] = (unsigned)x;
        else
            v.value.integer.value[i] = x;
    }
    return ioctl(c->fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &v) < 0 ? -1 : 0;
}

int audio_ctl_subscribe(AudioCtl *c)
{
    int on = 1;

    return ioctl(c->fd, SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS, &on) < 0 ? -1 : 0;
}

int audio_ctl_drain_events(AudioCtl *c)
{
    struct snd_ctl_event ev;
    int n = 0;

    while (read(c->fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev))
        n++;
    return n;
}

/* ------------------------------------------------------------------------------------------ mixer roles */

static int name_is(const AudioElem *e, const char *name)
{
    return strcmp(e->name, name) == 0;
}

#define TAKE(field, flag, e) do { if (!m->flag) { m->field = *(e); m->flag = 1; } } while (0)

void audio_mixer_probe(const AudioElem *el, int n, AudioMixer *m)
{
    memset(m, 0, sizeof(*m));
    for (int i = 0; i < n; i++) {
        const AudioElem *e = &el[i];

        if (e->iface == SNDRV_CTL_ELEM_IFACE_MIXER) {
            if (name_is(e, "Master Playback Volume")) TAKE(master_vol, f_master_vol, e);
            else if (name_is(e, "Master Playback Switch")) TAKE(master_sw, f_master_sw, e);
            else if (name_is(e, "Speaker Playback Volume")) TAKE(speaker_vol, f_speaker_vol, e);
            else if (name_is(e, "Speaker Playback Switch")) TAKE(speaker_sw, f_speaker_sw, e);
            else if (name_is(e, "Headphone Playback Volume")) TAKE(hp_vol, f_hp_vol, e);
            else if (name_is(e, "Headphone Playback Switch")) TAKE(hp_sw, f_hp_sw, e);
            else if (name_is(e, "PCM Playback Volume")) TAKE(pcm_vol, f_pcm_vol, e);
            else if (name_is(e, "Capture Volume")) TAKE(cap_vol, f_cap_vol, e);
            else if (name_is(e, "Capture Switch")) TAKE(cap_sw, f_cap_sw, e);
            else if (name_is(e, "Mic Boost Volume") || name_is(e, "Internal Mic Boost Volume")) TAKE(mic_boost, f_mic_boost, e);
            else if (name_is(e, "Auto-Mute Mode")) TAKE(automute, f_automute, e);
            else if (name_is(e, "Input Source") || name_is(e, "Capture Source")) TAKE(cap_source, f_cap_source, e);
        } else if (e->iface == SNDRV_CTL_ELEM_IFACE_CARD) {
            if (strstr(e->name, "Headphone Jack") && !strstr(e->name, "Phantom")) TAKE(hp_jack, f_hp_jack, e);
            else if (strstr(e->name, "Mic Jack") && !strstr(e->name, "Phantom")) TAKE(mic_jack, f_mic_jack, e);
        }
    }
    m->have = m->f_master_vol || m->f_speaker_vol || m->f_pcm_vol || m->f_hp_vol;
}

int audio_raw_to_percent(long raw, long min, long max)
{
    if (max <= min)
        return 0;
    if (raw < min)
        raw = min;
    if (raw > max)
        raw = max;
    return (int)(((raw - min) * 100 + (max - min) / 2) / (max - min));
}

long audio_percent_to_raw(int percent, long min, long max)
{
    if (percent < 0)
        percent = 0;
    if (percent > 100)
        percent = 100;
    if (max <= min)
        return min;
    return min + ((max - min) * percent + 50) / 100;
}

AudioRoute audio_route_decide(int hp, int mic)
{
    AudioRoute r;

    r.headphone_on = hp ? 1 : 0;
    r.speaker_on = hp ? 0 : 1;
    r.headset_mic = (hp && mic) ? 1 : 0;
    return r;
}

int audio_source_kind(const char *n)
{
    if (!n)
        return -1;
    if (strstr(n, "Headset") || strstr(n, "Headphone Mic") || strstr(n, "Line") || strstr(n, "External") ||
        (strstr(n, "Mic") && !strstr(n, "Internal") && !strstr(n, "Front") && !strstr(n, "Digital")))
        return 1;
    if (strstr(n, "Internal") || strstr(n, "Front Mic") || strstr(n, "Digital") || strstr(n, "Built"))
        return 0;
    return -1;
}

/* ---------------------------------------------------------------------------------------- high level */

static int set_vol(AudioCtl *c, const AudioElem *e, int percent)
{
    long raw = audio_percent_to_raw(percent, e->min, e->max);

    return audio_ctl_write(c, e, &raw, 1);
}

static int set_sw(AudioCtl *c, const AudioElem *e, int on)
{
    long v = on ? 1 : 0;

    return audio_ctl_write(c, e, &v, 1);
}

static const AudioElem *primary_vol(const AudioMixer *m)
{
    return m->f_master_vol ? &m->master_vol : m->f_pcm_vol ? &m->pcm_vol : m->f_speaker_vol ? &m->speaker_vol
           : m->f_hp_vol ? &m->hp_vol : NULL;
}

int audio_get_volume(AudioCtl *c, const AudioMixer *m, int *percent, int *muted)
{
    const AudioElem *v = primary_vol(m);
    long vals[2] = { 0, 0 };

    if (!v || audio_ctl_read(c, v, vals, 2) != 0)
        return -1;
    *percent = audio_raw_to_percent(vals[0] > vals[1] ? vals[0] : vals[1], v->min, v->max);
    *muted = 0;
    if (m->f_master_sw) {
        long sw[2] = { 1, 1 };

        if (audio_ctl_read(c, &m->master_sw, sw, 2) == 0)
            *muted = sw[0] == 0 && sw[1] == 0;
    }
    return 0;
}

int audio_set_volume(AudioCtl *c, const AudioMixer *m, int percent)
{
    const AudioElem *v = primary_vol(m);

    if (!v || set_vol(c, v, percent) != 0)
        return -1;
    if (m->f_master_sw)
        set_sw(c, &m->master_sw, 1);              /* moving the volume while muted is a request to hear it */
    return 0;
}

int audio_set_mute(AudioCtl *c, const AudioMixer *m, int mute)
{
    if (m->f_master_sw)
        return set_sw(c, &m->master_sw, !mute);
    /* no master switch: mute through the output switches that exist */
    {
        int ok = -1;

        if (m->f_speaker_sw && set_sw(c, &m->speaker_sw, !mute) == 0) ok = 0;
        if (m->f_hp_sw && set_sw(c, &m->hp_sw, !mute) == 0) ok = 0;
        return ok;
    }
}

int audio_get_mic(AudioCtl *c, const AudioMixer *m, int *percent, int *muted)
{
    long vals[2] = { 0, 0 };

    if (!m->f_cap_vol || audio_ctl_read(c, &m->cap_vol, vals, 2) != 0)
        return -1;
    *percent = audio_raw_to_percent(vals[0] > vals[1] ? vals[0] : vals[1], m->cap_vol.min, m->cap_vol.max);
    *muted = 0;
    if (m->f_cap_sw) {
        long sw[2] = { 1, 1 };

        if (audio_ctl_read(c, &m->cap_sw, sw, 2) == 0)
            *muted = sw[0] == 0 && sw[1] == 0;
    }
    return 0;
}

int audio_set_mic_mute(AudioCtl *c, const AudioMixer *m, int mute)
{
    return m->f_cap_sw ? set_sw(c, &m->cap_sw, !mute) : -1;
}

int audio_jacks(AudioCtl *c, const AudioMixer *m, int *hp, int *mic)
{
    long v[1];

    *hp = *mic = -1;
    if (m->f_hp_jack && audio_ctl_read(c, &m->hp_jack, v, 1) == 0)
        *hp = v[0] != 0;
    if (m->f_mic_jack && audio_ctl_read(c, &m->mic_jack, v, 1) == 0)
        *mic = v[0] != 0;
    return (*hp < 0 && *mic < 0) ? -1 : 0;
}

/* enum item names for a capture-source control */
static int enum_item_name(AudioCtl *c, const AudioElem *e, unsigned item, char *out, size_t sz)
{
    struct snd_ctl_elem_info info;

    memset(&info, 0, sizeof(info));
    info.id.numid = e->numid;
    info.value.enumerated.item = item;
    if (ioctl(c->fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) < 0)
        return -1;
    snprintf(out, sz, "%s", info.value.enumerated.name);
    return 0;
}

int audio_apply_route(AudioCtl *c, const AudioMixer *m, const AudioRoute *r)
{
    int changed = 0;

    /* Auto-Mute Mode: when the codec does it, let it; make sure it is on. Item 1 is "Enabled" on HDA ("Disabled", "Enabled"). */
    if (m->f_automute && m->automute.writable) {
        long on = 1;

        if (audio_ctl_write(c, &m->automute, &on, 1) == 0)
            changed++;
    }
    if (m->f_speaker_sw && set_sw(c, &m->speaker_sw, r->speaker_on) == 0)
        changed++;
    if (m->f_hp_sw && set_sw(c, &m->hp_sw, r->headphone_on) == 0)
        changed++;
    if (m->f_cap_source && m->cap_source.type == AE_ENUM && m->cap_source.writable) {
        unsigned items = 0;
        struct snd_ctl_elem_info info;

        memset(&info, 0, sizeof(info));
        info.id.numid = m->cap_source.numid;
        if (ioctl(c->fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) == 0)
            items = info.value.enumerated.items;
        for (unsigned i = 0; i < items && i < 32; i++) {
            char nm[64];
            int kind;

            if (enum_item_name(c, &m->cap_source, i, nm, sizeof(nm)) != 0)
                continue;
            kind = audio_source_kind(nm);
            if (kind == (r->headset_mic ? 1 : 0)) {
                long v = (long)i;

                if (audio_ctl_write(c, &m->cap_source, &v, 1) == 0)
                    changed++;
                break;
            }
        }
    }
    return changed;
}

int audio_init_defaults(AudioCtl *c, const AudioMixer *m)
{
    int n = 0;

    if (m->f_master_sw && set_sw(c, &m->master_sw, 1) == 0) n++;
    if (m->f_master_vol && set_vol(c, &m->master_vol, 70) == 0) n++;
    if (m->f_pcm_vol && set_vol(c, &m->pcm_vol, 100) == 0) n++;
    if (m->f_speaker_vol && set_vol(c, &m->speaker_vol, 100) == 0) n++;
    if (m->f_hp_vol && set_vol(c, &m->hp_vol, 100) == 0) n++;
    if (m->f_speaker_sw && set_sw(c, &m->speaker_sw, 1) == 0) n++;
    if (m->f_hp_sw && set_sw(c, &m->hp_sw, 1) == 0) n++;
    if (m->f_cap_sw && set_sw(c, &m->cap_sw, 1) == 0) n++;
    if (m->f_cap_vol && set_vol(c, &m->cap_vol, 60) == 0) n++;
    return n;
}

/* ------------------------------------------------------------------------------------------ PCM tone */

static void mask_set(struct snd_mask *m, unsigned bit)
{
    memset(m, 0, sizeof(*m));
    m->bits[bit / 32] = 1u << (bit % 32);
}

static void param_any(struct snd_pcm_hw_params *p)
{
    memset(p, 0, sizeof(*p));
    for (int i = SNDRV_PCM_HW_PARAM_FIRST_MASK; i <= SNDRV_PCM_HW_PARAM_LAST_MASK; i++)
        memset(&p->masks[i - SNDRV_PCM_HW_PARAM_FIRST_MASK].bits, 0xff, sizeof(p->masks[0].bits));
    for (int i = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; i <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; i++) {
        struct snd_interval *iv = &p->intervals[i - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];

        iv->min = 0;
        iv->max = UINT_MAX;
    }
    p->rmask = ~0u;
}

static void param_fixed(struct snd_pcm_hw_params *p, int param, unsigned v)
{
    struct snd_interval *iv = &p->intervals[param - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];

    iv->min = iv->max = v;
    iv->integer = 1;
}

int audio_play_tone(const char *root, int card, int device, int hz, int ms, int channel, int level)
{
    char path[PATH_MAX];
    struct snd_pcm_hw_params hp;
    struct snd_pcm_sw_params sp;
    int fd, rate = 48000, err = 0;
    long frames_total;
    int16_t buf[480 * 2];
    double phase = 0.0, step;
    double amp;

    if (card < 0 || card > 31 || device < 0 || device > 31 || hz < 20 || hz > 20000 || ms < 50 || ms > 10000 ||
        channel < 0 || channel > 2 || hwd_path(path, sizeof(path), root, "/dev/snd/pcmC%dD%dp", card, device) != 0) {
        errno = EINVAL;
        return -1;
    }
    if (level < 1)
        level = 1;
    if (level > 80)
        level = 80;                                          /* hardware tests must never be able to blast a headphone */
    amp = 32767.0 * (double)level / 100.0;
    fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return -1;
    param_any(&hp);
    mask_set(&hp.masks[SNDRV_PCM_HW_PARAM_ACCESS - SNDRV_PCM_HW_PARAM_FIRST_MASK], SNDRV_PCM_ACCESS_RW_INTERLEAVED);
    mask_set(&hp.masks[SNDRV_PCM_HW_PARAM_FORMAT - SNDRV_PCM_HW_PARAM_FIRST_MASK], SNDRV_PCM_FORMAT_S16_LE);
    mask_set(&hp.masks[SNDRV_PCM_HW_PARAM_SUBFORMAT - SNDRV_PCM_HW_PARAM_FIRST_MASK], SNDRV_PCM_SUBFORMAT_STD);
    param_fixed(&hp, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
    param_fixed(&hp, SNDRV_PCM_HW_PARAM_RATE, (unsigned)rate);
    if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hp) < 0) {
        err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    memset(&sp, 0, sizeof(sp));
    sp.tstamp_mode = SNDRV_PCM_TSTAMP_NONE;
    sp.period_step = 1;
    sp.avail_min = 1;
    sp.start_threshold = 1;
    sp.stop_threshold = (snd_pcm_uframes_t)rate * 4;
    sp.xfer_align = 1;
    sp.boundary = (snd_pcm_uframes_t)rate * 4;
    if (ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sp) < 0 || ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0) {
        err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    frames_total = (long)rate * ms / 1000;
    step = 2.0 * M_PI * (double)hz / (double)rate;
    while (frames_total > 0) {
        long n = frames_total < 480 ? frames_total : 480;
        struct snd_xferi x;

        for (long i = 0; i < n; i++) {
            double s = sin(phase) * amp;

            /* 5 ms linear fade in/out at the ends removes the click that a hard start makes in a speaker */
            long pos = (long)rate * ms / 1000 - frames_total + i, fade = rate / 200;
            long left = frames_total - i;

            if (pos < fade)
                s *= (double)pos / (double)fade;
            if (left < fade)
                s *= (double)left / (double)fade;
            buf[i * 2] = channel == 2 ? 0 : (int16_t)s;
            buf[i * 2 + 1] = channel == 1 ? 0 : (int16_t)s;
            phase += step;
            if (phase > 2.0 * M_PI)
                phase -= 2.0 * M_PI;
        }
        x.result = 0;
        x.buf = buf;
        x.frames = (snd_pcm_uframes_t)n;
        if (ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x) < 0) {
            if (errno == EPIPE) {
                ioctl(fd, SNDRV_PCM_IOCTL_PREPARE);
                continue;
            }
            if (errno == EAGAIN || errno == EINTR)
                continue;
            err = errno;
            close(fd);
            errno = err;
            return -1;
        }
        frames_total -= n;
    }
    ioctl(fd, SNDRV_PCM_IOCTL_DRAIN);
    close(fd);
    return 0;
}
