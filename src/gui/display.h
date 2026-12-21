/* Display integration: Linux KMS "dumb buffer" scanout via raw DRM ioctls (no libdrm, no GPU acceleration).
 * Works with any DRM driver that supports dumb buffers (bochs, virtio-gpu, i915, ...). Only bochs is
 * verified (QEMU); real GPUs such as the Intel HD 520 (i915) are UNTESTED. */
#ifndef AETHER_DISPLAY_H
#define AETHER_DISPLAY_H
#include <stddef.h>
#include <stdint.h>
#include "gfx.h"
#include "display_layout.h"

/* One lit output (Phase 3: up to DISPLAY_MAX_HEADS). The scene is Display.w x Display.h; head (x,y,w,h) is where it shows. */
#define DISPLAY_MAX_HEADS 3
typedef struct {
    uint32_t conn_id, crtc_id, fb_id, handle, pitch; size_t size; uint32_t *map;
    int w, h, x, y, mirror;                       /* mode size; origin in the scene; 1 = scaled copy of the whole scene */
    char name[24]; unsigned char mode[68];
} DisplayHead;

typedef struct {
    int fd; int w, h; uint32_t pitch; size_t size; uint32_t *map;     /* w,h: the SCENE size; pitch/size/map: head 0's buffer (single-head compatibility) */
    uint32_t crtc_id, fb_id, handle; char driver[32]; char card[32]; int headless;
    int seat_id; uint32_t conn_id; unsigned char mode[68];     /* seat device id; connector and mode kept so display_restore() can set them again after a VT switch */
    DisplayHead heads[DISPLAY_MAX_HEADS]; int nheads;
    DisplayLayout layout, effective;              /* requested and actually applied */
    char sig[160];                                /* connector status signature: changes when a monitor is plugged or unplugged */
} Display;

int display_open(Display *d, char *err, size_t errlen);              /* 0 ok */
void display_present(Display *d, const Surface *src);                /* copy a full frame to the scanout buffer */
Surface display_surface(const Display *d);                           /* view of the scanout buffer */
void display_close(Display *d);
int display_restore(Display *d);                                     /* re-apply the mode after the seat re-enabled this session (0 ok) */
void display_present_rect(Display *d, const Surface *src, Rect r);   /* copy only r (clipped); falls back gracefully on drivers without partial dirty */
/* Software-only display for tests and screenshots: no DRM, the "scanout" is plain memory (see compositor --headless). */
/* Phase 3 multi-display. Re-plan with the requested layout (lid_closed: the lid is shut, so AUTO uses the external output only).
 * Returns 0 unchanged scene size, 1 scene size changed (caller must resize its surfaces), -1 on failure (the previous setup is kept). */
int  display_set_layout(Display *d, DisplayLayout want, int lid_closed, char *err, size_t errlen);
/* Cheap hotplug probe: 1 if the set of connected outputs differs from the last applied one. */
int  display_outputs_changed(Display *d);
/* Human-readable summary, one line per head. */
int  display_describe(const Display *d, char *buf, size_t sz);
int display_open_headless(Display *d, int w, int h);
int display_resize_headless(Display *d, int w, int h);
#endif
