// Hide HUD: the game's own HUD layouts left out, menus kept (docs/notes/game-internals-2026-12-11.md).
// StageScene::drawMain draws the 2D in named groups ("２Ｄベース（メイン画面）", "２Ｄオーバー（メイン画面）", ...);
// each group runs its lists through al::ExecutorListLayoutDrawBase::executeList (virtual), whose name is at +8 (the
// ExecutorListBase's mName). The HUD's lists: counters (coins, moons, life), the mini map's icons, the button guide,
// the info balloons and the notices. The pause menu ("２Ｄポーズ"), talk balloons, wipes and the world map draw in
// other lists, so they stay.
// ODYSSEY_HIDE_HUD=1 turns it on (until the menu option exists).
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../rt.h"

static GuestFn g_execute_list;
static bool g_hide_hud;

static const char *const k_hud_lists[] = {
    "２Ｄカウンター",      // coins, moons, life
    "２Ｄマップアイコン",  // the mini map's icons
    "２Ｄガイド",          // the button guide
    "２Ｄ情報バルーン",    // info balloons over things
    "２Ｄ通知",            // notices
};

static bool is_hud_list(const char *name) {
    for (size_t i = 0; i < sizeof k_hud_lists / sizeof k_hud_lists[0]; i++)
        if (!strcmp(name, k_hud_lists[i])) return true;
    return false;
}

static void layout_execute_list(Cpu *c) {
    if (g_hide_hud) {
        const char *name = *(const char **)(uintptr_t)(c->x[0] + 8);
        if (name && is_hud_list(name)) return;
    }
    g_execute_list(c);
}

void odyssey_hud_hooks(void) {
    const char *e = getenv("ODYSSEY_HIDE_HUD");
    g_hide_hud = e && atoi(e) != 0;
    uint64_t f = loader_find_symbol("_ZNK2al26ExecutorListLayoutDrawBase11executeListEv");
    if (!f) {
        LOG("[hud] ExecutorListLayoutDrawBase::executeList not found: no Hide HUD\n");
        return;
    }
    g_execute_list = dispatch_lookup(f);
    hle_override(f, layout_execute_list, "al::ExecutorListLayoutDrawBase::executeList (Hide HUD)");
}
