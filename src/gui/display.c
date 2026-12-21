#define _GNU_SOURCE
#include "display.h"
#include "devopen.h"
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

static void seterr(char *e, size_t n, const char *fmt, const char *a) { if (e) snprintf(e, n, fmt, a, strerror(errno)); }
/* DRM_MODE_CONNECTED lives in libdrm, not in the kernel uapi header */
#define DRM_CONNECTED 1
static uint64_t P(const void *p) { return (uint64_t)(uintptr_t)p; }


/* ------------------------------------------------------------------ enumeration */
typedef struct {
    uint32_t conn_id, crtc_mask; int internal; int w, h; char name[24]; unsigned char mode[68];
} Found;

static const char *conn_type_name(uint32_t t)
{
    switch (t) {
    case 1: return "VGA"; case 2: return "DVI-I"; case 3: return "DVI-D"; case 4: return "DVI-A"; case 5: return "Composite";
    case 6: return "SVIDEO"; case 7: return "LVDS"; case 8: return "Component"; case 9: return "DIN"; case 10: return "DP";
    case 11: return "HDMI-A"; case 12: return "HDMI-B"; case 13: return "TV"; case 14: return "eDP"; case 15: return "Virtual";
    case 16: return "DSI"; case 17: return "DPI"; case 18: return "Writeback"; default: return "Unknown";
    }
}
static int conn_internal(uint32_t t) { return t == 7 || t == 14 || t == 16; }

static int load_res(Display *d, struct drm_mode_card_res *res, uint32_t **crtcs, uint32_t **conns, uint32_t **encs)
{
    uint32_t *fbs;
    memset(res, 0, sizeof *res);
    if (ioctl(d->fd, DRM_IOCTL_MODE_GETRESOURCES, res) != 0) return -1;
    *crtcs = calloc(res->count_crtcs + 1, 4); *conns = calloc(res->count_connectors + 1, 4); *encs = calloc(res->count_encoders + 1, 4); fbs = calloc(res->count_fbs + 1, 4);
    res->crtc_id_ptr = P(*crtcs); res->connector_id_ptr = P(*conns); res->encoder_id_ptr = P(*encs); res->fb_id_ptr = P(fbs);
    if (!*crtcs || !*conns || !*encs || !fbs || ioctl(d->fd, DRM_IOCTL_MODE_GETRESOURCES, res) != 0) { free(*crtcs); free(*conns); free(*encs); free(fbs); return -1; }
    free(fbs); res->fb_id_ptr = 0; res->count_fbs = 0;
    return 0;
}

/* Connected connectors with a mode, internal panel first. */
static int enum_outputs(Display *d, const struct drm_mode_card_res *res, const uint32_t *crtcs, const uint32_t *conns, const uint32_t *encs, Found *out, int max)
{
    int n = 0;
    for (uint32_t c = 0; c < res->count_connectors && n < max; c++) {
        struct drm_mode_get_connector gc; memset(&gc, 0, sizeof gc); gc.connector_id = conns[c];
        if (ioctl(d->fd, DRM_IOCTL_MODE_GETCONNECTOR, &gc) != 0 || gc.connection != DRM_CONNECTED || gc.count_modes == 0) continue;
        uint32_t nm = gc.count_modes, ne = gc.count_encoders, ctype = gc.connector_type, cid = gc.connector_type_id;
        struct drm_mode_modeinfo *modes = calloc(nm, sizeof *modes); uint32_t *eids = calloc(ne + 1, 4);
        memset(&gc, 0, sizeof gc); gc.connector_id = conns[c]; gc.count_modes = nm; gc.modes_ptr = P(modes); gc.count_encoders = ne; gc.encoders_ptr = P(eids);
        if (modes && eids && ioctl(d->fd, DRM_IOCTL_MODE_GETCONNECTOR, &gc) == 0 && gc.count_modes > 0) {
            uint32_t pick = 0, mask = 0;
            for (uint32_t k = 0; k < gc.count_modes && k < nm; k++) if (modes[k].type & (1u << 3) /* DRM_MODE_TYPE_PREFERRED */) { pick = k; break; }
            for (uint32_t e = 0; e < ne && e < gc.count_encoders; e++) { struct drm_mode_get_encoder ge; memset(&ge, 0, sizeof ge); ge.encoder_id = eids[e]; if (ioctl(d->fd, DRM_IOCTL_MODE_GETENCODER, &ge) == 0) mask |= ge.possible_crtcs; }
            if (!mask) for (uint32_t e = 0; e < res->count_encoders; e++) { struct drm_mode_get_encoder ge; memset(&ge, 0, sizeof ge); ge.encoder_id = encs[e]; if (ioctl(d->fd, DRM_IOCTL_MODE_GETENCODER, &ge) == 0) mask |= ge.possible_crtcs; }
            (void)crtcs;
            Found *f = &out[n++]; memset(f, 0, sizeof *f);
            f->conn_id = conns[c]; f->crtc_mask = mask; f->internal = conn_internal(ctype);
            f->w = modes[pick].hdisplay; f->h = modes[pick].vdisplay;
            snprintf(f->name, sizeof f->name, "%s-%u", conn_type_name(ctype), cid);
            memcpy(f->mode, &modes[pick], sizeof modes[pick]);
        }
        free(modes); free(eids);
    }
    /* internal panel first so display_plan's primary choice and the legacy "first connected" behaviour agree */
    for (int i = 1; i < n; i++) if (out[i].internal && !out[0].internal) { Found t = out[0]; out[0] = out[i]; out[i] = t; break; }
    return n;
}

