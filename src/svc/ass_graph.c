/*
 * ASS dependency resolution.
 *
 * The result is per service, not all-or-nothing: a service that requires an
 * undefined service, sits on a dependency cycle, or requires something
 * unusable is flagged with a precise message, and every other service is
 * still ordered and can be started. (The previous PID-1 supervisor falls back
 * to a recovery shell for the whole system on any graph error; ASS keeps the
 * damage local.)
 */
#include "ass.h"

#include <stdio.h>
#include <string.h>

int ass_find(const AssDef *defs, int n, const char *name)
{
    for (int i = 0; i < n; i++)
        if (strcmp(defs[i].name, name) == 0)
            return i;
    return -1;
}

/* Depth-first search for a path from `u` back to `start` through leftover
 * nodes. path[] collects the nodes after `start`. */
static int cycle_dfs(const AssDef *defs, int n, const char *leftover, int start,
                     int u, char *visited, int *path, int *len)
{
    visited[u] = 1;
    for (int d = 0; d < defs[u].ndeps; d++) {
        int v = ass_find(defs, n, defs[u].deps[d]);

        if (v < 0 || !leftover[v])
            continue;
        if (v == start)
            return 1;
        if (visited[v])
            continue;
        path[(*len)++] = v;
        if (cycle_dfs(defs, n, leftover, start, v, visited, path, len))
            return 1;
        (*len)--;
    }
    return 0;
}

static void describe_cycle(const AssDef *defs, int n, const char *leftover,
                           int start, char *out, size_t sz)
{
    char visited[ASS_MAX_SERVICES] = { 0 };
    int path[ASS_MAX_SERVICES], len = 0;
    size_t used;

    used = (size_t)snprintf(out, sz, "dependency cycle: %s", defs[start].name);
    if (cycle_dfs(defs, n, leftover, start, start, visited, path, &len)) {
        for (int i = 0; i < len && used < sz; i++)
            used += (size_t)snprintf(out + used, sz - used, " -> %s",
                                     defs[path[i]].name);
        if (used < sz)
            snprintf(out + used, sz - used, " -> %s", defs[start].name);
    }
}

int ass_graph_build(const AssDef *defs, int n, AssGraph *g)
{
    char placed[ASS_MAX_SERVICES] = { 0 };
    char leftover[ASS_MAX_SERVICES] = { 0 };
    int bad = 0, changed;

    memset(g, 0, sizeof(*g));
    if (n < 0 || n > ASS_MAX_SERVICES)
        n = n < 0 ? 0 : ASS_MAX_SERVICES;
    g->count = n;

    /* 1. Undefined dependencies. */
    for (int i = 0; i < n; i++) {
        for (int d = 0; d < defs[i].ndeps; d++) {
            if (ass_find(defs, n, defs[i].deps[d]) < 0) {
                g->status[i] = ASS_NODE_MISSING_DEP;
                snprintf(g->message[i], sizeof(g->message[i]),
                         "requires undefined service '%s'", defs[i].deps[d]);
                break;
            }
        }
    }

    /* 2. Anything requiring an unusable service is unusable. */
    do {
        changed = 0;
        for (int i = 0; i < n; i++) {
            if (g->status[i] != ASS_NODE_OK)
                continue;
            for (int d = 0; d < defs[i].ndeps; d++) {
                int j = ass_find(defs, n, defs[i].deps[d]);

                if (j >= 0 && g->status[j] != ASS_NODE_OK) {
                    g->status[i] = ASS_NODE_BAD_DEP;
                    snprintf(g->message[i], sizeof(g->message[i]),
                             "requires '%s', which cannot be started (%.50s)",
                             defs[j].name, g->message[j]);
                    changed = 1;
                    break;
                }
            }
        }
    } while (changed);

    /* 3. Topological order of the rest: always the lowest-index ready node,
     * so the order is deterministic. */
    for (;;) {
        int pick = -1;

        for (int i = 0; i < n && pick < 0; i++) {
            int ready = 1;

            if (placed[i] || g->status[i] != ASS_NODE_OK)
                continue;
            for (int d = 0; d < defs[i].ndeps; d++) {
                int j = ass_find(defs, n, defs[i].deps[d]);

                if (j < 0 || !placed[j]) {
                    ready = 0;
                    break;
                }
            }
            if (ready)
                pick = i;
        }
        if (pick < 0)
            break;
        placed[pick] = 1;
        g->order[g->order_count++] = pick;
    }

    /* 4. What is still unplaced is on a cycle or hangs off one. */
    for (int i = 0; i < n; i++)
        if (g->status[i] == ASS_NODE_OK && !placed[i])
            leftover[i] = 1;
    for (int i = 0; i < n; i++) {
        char visited[ASS_MAX_SERVICES] = { 0 };
        int path[ASS_MAX_SERVICES], len = 0;

        if (!leftover[i])
            continue;
        if (cycle_dfs(defs, n, leftover, i, i, visited, path, &len)) {
            g->status[i] = ASS_NODE_CYCLE;
            describe_cycle(defs, n, leftover, i, g->message[i],
                           sizeof(g->message[i]));
        }
    }
    for (int i = 0; i < n; i++) {
        if (leftover[i] && g->status[i] == ASS_NODE_OK) {
            g->status[i] = ASS_NODE_BAD_DEP;
            snprintf(g->message[i], sizeof(g->message[i]),
                     "requires a service that is part of a dependency cycle");
        }
    }

    for (int i = 0; i < n; i++)
        if (g->status[i] != ASS_NODE_OK)
            bad++;
    return bad;
}

void ass_graph_deps_closure(const AssDef *defs, int n, int idx, char *mark)
{
    int stack[ASS_MAX_SERVICES], sp = 0;

    if (idx < 0 || idx >= n)
        return;
    mark[idx] = 1;
    stack[sp++] = idx;
    while (sp > 0) {
        int u = stack[--sp];

        for (int d = 0; d < defs[u].ndeps; d++) {
            int v = ass_find(defs, n, defs[u].deps[d]);

            if (v >= 0 && !mark[v]) {
                mark[v] = 1;
                if (sp < ASS_MAX_SERVICES)
                    stack[sp++] = v;
            }
        }
    }
}

void ass_graph_dependents_closure(const AssDef *defs, int n, int idx, char *mark)
{
    int stack[ASS_MAX_SERVICES], sp = 0;

    if (idx < 0 || idx >= n)
        return;
    mark[idx] = 1;
    stack[sp++] = idx;
    while (sp > 0) {
        int u = stack[--sp];

        for (int i = 0; i < n; i++) {
            if (mark[i])
                continue;
            for (int d = 0; d < defs[i].ndeps; d++) {
                if (strcmp(defs[i].deps[d], defs[u].name) == 0) {
                    mark[i] = 1;
                    if (sp < ASS_MAX_SERVICES)
                        stack[sp++] = i;
                    break;
                }
            }
        }
    }
}
