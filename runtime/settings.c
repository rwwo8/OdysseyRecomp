#include "settings.h"

#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "input_bind.h"
#include "platform.h"

#define SETTINGS_FILE settings_file()

// ODYSSEY_SETTINGS=<path>: another settings file (test runs never touch the player's odyssey.ini)
static const char *settings_file(void) {
    const char *e = getenv("ODYSSEY_SETTINGS");
    return e && *e ? e : "odyssey.ini";
}

Settings g_settings = {
    .fullscreen = false,
    .volume = 1.0f,
    .reverb = true,
    .movie_audio = true,
    .show_fps = false,
    .upscaler = UPSCALE_SHARP,  // (MetalFX on macOS, AMD FSR 1 on Windows)
    .deband = true,
    .rumble = true,
    .aniso = 16,
    .sharpen = SHARPEN_AUTO,
    .brightness = 1.0f,
    .contrast = 1.0f,
    .shadow_scale = 1,
    .mouse_camera = true,
    .mouse_sens = 100,
    .frame_rate = 60,
    .vsync = true,
    .motion_sens = 60,
    .dsu = true,
    .saturation = 1.0f,
    .menu_help = true,
};

// The game's own text languages: its RomFS carries these per region (regionUS/USen|USes|USfr, regionEU/EUen|EUes|...,
// regionJP/JPja, regionKR/KRkr, regionTW/TWch, regionCN/CNch), and the game picks one from the system language it
// reads back (runtime/services/am.c), exactly as it does on the console. Codes as the Switch reports them.
const char *const g_language_codes[N_LANGUAGES] = {"auto", "ja", "en-US", "es", "fr", "de", "it", "nl", "ru", "ko",
                                                   "zh-CN", "zh-TW"};
const char *const g_language_names[N_LANGUAGES] = {"Auto", "Japanese", "English", "Spanish", "French", "German",
                                                   "Italian", "Dutch", "Russian", "Korean", "Chinese (Simplified)",
                                                   "Chinese (Traditional)"};

// LANG_AUTO: the host's own language (LANG=es_ES.UTF-8 -> es), en-US when it is none of the game's. Linux only:
// macOS / Windows apps get no locale variables from the system, so Auto is English there (pick one in settings).
static const char *host_language(void) {
#ifndef __linux__
    return "en-US";
#endif
    const char *e = getenv("LC_ALL");
    if (!e || !*e) e = getenv("LC_MESSAGES");
    if (!e || !*e) e = getenv("LANG");
    if (!e || !*e || !strcmp(e, "C") || !strcmp(e, "POSIX")) return "en-US";
    char l[8] = {0};
    size_t n = 0;
    for (const char *p = e; *p && *p != '.' && *p != '@' && *p != '_' && n < sizeof l - 1; p++) l[n++] = *p;
    static const struct { const char *loc, *code; } map[] = {{"ja", "ja"}, {"ko", "ko"}, {"ru", "ru"}, {"nl", "nl"},
                                                             {"de", "de"}, {"it", "it"}, {"fr", "fr"}, {"es", "es"}};
    for (size_t i = 0; i < sizeof map / sizeof *map; i++)
        if (!strcmp(l, map[i].loc)) return map[i].code;
    if (!strcmp(l, "zh")) return e[n] == '_' && e[n + 1] == 'T' ? "zh-TW" : "zh-CN";  // (TW / HK: traditional)
    return "en-US";
}

const char *settings_language(void) {
    int i = g_settings.language;
    return i > LANG_AUTO && i < N_LANGUAGES ? g_language_codes[i] : host_language();
}

const char *settings_language_name(void) {
    const char *c = settings_language();
    for (int i = 0; i < N_LANGUAGES; i++)
        if (!strcmp(c, g_language_codes[i])) return g_language_names[i];
    return "English";
}

static char **g_mod_off;  // the switched-off mods' folders (relative to mods/)
static int g_nmod_off;

bool settings_mod_off(const char *id) {
    for (int i = 0; i < g_nmod_off; i++)
        if (!strcmp(g_mod_off[i], id)) return true;
    return false;
}

void settings_set_mod_off(const char *id, bool off) {
    for (int i = 0; i < g_nmod_off; i++) {
        if (strcmp(g_mod_off[i], id)) continue;
        if (!off) { free(g_mod_off[i]); g_mod_off[i] = g_mod_off[--g_nmod_off]; }
        return;
    }
    if (!off) return;
    g_mod_off = realloc(g_mod_off, sizeof *g_mod_off * (g_nmod_off + 1));
    g_mod_off[g_nmod_off++] = strdup(id);
}

