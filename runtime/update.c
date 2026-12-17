// Updates from inside the app: the launcher asks GitHub for the latest release of rwwo8/OdysseyRecomp (the public
// releases API: nothing about the player is sent). When it is newer than this program, it is downloaded right away in
// the background (0.2.5: no click needed; ODYSSEY_UPDATE_AUTO=0: only offered) and
// unpacked into update/, and the launcher shows "Update ready - restart now": taking it hands over to a small script
// that waits for this program to end, copies the new program files over the old ones and starts the new version. The
// release holds program files only (never saves, settings, mods, the game's files or the game code), so save/,
// odyssey.ini, mods/, extracted/ and cache/ stay as they are; the new version builds its game code again on its first
// start if it has to, as after any update. Windows: the release's -windows.zip with Windows' own curl.exe / tar.exe;
// Linux (0.2.5): the -linux-x86_64.tar.gz with the system's curl and tar, into the folder OdysseyRecomp.sh is in. Not
// in a source checkout (rt_dev_mode) or a test run. ODYSSEY_UPDATE_CHECK=0: never asks; ODYSSEY_UPDATE_TAG=<tag> (and
// ODYSSEY_UPDATE_URL=<archive>, ODYSSEY_UPDATE_SHA256=<hex>): pretend that's the latest.
#include "update.h"

#include <ctype.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "paths.h"
#include "platform.h"
#include "rt.h"
#include "version.h"

#if defined(_WIN32) || defined(__linux__)
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#define ASSET_SUFFIX "-windows.zip"
#define ARCHIVE "update/new.zip"
#define PROGRAM_IN_ARCHIVE "update/new/Odyssey Recomp/OdysseyRecomp.exe"
static void sleep_ms(int ms) { Sleep((DWORD)ms); }
#else
#include <signal.h>
#include <unistd.h>
#define MKDIR(p) mkdir(p, 0755)
#define ASSET_SUFFIX "-linux-x86_64.tar.gz"
#define ARCHIVE "update/new.tar.gz"
#define PROGRAM_IN_ARCHIVE "update/new/Odyssey Recomp/usr/bin/OdysseyRecomp"
static void sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }
#endif

#define RELEASES_API "https://api.github.com/repos/rwwo8/OdysseyRecomp/releases/latest"

static _Atomic int g_state;  // UPDATE_*
static char g_tag[64], g_url[1024], g_digest[80], g_error[200];
static _Atomic float g_frac;

int update_state(void) { return atomic_load(&g_state); }
static _Atomic int g_checked;  // (the release list was read: "up to date" means something)
int update_checked(void) { return atomic_load(&g_checked); }
const char *update_latest(void) { return g_tag; }
const char *update_error(void) { return g_error; }
float update_progress(void) { return atomic_load(&g_frac); }
int update_downloaded_mb(void) {  // (UPDATE_DOWNLOADING: how much of the archive is there)
    struct stat st;
    return stat(ARCHIVE, &st) == 0 ? (int)(st.st_size >> 20) : 0;
}

// "0.2.10" > "0.2.9": the numbers compared one by one
static int version_cmp(const char *a, const char *b) {
    for (int part = 0; part < 8; part++) {
        long x = 0, y = 0;
        while (*a >= '0' && *a <= '9') x = x * 10 + (*a++ - '0');
        while (*b >= '0' && *b <= '9') y = y * 10 + (*b++ - '0');
        if (x != y) return x < y ? -1 : 1;
        if (*a != '.' && *b != '.') break;
        if (*a == '.') a++;
        if (*b == '.') b++;
    }
    // a test build ("0.3.0-test1") comes before its release ("0.3.0"), so its players are offered the release
    bool pa = *a == '-', pb = *b == '-';
    return pa == pb ? 0 : pa ? -1 : 1;
}

// the system's own curl / tar (Windows: System32's, Windows 10 1803 and later; Linux: on the PATH)
static const char *sys_tool(const char *name) {
#ifdef _WIN32
    static char buf[4][MAX_PATH + 32];
    static int k;
    char *b = buf[k++ & 3];
    UINT n = GetSystemDirectoryA(b, MAX_PATH);
    if (!n || n >= MAX_PATH) return name;
    snprintf(b + n, sizeof buf[0] - n, "\\%s.exe", name);
    return b;
#else
    return name;
#endif
}

static bool run_wait(const char *const argv[], const char *log, int timeout_s) {
    PlatProc p = plat_spawn(argv, log, false);
    if (!p) return false;
    for (int i = 0; i < timeout_s * 20; i++) {
        int c = plat_proc_wait(p, false);
        if (c >= 0) return c == 0;
        sleep_ms(50);
    }
    plat_proc_kill(p);
    return false;
}