static void make_sig(const Found *f, int n, char *sig, size_t sz)
{
    size_t u = 0; sig[0] = 0;
    for (int i = 0; i < n; i++) u += (size_t)snprintf(sig + u, u < sz ? sz - u : 0, "%u:%dx%d;", f[i].conn_id, f[i].w, f[i].h);
}

/* ------------------------------------------------------------------ head buffers */
static void head_free(Display *d, DisplayHead *h)
{
    if (h->map) munmap(h->map, h->size);
    if (h->fb_id) { uint32_t id = h->fb_id; ioctl(d->fd, DRM_IOCTL_MODE_RMFB, &id); }
    if (h->handle) { struct drm_mode_destroy_dumb dd; memset(&dd, 0, sizeof dd); dd.handle = h->handle; ioctl(d->fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dd); }
    memset(h, 0, sizeof *h);
}
static int head_alloc(Display *d, DisplayHead *h, char *err, size_t errlen)
{
    struct drm_mode_create_dumb cd; memset(&cd, 0, sizeof cd); cd.width = (uint32_t)h->w; cd.height = (uint32_t)h->h; cd.bpp = 32;
    if (ioctl(d->fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd) != 0) { seterr(err, errlen, "%s: CREATE_DUMB: %s", h->name); return -1; }
    h->handle = cd.handle; h->pitch = cd.pitch; h->size = (size_t)cd.size;
    struct drm_mode_fb_cmd fb; memset(&fb, 0, sizeof fb); fb.width = (uint32_t)h->w; fb.height = (uint32_t)h->h; fb.pitch = cd.pitch; fb.bpp = 32; fb.depth = 24; fb.handle = cd.handle;
    if (ioctl(d->fd, DRM_IOCTL_MODE_ADDFB, &fb) != 0) { seterr(err, errlen, "%s: ADDFB: %s", h->name); return -1; }
    h->fb_id = fb.fb_id;
    struct drm_mode_map_dumb md; memset(&md, 0, sizeof md); md.handle = cd.handle;
    if (ioctl(d->fd, DRM_IOCTL_MODE_MAP_DUMB, &md) != 0) { seterr(err, errlen, "%s: MAP_DUMB: %s", h->name); return -1; }
    void *m = mmap(NULL, h->size, PROT_READ | PROT_WRITE, MAP_SHARED, d->fd, (off_t)md.offset);
    if (m == MAP_FAILED) { seterr(err, errlen, "%s: mmap: %s", h->name); return -1; }
    h->map = m; memset(h->map, 0, h->size);
    return 0;
}
static int head_setcrtc(Display *d, DisplayHead *h)
{
    struct drm_mode_crtc sc; memset(&sc, 0, sizeof sc); sc.crtc_id = h->crtc_id; sc.fb_id = h->fb_id; sc.set_connectors_ptr = P(&h->conn_id); sc.count_connectors = 1; sc.mode_valid = 1;
    memcpy(&sc.mode, h->mode, sizeof sc.mode);
    return ioctl(d->fd, DRM_IOCTL_MODE_SETCRTC, &sc);
}
static void crtc_off(Display *d, uint32_t crtc)
{
    struct drm_mode_crtc sc; memset(&sc, 0, sizeof sc); sc.crtc_id = crtc; ioctl(d->fd, DRM_IOCTL_MODE_SETCRTC, &sc);
}
static void sync_legacy(Display *d)
{
    if (d->nheads > 0) { DisplayHead *h = &d->heads[0]; d->crtc_id = h->crtc_id; d->fb_id = h->fb_id; d->handle = h->handle; d->pitch = h->pitch; d->size = h->size; d->map = h->map; d->conn_id = h->conn_id; memcpy(d->mode, h->mode, sizeof d->mode); }
}

