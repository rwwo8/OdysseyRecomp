// First start: the player's own game files (setup.h). The page is drawn by the menu (menu.mm calls setup_draw in setup
// mode, its ImGui context, fonts and input); a thread does the work: exefs copied into the data root's extracted/, the
// RomFS image built straight from the picked romfs (runtime/romfs_build.c: about 5 GB, the only copy of it), the game
// code recompiled on this machine (runtime/gamebuild.c: a few minutes). An app update with new game code rebuilds
// only that, at once.
#include <SDL3/SDL.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <algorithm>
#include <atomic>
#include <string>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/statvfs.h>
#include <unistd.h>
#endif

#include "imgui.h"
#include "theme.h"

#ifdef __APPLE__
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#endif
#include "menu.h"
#include "setup.h"
#include "launcher.h"

extern "C" void input_menu_event(const SDL_Event *e);  // runtime/hle/input.c
extern "C" {
#include "../gamebuild.h"
#include "../gamelib.h"
#include "../paths.h"
#include "../platform.h"
#include "../romfs_build.h"
#include "../rt.h"
#ifdef __APPLE__
void *ui_metal_layer(void);
void *ui_metal_device(void);
#else
bool vk_frame_begin(const float clear[4]);
void vk_frame_end(const char *shot_path);
void *vk_frame_cmd(void);
#endif
void ui_window_init(void);
SDL_Window *ui_window(void);
}

// ------------------------------------------------------------------ files
static bool file_exists(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}
static bool is_dir(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static uint64_t read_le64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

static bool romfs_image_ready(const std::string &p) {
    FILE *f = fopen(p.c_str(), "rb");
    if (!f) return false;
    uint8_t hdr[0x50];
    struct stat st;
    bool ok = fread(hdr, 1, sizeof hdr, f) == sizeof hdr && stat(p.c_str(), &st) == 0 && st.st_size >= 4500000000ll;
    fclose(f);
    if (!ok) return false;
    uint64_t h[10];
    for (int i = 0; i < 10; i++) h[i] = read_le64(hdr + 8 * i);
    uint64_t size = (uint64_t)st.st_size;
    return h[0] == 0x50 && h[9] == 0x200 && h[1] >= 4500000000ull && h[1] <= size && h[2] <= size - h[1] &&
           h[2] && h[4] >= 0x18 && h[6] && h[8] >= 0x20 && !((h[1] | h[4] | h[8]) & 3) &&
           !(h[2] & 3) && h[3] == h[1] + h[2] && h[4] <= size - h[3] && h[5] == h[3] + h[4] &&
           h[6] <= size - h[5] && !(h[6] & 3) && h[7] == h[5] + h[6] && h[8] == size - h[7];
}

static bool missing(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) != 0 && errno == ENOENT;
}

static bool data_there(const std::string &root) {
    if (!file_exists(root + "/exefs/sdk") || loader_peek_game((root + "/exefs/main").c_str()) != GAME_ODYSSEY)
        return false;
    // main.c only builds from a source checkout if the image is absent.
    if (!missing(root + "/romfs.bin")) return romfs_image_ready(root + "/romfs.bin");
    return is_dir(root + "/romfs/StageData") && is_dir(root + "/romfs/SystemData") &&
           romfs_dir_bytes((root + "/romfs").c_str()) >= 4500000000ull;
}

// Don't mistake another running setup for one that was interrupted.
struct SetupLock {
#ifdef _WIN32
    HANDLE mutex = CreateMutexA(NULL, FALSE, "Local\\OdysseyRecompSetup");
    bool locked = mutex && GetLastError() != ERROR_ALREADY_EXISTS;
    ~SetupLock() { if (mutex) CloseHandle(mutex); }
#else
    int fd = open(".", O_RDONLY | O_CLOEXEC);
    bool locked = fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0;
    ~SetupLock() { if (fd >= 0) close(fd); }
#endif
};

static const char *const install_files[] = {"exefs", "romfs", "romfs.bin", GAMELIB_NAME, GAMELIB_NAME ".id", NULL};

static bool move_entry(const std::string &from, const std::string &to) {
    return missing(to) && rename(from.c_str(), to.c_str()) == 0;
}