static char *read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *s = n > 0 && n < (8 << 20) ? malloc((size_t)n + 1) : NULL;
    if (s && fread(s, 1, (size_t)n, f) == (size_t)n) s[n] = 0;
    else { free(s); s = NULL; }
    fclose(f);
    return s;
}

// Walk one JSON value at a time. Ignore nested fields (e.g. uploader) and quoted delimiters.
static const char *skip_space(const char *p) {
    while (isspace((unsigned char)*p)) p++;
    return p;
}

static const char *value_end(const char *p) {
    int depth = 0;
    bool quoted = false;
    for (; *p; p++) {
        if (quoted) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') quoted = false;
        } else if (*p == '"') quoted = true;
        else if (*p == '{' || *p == '[') depth++;
        else if (*p == '}' || *p == ']') {
            if (!depth) return p;
            if (!--depth) return p + 1;
        } else if (!depth && *p == ',') return p;
    }
    return NULL;
}

static const char *json_field(const char *obj, const char *key) {
    if (!obj || *obj != '{') return NULL;
    const char *p = skip_space(obj + 1);
    while (*p == '"') {
        const char *q = p + 1;
        while (*q && *q != '"') {
            if (*q == '\\' && q[1]) q++;
            q++;
        }
        if (!*q) return NULL;
        bool match = (size_t)(q - p - 1) == strlen(key) && !memcmp(p + 1, key, strlen(key));
        p = skip_space(q + 1);
        if (*p != ':') return NULL;
        p = skip_space(p + 1);
        if (match) return p;
        p = value_end(p);
        if (!p) return NULL;
        p = skip_space(p);
        if (*p != ',') return NULL;
        p = skip_space(p + 1);
    }
    return NULL;
}

// Release tags, URLs, archive names and digests are plain strings.
static bool json_str(const char *obj, const char *key, char *out, size_t n) {
    const char *p = json_field(obj, key);
    if (!p || *p++ != '"') return false;
    size_t len = strcspn(p, "\"\\\r\n");
    if (p[len] != '"' || !len || len >= n) return false;
    memcpy(out, p, len);
    out[len] = 0;
    return true;
}

static bool valid_digest(const char *hex) {
    return strlen(hex) == 64 && strspn(hex, "0123456789abcdefABCDEF") == 64;
}

static bool json_release_asset(const char *json, char *url, size_t url_n, char *digest, size_t digest_n) {
    const char *p = json_field(json, "assets");
    if (!p || *p != '[' || digest_n < 65) return false;
    const size_t suffix = strlen(ASSET_SUFFIX);
    do {
        p = skip_space(p + 1);
        if (*p != '{') return false;
        const char *end = value_end(p);
        if (!end || end[-1] != '}') return false;
        char name[256], hash[72];
        if (json_str(p, "name", name, sizeof name) && strlen(name) > suffix &&
            !strcmp(name + strlen(name) - suffix, ASSET_SUFFIX) &&
            json_str(p, "digest", hash, sizeof hash) && !strncmp(hash, "sha256:", 7) && valid_digest(hash + 7) &&
            json_str(p, "browser_download_url", url, url_n) && !strncmp(url, "https://", 8)) {
            memcpy(digest, hash + 7, 65);
            return true;
        }
        p = skip_space(end);
    } while (*p == ',');
    return false;
}

static bool auto_download(void) {
    const char *e = getenv("ODYSSEY_UPDATE_AUTO");
    return !e || atoi(e) != 0;
}