int display_set_layout(Display *d, DisplayLayout want, int lid_closed, char *err, size_t errlen)
{
    struct drm_mode_card_res res; uint32_t *crtcs, *conns, *encs; Found f[8]; OutDesc od[8]; LayoutPlan plan;
    DisplayHead nh[DISPLAY_MAX_HEADS]; int nn = 0, nf, used_crtc = 0, oldw = d->w, oldh = d->h, nhd = 0;
    if (d->headless || d->fd < 0) return -1;
    if (load_res(d, &res, &crtcs, &conns, &encs) != 0) { seterr(err, errlen, "%s: GETRESOURCES: %s", d->card); return -1; }
    nf = enum_outputs(d, &res, crtcs, conns, encs, f, 8);
    if (nf < 1) { if (err) snprintf(err, errlen, "%s: no connected display with a usable mode", d->card); free(crtcs); free(conns); free(encs); return -1; }
    for (int i = 0; i < nf; i++) { snprintf(od[i].name, sizeof od[i].name, "%s", f[i].name); od[i].internal = f[i].internal; od[i].w = f[i].w; od[i].h = f[i].h; }
    if (display_plan(want, od, nf < DL_MAX_OUTPUTS ? nf : DL_MAX_OUTPUTS, lid_closed, &plan) != 0) { free(crtcs); free(conns); free(encs); return -1; }
    memset(nh, 0, sizeof nh);
    for (int i = 0; i < nf && i < DL_MAX_OUTPUTS && nn < DISPLAY_MAX_HEADS; i++) {
        if (!plan.p[i].enabled) continue;
        uint32_t crtc = 0; int bit = -1;
        for (uint32_t k = 0; k < res.count_crtcs && k < 32; k++) if ((f[i].crtc_mask & (1u << k)) && !(used_crtc & (1 << k))) { bit = (int)k; crtc = crtcs[k]; break; }
        if (!crtc) continue;                                          /* no free CRTC for this output: it stays dark */
        used_crtc |= 1 << bit;
        DisplayHead *h = &nh[nn++]; h->conn_id = f[i].conn_id; h->crtc_id = crtc; h->w = plan.p[i].w; h->h = plan.p[i].h; h->x = plan.p[i].x; h->y = plan.p[i].y; h->mirror = plan.p[i].mirror;
        snprintf(h->name, sizeof h->name, "%s", f[i].name); memcpy(h->mode, f[i].mode, sizeof h->mode);
    }
    if (nn == 0) { if (err) snprintf(err, errlen, "%s: no CRTC available for any connected display", d->card); free(crtcs); free(conns); free(encs); return -1; }
    /* allocate all new buffers first: a failure leaves the running setup untouched */
    for (nhd = 0; nhd < nn; nhd++) if (head_alloc(d, &nh[nhd], err, errlen) != 0) { for (int k = 0; k <= nhd; k++) head_free(d, &nh[k]); free(crtcs); free(conns); free(encs); return -1; }
    for (int k = 0; k < nn; k++) if (head_setcrtc(d, &nh[k]) != 0) { seterr(err, errlen, "SETCRTC failed: %s%s", nh[k].name); for (int j = 0; j < nn; j++) head_free(d, &nh[j]); free(crtcs); free(conns); free(encs); return -1; }
    /* CRTCs that carried an old head and are no longer used go dark; then the old buffers are released */
    for (int k = 0; k < d->nheads; k++) { int still = 0; for (int j = 0; j < nn; j++) if (nh[j].crtc_id == d->heads[k].crtc_id) still = 1; if (!still) crtc_off(d, d->heads[k].crtc_id); }
    for (int k = 0; k < d->nheads; k++) head_free(d, &d->heads[k]);
    memset(d->heads, 0, sizeof d->heads); memcpy(d->heads, nh, sizeof nh[0] * (size_t)nn); d->nheads = nn;
    d->w = plan.sw; d->h = plan.sh; d->layout = want; d->effective = plan.effective; sync_legacy(d);
    make_sig(f, nf, d->sig, sizeof d->sig);
    free(crtcs); free(conns); free(encs);
    return (d->w != oldw || d->h != oldh) ? 1 : 0;
}

