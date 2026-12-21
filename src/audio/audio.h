/*
 * audio - Aether sound support (Phase 3, P3.7). docs/audio.md.
 *
 * What is here: the ALSA *control* interface (mixer, jack detection) and a direct PCM tone generator for hardware tests,
 * both through the kernel's /dev/snd ioctls (no alsa-lib). What is NOT here: a PCM mixing / sound server for desktop
 * applications. The kernel drivers (HDA, USB audio) are the Linux ones; a sound server (PipeWire) is the Phase 5 work
 * that applications need, and nothing in this file claims otherwise.
 *
 * `root` prefixes /dev and /proc for tests where it matters; the ioctl paths themselves need a real sound card.
 */
#ifndef AETHER_AUDIO_H
#define AETHER_AUDIO_H

#include <stddef.h>

#define AUDIO_MAX_CARDS 8
#define AUDIO_MAX_ELEMS 512

typedef struct { int index; char id[24]; char name[64]; } AudioCard;
int audio_cards(const char *root, AudioCard *out, int max);          /* from /proc/asound/cards */

/* ---- control handle -------------------------------------------------------------------------------------------- */
typedef struct { int fd; int card; } AudioCtl;
int  audio_ctl_open(const char *root, int card, AudioCtl *c);        /* 0 or -1 (errno) */
void audio_ctl_close(AudioCtl *c);

typedef enum { AE_BOOL = 1, AE_INT, AE_ENUM, AE_BYTES, AE_OTHER } AudioElemType;
typedef struct {
    unsigned numid;
    char name[48];
    int  iface;                    /* SNDRV_CTL_ELEM_IFACE_*: 1 = card, 2 = hwdep, 3 = mixer, ... */
    AudioElemType type;
    int  count;                    /* channels / values */
    long min, max, step;           /* AE_INT */
    int  writable;
    long value[4];                 /* first four values (volume/switch/enum item) */
} AudioElem;
int audio_ctl_list(AudioCtl *c, AudioElem *out, int max);            /* number listed, or -1 */
int audio_ctl_read(AudioCtl *c, const AudioElem *e, long *vals, int n);   /* reads min(n,count) values; 0 or -1 */
int audio_ctl_write(AudioCtl *c, const AudioElem *e, const long *vals, int n);
/* subscribe to control change events; afterwards the fd is pollable and audio_ctl_drain_events() empties it */
int audio_ctl_subscribe(AudioCtl *c);
int audio_ctl_drain_events(AudioCtl *c);                             /* number of events read */

/* ---- the mixer view: which controls play which role ---------------------------------------------------------------- */
typedef struct {
    int have;
    AudioElem master_vol, master_sw, speaker_vol, speaker_sw, hp_vol, hp_sw, pcm_vol,
              cap_vol, cap_sw, mic_boost, automute, cap_source, hp_jack, mic_jack;
    int f_master_vol, f_master_sw, f_speaker_vol, f_speaker_sw, f_hp_vol, f_hp_sw, f_pcm_vol,
        f_cap_vol, f_cap_sw, f_mic_boost, f_automute, f_cap_source, f_hp_jack, f_mic_jack;   /* 1 = present */
} AudioMixer;
void audio_mixer_probe(const AudioElem *elems, int n, AudioMixer *m);

/* Pure helpers (unit-tested) */
int  audio_raw_to_percent(long raw, long min, long max);             /* 0..100, rounded */
long audio_percent_to_raw(int percent, long min, long max);          /* clamped; percent 0 -> min */
typedef struct { int speaker_on, headphone_on, headset_mic; } AudioRoute;
AudioRoute audio_route_decide(int headphone_plugged, int mic_plugged);
/* pick the capture-source enum item name to use for the given route; returns 1 if `name` is a headset/external mic, 0 internal, -1 unknown */
int  audio_source_kind(const char *item_name);

/* ---- high level ---------------------------------------------------------------------------------------------------- */
int  audio_get_volume(AudioCtl *c, const AudioMixer *m, int *percent, int *muted);        /* 0 or -1 */
int  audio_set_volume(AudioCtl *c, const AudioMixer *m, int percent);                      /* also unmutes */
int  audio_set_mute(AudioCtl *c, const AudioMixer *m, int mute);
int  audio_get_mic(AudioCtl *c, const AudioMixer *m, int *percent, int *muted);
int  audio_set_mic_mute(AudioCtl *c, const AudioMixer *m, int mute);
int  audio_jacks(AudioCtl *c, const AudioMixer *m, int *headphone, int *mic);              /* -1 when the card has no jack controls */
/* Apply the route for the current jack state: speaker/headphone switches, auto-mute, capture source. Returns the number of controls changed. */
int  audio_apply_route(AudioCtl *c, const AudioMixer *m, const AudioRoute *r);
/* First-run defaults: unmute the playback path, sane levels (HDA codecs power up muted or at 0 dB-minimum). */
int  audio_init_defaults(AudioCtl *c, const AudioMixer *m);

/* ---- PCM tone (hardware test) -------------------------------------------------------------------------------------- */
/* Play a sine on card/device for `ms` milliseconds. channel: 0 both, 1 left only, 2 right only. Returns 0 or -1 (errno). */
int  audio_play_tone(const char *root, int card, int device, int hz, int ms, int channel, int level_percent);

#endif