// The backup directory is the journal. A missing staged entry has already moved into place.
// Moving it back first makes rollback restartable even if interrupted a second time.
static bool install_fileset(const std::string &root, bool code_only, bool recover) {
    const std::string work = root + "/.gamebuild", stage = work + "/new";
    const std::string old = work + (code_only ? "/old-code" : "/old");
    if (recover && missing(old)) return true;
    if (!rt_game_file_ok(root.c_str(), ".gamebuild") || !is_dir(stage) ||
        rt_is_link(stage.c_str()) || rt_is_link(old.c_str())) return false;
    const char *const *first = install_files + (code_only ? 3 : 0);
    for (auto p = first; *p; ++p) {
        std::string next = stage + "/" + *p;
        if (!rt_game_file_ok(root.c_str(), *p) || rt_is_link(next.c_str()) ||
            rt_is_link((old + "/" + *p).c_str()) || (!recover && missing(next))) return false;
    }
    if (recover ? !is_dir(old) : mkdir(old.c_str(), 0755) != 0) return false;
    for (auto p = first; *p; ++p) {
        std::string live = root + "/" + *p, next = stage + "/" + *p, prev = old + "/" + *p;
        if (recover) {
            if (missing(next) && !move_entry(live, next)) return false;
            if (!missing(prev) && !move_entry(prev, live)) return false;
        } else {
            if (!missing(live) && !move_entry(live, prev)) return false;
            if (!move_entry(next, live)) return false;
        }
    }
    if (!recover && (!data_there(root) || !gamelib_present(root.c_str()))) return false;
    return move_entry(old, work + "/done");
}

static bool recover_setup(const std::string &root) {
    return install_fileset(root, false, true) && install_fileset(root, true, true);
}

bool setup_ready(const char *root) {
    SetupLock lock;
    return lock.locked && recover_setup(root) && data_there(root) && gamelib_present(root);
}

// exefs: the folder with main and main.npdm; romfs: the folder with StageData and SystemData (the game's data root).
// Found in the picked folder or a few levels below it (dumping tools nest them differently).
static int g_scan_errno;  // the first folder that couldn't be read while looking (EPERM / EACCES: macOS privacy)
static void find_game(const std::string &dir, int depth, std::string &exefs, std::string &romfs, bool &packaged) {
    if (depth > 4 || (!exefs.empty() && !romfs.empty())) return;
    if (exefs.empty() && file_exists(dir + "/main") && file_exists(dir + "/main.npdm")) exefs = dir;
    if (romfs.empty() && is_dir(dir + "/StageData") && is_dir(dir + "/SystemData")) romfs = dir;
    DIR *d = opendir(dir.c_str());
    if (!d) {
        if (!g_scan_errno) g_scan_errno = errno ? errno : EACCES;
        LOG("[setup] can't read %s: %s\n", dir.c_str(), strerror(errno));
        return;
    }
    if (depth == 0) {  // (what the chosen folder holds: the log says why nothing was found)
        std::string names;
        int n = 0;
        while (struct dirent *e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            if (n++ < 12) names += std::string(n > 1 ? ", " : "") + e->d_name;
        }
        LOG("[setup] chosen folder %s holds %d entries: %s%s\n", dir.c_str(), n, names.c_str(), n > 12 ? ", ..." : "");
        rewinddir(d);
    }
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] == '.') continue;
        std::string ext = n.size() > 4 ? n.substr(n.size() - 4) : "";
        for (auto &ch : ext) ch = (char)tolower((unsigned char)ch);
        if (ext == ".xci" || ext == ".nsp" || ext == ".nca" || ext == ".nsz" || ext == ".xcz") packaged = true;
        if (n != "StageData" && n != "ObjectData" && is_dir(dir + "/" + n)) sub.push_back(dir + "/" + n);
    }
    closedir(d);
    std::sort(sub.begin(), sub.end());
    for (auto &s : sub) find_game(s, depth + 1, exefs, romfs, packaged);
}