static void *check_thread(void *a) {
    (void)a;
    MKDIR("update");
    const char *fake = getenv("ODYSSEY_UPDATE_TAG");
    if (fake && *fake) {
        snprintf(g_tag, sizeof g_tag, "%s", fake);
        snprintf(g_url, sizeof g_url, "%s", getenv("ODYSSEY_UPDATE_URL") ? getenv("ODYSSEY_UPDATE_URL") : "");
        snprintf(g_digest, sizeof g_digest, "%s", getenv("ODYSSEY_UPDATE_SHA256") ? getenv("ODYSSEY_UPDATE_SHA256") : "");
    } else {
        const char *argv[] = {sys_tool("curl"), "-s", "-L", "-m", "15", "-H", "Accept: application/vnd.github+json", "-o",
                              "update/latest.json", RELEASES_API, NULL};
        if (!run_wait(argv, "update/check.txt", 20)) { atomic_store(&g_state, UPDATE_NONE); return NULL; }
        char *j = read_file("update/latest.json");
        remove("update/latest.json");
        if (!j) { atomic_store(&g_state, UPDATE_NONE); return NULL; }
        bool ok = json_str(skip_space(j), "tag_name", g_tag, sizeof g_tag);
        g_url[0] = g_digest[0] = 0;
        ok = ok && json_release_asset(skip_space(j), g_url, sizeof g_url, g_digest, sizeof g_digest);
        free(j);
        if (!ok || !g_url[0] || !g_digest[0]) { atomic_store(&g_state, UPDATE_NONE); return NULL; }
    }
    const char *t = g_tag[0] == 'v' ? g_tag + 1 : g_tag;
    bool newer = version_cmp(t, APP_VERSION) > 0;
    LOG("[update] latest release %s, this is %s%s\n", g_tag, APP_VERSION, newer ? ": an update is there" : "");
    atomic_store(&g_checked, 1);
    atomic_store(&g_state, newer && g_url[0] ? UPDATE_AVAILABLE : UPDATE_NONE);
    if (atomic_load(&g_state) == UPDATE_AVAILABLE && (auto_download() || getenv("ODYSSEY_UPDATE_INSTALL_TEST")))
        update_install_start();  // (downloaded right away: the player only restarts)
    return NULL;
}

void update_check_start(void) {
    static bool started;
    if (started) return;
    started = true;
    const char *e = getenv("ODYSSEY_UPDATE_CHECK");
    if ((e && !atoi(e)) || rt_dev_mode() || ((getenv("ODYSSEY_HIDDEN") || getenv("ODYSSEY_INPUT")) && !getenv("ODYSSEY_UPDATE_TAG"))) return;
    atomic_store(&g_state, UPDATE_CHECKING);
    pthread_t th;
    if (pthread_create(&th, NULL, check_thread, NULL) == 0) pthread_detach(th);
    else atomic_store(&g_state, UPDATE_NONE);
}

static void fail(const char *why) {
    snprintf(g_error, sizeof g_error, "%s", why);
    LOG("[update] failed: %s\n", why);
    atomic_store(&g_state, UPDATE_FAILED);
}

// Keep paths out of the generated source. Both helpers inherit the data root as their working directory.
#ifdef _WIN32
#define INSTALLER "update/apply.ps1"
static const char installer[] =
    "param([int]$OldPid, [string]$Exe)\n"
    "$ErrorActionPreference = 'Stop'\n"
    "while (Get-Process -Id $OldPid -ErrorAction SilentlyContinue) { Start-Sleep -Seconds 1 }\n"
    "$install = [IO.Path]::GetDirectoryName($Exe)\n"
    "$Exe = [IO.Path]::Combine($install, 'OdysseyRecomp.exe')\n"
    "$source = [IO.Path]::Combine($PSScriptRoot, 'new', 'Odyssey Recomp')\n"
    "$backup = [IO.Path]::Combine($PSScriptRoot, 'backup-' + [guid]::NewGuid())\n"
    "$log = [IO.Path]::Combine($PSScriptRoot, 'apply.txt')\n"
    "$changes = [Collections.Generic.List[object]]::new()\n"
    "function CopyFile($from, $to) {\n"
    "    [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($to)) | Out-Null\n"
    "    [IO.File]::Copy($from, $to, $true)\n"
    "}\n"
    "try {\n"
    "    foreach ($file in Get-ChildItem -LiteralPath $source -Recurse -File -Force) {\n"
    "        $rel = $file.FullName.Substring($source.Length + 1)\n"
    "        $dest = [IO.Path]::Combine($install, $rel)\n"
    "        $bak = $null\n"
    "        if ([IO.File]::Exists($dest)) {\n"
    "            $bak = [IO.Path]::Combine($backup, $rel)\n"
    "            CopyFile $dest $bak\n"
    "        }\n"
    "        $changes.Add(@($dest, $bak))\n"
    "        CopyFile $file.FullName $dest\n"
    "    }\n"
    "    $app = [Diagnostics.ProcessStartInfo]::new($Exe)\n"
    "    $app.UseShellExecute = $false\n"
    "    $proc = [Diagnostics.Process]::Start($app)\n"
    "    if ($proc.WaitForExit(1000) -and $proc.ExitCode -ne 0) { throw 'Restart failed' }\n"
    "} catch {\n"
    "    $errors = @($_.Exception.Message, $backup)\n"
    "    foreach ($change in $changes) {\n"
    "        try {\n"
    "            if ($change[1]) { CopyFile $change[1] $change[0] }\n"
    "            else { [IO.File]::Delete($change[0]) }\n"
    "        } catch { $errors += $_.Exception.Message }\n"
    "    }\n"
    "    [IO.File]::WriteAllLines($log, [string[]]$errors)\n"
    "    exit 1\n"
    "}\n"
    "foreach ($name in 'new', 'new.zip') {\n"
    "    Remove-Item -LiteralPath ([IO.Path]::Combine($PSScriptRoot, $name)) -Recurse -Force -ErrorAction SilentlyContinue\n"
    "}\n"
    "Remove-Item -LiteralPath $backup -Recurse -Force -ErrorAction SilentlyContinue\n";