const Resolution g_resolutions[RES_COUNT] = {
    {RES_540, 540, "540p", "540p (weak GPUs)"}, {RES_720, 720, "720p", "720p (handhelds)"},
    {1, 1080, "1080p", "1080p"}, {RES_1260, 1260, "1260p", "1260p"},
    {RES_1440, 1440, "1440p", "1440p"}, {RES_1620, 1620, "1620p", "1620p"},
    {RES_1800, 1800, "1800p", "1800p"}, {2, 2160, "4k", "4K"},
    {RES_5K, 2880, "5k", "5K"}, {3, 3240, "6k", "6K"}, {4, 4320, "8k", "8K"},
};

int settings_resolution_index(int mode) {
    int fallback = 0;
    for (int i = 0; i < RES_COUNT; i++) {
        if (g_resolutions[i].mode == mode) return i;
        if (g_resolutions[i].mode == RES_DEFAULT) fallback = i;
    }
    return fallback;
}

static const char *const aa_names[AA_COUNT] = {"off", "smaa", "fxaa", "smaa_low", "smaa_ultra"};

static float setting_float(const char *v, float lo, float hi, float def) {
    char *end;
    float x = strtof(v, &end);
    return end != v && !*end && isfinite(x) && x >= lo && x <= hi ? x : def;
}

static int signed_setting(const char *v, int limit) {
    char *end;
    long x = strtol(v, &end, 10);
    return end != v && !*end && x >= -limit && x <= limit ? (int)x : 0;
}

