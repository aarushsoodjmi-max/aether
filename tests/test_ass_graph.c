/* Unit tests: ASS dependency graph (ordering, cycles, closures) and pure
 * state-machine / restart-policy functions. */
#include "../src/svc/ass.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond, name) do { \
    if (cond) printf("PASS: %s\n", name); \
    else { printf("FAIL: %s\n", name); failures++; } } while (0)

/* "name:dep1,dep2" */
static void def(AssDef *d, const char *spec)
{
    char tmp[256], *colon, *tok, *save = NULL;

    memset(d, 0, sizeof(*d));
    snprintf(tmp, sizeof(tmp), "%s", spec);
    colon = strchr(tmp, ':');
    if (colon)
        *colon++ = '\0';
    snprintf(d->name, sizeof(d->name), "%s", tmp);
    snprintf(d->exec, sizeof(d->exec), "/bin/true");
    if (colon && *colon)
        for (tok = strtok_r(colon, ",", &save); tok; tok = strtok_r(NULL, ",", &save))
            snprintf(d->deps[d->ndeps++], sizeof(d->deps[0]), "%s", tok);
}

static int build(const char **specs, int n, AssDef *defs, AssGraph *g)
{
    for (int i = 0; i < n; i++)
        def(&defs[i], specs[i]);
    return ass_graph_build(defs, n, g);
}

static int pos(const AssGraph *g, const AssDef *defs, const char *name)
{
    for (int k = 0; k < g->order_count; k++)
        if (strcmp(defs[g->order[k]].name, name) == 0)
            return k;
    return -1;
}

static AssGraph g;

