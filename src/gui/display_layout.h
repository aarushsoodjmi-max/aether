/* Multi-display layout planner (Phase 3, P3.1/P3.10). Pure: no DRM, no files; unit-tested on synthetic output lists.
 * Decides which connected outputs are lit, where each sits in the compositor's scene and how big the scene is. */
#ifndef AETHER_DISPLAY_LAYOUT_H
#define AETHER_DISPLAY_LAYOUT_H

#define DL_MAX_OUTPUTS 3
#define DL_MAX_SCENE_W 8192
#define DL_MAX_SCENE_H 4320

typedef enum {
    DL_AUTO = 0,     /* nothing external: internal panel; external present: extend (or external only when the lid is closed) */
    DL_SINGLE,       /* primary panel only */
    DL_MIRROR,       /* same picture on every output, scaled to fit */
    DL_EXTEND,       /* outputs side by side, primary at the left */
    DL_EXTERNAL,     /* first external output only, panel off */
    DL_COUNT
} DisplayLayout;

typedef struct { char name[24]; int internal; int w, h; } OutDesc;                 /* a connected output and its preferred mode */
typedef struct { int enabled, x, y, w, h, mirror; } OutPlace;                         /* x,y: origin in the scene (extend); mirror: scaled copy of the scene */
typedef struct { int sw, sh; int n_enabled; OutPlace p[DL_MAX_OUTPUTS]; DisplayLayout effective; } LayoutPlan;

const char   *display_layout_name(DisplayLayout l);
int           display_layout_parse(const char *s, DisplayLayout *l);               /* 0 ok, -1 unknown */
DisplayLayout display_layout_next(DisplayLayout cur);                              /* Super+P cycle: single -> mirror -> extend -> external */
/* Plan for `n` connected outputs (first `internal` one is the primary; else the first output). lid_closed forces AUTO to EXTERNAL
 * when an external output exists. Returns 0, or -1 for n < 1. Outputs beyond DL_MAX_OUTPUTS are left dark. */
int           display_plan(DisplayLayout want, const OutDesc *o, int n, int lid_closed, LayoutPlan *out);
/* Mirror geometry: the rectangle inside a w x h output where a sw x sh scene is drawn, aspect preserved. */
void          display_fit(int sw, int sh, int w, int h, int *x, int *y, int *fw, int *fh);

#endif