void settings_load(void) {
    static bool loaded;
    if (loaded) return;
    loaded = true;
    // 1440p unless chosen otherwise; Steam Deck: 1080p, the smallest (its screen has 1280 x 800)
    g_settings.res_mode = plat_is_steam_deck() ? 1 : RES_DEFAULT;
    FILE *f = fopen(SETTINGS_FILE, "r");
    // (larecomp.ini, the earliest builds' settings, is read once)
    if (!f && !getenv("ODYSSEY_SETTINGS")) f = fopen("larecomp.ini", "r");
    if (!f) return;
    char line[700];
    while (fgets(line, sizeof line, f)) {
        char key[64];
        char val[600];  // (a mod's folder can be long)
        if (sscanf(line, " %63[^= ] = %599[^\n]", key, val) < 2) continue;
        for (size_t n = strlen(val); n && (val[n - 1] == ' ' || val[n - 1] == '\r'); n--) val[n - 1] = 0;
        if (!strcmp(key, "fullscreen")) g_settings.fullscreen = atoi(val) != 0;
        else if (!strcmp(key, "borderless")) g_settings.borderless = atoi(val) != 0;
        else if (!strcmp(key, "mouse_camera")) g_settings.mouse_camera = atoi(val) != 0;
        else if (!strcmp(key, "dsu")) g_settings.dsu = atoi(val) != 0;
        else if (!strcmp(key, "dsu_server")) snprintf(g_settings.dsu_server, sizeof g_settings.dsu_server, "%s", val);
        else if (!strcmp(key, "motion_sensitivity")) g_settings.motion_sens = atoi(val) < 0 ? 0 : atoi(val) > 200 ? 200 : atoi(val);
        else if (!strcmp(key, "mouse_sensitivity")) g_settings.mouse_sens = atoi(val) < 10 ? 10 : atoi(val) > 1000 ? 1000 : atoi(val);
        else if (!strcmp(key, "mouse_invert_y")) g_settings.mouse_invert_y = atoi(val) != 0;
        else if (!strcmp(key, "mod_off")) settings_set_mod_off(val, true);
        else if (!strcmp(key, "volume")) g_settings.volume = setting_float(val, -1e30f, 1e30f, 1.0f);
        else if (!strcmp(key, "reverb")) g_settings.reverb = atoi(val) != 0;
        else if (!strcmp(key, "movie_audio")) g_settings.movie_audio = atoi(val) != 0;
        else if (!strcmp(key, "show_fps")) g_settings.show_fps = atoi(val) != 0;
        else if (!strcmp(key, "vibration")) g_settings.rumble = atoi(val) != 0;
        else if (!strcmp(key, "stick_deadzone")) g_settings.stick_deadzone = atoi(val) < 0 ? 0 : atoi(val) > 40 ? 40 : atoi(val);
        else if (!strcmp(key, "resolution")) {
            g_settings.res_chosen = true;
            int legacy = val[0] - '0';
            g_settings.res_mode = !strcasecmp(val, "900p") || strchr(val, '%') ? 1 :
                                  !val[1] && legacy >= 1 && legacy <= 4 ? legacy : RES_DEFAULT;
            for (int i = 0; i < RES_COUNT; i++)
                if (!strcasecmp(val, g_resolutions[i].key)) g_settings.res_mode = g_resolutions[i].mode;
        }
        else if (!strcmp(key, "upscaler")) g_settings.upscaler = !strcmp(val, "bilinear") ? UPSCALE_BILINEAR : UPSCALE_SHARP;  // (metalfx / fsr1: this OS's)
        else if (!strcmp(key, "antialias")) {
            g_settings.antialias = AA_OFF;
            for (int i = 0; i < AA_COUNT; i++)
                if (!strcasecmp(val, aa_names[i])) g_settings.antialias = i;
#ifdef __APPLE__
            if (g_settings.antialias > AA_SMAA) g_settings.antialias = AA_SMAA;
#endif
        }
        else if (!strcmp(key, "deband")) g_settings.deband = atoi(val) != 0;
        else if (!strcmp(key, "aspect")) g_settings.aspect = !strcmp(val, "fill") ? ASPECT_FILL : ASPECT_16_9;
        else if (!strcmp(key, "frame_interp")) { g_settings.frame_interp = atoi(val) != 0; if (g_settings.frame_interp && g_settings.frame_rate == 60) g_settings.frame_rate = 120; }
        else if (!strcmp(key, "vsync")) g_settings.vsync = atoi(val) != 0;
        else if (!strcmp(key, "frame_rate")) {
            int r = atoi(val);
            g_settings.frame_rate = r == 0 || r == 1 || r == 120 || r == 180 || r == 240 ? r : 60;  // (1: uncapped)
            g_settings.frame_interp = g_settings.frame_rate != 60;
        }
        else if (!strcmp(key, "anisotropic")) {
            int a = !strcmp(val, "game") ? 0 : atoi(val);
            g_settings.aniso = a >= 16 ? 16 : a >= 8 ? 8 : a >= 4 ? 4 : a >= 2 ? 2 : 0;
        }
        else if (!strcmp(key, "sharpening"))
            g_settings.sharpen = !strcmp(val, "off") ? SHARPEN_OFF : !strcmp(val, "low") ? SHARPEN_LOW :
                                 !strcmp(val, "medium") ? SHARPEN_MEDIUM : !strcmp(val, "high") ? SHARPEN_HIGH : SHARPEN_AUTO;
        else if (!strcmp(key, "menu_help")) g_settings.menu_help = atoi(val) != 0;
        else if (!strcmp(key, "frame_graph")) g_settings.frame_graph = atoi(val) != 0;
        else if (!strcmp(key, "brightness")) g_settings.brightness = setting_float(val, 0.5f, 1.5f, 1.0f);
        else if (!strcmp(key, "saturation")) g_settings.saturation = setting_float(val, 0, 2, 1.0f);
        else if (!strcmp(key, "contrast")) g_settings.contrast = setting_float(val, 0.5f, 1.5f, 1.0f);
        else if (!strcmp(key, "warmth")) g_settings.warmth = signed_setting(val, 100);
        else if (!strcmp(key, "shadows")) g_settings.shadows = signed_setting(val, 100);
        else if (!strcmp(key, "highlights")) g_settings.highlights = signed_setting(val, 100);
        else if (!strcmp(key, "texture_detail")) g_settings.texture_detail = signed_setting(val, 2);
        else if (!strcmp(key, "shadow_scale")) g_settings.shadow_scale = !strcmp(val, "4") ? 4 : !strcmp(val, "2") ? 2 : 1;
        else if (!strcmp(key, "button_layout"))
            g_settings.face_layout = !strcmp(val, "nintendo") ? FACE_POSITION : !strcmp(val, "xbox") ? FACE_NAME : FACE_AUTO;
        else if (!strcmp(key, "button_icons"))
            g_settings.button_icons = !strcmp(val, "nintendo") ? ICONS_NINTENDO : !strcmp(val, "xbox") ? ICONS_XBOX :
                                      !strcmp(val, "playstation") ? ICONS_PLAYSTATION : ICONS_AUTO;
        else if (!strcmp(key, "language")) {  // ("auto" or one of the game's codes; anything else: auto)
            g_settings.language = LANG_AUTO;
            for (int i = 1; i < N_LANGUAGES; i++)
                if (!strcmp(val, g_language_codes[i])) g_settings.language = i;
        }
        else bind_settings_load(key, val);  // bind_pad_* / bind_key_*: runtime/hle/bindings.c (others: ignored)
    }
    fclose(f);
    if (g_settings.volume < 0) g_settings.volume = 0;
    if (g_settings.volume > 2) g_settings.volume = 2;
    LOG("[settings] loaded\n");
}