#else
#define INSTALLER "update/apply.sh"
static const char installer[] =
    "#!/bin/bash\n"
    "set -eu\n"
    "while kill -0 \"$1\" 2>/dev/null; do sleep 1; done\n"
    "dir=$2\n"
    "update=$PWD/update\n"
    "exec > \"$update/apply.txt\" 2>&1\n"
    "source=\"$update/new/Odyssey Recomp\"\n"
    "backup=$(mktemp -d \"$update/backup.XXXXXXXX\")\n"
    "cd \"$source\"\n"
    "test -x OdysseyRecomp.sh && test -x usr/bin/OdysseyRecomp || exit 1\n"
    "find . -mindepth 1 -printf '%P\\0' > \"$backup/list\"\n"
    "files=() old=() added=()\n"
    "while IFS= read -r -d '' rel; do\n"
    "    dest=\"$dir/$rel\"\n"
    "    if [[ -d $rel && ! -L $rel ]]; then\n"
    "        [[ ! -L $dest && ( ! -e $dest || -d $dest ) ]] || exit 1\n"
    "        continue\n"
    "    fi\n"
    "    [[ ! -d $dest || -L $dest ]] || exit 1\n"
    "    files+=(\"$rel\")\n"
    "    if [[ -e $dest || -L $dest ]]; then old+=(\"$rel\"); else added+=(\"$rel\"); fi\n"
    "done < \"$backup/list\"\n"
    "copy_files() (\n"
    "    cd \"$1\" || exit 1\n"
    "    local to=$2\n"
    "    shift 2\n"
    "    while (( $# )); do\n"
    "        cp -a --parents --remove-destination -t \"$to\" -- \"${@:1:128}\" || exit 1\n"
    "        shift \"$(( $# < 128 ? $# : 128 ))\"\n"
    "    done\n"
    ")\n"
    "mkdir \"$backup/files\"\n"
    "copy_files \"$dir\" \"$backup/files\" \"${old[@]}\"\n"
    "rollback() {\n"
    "    set +e\n"
    "    for rel in \"${added[@]}\"; do rm -f -- \"$dir/$rel\"; done\n"
    "    copy_files \"$backup/files\" \"$dir\" \"${old[@]}\"\n"
    "    exit 1\n"
    "}\n"
    "trap rollback EXIT\n"
    "copy_files \"$source\" \"$dir\" \"${files[@]}\"\n"
    "cd \"$update/..\"\n"
    "\"$dir/OdysseyRecomp.sh\" &\n"
    "pid=$!\n"
    "sleep 1\n"
    "if ! kill -0 \"$pid\" 2>/dev/null; then wait \"$pid\"; fi\n"
    "trap - EXIT\n"
    "rm -rf -- \"$update/new\" \"$update/new.tar.gz\" \"$backup\"\n";
#endif

static bool verify_archive_digest(void) {
    if (!valid_digest(g_digest)) return false;
#ifdef _WIN32
    const char *argv[] = {sys_tool("certutil"), "-hashfile", ARCHIVE, "SHA256", NULL};
#else
    const char *argv[] = {"sha256sum", ARCHIVE, NULL};
#endif
    const char *log = "update/hash.txt";
    if (!run_wait(argv, log, 30)) return false;
    char *text = read_file(log);
    if (!text) return false;
    bool match = false;
    for (const char *p = text; *p;) {
        if (!isxdigit((unsigned char)*p)) { p++; continue; }
        const char *start = p;
        while (isxdigit((unsigned char)*p)) p++;
        if (p - start != 64) continue;
        match = true;
        for (int i = 0; i < 64; i++)
            if (tolower((unsigned char)start[i]) != tolower((unsigned char)g_digest[i])) { match = false; break; }
        if (match) break;
    }
    free(text);
    return match;
}