int display_outputs_changed(Display *d)
{
    struct drm_mode_card_res res; uint32_t *crtcs, *conns, *encs; Found f[8]; char sig[160]; int nf;
    if (d->headless || d->fd < 0) return 0;
    if (load_res(d, &res, &crtcs, &conns, &encs) != 0) return 0;
    nf = enum_outputs(d, &res, crtcs, conns, encs, f, 8); make_sig(f, nf, sig, sizeof sig);
    free(crtcs); free(conns); free(encs);
    return strcmp(sig, d->sig) != 0;
}

int display_describe(const Display *d, char *buf, size_t sz)
{
    size_t u = 0; buf[0] = 0;
    u += (size_t)snprintf(buf + u, u < sz ? sz - u : 0, "layout %s (requested %s), scene %dx%d\n", display_layout_name(d->effective), display_layout_name(d->layout), d->w, d->h);
    for (int i = 0; i < d->nheads; i++) { const DisplayHead *h = &d->heads[i]; u += (size_t)snprintf(buf + u, u < sz ? sz - u : 0, "  %s %dx%d at %d,%d%s\n", h->name, h->w, h->h, h->x, h->y, h->mirror ? " (mirror)" : ""); }
    return (int)u;
}

int display_open(Display *d, char *err, size_t errlen)
{
    memset(d, 0, sizeof *d); d->fd = -1; d->seat_id = -1;
    for (int i = 0; i < 4 && d->fd < 0; i++) {
        snprintf(d->card, sizeof d->card, "/dev/dri/card%d", i);
        d->fd = gui_dev_open(d->card, O_RDWR, &d->seat_id);
    }
    if (d->fd < 0) { seterr(err, errlen, "no DRM device (%s: %s); is the GPU driver module loaded?", "/dev/dri/card*"); return -1; }
    if (!gui_seat_enabled()) ioctl(d->fd, DRM_IOCTL_SET_MASTER, 0);          /* legacy path; with a seat, the seat grants and revokes master */
    if (display_set_layout(d, DL_AUTO, 0, err, errlen) < 0) { display_close(d); return -1; }
    char link[96], target[128]; const char *base = strrchr(d->card, '/'); snprintf(link, sizeof link, "/sys/class/drm/%s/device/driver", base ? base + 1 : "card0");
    ssize_t n = readlink(link, target, sizeof target - 1); if (n > 0) { target[n] = 0; const char *b = strrchr(target, '/'); snprintf(d->driver, sizeof d->driver, "%.31s", b ? b + 1 : target); } else snprintf(d->driver, sizeof d->driver, "unknown");
    return 0;
}

Surface display_surface(const Display *d) { Surface s = { d->map, d->w, d->h, (int)(d->pitch / 4) }; return s; }

static Surface head_surface(const DisplayHead *h) { Surface s = { h->map, h->w, h->h, (int)(h->pitch / 4) }; return s; }

/* Nearest-neighbour scaled copy of the part of `src` that lies in r (scene coordinates) into a letterboxed mirror head. */
static void mirror_rect(DisplayHead *h, const Surface *src, Rect r)
{
    int fx, fy, fw, fh; Surface dst = head_surface(h);
    display_fit(src->w, src->h, h->w, h->h, &fx, &fy, &fw, &fh);
    int dx0 = fx + (int)((long long)r.x * fw / src->w), dy0 = fy + (int)((long long)r.y * fh / src->h);
    int dx1 = fx + (int)(((long long)(r.x + r.w) * fw + src->w - 1) / src->w), dy1 = fy + (int)(((long long)(r.y + r.h) * fh + src->h - 1) / src->h);
    if (dx0 < fx) dx0 = fx;
    if (dy0 < fy) dy0 = fy;
    if (dx1 > fx + fw) dx1 = fx + fw;
    if (dy1 > fy + fh) dy1 = fy + fh;
    for (int y = dy0; y < dy1; y++) {
        int sy = (int)((long long)(y - fy) * src->h / fh); if (sy >= src->h) sy = src->h - 1;
        const uint32_t *srow = src->px + (size_t)sy * (size_t)src->stride; uint32_t *drow = dst.px + (size_t)y * (size_t)dst.stride;
        for (int x = dx0; x < dx1; x++) { int sx = (int)((long long)(x - fx) * src->w / fw); if (sx >= src->w) sx = src->w - 1; drow[x] = srow[sx]; }
    }
}

