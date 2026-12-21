#include "display_layout.h"
#include <string.h>

static const char *const kNames[DL_COUNT] = { "auto", "single", "mirror", "extend", "external" };

const char *display_layout_name(DisplayLayout l) { return (l >= 0 && l < DL_COUNT) ? kNames[l] : "?"; }
int display_layout_parse(const char *s, DisplayLayout *l)
{
    for (int i = 0; s && i < DL_COUNT; i++) if (strcmp(s, kNames[i]) == 0) { *l = (DisplayLayout)i; return 0; }
    if (s && (strcmp(s, "internal") == 0 || strcmp(s, "panel") == 0)) { *l = DL_SINGLE; return 0; }
    return -1;
}
DisplayLayout display_layout_next(DisplayLayout cur)
{
    switch (cur) { case DL_SINGLE: return DL_MIRROR; case DL_MIRROR: return DL_EXTEND; case DL_EXTEND: return DL_EXTERNAL; default: return DL_SINGLE; }
}

void display_fit(int sw, int sh, int w, int h, int *x, int *y, int *fw, int *fh)
{
    if (sw < 1 || sh < 1 || w < 1 || h < 1) { *x = *y = 0; *fw = w; *fh = h; return; }
    /* compare sw/sh with w/h without floating point */
    if ((long long)sw * h >= (long long)w * sh) { *fw = w; *fh = (int)((long long)sh * w / sw); }
    else { *fh = h; *fw = (int)((long long)sw * h / sh); }
    if (*fw < 1) *fw = 1;
    if (*fh < 1) *fh = 1;
    *x = (w - *fw) / 2; *y = (h - *fh) / 2;
}

int display_plan(DisplayLayout want, const OutDesc *o, int n, int lid_closed, LayoutPlan *out)
{
    int prim = 0, ext = -1, cnt;
    DisplayLayout l = want;

    memset(out, 0, sizeof *out);
    if (n < 1) return -1;
    cnt = n > DL_MAX_OUTPUTS ? DL_MAX_OUTPUTS : n;
    for (int i = 0; i < cnt; i++) if (o[i].internal) { prim = i; break; }
    for (int i = 0; i < cnt; i++) if (i != prim && !o[i].internal) { ext = i; break; }
    if (ext < 0) for (int i = 0; i < cnt; i++) if (i != prim) { ext = i; break; }
    if (l == DL_AUTO) l = ext < 0 ? DL_SINGLE : (lid_closed && o[prim].internal ? DL_EXTERNAL : DL_EXTEND);
    if ((l == DL_MIRROR || l == DL_EXTEND || l == DL_EXTERNAL) && ext < 0) l = DL_SINGLE;       /* nothing to mirror/extend onto */
    out->effective = l;

    if (l == DL_SINGLE) {
        out->p[prim] = (OutPlace){ 1, 0, 0, o[prim].w, o[prim].h, 0 };
        out->sw = o[prim].w; out->sh = o[prim].h; out->n_enabled = 1;
    } else if (l == DL_EXTERNAL) {
        out->p[ext] = (OutPlace){ 1, 0, 0, o[ext].w, o[ext].h, 0 };
        out->sw = o[ext].w; out->sh = o[ext].h; out->n_enabled = 1;
    } else if (l == DL_MIRROR) {
        /* the scene has the primary's size; every other output shows a scaled copy of it */
        out->sw = o[prim].w; out->sh = o[prim].h;
        for (int i = 0; i < cnt; i++) {
            out->p[i] = (OutPlace){ 1, 0, 0, o[i].w, o[i].h, i != prim };
            out->n_enabled++;
        }
    } else {                                              /* extend: primary first at x = 0, the others to its right in order */
        int x = 0, hmax = 0;
        out->p[prim] = (OutPlace){ 1, 0, 0, o[prim].w, o[prim].h, 0 };
        x = o[prim].w; hmax = o[prim].h; out->n_enabled = 1;
        for (int i = 0; i < cnt; i++) {
            if (i == prim) continue;
            if (x + o[i].w > DL_MAX_SCENE_W) continue;       /* does not fit in a scene we can allocate: leave dark */
            out->p[i] = (OutPlace){ 1, x, 0, o[i].w, o[i].h, 0 };
            x += o[i].w; if (o[i].h > hmax) hmax = o[i].h; out->n_enabled++;
        }
        out->sw = x; out->sh = hmax > DL_MAX_SCENE_H ? DL_MAX_SCENE_H : hmax;
        if (out->n_enabled == 1) out->effective = DL_SINGLE;
    }
    return 0;
}