static void *install_thread(void *a) {
    (void)a;
    MKDIR("update");
    remove(ARCHIVE);
    atomic_store(&g_frac, 0.05f);
    LOG("[update] downloading %s\n", g_url);
    const char *dl[] = {sys_tool("curl"), "-s", "-L", "--fail", "-m", "1800", "-o", ARCHIVE, g_url, NULL};
    if (!run_wait(dl, "update/download.txt", 1860)) { fail("The download didn't finish (no connection?)"); return NULL; }
    struct stat st;
    if (stat(ARCHIVE, &st) != 0 || st.st_size < (1 << 20)) { fail("The download is incomplete"); return NULL; }
    if (!verify_archive_digest()) { fail("The downloaded update failed its SHA-256 check"); return NULL; }
    atomic_store(&g_frac, 0.8f);
    plat_remove_tree("update/new");
    if (MKDIR("update/new") != 0) { fail("The update folder couldn't be prepared"); return NULL; }
    const char *ux[] = {sys_tool("tar"), "-xf", ARCHIVE, "-C", "update/new", NULL};
    if (!run_wait(ux, "update/unpack.txt", 600)) { fail("The download couldn't be unpacked"); return NULL; }
    if (stat(PROGRAM_IN_ARCHIVE, &st) || !S_ISREG(st.st_mode)) { fail("The download holds no program"); return NULL; }
    atomic_store(&g_frac, 0.95f);
    FILE *f = fopen(INSTALLER, "wb");
    if (!f) { fail("The installer script couldn't be written"); return NULL; }
    bool saved = fputs(installer, f) >= 0;
    if (fclose(f) != 0 || !saved) { fail("The installer script couldn't be saved"); return NULL; }
    atomic_store(&g_frac, 1);
    atomic_store(&g_state, UPDATE_READY);
    return NULL;
}

void update_install_start(void) {
    int s = atomic_load(&g_state);
    if (s != UPDATE_AVAILABLE && s != UPDATE_FAILED) return;
    if (!atomic_compare_exchange_strong(&g_state, &s, UPDATE_DOWNLOADING)) return;
    g_error[0] = 0;
    pthread_t th;
    if (pthread_create(&th, NULL, install_thread, NULL) == 0) pthread_detach(th);
    else fail("couldn't start");
}

void update_apply_and_exit(void) {
    if (atomic_load(&g_state) != UPDATE_READY) return;
    LOG("[update] installing %s: this program ends, the new one starts\n", g_tag);
#ifdef _WIN32
    // Launch PowerShell directly; cmd.exe would expand '%' in an install path before the script starts.
    wchar_t app[MAX_PATH + 64], cmd[4400], exe[2048];
    UINT n = GetSystemDirectoryW(app, MAX_PATH);
    DWORD len = GetModuleFileNameW(NULL, exe, sizeof exe / sizeof *exe);
    if (!n || n >= MAX_PATH || !len || len >= sizeof exe / sizeof *exe) { fail("The installer path is too long"); return; }
    wcscpy(app + n, L"\\WindowsPowerShell\\v1.0\\powershell.exe");
    swprintf(cmd, sizeof cmd / sizeof *cmd, L"\"%ls\" -NoProfile -ExecutionPolicy Bypass -File update\\apply.ps1 %lu \"%ls\"",
             app, GetCurrentProcessId(), exe);
    STARTUPINFOW si = {.cb = sizeof si};
    PROCESS_INFORMATION pi;
    BOOL ok = CreateProcessW(app, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB | CREATE_NEW_PROCESS_GROUP,
                             NULL, NULL, &si, &pi);
    if (!ok) ok = CreateProcessW(app, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP, NULL, NULL, &si, &pi);
    if (!ok) { fail("The installer didn't start"); return; }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
#else
    char dir[4096], parent[32];
    const char suffix[] = "/usr/bin/OdysseyRecomp";
    if (!plat_exe_path(dir, sizeof dir) || strlen(dir) <= strlen(suffix) ||
        strcmp(dir + strlen(dir) - strlen(suffix), suffix)) { fail("This program's folder wasn't found"); return; }
    dir[strlen(dir) - strlen(suffix)] = 0;
    snprintf(parent, sizeof parent, "%d", (int)getpid());
    if (access("/bin/bash", X_OK)) { fail("Bash is required to install the update"); return; }
    pid_t pid = fork();
    if (pid < 0) { fail("The installer didn't start"); return; }
    if (pid == 0) {  // (its own session: it outlives this process)
        setsid();
        execl("/bin/bash", "bash", INSTALLER, parent, dir, (char *)NULL);
        _exit(127);
    }
#endif
    plat_terminate();
}

#else  // (macOS: updates come with the app as before)
int update_checked(void) { return 0; }
int update_state(void) { return UPDATE_NONE; }
const char *update_latest(void) { return ""; }
const char *update_error(void) { return ""; }
float update_progress(void) { return 0; }
int update_downloaded_mb(void) { return 0; }
void update_check_start(void) {}
void update_install_start(void) {}
void update_apply_and_exit(void) {}
#endif