static double free_gb(const char *dir) {  // < 0: unknown
#ifdef _WIN32
    wchar_t w[1100];
    ULARGE_INTEGER avail;
    MultiByteToWideChar(CP_UTF8, 0, dir, -1, w, 1100);
    return GetDiskFreeSpaceExW(w, &avail, NULL, NULL) ? (double)avail.QuadPart / 1e9 : -1;
#else
    struct statvfs s;
    return statvfs(dir, &s) == 0 ? (double)s.f_bavail * (double)s.f_frsize / 1e9 : -1;
#endif
}

static std::string lower_slashes(std::string s) {  // (comparing folders: one separator, one case on Windows)
    char absolute[PATH_MAX];
    if (realpath(s.c_str(), absolute)) s = absolute;
    for (auto &c : s) {
        if (c == '\\') c = '/';
#ifdef _WIN32
        c = (char)tolower((unsigned char)c);
#endif
    }
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    return s;
}

static bool path_inside(const std::string &path, const std::string &root) {
    return path.size() > root.size() && path.compare(0, root.size(), root) == 0 && path[root.size()] == '/';
}

// ------------------------------------------------------------------ the work (its own thread)
enum { ST_IDLE, ST_BUSY, ST_FAILED, ST_DONE };
static std::atomic<int> g_state{ST_IDLE};
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static std::string g_root;                  // where the game files go (the data root's extracted/)
static std::string g_pick;                  // the folder the player chose ("" = only the game code to build)
static std::atomic<bool> g_picked{false};   // (the folder dialog answers on any thread)
static std::string g_step, g_fail_head, g_fail_hint;
static std::atomic<float> g_frac{0};
static uint64_t g_t0;                       // when the work started (time left)
static bool g_code_only;                    // the files are there: only the game code (a new version of the app)
static int g_mode;                          // SETUP_* (setup.h): opened by the launcher's Game page, or the first start
static std::atomic<bool> g_back{false};     // (SETUP_CHANGE) Back: to the launcher, nothing changed

static void set_step(const char *s) {
    pthread_mutex_lock(&g_lock);
    g_step = s;
    pthread_mutex_unlock(&g_lock);
    LOG("[setup] %s\n", s);
}

enum { FAIL_NOT_FOUND, FAIL_PACKAGED, FAIL_VERSION, FAIL_INCOMPLETE, FAIL_SPACE, FAIL_COPY, FAIL_BUILDER, FAIL_BUILD,
       FAIL_ACCESS, FAIL_ROMFS };
static bool fail(int k, double need_gb = 0) {
    static const char *const head[] = {"No game files found in that folder", "Those files can't be used",
                                       "Wrong version of the game", "Game files incomplete", "Not enough free space",
                                       "Setup didn't finish", "The game code builder is missing",
                                       "The game code didn't build", "No access to that folder", "Game files incomplete"};
    static const char *const hint[] = {
        "Choose the folder that holds the extracted game: exefs and romfs, or their contents.",
        "Odyssey Recomp needs the extracted game files (exefs and romfs), not a game package (NSP, XCI).",
        "Odyssey Recomp runs version 1.0.0 of Super Mario Odyssey only, without updates.",
        "exefs has no sdk. Extract the game files again and choose that folder.",
        "",
        "Writing the game data failed. Make sure the drive has room and try again.",
        "Download Odyssey Recomp again and keep everything in its folder together (the zig and odysseygen folders).",
        "Make sure there's about 2 GB free and try again. If it happens again, report it with OdysseyRecomp.log.",
#ifdef __APPLE__
        "macOS didn't let Odyssey Recomp read it. Move the game files into a folder in your home folder (not the "
        "Desktop, Documents, Downloads or iCloud Drive) and choose that, or allow access: System Settings - Privacy & "
        "Security - Files and Folders (or Full Disk Access) for Odyssey Recomp, or Terminal if you started it there."
#else
        "The system didn't let Odyssey Recomp read it. Copy the game files to a folder you own and choose that."
#endif
        , ""};
    char h[600];
    if (k == FAIL_SPACE)
        snprintf(h, sizeof h, "Setup needs about %.0f GB free on this drive, next to Odyssey Recomp. Free some space or "
                 "move the Odyssey Recomp folder to a drive with more room.", ceil(need_gb));
    else if (k == FAIL_ROMFS)  // (need_gb: the size found)
        snprintf(h, sizeof h, "Its romfs holds %.1f GB, Super Mario Odyssey 1.0.0's holds 5.2 GB. This is probably the "
                 "romfs of an update (only the files it changes): extract the base game, version 1.0.0, without "
                 "updates, and choose that folder.", need_gb);
    else if (k == FAIL_BUILDER && rt_dev_mode())  // (a source checkout: its build/ holds game code for another exe)
        snprintf(h, sizeof h, "This is a source checkout and build/" GAMELIB_NAME " was built for another version of "
                 "the app. Run make in the MSYS2 UCRT64 shell (after make gen if the generator changed), then start "
                 "build/OdysseyRecomp.exe again.");
    else
        snprintf(h, sizeof h, "%s", hint[k]);
    pthread_mutex_lock(&g_lock);
    g_fail_head = head[k];
    g_fail_hint = h;
    pthread_mutex_unlock(&g_lock);
    LOG("[setup] failed: %s\n", head[k]);
    return false;
}

