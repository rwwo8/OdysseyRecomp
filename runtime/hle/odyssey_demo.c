// Cutscenes ("demos"): each one's start and end in the log, with the frame, so a hitch can be placed in one
// (docs/notes/cutscenes-2026-12-11.md). The game asks ProjectDemoDirector (its al::DemoDirector) to start or end a
// demo by name; al::DemoDirector::requestStartDemo / requestEndDemo then call its virtual startDemo / endDemo.
#include <stdint.h>
#include <string.h>

#include "../hle.h"
#include "../rt.h"

extern uint64_t renderer_present_count(void);

static GuestFn g_req_start, g_req_end;
static char g_active[96];
static uint64_t g_active_from;

static const char *demo_name(uint64_t p) {
    const char *s = p ? (const char *)(uintptr_t)p : NULL;
    return s && *s ? s : "?";
}

static void demo_started(const char *who, uint64_t name, uint64_t ok) {
    uint64_t f = renderer_present_count();
    LOG("[demo] start \"%s\" (%s) at frame %llu%s\n", demo_name(name), who, (unsigned long long)f, ok & 1 ? "" : " - refused");
    if (ok & 1) {
        strncpy(g_active, demo_name(name), sizeof g_active - 1);
        g_active_from = f;
    }
}

static void demo_ended(const char *who, uint64_t name) {
    uint64_t f = renderer_present_count();
    LOG("[demo] end \"%s\" (%s) at frame %llu (%llu frames)\n", demo_name(name), who, (unsigned long long)f,
        (unsigned long long)(g_active_from ? f - g_active_from : 0));
    g_active[0] = 0;
    g_active_from = 0;
}

static void req_start(Cpu *c) {
    uint64_t name = c->x[1];
    g_req_start(c);
    demo_started("project", name, c->x[0]);
}
static void req_end(Cpu *c) {
    uint64_t name = c->x[1];
    g_req_end(c);
    demo_ended("project", name);
}
// the cutscene playing now ("" when none): the hitch lines name it
const char *odyssey_demo_active(void) { return g_active; }

static void hook(const char *sym, GuestFn *orig, void (*fn)(Cpu *), const char *what) {
    uint64_t f = loader_find_symbol(sym);
    if (!f) { LOG("[demo] %s not found\n", what); return; }
    *orig = dispatch_lookup(f);
    hle_override(f, fn, what);
}

void odyssey_demo_hooks(void) {
    // (virtual: al::DemoDirector::requestStartDemo / requestEndDemo call them through the vtable, so the dispatch
    // reaches the hook; the request functions themselves are called directly and can't be hooked)
    hook("_ZN19ProjectDemoDirector9startDemoEPKc", &g_req_start, req_start, "ProjectDemoDirector::startDemo (log)");
    hook("_ZN19ProjectDemoDirector7endDemoEPKc", &g_req_end, req_end, "ProjectDemoDirector::endDemo (log)");
}