void settings_save(void) {
    char tmp[1100];
    if (snprintf(tmp, sizeof tmp, "%s.tmp", SETTINGS_FILE) >= (int)sizeof tmp) {
        LOG("[settings] path too long\n");
        return;
    }
    FILE *f = fopen(tmp, "wb");
    if (!f) { LOG("[settings] cannot write %s\n", SETTINGS_FILE); return; }
    fprintf(f, "# Odyssey Recomp settings (edited from the in-game menu: F1, Esc, or the controller's Home button)\n");
    fprintf(f, "fullscreen = %d\n", g_settings.fullscreen);
    fprintf(f, "borderless = %d%c", g_settings.borderless, 10);
    fprintf(f, "mouse_camera = %d%c", g_settings.mouse_camera, 10);
    fprintf(f, "mouse_sensitivity = %d%c", g_settings.mouse_sens, 10);
    fprintf(f, "motion_sensitivity = %d%c", g_settings.motion_sens, 10);
    fprintf(f, "dsu = %d%c", g_settings.dsu ? 1 : 0, 10);
    if (g_settings.dsu_server[0]) fprintf(f, "dsu_server = %s%c", g_settings.dsu_server, 10);
    fprintf(f, "mouse_invert_y = %d%c", g_settings.mouse_invert_y, 10);
    fprintf(f, "volume = %.2f\n", g_settings.volume);
    fprintf(f, "reverb = %d\n", g_settings.reverb);
    fprintf(f, "movie_audio = %d\n", g_settings.movie_audio);
    fprintf(f, "show_fps = %d\n", g_settings.show_fps);
    fprintf(f, "vibration = %d\n", g_settings.rumble);
    fprintf(f, "stick_deadzone = %d\n", g_settings.stick_deadzone);
    fprintf(f, "upscaler = %s\n", g_settings.upscaler == UPSCALE_METALFX ? "metalfx" : g_settings.upscaler == UPSCALE_FSR1 ? "fsr1" : "bilinear");
    fprintf(f, "antialias = %s\n", aa_names[(unsigned)g_settings.antialias < AA_COUNT ? g_settings.antialias : AA_OFF]);
    fprintf(f, "deband = %d\n", g_settings.deband);
    fprintf(f, "aspect = %s\n", g_settings.aspect == ASPECT_FILL ? "fill" : "16:9");
    fprintf(f, "frame_interp = %d\n", g_settings.frame_interp);
    fprintf(f, "frame_rate = %d\n", g_settings.frame_rate);
    fprintf(f, "vsync = %d\n", g_settings.vsync ? 1 : 0);
    if (g_settings.aniso) fprintf(f, "anisotropic = %d\n", g_settings.aniso);
    else fprintf(f, "anisotropic = game\n");
    static const char *const sh[] = {"off", "low", "medium", "high", "auto"};
    fprintf(f, "sharpening = %s\n", sh[g_settings.sharpen >= 0 && g_settings.sharpen <= 4 ? g_settings.sharpen : 4]);
    fprintf(f, "frame_graph = %d\n", g_settings.frame_graph);
    fprintf(f, "menu_help = %d\n", g_settings.menu_help);
    fprintf(f, "brightness = %.2f%c", g_settings.brightness, 10);
    fprintf(f, "saturation = %.2f%c", g_settings.saturation, 10);
    fprintf(f, "shadow_scale = %d\n", g_settings.shadow_scale);
    fprintf(f, "contrast = %.2f\nwarmth = %d\nshadows = %d\nhighlights = %d\ntexture_detail = %d\n",
            g_settings.contrast, g_settings.warmth, g_settings.shadows, g_settings.highlights, g_settings.texture_detail);
    static const char *const fl[] = {"auto", "nintendo", "xbox"};
    fprintf(f, "button_layout = %s\n", fl[g_settings.face_layout % 3]);
    static const char *const bi[] = {"auto", "nintendo", "xbox", "playstation"};
    fprintf(f, "button_icons = %s\n", bi[g_settings.button_icons & 3]);
    fprintf(f, "resolution = %s\n", g_resolutions[settings_resolution_index(g_settings.res_mode)].key);
    fprintf(f, "language = %s\n", g_language_codes[g_settings.language > LANG_AUTO && g_settings.language < N_LANGUAGES
                                                     ? g_settings.language : LANG_AUTO]);
    for (int i = 0; i < g_nmod_off; i++) fprintf(f, "mod_off = %s\n", g_mod_off[i]);
    bind_settings_save(f);
    bool ok = fflush(f) == 0 && !ferror(f);
    if (fclose(f) != 0) ok = false;
    if (!ok || !plat_replace_file(tmp, SETTINGS_FILE)) {
        remove(tmp);
        LOG("[settings] couldn't safely replace %s\n", SETTINGS_FILE);
    }
}