static void data_progress(uint64_t done, uint64_t total) {  // the RomFS image: the first fifth of the bar
    if (total) g_frac = 0.2f * (float)((double)done / (double)total);
}
static void code_progress(double f, const char *step) {  // the game code: the rest
    g_frac = (g_code_only ? 0 : 0.2f) + (g_code_only ? 1.0f : 0.8f) * (float)f;
    static const char *last;
    if (step != last) last = step, set_step(step);
}

struct SetupStage {
    std::string root;
    std::string work = root + "/.gamebuild";
    std::string next = work + "/new";
    bool created = false;
    bool prepare() {
        if (root == "extracted" && mkdir(root.c_str(), 0755) && errno != EEXIST) return false;
        if (!rt_remove_game_file(root.c_str(), ".gamebuild")) return false;
        created = mkdir(work.c_str(), 0755) == 0;
        return created && mkdir(next.c_str(), 0755) == 0;
    }
    ~SetupStage() {
        if (created && !getenv("ODYSSEY_KEEP_GAMEBUILD") && missing(work + "/old") && missing(work + "/old-code"))
            rt_remove_game_file(root.c_str(), ".gamebuild");
    }
};

static bool run_setup() {
    std::string root = g_root, src;
    pthread_mutex_lock(&g_lock);
    src = g_pick;
    pthread_mutex_unlock(&g_lock);
    g_frac = 0;
    g_t0 = plat_now_ns();
    SetupLock lock;
    if (!lock.locked || !recover_setup(root)) return fail(FAIL_COPY);
    SetupStage stage{root};
    if (!gamebuild_available()) return fail(FAIL_BUILDER);
    bool code_only = g_code_only;
    if (!code_only) {
        set_step("Looking for the game files...");
        std::string mine = lower_slashes(root);
        if (lower_slashes(src) == mine && data_there(root)) { code_only = true; goto build; }
        std::string exefs, romfs;
        bool packaged = false;
        g_scan_errno = 0;
        find_game(src, 0, exefs, romfs, packaged);
        LOG("[setup] exefs: %s, romfs: %s%s\n", exefs.empty() ? "(none)" : exefs.c_str(), romfs.empty() ? "(none)" : romfs.c_str(),
            packaged ? " (a game package is there)" : "");
        if (exefs.empty() || romfs.empty()) {
            return fail(packaged ? FAIL_PACKAGED : g_scan_errno == EPERM || g_scan_errno == EACCES ? FAIL_ACCESS : FAIL_NOT_FOUND);
        }
        if (loader_peek_game((exefs + "/main").c_str()) != GAME_ODYSSEY) return fail(FAIL_VERSION);
        if (!file_exists(exefs + "/sdk")) return fail(FAIL_INCOMPLETE);
        // The picked folder is our own copy (after an update a player picked the game files the setup had made - and was
        // told "No game files found", GitHub #18): it isn't copied onto itself, the game code is made again from it.
        std::string pe = lower_slashes(exefs), pr = lower_slashes(romfs);
        bool own = path_inside(pe, mine) || path_inside(pr, mine) || pe == mine || pr == mine;
        if (pe == mine + "/exefs" && pr == mine + "/romfs" && data_there(root)) {
            LOG("[setup] the picked folder is the copy set up before: the game code is made again from it\n");
            code_only = true;
            goto build;
        }
        if (own || path_inside(mine, pe) || path_inside(mine, pr)) return fail(FAIL_NOT_FOUND);
        if (!stage.prepare()) return fail(FAIL_COPY);
        uint64_t rbytes = romfs_dir_bytes(romfs.c_str());
        double need = (double)rbytes / 1e9 + 1.5, have = free_gb(rt_data_root());  // (+ the game code while it builds)
        LOG("[setup] exefs %s, romfs %s (%.1f GB); %.1f GB free here\n", exefs.c_str(), romfs.c_str(), rbytes / 1e9, have);
        // (1.0.0's is 5.2 GB; a player chose an update's, 1.2 GB, and the game stopped at boot: services/fs.c)
        if (rbytes < 4500000000ull) return fail(FAIL_ROMFS, rbytes / 1e9);
        if (have >= 0 && have < need) return fail(FAIL_SPACE, need);
        set_step("Copying the game files...");
        if (!romfs_copy_tree(exefs.c_str(), (stage.next + "/exefs").c_str(), NULL)) return fail(FAIL_COPY);
        // the videos (227 MB): the movie player opens them as files (hle/movie.c), not from the RomFS image - without
        // them the first tutorial clip (after Cappy) crashed the game's decoder thread
        if (mkdir((stage.next + "/romfs").c_str(), 0755) != 0 ||
            (is_dir(romfs + "/MovieData") &&
             !romfs_copy_tree((romfs + "/MovieData").c_str(), (stage.next + "/romfs/MovieData").c_str(), NULL))) {
            return fail(FAIL_COPY);
        }
        set_step("Building the game data...");
        char why[256] = "";
        if (!romfs_build(romfs.c_str(), (stage.next + "/romfs.bin").c_str(), data_progress, why, sizeof why)) {
            LOG("[setup] RomFS image: %s\n", why);
            return fail(FAIL_COPY);
        }
        g_frac = 0.2f;
    }
build:
    const std::string &input = code_only ? root : stage.next;
    if (!data_there(input)) return fail(FAIL_INCOMPLETE);
    if (code_only && !stage.prepare()) return fail(FAIL_COPY);
    set_step("Recompiling the game code...");
    int cores = plat_available_cpus(SDL_GetNumLogicalCPUCores()), ram_gb = SDL_GetSystemRAM() / 1024;
    GameBuildOpts o = {code_progress, cores < ram_gb - 2 ? cores : ram_gb - 2 > 1 ? ram_gb - 2 : 1};
    char why[256] = "";
    if (!gamebuild_run(input.c_str(), stage.next.c_str(), &o, why, sizeof why)) {
        LOG("[setup] game code: %s\n", why);
        return fail(FAIL_BUILD);
    }
    if (!install_fileset(root, code_only, false)) {
        if (!recover_setup(root)) LOG("[setup] rollback pending, keeping backup for the next start\n");
        return fail(FAIL_COPY);
    }
    LOG("[setup] done in %.0fs\n", (double)(plat_now_ns() - g_t0) / 1e9);
    g_frac = 1;
    return true;
}