int main(void)
{
    AssDef defs[16];

    /* ---- ordering ---- */
    CHECK(ass_graph_build(defs, 0, &g) == 0 && g.order_count == 0, "empty graph");
    {
        const char *s[] = { "c:b", "b:a", "a" };
        CHECK(build(s, 3, defs, &g) == 0 && g.order_count == 3 &&
              pos(&g, defs, "a") < pos(&g, defs, "b") &&
              pos(&g, defs, "b") < pos(&g, defs, "c"), "chain: dependencies first");
    }
    {
        const char *s[] = { "app:db,cache", "cache:base", "db:base", "base" };
        CHECK(build(s, 4, defs, &g) == 0 && pos(&g, defs, "base") == 0 &&
              pos(&g, defs, "app") == 3, "diamond ordered");
    }
    {
        const char *s[] = { "m", "k", "z", "a" };
        int a, b;

        build(s, 4, defs, &g);
        a = g.order[0]; b = g.order[3];
        CHECK(a == 0 && b == 3, "independent services keep input order (deterministic)");
        build(s, 4, defs, &g);
        CHECK(g.order[0] == a && g.order[3] == b, "ordering is repeatable");
    }

    /* ---- missing dependency ---- */
    {
        const char *s[] = { "web:db,ghost", "db", "other" };
        CHECK(build(s, 3, defs, &g) == 1 &&
              g.status[0] == ASS_NODE_MISSING_DEP &&
              strstr(g.message[0], "undefined service 'ghost'") &&
              g.status[1] == ASS_NODE_OK && g.status[2] == ASS_NODE_OK &&
              g.order_count == 2, "missing dependency flags only that service");
    }
    {
        const char *s[] = { "top:mid", "mid:ghost", "fine" };
        CHECK(build(s, 3, defs, &g) == 2 && g.status[1] == ASS_NODE_MISSING_DEP &&
              g.status[0] == ASS_NODE_BAD_DEP && strstr(g.message[0], "'mid'") &&
              g.status[2] == ASS_NODE_OK, "service requiring an unusable service is unusable");
    }

    /* ---- cycles ---- */
    {
        const char *s[] = { "a:a" };
        CHECK(build(s, 1, defs, &g) == 1 && g.status[0] == ASS_NODE_CYCLE &&
              g.order_count == 0, "self cycle detected");
    }
    {
        const char *s[] = { "a:b", "b:a", "ok" };
        CHECK(build(s, 3, defs, &g) == 2 && g.status[0] == ASS_NODE_CYCLE &&
              g.status[1] == ASS_NODE_CYCLE && g.status[2] == ASS_NODE_OK &&
              g.order_count == 1, "two-node cycle detected, unrelated service still ordered");
        CHECK(strstr(g.message[0], "a -> b -> a") != NULL, "cycle message names the path");
    }
    {
        const char *s[] = { "a:c", "b:a", "c:b", "d:c", "e" };
        CHECK(build(s, 5, defs, &g) == 4 &&
              g.status[0] == ASS_NODE_CYCLE && g.status[1] == ASS_NODE_CYCLE &&
              g.status[2] == ASS_NODE_CYCLE &&
              strstr(g.message[0], "a -> c -> b -> a") != NULL, "three-node cycle with path");
        CHECK(g.status[3] == ASS_NODE_BAD_DEP && strstr(g.message[3], "cycle") != NULL,
              "service hanging off a cycle is flagged, not on-cycle");
        CHECK(g.status[4] == ASS_NODE_OK && g.order_count == 1 && g.order[0] == 4,
              "healthy service unaffected by a cycle elsewhere");
    }
    {
        /* healthy services depending on each other next to a cycle keep their order */
        const char *s[] = { "x:y", "y", "p:q", "q:p" };
        build(s, 4, defs, &g);
        CHECK(g.order_count == 2 && pos(&g, defs, "y") < pos(&g, defs, "x"),
              "ordering of healthy part preserved");
    }

    /* ---- closures ---- */
    {
        const char *s[] = { "app:db,cache", "cache:base", "db:base", "base", "lone" };
        char mark[16];

        build(s, 5, defs, &g);
        memset(mark, 0, sizeof(mark));
        ass_graph_deps_closure(defs, 5, 0, mark);
        CHECK(mark[0] && mark[1] && mark[2] && mark[3] && !mark[4], "dependency closure of app");
        memset(mark, 0, sizeof(mark));
        ass_graph_dependents_closure(defs, 5, 3, mark);
        CHECK(mark[0] && mark[1] && mark[2] && mark[3] && !mark[4], "dependents closure of base");
        memset(mark, 0, sizeof(mark));
        ass_graph_dependents_closure(defs, 5, 0, mark);
        CHECK(mark[0] && !mark[1] && !mark[2] && !mark[3], "dependents closure of a leaf is itself");
        memset(mark, 0, sizeof(mark));
        ass_graph_deps_closure(defs, 5, 99, mark);
        CHECK(!mark[0], "closure with bad index is a no-op");
    }
    CHECK(ass_find(defs, 5, "db") == 2 && ass_find(defs, 5, "nope") == -1, "ass_find");

    /* ---- state transition table: exhaustive ---- */
    {
        static const int allowed[6][6] = {
            /* to:        INACT STARTING RUNNING STOPPING FAILED EXITED */
            /* INACTIVE */ { 0, 1, 0, 0, 0, 0 },
            /* STARTING */ { 1, 1, 1, 1, 1, 1 },
            /* RUNNING  */ { 1, 1, 0, 1, 1, 0 },
            /* STOPPING */ { 1, 0, 0, 0, 1, 0 },
            /* FAILED   */ { 1, 0, 0, 0, 0, 0 },
            /* EXITED   */ { 1, 0, 0, 0, 0, 0 },
        };
        int bad = 0;

        for (int f = 0; f < 6; f++)
            for (int t = 0; t < 6; t++)
                if (ass_state_transition_allowed((AssState)f, (AssState)t) != allowed[f][t])
                    bad++;
        CHECK(bad == 0, "state transition table matches the specification (36 pairs)");
        CHECK(!ass_state_transition_allowed(ASS_FAILED, ASS_RUNNING) &&
              !ass_state_transition_allowed(ASS_INACTIVE, ASS_RUNNING) &&
              !ass_state_transition_allowed(ASS_STOPPING, ASS_RUNNING),
              "impossible transitions (failed/inactive/stopping -> running) refused");
        CHECK(strcmp(ass_state_name(ASS_FAILED), "failed") == 0 &&
              strcmp(ass_state_name(ASS_STOPPING), "stopping") == 0, "state names");
    }

    /* ---- restart policy (pure) ---- */
    {
        int c = 0;

        CHECK(ass_restart_decide(ASS_RESTART_NEVER, 0, &c, 5, 0, 1000) == ASS_RESTART_DECISION_NO && c == 0,
              "policy never: no restart");
        CHECK(ass_restart_decide(ASS_RESTART_ON_FAILURE, 1, &c, 5, 0, 1000) == ASS_RESTART_DECISION_NO,
              "on-failure: clean exit is not restarted");
        CHECK(ass_restart_decide(ASS_RESTART_ON_FAILURE, 0, &c, 5, 0, 1000) == ASS_RESTART_DECISION_YES && c == 1,
              "on-failure: failure restarted, count incremented");
        CHECK(ass_restart_decide(ASS_RESTART_ALWAYS, 1, &c, 5, 0, 1000) == ASS_RESTART_DECISION_YES && c == 2,
              "always: clean exit restarted");
        c = 0;
        {
            int yes = 0;

            for (int i = 0; i < 20; i++)
                if (ass_restart_decide(ASS_RESTART_ALWAYS, 0, &c, 3, 10, 1000) == ASS_RESTART_DECISION_YES)
                    yes++;
            CHECK(yes == 3 && ass_restart_decide(ASS_RESTART_ALWAYS, 0, &c, 3, 10, 1000) ==
                  ASS_RESTART_DECISION_LIMIT, "crash loop: exactly max restarts, then LIMIT");
        }
        CHECK(ass_restart_decide(ASS_RESTART_ALWAYS, 0, &c, 3, 5000, 1000) == ASS_RESTART_DECISION_YES && c == 1,
              "a run longer than STABLE_MS resets the budget");
        c = 0;
        CHECK(ass_restart_decide(ASS_RESTART_ALWAYS, 0, &c, 0, 0, 1000) == ASS_RESTART_DECISION_LIMIT,
              "MAX_RESTARTS=0: never restarts");
        CHECK(ass_restart_delay_ms(100, 1) == 100 && ass_restart_delay_ms(100, 2) == 200 &&
              ass_restart_delay_ms(100, 4) == 800, "restart backoff doubles");
        CHECK(ass_restart_delay_ms(1000, 50) == ASS_RESTART_DELAY_CAP_MS &&
              ass_restart_delay_ms(60000, 1) == ASS_RESTART_DELAY_CAP_MS, "restart backoff is capped");
    }

    printf("%s (%d failure%s)\n", failures ? "FAILED" : "ALL PASSED", failures,
           failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