static void dirty_head(Display *d, const DisplayHead *h, const struct drm_clip_rect *clip)
{
    struct drm_mode_fb_dirty_cmd dirty; memset(&dirty, 0, sizeof dirty); dirty.fb_id = h->fb_id;
    if (clip) {
        dirty.num_clips = 1; dirty.clips_ptr = P(clip);
        if (ioctl(d->fd, DRM_IOCTL_MODE_DIRTYFB, &dirty) == 0) return;
        memset(&dirty, 0, sizeof dirty); dirty.fb_id = h->fb_id;
    }
    ioctl(d->fd, DRM_IOCTL_MODE_DIRTYFB, &dirty);      /* drivers that scan out directly may answer ENOSYS/EINVAL; that is fine */
}

void display_present(Display *d, const Surface *src)
{
    if (d->headless) { Surface dst = display_surface(d); gfx_blit(&dst, 0, 0, src, rect_make(0, 0, src->w, src->h)); return; }
    for (int i = 0; i < d->nheads; i++) {
        DisplayHead *h = &d->heads[i]; Surface dst = head_surface(h);
        if (h->mirror) mirror_rect(h, src, rect_make(0, 0, src->w, src->h));
        else { Rect r = rect_intersect(rect_make(h->x, h->y, h->w, h->h), rect_make(0, 0, src->w, src->h)); if (r.w > 0 && r.h > 0) gfx_blit(&dst, r.x - h->x, r.y - h->y, src, r); }
        /* Drivers with shadow buffers (bochs, virtio-gpu, ...) copy to scanout memory only when told the framebuffer changed. */
        dirty_head(d, h, NULL);
    }
}
void display_present_rect(Display *d, const Surface *src, Rect r)
{
    r = rect_intersect(r, rect_make(0, 0, src->w, src->h));
    if (r.w <= 0 || r.h <= 0) return;
    if (d->headless) { Surface dst = display_surface(d); gfx_blit(&dst, r.x, r.y, src, r); return; }
    for (int i = 0; i < d->nheads; i++) {
        DisplayHead *h = &d->heads[i]; Surface dst = head_surface(h);
        if (h->mirror) { mirror_rect(h, src, r); dirty_head(d, h, NULL); continue; }
        Rect hr = rect_intersect(r, rect_make(h->x, h->y, h->w, h->h)); if (hr.w <= 0 || hr.h <= 0) continue;
        gfx_blit(&dst, hr.x - h->x, hr.y - h->y, src, hr);
        struct drm_clip_rect clip = { (uint16_t)(hr.x - h->x), (uint16_t)(hr.y - h->y), (uint16_t)(hr.x - h->x + hr.w), (uint16_t)(hr.y - h->y + hr.h) };
        dirty_head(d, h, &clip);
    }
}
int display_open_headless(Display *d, int w, int h)
{
    memset(d, 0, sizeof *d); d->fd = -1; d->headless = 1; d->w = w; d->h = h; d->pitch = (uint32_t)w * 4; d->size = (size_t)d->pitch * (size_t)h;
    d->map = calloc(1, d->size); snprintf(d->driver, sizeof d->driver, "headless"); snprintf(d->card, sizeof d->card, "memory");
    return d->map ? 0 : -1;
}
int display_resize_headless(Display *d, int w, int h)
{
    if (!d->headless || w < 1 || h < 1) return -1;
    free(d->map); d->w = w; d->h = h; d->pitch = (uint32_t)w * 4; d->size = (size_t)d->pitch * (size_t)h; d->map = calloc(1, d->size); return d->map ? 0 : -1;
}
void display_close(Display *d)
{
    if (d->headless) { free(d->map); memset(d, 0, sizeof *d); d->fd = -1; return; }
    if (d->fd >= 0) { for (int i = 0; i < d->nheads; i++) head_free(d, &d->heads[i]); gui_dev_close(d->fd, d->seat_id); }
    memset(d, 0, sizeof *d); d->fd = -1; d->seat_id = -1;
}
int display_restore(Display *d)
{
    int bad = 0;
    if (d->headless || d->fd < 0) return 0;
    for (int i = 0; i < d->nheads; i++) if (head_setcrtc(d, &d->heads[i]) != 0) bad = 1;
    return bad ? -1 : 0;
}