static void *work(void *) {
    // Publish the result only after the staging directory is cleaned up and the lock released.
    g_state = run_setup() ? ST_DONE : ST_FAILED;
    return NULL;
}

static void start_work(void) {
    g_state = ST_BUSY;
    pthread_t th;
    if (pthread_create(&th, NULL, work, NULL) == 0) pthread_detach(th);
    else { fail(FAIL_COPY); g_state = ST_FAILED; }
}

// RecompLauncher (recomplauncher.com/sdk, "prepare"): the store runs this on its own setup screen after it has checked
// the player's copy - the same work as the page, no window, its progress as "progress <fraction> <text>" lines.
int setup_headless(const char *root, const char *game) {
    g_root = root;
    pthread_mutex_lock(&g_lock);
    g_pick = game ? game : "";
    pthread_mutex_unlock(&g_lock);
    g_code_only = false;
    g_mode = SETUP_FIRST;
    // (an update through RecompLauncher runs it again: what is set up already isn't copied again - ready as it is, or
    // only the game code made again for the new version)
    std::string r = root;
    if (setup_ready(root)) {
        LOG("[setup] without a window (--setup): set up already\n");
        printf("progress 1 Ready to play\n");
        fflush(stdout);
        return 0;
    }
    if (data_there(r)) g_code_only = true;
    else if (!game || !game[0]) {  // (run again by the launcher without the copy, and the install has none: ask for it)
        LOG("[setup] without a window (--setup): no copy given and none in %s\n", root);
        printf("error The game files are needed again. Pick your Super Mario Odyssey 1.0.0 folder (exefs and romfs).\n");
        fflush(stdout);
        return 2;
    }
    g_state = ST_BUSY;
    LOG("[setup] without a window (--setup): %s%s\n", g_pick.c_str(), g_code_only ? " (the game code only: the files are there)" : "");
    pthread_t th;
    if (pthread_create(&th, NULL, work, NULL) != 0) { printf("error Setup didn't start\n"); fflush(stdout); return 2; }
    std::string last;
    float lastf = -1;
    while (g_state == ST_BUSY) {
        pthread_mutex_lock(&g_lock);
        std::string step = g_step;
        pthread_mutex_unlock(&g_lock);
        float f = g_frac;
        if (step != last || f - lastf >= 0.01f) {
            printf("progress %.3f %s\n", f, step.c_str());
            fflush(stdout);
            last = step, lastf = f;
        }
        SDL_Delay(250);
    }
    pthread_join(th, NULL);
    if (g_state == ST_DONE) {
        printf("progress 1 Ready to play\n");
        fflush(stdout);
        return 0;
    }
    pthread_mutex_lock(&g_lock);
    printf("error %s. %s\n", g_fail_head.c_str(), g_fail_hint.c_str());
    pthread_mutex_unlock(&g_lock);
    fflush(stdout);
    return 2;
}

static void SDLCALL picked(void *, const char *const *files, int) {
    if (!files || !files[0]) return;  // (cancelled, or the dialog failed)
    pthread_mutex_lock(&g_lock);
    g_pick = files[0];
    pthread_mutex_unlock(&g_lock);
    g_picked = true;
}

// ------------------------------------------------------------------ the page (render thread, menu.mm)
static std::atomic<bool> g_want_dialog{false};  // (the dialog opens on the main thread)

static bool accent_button(const char *label, float scale) {
    ImGui::PushStyleColor(ImGuiCol_Button, kActionV);  // (the main action: Mario's red, as the launcher's Play)
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(fminf(kActionV.x * 1.08f, 1), kActionV.y * 1.25f, kActionV.z * 1.25f, 1));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(kActionV.x * 0.7f, kActionV.y * 0.7f, kActionV.z * 0.7f, 1));
    ImGui::PushStyleColor(ImGuiCol_NavCursor, kTextV);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(30 * scale, 14 * scale));
    bool r = ImGui::Button(label);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(4);
    return r;
}

void setup_draw(float scale, void *font_v, void *font_big_v) {
    ImFont *font = (ImFont *)font_v, *big = (ImFont *)font_big_v;
    ImGuiIO &io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    launcher_backdrop(ImGui::GetBackgroundDrawList(), io.DisplaySize, scale);  // (the launcher's sky)
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
    ImGui::Begin("##setup", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PushFont(font);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float colw = fminf(io.DisplaySize.x - 2 * 56 * scale, 980 * scale);
    float top = fmaxf(io.DisplaySize.y * 0.14f, 40 * scale);
    ImGui::SetCursorPos(ImVec2((io.DisplaySize.x - colw) * 0.5f, top));
    ImGui::BeginChild("##col", ImVec2(colw, io.DisplaySize.y - top - 30 * scale), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
    ImGui::PushTextWrapPos(colw);

    // the name (the launcher's lettering: the game's logo comes from the files this page sets up), what this is
    ImGui::PushFont(big);
    {
        float lh = ImGui::GetFontSize(), sp = 5 * scale, x = 0;
        ImVec2 lp = ImGui::GetCursorScreenPos();
        for (const char *c = "ODYSSEY RECOMP"; *c; c++) {
            char one[2] = {*c, 0};
            dl->AddText(big, lh, ImVec2(lp.x + x, lp.y), IM_COL32(255, 255, 255, 255), one);
            x += ImGui::CalcTextSize(one).x + sp;
        }
        ImGui::Dummy(ImVec2(x, lh));
    }
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(156 / 255.0f, 195 / 255.0f, 211 / 255.0f, 1));
    ImGui::TextUnformatted("Super Mario Odyssey, recompiled to run natively on this PC.");
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0, 26 * scale));

    int st = g_state.load();
    std::string step, head, hint;
    pthread_mutex_lock(&g_lock);
    step = g_step, head = g_fail_head, hint = g_fail_hint;
    pthread_mutex_unlock(&g_lock);
    if (st == ST_BUSY || st == ST_DONE) {
        ImGui::TextUnformatted(g_code_only ? "Getting the game code ready for this version." : "Setting up your game files.");
        ImGui::Dummy(ImVec2(0, 10 * scale));
        float f = g_frac.load();
        ImVec2 p = ImGui::GetCursorScreenPos();
        float h = 8 * scale;
        dl->AddRectFilled(p, ImVec2(p.x + colw, p.y + h), theme_u32(kSurfaceV));
        dl->AddRectFilled(p, ImVec2(p.x + colw * fminf(fmaxf(f, 0), 1), p.y + h), kAccent);
        ImGui::Dummy(ImVec2(colw, h));
        ImGui::Dummy(ImVec2(0, 6 * scale));
        char line[200];
        double secs = (double)(plat_now_ns() - g_t0) / 1e9;
        int left = f > 0.04f ? (int)ceil(secs * (1 - f) / f / 60) : 0;
        if (left > 0) snprintf(line, sizeof line, "%s   %.0f%%   about %d min left", step.c_str(), f * 100, left);
        else snprintf(line, sizeof line, "%s   %.0f%%", step.c_str(), f * 100);
        ImGui::TextUnformatted(line);
        ImGui::Dummy(ImVec2(0, 18 * scale));
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDimV);
        ImGui::TextUnformatted("This takes a few minutes, once. The game starts when it's done; you can keep using your PC "
                               "meanwhile.");
        ImGui::PopStyleColor();
    } else {
        if (st == ST_FAILED) {
            ImGui::PushStyleColor(ImGuiCol_Text, kAccentSoftV);
            ImGui::TextUnformatted(head.c_str());
            ImGui::PopStyleColor();
            ImGui::TextUnformatted(hint.c_str());
        } else {
            if (g_mode == SETUP_CHANGE)
                ImGui::TextUnformatted("Choose the folder with the game files to use from now on: Super Mario Odyssey "
                                       "version 1.0.0 (no updates), extracted (the exefs and romfs folders). The ones "
                                       "set up now are replaced only once the new folder checks out; your saves stay.");
            else
                ImGui::TextUnformatted("To play, choose the folder with your own game files: Super Mario Odyssey version "
                                       "1.0.0 (no updates), extracted (the exefs and romfs folders).");
            ImGui::Dummy(ImVec2(0, 6 * scale));
            ImGui::PushStyleColor(ImGuiCol_Text, kTextDimV);
            ImGui::TextUnformatted("Odyssey Recomp includes no game files, and nothing is uploaded anywhere. Setup "
                                   "copies what the game needs next to Odyssey Recomp (about 6 GB) and recompiles the "
                                   "game code on this PC.");
            ImGui::PopStyleColor();
        }
        ImGui::Dummy(ImVec2(0, 24 * scale));
        if (accent_button(st == ST_FAILED ? "Choose another folder" : "Choose game folder", scale)) g_want_dialog = true;
        ImGui::SetItemDefaultFocus();
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere(-1);
        if (g_mode == SETUP_CHANGE) {  // (from the launcher: the game set up already - back without a change)
            ImGui::SameLine(0, 18 * scale);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(30 * scale, 14 * scale));
            if (ImGui::Button("Back")) g_back = true;
            ImGui::PopStyleVar();
        }
    }
    ImGui::PopTextWrapPos();
    ImGui::EndChild();

    // footer
    {
        const char *t = "A fan project, not affiliated with or endorsed by Nintendo.";
        ImVec2 ts = ImGui::CalcTextSize(t);
        float s = 0.72f;
        ImGui::SetWindowFontScale(s);
        ImGui::SetCursorPos(ImVec2((io.DisplaySize.x - ts.x * s) * 0.5f, io.DisplaySize.y - ts.y * s - 22 * scale));
        ImGui::PushStyleColor(ImGuiCol_Text, kTextOffV);
        ImGui::TextUnformatted(t);
        ImGui::PopStyleColor();
        ImGui::SetWindowFontScale(1);
    }
    ImGui::PopFont();
    ImGui::End();
    ImGui::PopStyleColor();
}

// ------------------------------------------------------------------ the loop (main thread)
bool setup_run(const char *root) { return setup_run_mode(root, SETUP_FIRST); }

bool setup_run_mode(const char *root, int mode) {
    g_root = root;
    g_mode = mode;
    g_state = ST_IDLE;  // (a second run: from the launcher's Game page)
    g_frac = 0;
    g_code_only = false;
    g_back = false;
    pthread_mutex_lock(&g_lock);
    g_fail_head.clear(), g_fail_hint.clear();
    pthread_mutex_unlock(&g_lock);
    ui_window_init();
    SDL_Window *w = ui_window();
    std::string r = root;
    LOG("[setup] data root %s, game files %s\n", rt_data_root(), root);
    if (mode == SETUP_REBUILD || (mode == SETUP_FIRST && data_there(r))) {
        g_code_only = true;  // a new version of the app (or Rebuild): the files are there, the game code is made again
        start_work();
    }
    menu_setup_mode(true);
    if (const char *p = getenv("ODYSSEY_SETUP_PICK")) picked(NULL, &p, 0);  // (test) as if that folder was chosen
    static const char *shot = getenv("ODYSSEY_SETUP_SHOT");  // (test) <frame>: the page as build/setup.png
    long frame = 0;
    while (g_state.load() != ST_DONE) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_QUIT) {  // (a build running: its helpers end with this process)
                LOG("window closed during setup\n");
                menu_setup_mode(false);
                return false;
            }
            input_menu_event(&e);  // (the controllers opened: GitHub #27)
            menu_handle_event(&e);
        }
        menu_apply_window_requests(w);
        if (g_back.exchange(false) && g_state.load() != ST_BUSY) {
            LOG("[setup] back to the launcher, nothing changed\n");
            menu_setup_mode(false);
            return true;
        }
        if (g_want_dialog.exchange(false) && g_state.load() != ST_BUSY) SDL_ShowOpenFolderDialog(picked, NULL, w, NULL, false);
        if (g_picked.exchange(false) && g_state.load() != ST_BUSY) { g_code_only = false; start_work(); }
#ifdef __APPLE__
        @autoreleasepool {  // the window's Metal layer: the page drawn over the whole drawable, then presented
            CAMetalLayer *layer = (__bridge CAMetalLayer *)ui_metal_layer();
            id<MTLDevice> dev = (__bridge id<MTLDevice>)ui_metal_device();
            static id<MTLCommandQueue> queue;
            if (!queue) queue = [dev newCommandQueue];
            id<CAMetalDrawable> d = layer ? [layer nextDrawable] : nil;
            if (d) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                menu_render(dev, cb, d.texture);
                [cb presentDrawable:d];
                [cb commit];
            } else {
                SDL_Delay(16);
            }
        }
#else
        static const float bg[4] = {18 / 255.0f, 19 / 255.0f, 22 / 255.0f, 1};
        if (vk_frame_begin(bg)) {
            int pw, ph;
            SDL_GetWindowSizeInPixels(w, &pw, &ph);
            menu_render(vk_frame_cmd(), (uint32_t)pw, (uint32_t)ph);
            frame++;
            bool s = shot && frame == atol(shot);
            vk_frame_end(s ? "build/setup.png" : NULL);
        } else {
            SDL_Delay(16);
        }
#endif
    }
    menu_setup_mode(false);
    return true;
}
