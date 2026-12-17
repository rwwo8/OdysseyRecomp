// fsp-srv: RomFS as a raw storage image, save data and SD card backed by host directories.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#undef IN
#undef OUT
#endif

#include "../hle.h"
#include "../ipc.h"
#include "../mods.h"
#include "../paths.h"

#define FS_PATH_NOT_FOUND MAKE_RESULT(2, 1)
#define FS_PATH_EXISTS MAKE_RESULT(2, 2)
#define FS_TARGET_LOCKED MAKE_RESULT(2, 7)
#define FS_NOT_EMPTY MAKE_RESULT(2, 8)

const char *g_save_dir = "save";
static pthread_mutex_t save_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t save_renames;  // protected by save_lock, shared across mounts
static bool restored[UINT8_MAX + 1];  // once per save type per boot, across all mounts
static int romfs_fd = -1;

// ------------------------------------------------------------------ RomFS file index (offset -> path)
typedef struct { uint64_t start, size; char *path; int fd; const uint8_t *mem; } Overlay;
// in-image patches (copies of RomFS tables with changes): header, dir meta, file hash, file meta
typedef struct { uint64_t off, size; uint8_t *data; } Patch;
static Patch patches[8];
static int npatches;
static Overlay *ov;
static int ov_n, ov_cap;
static uint8_t *ov_meta;
static uint64_t ov_meta_off, ov_meta_size, ov_end;
// Lets the runtime see which game files are being streamed (e.g. which level is loading).
typedef struct { uint64_t off, size; char *path; uint32_t meta; } RomFile;
static RomFile *rom_files;
static int rom_nfiles;
static uint64_t rom_data_off;

// Reboot: the index / overlay is built again when the game opens the RomFS again.
RT_ON_RESET(fs_reset) {
    for (int i = 0; i < ov_n; i++) {
        if (ov[i].fd >= 0) close(ov[i].fd);
        free(ov[i].path);
    }
    for (int i = 0; i < npatches; i++) free(patches[i].data);  // (ov_meta and the extended table are among these)
    for (int i = 0; i < rom_nfiles; i++) free(rom_files[i].path);
    free(ov), free(rom_files);
    ov = NULL, ov_n = ov_cap = 0;
    ov_meta = NULL, ov_meta_off = ov_meta_size = ov_end = 0;
    npatches = 0;
    rom_files = NULL, rom_nfiles = 0, rom_data_off = 0;
    if (romfs_fd >= 0) close(romfs_fd);
    romfs_fd = -1;
    g_save_dir = "save";
    memset(restored, 0, sizeof restored);
}

static int rom_cmp(const void *a, const void *b) {
    const RomFile *x = a, *y = b;
    return x->off < y->off ? -1 : x->off > y->off;
}

static void rom_dir_path(const uint8_t *dmeta, uint32_t dsize, uint32_t dir, char *out, size_t cap) {
    char parts[16][256];
    int n = 0;
    while (dir != 0 && dir < dsize && n < 16) {  // root (offset 0) has an empty name
        uint32_t parent, namelen;
        memcpy(&parent, dmeta + dir, 4);
        memcpy(&namelen, dmeta + dir + 0x14, 4);
        if (namelen > 255) namelen = 255;
        memcpy(parts[n], dmeta + dir + 0x18, namelen);
        parts[n][namelen] = 0;
        n++;
        dir = parent;
    }
    out[0] = 0;
    for (int i = n - 1; i >= 0; i--) { strlcat(out, parts[i], cap); strlcat(out, "/", cap); }
}

// ---- files a mod ADDS (names the game's RomFS doesn't have). The game parses the
// RomFS tables itself, so they're extended: a copy of the file-meta table with the new entries appended (linked
// into their directory's file list and the name hash buckets) is placed past the end of the image, the header,
// directory table and hash table are patched to match. New files must go into existing directories.
static uint32_t romfs_hash(uint32_t parent, const char *name, uint32_t len) {
    uint32_t hash = parent ^ 123456789;
    for (uint32_t i = 0; i < len; i++) { hash = (hash >> 5) | (hash << 27); hash ^= (uint8_t)name[i]; }
    return hash;
}

// directory entry offset for "a/b/c" (NULL-terminated walk from the root, offset 0), -1 if missing
static int64_t dir_lookup(const uint8_t *dm, uint64_t dsz, const char *path) {
    uint32_t cur = 0;
    char buf[1024];
    strlcpy(buf, path, sizeof buf);
    for (char *tok = strtok(buf, "/"); tok; tok = strtok(NULL, "/")) {
        uint32_t child;
        memcpy(&child, dm + cur + 8, 4);
        while (child != 0xFFFFFFFFu && child + 0x18 <= dsz) {
            uint32_t nl;
            memcpy(&nl, dm + child + 0x14, 4);
            // (case-insensitive: a mod made on Windows may spell a folder differently from the game)
            if (nl == strlen(tok) && !strncasecmp((const char *)dm + child + 0x18, tok, nl)) break;
            memcpy(&child, dm + child + 4, 4);
        }
        if (child == 0xFFFFFFFFu || child + 0x18 > dsz) return -1;
        cur = child;
    }
    return cur;
}

// RomFS mods (runtime/mods.c: the folders in mods/ in the data root, paths as in the game's RomFS): their files replace
// the game's, new ones are added; the game's own image is never changed.
typedef struct { char rel[1024]; char host[1400]; uint64_t size; int mod; } NewFile;

// the mod files that replace none of the game's (mf[i].used: one that does)
static void add_new_files(int fd, const uint64_t *h, const uint8_t *dmeta, uint64_t dsz, uint64_t fsz,
                          const ModFile *mf, int nmf) {
    int n = 0;
    for (int i = 0; i < nmf; i++) n += !mf[i].used;
    if (!n) return;
    NewFile *nf = malloc(sizeof *nf * n);
    n = 0;
    for (int i = 0; i < nmf; i++) {
        if (mf[i].used) continue;
        strlcpy(nf[n].rel, mf[i].rel, sizeof nf[n].rel);
        strlcpy(nf[n].host, mf[i].host, sizeof nf[n].host);
        nf[n].size = mf[i].size, nf[n].mod = mf[i].mod;
        n++;
    }
    rom_files = realloc(rom_files, sizeof(RomFile) * (rom_nfiles + n));
    uint64_t hoff = h[5], hsz = h[6];
    uint8_t *dcopy = malloc(dsz), *hcopy = malloc(hsz), *head = malloc(0x50);
    memcpy(dcopy, dmeta, dsz);
    if (pread(fd, hcopy, hsz, (off_t)hoff) != (ssize_t)hsz || pread(fd, head, 0x50, 0) != 0x50) return;
    // the file-meta table to extend: the override-patched copy if there is one
    const uint8_t *base_meta = ov_meta;
    uint8_t *tmp = NULL;
    if (!base_meta) { tmp = malloc(fsz); pread(fd, tmp, fsz, (off_t)h[7]); base_meta = tmp; }
    uint64_t extra = 0;
    for (int i = 0; i < n; i++) {
        const char *name = strrchr(nf[i].rel, '/');
        name = name ? name + 1 : nf[i].rel;
        extra += 0x20 + ((strlen(name) + 3) & ~3u);
    }
    uint64_t nsz = fsz + extra;
    uint8_t *meta = calloc(1, nsz);
    memcpy(meta, base_meta, fsz);
    free(tmp);
    if (!ov_end) {
        struct stat rs;
        fstat(fd, &rs);
        ov_end = (rs.st_size + 0xF) & ~0xFull;
    }
    uint64_t meta_at = ov_end;  // the new table first, then the new files' data
    uint64_t data_at = (meta_at + nsz + 0xF) & ~0xFull;
    uint32_t nb = (uint32_t)(hsz / 4);
    uint64_t o = fsz;
    int added = 0;
    for (int i = 0; i < n; i++) {
        char dirp[1024];
        strlcpy(dirp, nf[i].rel, sizeof dirp);
        char *slash = strrchr(dirp, '/');
        const char *name = slash ? slash + 1 : nf[i].rel;
        if (slash) *slash = 0; else dirp[0] = 0;
        int64_t dir = dir_lookup(dcopy, dsz, dirp);
        if (dir < 0) {
            LOG("[fs] mod file %s: directory not in the game's RomFS, skipped\n", nf[i].rel);
            mods_tally(nf[i].mod, MOD_SKIPPED);
            continue;
        }
        mods_tally(nf[i].mod, MOD_ADDED);
        uint32_t nl = (uint32_t)strlen(name), d32 = (uint32_t)dir, entry = (uint32_t)o, child;
        memcpy(&child, dcopy + dir + 0xC, 4);  // dir's first file -> becomes our sibling
        uint64_t rel = data_at - rom_data_off, size = nf[i].size;
        uint32_t bucket = romfs_hash(d32, name, nl) % nb, prev;
        memcpy(&prev, hcopy + 4 * bucket, 4);
        memcpy(meta + o, &d32, 4);
        memcpy(meta + o + 4, &child, 4);
        memcpy(meta + o + 8, &rel, 8);
        memcpy(meta + o + 0x10, &size, 8);
        memcpy(meta + o + 0x18, &prev, 4);
        memcpy(meta + o + 0x1C, &nl, 4);
        memcpy(meta + o + 0x20, name, nl);
        memcpy(dcopy + dir + 0xC, &entry, 4);
        memcpy(hcopy + 4 * bucket, &entry, 4);
        o += 0x20 + ((nl + 3) & ~3u);
        if (ov_n == ov_cap) { ov_cap = ov_cap ? ov_cap * 2 : 256; ov = realloc(ov, sizeof *ov * ov_cap); }
        ov[ov_n++] = (Overlay){data_at, size, strdup(nf[i].host), -1, NULL};
        rom_files[rom_nfiles++] = (RomFile){data_at, size, strdup(nf[i].rel), entry};
        data_at = (data_at + size + 0xF) & ~0xFull;
        added++;
    }
    // the new table goes before the new data (keep the overlay list sorted by start)
    if (ov_n == ov_cap) { ov_cap = ov_cap ? ov_cap * 2 : 256; ov = realloc(ov, sizeof *ov * ov_cap); }
    memmove(ov + (ov_n - added) + 1, ov + (ov_n - added), sizeof *ov * added);
    ov[ov_n - added] = (Overlay){meta_at, nsz, NULL, -1, meta};
    ov_n++;
    ov_end = data_at;
    uint64_t fmeta_off = meta_at, fmeta_size = o;
    memcpy(head + 7 * 8, &fmeta_off, 8);
    memcpy(head + 8 * 8, &fmeta_size, 8);
    patches[npatches++] = (Patch){0, 0x50, head};
    patches[npatches++] = (Patch){h[3], dsz, dcopy};
    patches[npatches++] = (Patch){hoff, hsz, hcopy};
    free(nf);
    LOG("[fs] mods: %d new romfs files\n", added);
}

static void rom_index(int fd) {
    uint64_t h[10];
    if (pread(fd, h, sizeof h, 0) != (ssize_t)sizeof h) return;
    // header: size, dir hash (off,size), dir meta (off,size), file hash (off,size), file meta (off,size), data off
    uint64_t doff = h[3], dsz = h[4], foff = h[7], fsz = h[8];
    rom_data_off = h[9];
    uint8_t *dmeta = malloc(dsz), *fmeta = malloc(fsz);
    if (pread(fd, dmeta, dsz, (off_t)doff) != (ssize_t)dsz || pread(fd, fmeta, fsz, (off_t)foff) != (ssize_t)fsz) return;
    int cap = 4096;
    rom_files = malloc(sizeof(RomFile) * cap);
    for (uint64_t o = 0; o + 0x20 <= fsz;) {
        uint32_t parent, namelen;
        uint64_t data, size;
        memcpy(&parent, fmeta + o, 4);
        memcpy(&data, fmeta + o + 8, 8);
        memcpy(&size, fmeta + o + 0x10, 8);
        memcpy(&namelen, fmeta + o + 0x1C, 4);
        char dir[1024], name[256];
        rom_dir_path(dmeta, (uint32_t)dsz, parent, dir, sizeof dir);
        uint32_t nl = namelen > 255 ? 255 : namelen;
        memcpy(name, fmeta + o + 0x20, nl);
        name[nl] = 0;
        if (rom_nfiles == cap) { cap *= 2; rom_files = realloc(rom_files, sizeof(RomFile) * cap); }
        char *path = malloc(strlen(dir) + nl + 1);
        strcpy(path, dir);
        strcat(path, name);
        rom_files[rom_nfiles++] = (RomFile){rom_data_off + data, size, path, (uint32_t)o};
        o += 0x20 + ((namelen + 3) & ~3u);
    }
    // Mods: replacement files are served from their mod's folder. The file-meta table is patched (in a copy) to point
    // them at data appended past the end of the image; reads there go to host files.
    ModFile *mf = NULL;
    int nmf = mods_files(&mf), replaced = 0;
    for (int i = 0; nmf && i < rom_nfiles; i++) {
        ModFile *m = mods_find(mf, nmf, rom_files[i].path);
        if (!m) continue;
        m->used = true;
        mods_tally(m->mod, MOD_REPLACED);
        replaced++;
        if (!ov_meta) {
            ov_meta = malloc(fsz);
            memcpy(ov_meta, fmeta, fsz);
            ov_meta_off = foff;
            ov_meta_size = fsz;
            struct stat rs;
            fstat(fd, &rs);
            ov_end = (rs.st_size + 0xF) & ~0xFull;
        }
        uint64_t rel = ov_end - rom_data_off, size = m->size;
        memcpy(ov_meta + rom_files[i].meta + 8, &rel, 8);
        memcpy(ov_meta + rom_files[i].meta + 0x10, &size, 8);
        if (ov_n == ov_cap) { ov_cap = ov_cap ? ov_cap * 2 : 256; ov = realloc(ov, sizeof *ov * ov_cap); }
        ov[ov_n].start = ov_end;
        ov[ov_n].size = size;
        ov[ov_n].path = strdup(m->host);
        ov[ov_n].fd = -1;
        ov[ov_n].mem = NULL;
        ov_n++;
        ov_end = (ov_end + size + 0xF) & ~0xFull;
    }
    if (replaced) LOG("[fs] mods: %d romfs files replaced\n", replaced);
    if (ov_meta) { patches[npatches++] = (Patch){ov_meta_off, ov_meta_size, ov_meta}; }
    add_new_files(fd, h, dmeta, dsz, fsz, mf, nmf);
    mods_files_free(mf, nmf);
    qsort(rom_files, rom_nfiles, sizeof *rom_files, rom_cmp);
    free(dmeta);
    free(fmeta);
    LOG("[fs] romfs index: %d files\n", rom_nfiles);
    // Odyssey 1.0.0's RomFS has 4,636 files (5.2 GB). A player's had 1,247 (1.2 GB: an update's RomFS, which holds only
    // the files it changes) and the game stopped at boot (sead::PrimitiveDrawMgrNvn, a file it needs missing).
    if (game_is_odyssey() && rom_nfiles < 4000) {
        char msg[700];
        snprintf(msg, sizeof msg,
                 "The game files are incomplete: their romfs has %d files, Super Mario Odyssey 1.0.0's has 4,636 "
                 "(5.2 GB).\n\nThis is probably the romfs of an update (it holds only the files the update changes). "
                 "Extract the base game, version 1.0.0, without updates.\n\nThen delete the folder \"extracted\" in %s "
                 "and start Odyssey Recomp again: the setup asks for the game files again.",
                 rom_nfiles, rt_data_root());
        rt_fail(msg);
    }
}

// Virtual RomFS image read: original bytes, with the patched file table and appended replacement files.
static ssize_t romfs_read(int fd, uint8_t *dst, uint64_t size, uint64_t off) {
    if (!ov_n) return pread(fd, dst, size, (off_t)off);
    uint64_t done = 0;
    while (done < size) {
        uint64_t o = off + done, n = size - done;
        if (o >= ov[0].start) {  // appended region
            int i = 0;
            while (i < ov_n && !(o >= ov[i].start && o < ov[i].start + ((ov[i].size + 0xF) & ~0xFull))) i++;
            if (i == ov_n) { memset(dst + done, 0, n); done += n; break; }
            uint64_t in = o - ov[i].start, avail = ((ov[i].size + 0xF) & ~0xFull) - in;
            if (n > avail) n = avail;
            ssize_t r;
            if (ov[i].mem) {  // in-memory blob (the extended file table)
                r = in < ov[i].size ? (ssize_t)(n < ov[i].size - in ? n : ov[i].size - in) : 0;
                memcpy(dst + done, ov[i].mem + in, (size_t)r);
            } else {
                if (ov[i].fd < 0) ov[i].fd = open(ov[i].path, O_RDONLY);
                r = in < ov[i].size ? pread(ov[i].fd, dst + done, n < ov[i].size - in ? n : ov[i].size - in, (off_t)in) : 0;
            }
            if (r < 0) r = 0;
            if ((uint64_t)r < n) memset(dst + done + r, 0, n - r);
        } else {
            if (o + n > ov[0].start) n = ov[0].start - o;
            ssize_t r = pread(fd, dst + done, n, (off_t)o);
            if (r < 0) r = 0;
            if ((uint64_t)r < n) memset(dst + done + r, 0, n - r);
            // overlay the patched tables (file meta, and with added files: header, dir meta, file hash)
            for (int k = 0; k < npatches; k++) {
                uint64_t a = o > patches[k].off ? o : patches[k].off;
                uint64_t b = o + n < patches[k].off + patches[k].size ? o + n : patches[k].off + patches[k].size;
                if (a < b) memcpy(dst + done + (a - o), patches[k].data + (a - patches[k].off), b - a);
            }
        }
        done += n;
    }
    return (ssize_t)done;
}

// Path of the RomFS file containing image offset `off` (NULL if none).
const char *romfs_file_at(uint64_t off) {
    int lo = 0, hi = rom_nfiles - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (off < rom_files[mid].off) hi = mid - 1;
        else if (off >= rom_files[mid].off + rom_files[mid].size) lo = mid + 1;
        else return rom_files[mid].path;
    }
    return NULL;
}

// ------------------------------------------------------------------ IStorage (raw RomFS image)
typedef struct { int fd; uint64_t size; } Storage;

static void storage(Service *s, IpcReq *req, IpcResp *resp) {
    Storage *st = s->state;
    switch (req->cmd) {
    case 0: {  // Read(offset, size) -> B buffer
        uint64_t off = IN(uint64_t, 0), size = IN(uint64_t, 8);
        IpcBuf *b = out_buf(req, 0);
        if (!b) { resp->result = MAKE_RESULT(2, 6001); break; }
        if (size > b->size) size = b->size;
        ssize_t n = romfs_read(st->fd, (uint8_t *)(uintptr_t)b->addr, size, off);
        if (n < 0) LOG("[fs] storage read failed at %llx: %s\n", off, strerror(errno));
        {
            const char *path = romfs_file_at(off);
            static const char *last;
            if (path && path != last) {
                last = path;
                if (getenv("ODYSSEY_LOG_FILES")) LOG("[fs] read %s\n", path);
            }
        }
        static uint64_t reads, bytes;
        reads++;
        bytes += size;
        if ((reads & (reads - 1)) == 0) LOG("[fs] romfs reads: %llu (%llu KB)\n", reads, bytes >> 10);
        break;
    }
    case 4: OUT(uint64_t, 0) = ov_n ? ov_end : st->size; resp_size(resp, 8); break;  // GetSize
    default: LOG("[fs] IStorage cmd %u (ok)\n", req->cmd);
    }
}

static void fs_state_close(Service *s) { free(s->state); }

static Service *open_romfs_storage(void) {
    if (romfs_fd < 0) {
        char path[1024];
        snprintf(path, sizeof path, "%s.bin", g_romfs_dir);  // extracted/romfs.bin
        romfs_fd = open(path, O_RDONLY);
        if (romfs_fd < 0) FATAL("cannot open %s (the game files: README.md)\n", path);
        rom_index(romfs_fd);
    }
    Storage *st = calloc(1, sizeof *st);
    st->fd = romfs_fd;
    struct stat sb;
    fstat(romfs_fd, &sb);
    st->size = sb.st_size;
    Service *svc = service_new("IStorage(romfs)", storage, st);
    svc->on_close = fs_state_close;  // romfs_fd is shared and closed on reset
    return svc;
}

// ------------------------------------------------------------------ host-directory filesystem
typedef struct { char root[1024]; bool journal; } HostFs;
typedef struct { int fd; char path[2048]; HostFs save; uint64_t checked_rename; } HostFile;

static int rm_rf(const char *p, bool keep_root);
static bool host_link(const char *p);
static bool host_path(HostFs *fs, const char *p, char *out, size_t n);
// Save journal: on the console a save is written to a working copy and made permanent by CommitSaveData (the game:
// sead::NinSaveFileDevice::tryCommit). Here writes go to the live file, so a crash or power loss mid-autosave left a
// half-written save. Now a file's last committed state is copied to <root>.journal/ before the first write after a
// commit; Commit deletes the journal; a journal found at mount (no commit came) is copied back.
// A .new- marker records an absent path and .dir- records an existing directory (including empty ones).
typedef enum { SAVE_ABSENT, SAVE_DIR, SAVE_FILE } SaveEntry;
static SaveEntry journal_kind(const char *name) {
    if (!strncmp(name, ".new-", 5)) return SAVE_ABSENT;
    if (!strncmp(name, ".dir-", 5)) return SAVE_DIR;
    return SAVE_FILE;
}

// Remove new children before their parents, recreate committed directories before their files.
static int journal_order(const void *a, const void *b) {
    const char *x = *(char *const *)a, *y = *(char *const *)b;
    SaveEntry k = journal_kind(x), l = journal_kind(y);
    if (k != l) return (int)k - (int)l;
    int depth = 0;
    for (; *x; x++) if (*x == '#') depth++;
    for (; *y; y++) if (*y == '#') depth--;
    return k == SAVE_ABSENT ? -depth : depth;
}

static bool copy_file_atomic(const char *from, const char *to, const char *journal) {
    int in = open(from, O_RDONLY);
    if (in < 0) return false;
    // Keep interrupted copies out of the live save, even during recovery.
    char tmp[2200];
    int len = snprintf(tmp, sizeof tmp, "%s/.tmp-XXXXXX", journal);
    if (len < 0 || len >= (int)sizeof tmp) {
        close(in);
        errno = ENAMETOOLONG;
        return false;
    }
    int out = mkstemp(tmp);
    if (out < 0) { close(in); return false; }
    bool ok = true;
    char buf[65536];
    ssize_t n;
    while (ok) {
        n = read(in, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { ok = false; break; }
        if (!n) break;
        for (ssize_t off = 0; off < n;) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) { ok = false; break; }
            off += w;
        }
    }
    if (close(in) != 0) ok = false;
    if (fsync(out) != 0) ok = false;
    if (close(out) != 0) ok = false;
    if (ok) ok = plat_replace_file(tmp, to);
    if (!ok) unlink(tmp);
    return ok;
}
static bool journal_path(HostFs *fs, const char *file, char *out, size_t n) {
    const char *rel = file + strlen(fs->root);
    while (*rel == '/') rel++;
    int l = snprintf(out, n, "%s.journal/", fs->root);
    if (l < 0 || (size_t)l >= n) return false;
    const char *start = rel;
    for (; *rel; rel++) {
        const char *esc = *rel == '/' ? "#" : *rel == '#' ? "%23" : *rel == '%' ? "%25" : NULL;
        // A case-insensitive host may enumerate slot.tmp after a write through slot.TMP.
        if (*rel == '.' && (rel == start || !strcasecmp(rel, ".tmp"))) esc = "%2E";
        size_t add = esc ? strlen(esc) : 1;
        if ((size_t)l + add >= n) return false;
        if (esc) { memcpy(out + l, esc, add); l += (int)add; }
        else out[l++] = *rel;
    }
    out[l] = 0;
    return true;
}
// host_path has already validated every component. A removed directory may have
// contained committed files, so recreate missing parents on snapshot recovery.
static bool restore_parents(HostFs *fs, char *path) {
    for (char *p = path + strlen(fs->root) + 1; (p = strchr(p, '/')); p++) {
        *p = 0;
        struct stat st;
        bool ok = (mkdir(path, 0755) == 0 || errno == EEXIST) &&
                  !host_link(path) && !stat(path, &st) && S_ISDIR(st.st_mode);
        *p = '/';
        if (!ok) return false;
    }
    return true;
}
static bool journal_restore(HostFs *fs) {
    char dir[1100];
    snprintf(dir, sizeof dir, "%s.journal", fs->root);
    if (host_link(dir)) return false;
    struct stat st;
    if (stat(dir, &st)) return errno == ENOENT;
    if (!S_ISDIR(st.st_mode)) return false;
    DIR *d = opendir(dir);
    if (!d) return false;
    char **entries = NULL;
    size_t count = 0, cap = 0;
    bool ok = false;
    struct dirent *e;
    for (;;) {
        errno = 0;
        e = readdir(d);
        if (!e) { ok = !errno; break; }
        size_t l = strlen(e->d_name);
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strncmp(e->d_name, ".tmp-", 5) ||
            (l > 4 && !strcmp(e->d_name + l - 4, ".tmp"))) continue;
        if (count == cap) {
            cap = cap ? cap * 2 : 32;
            char **more = realloc(entries, cap * sizeof *entries);
            if (!more) break;
            entries = more;
        }
        if (!(entries[count] = strdup(e->d_name))) break;
        count++;
    }
    if (closedir(d)) ok = false;
    if (count > 1) qsort(entries, count, sizeof *entries, journal_order);
    for (size_t i = 0; ok && i < count; i++) {
        ok = false;
        const char *name = entries[i];
        char from[2200], to[2048], rel[2048];
        int n = snprintf(from, sizeof from, "%s/%s", dir, name);
        if (n < 0 || n >= (int)sizeof from || strlen(name) >= sizeof rel || host_link(from) ||
            stat(from, &st) || !S_ISREG(st.st_mode)) break;
        SaveEntry kind = journal_kind(name);
        const char *q = name + (kind == SAVE_FILE ? 0 : 5);
        if (!*q || (kind != SAVE_FILE && st.st_size != 0)) break;
        char *w = rel;
        while (*q) {
            if (*q == '#') { *w++ = '/'; q++; }
            else if (q[0] == '%' && q[1] == '2' && q[2] == '3') { *w++ = '#'; q += 3; }
            else if (q[0] == '%' && q[1] == '2' && q[2] == '5') { *w++ = '%'; q += 3; }
            else if (q[0] == '%' && q[1] == '2' && q[2] == 'E') { *w++ = '.'; q += 3; }
            else *w++ = *q++;
        }
        *w = 0;
        if (!host_path(fs, rel, to, sizeof to) || !strcmp(to, fs->root)) break;
        bool exists = stat(to, &st) == 0;
        if (!exists && errno != ENOENT && errno != ENOTDIR) break;
        // Never remove a subtree on recovery. An unexpected child must block recovery and leave the journal intact.
        if (kind == SAVE_ABSENT) {
            ok = !exists || (S_ISDIR(st.st_mode) ? rmdir(to) : unlink(to)) == 0;
        } else if (restore_parents(fs, to)) {
            if (kind == SAVE_DIR)
                ok = (exists && S_ISDIR(st.st_mode)) || ((!exists || !unlink(to)) && !mkdir(to, 0755));
            else
                ok = (!exists || !S_ISDIR(st.st_mode) || !rmdir(to)) && copy_file_atomic(from, to, dir);
        }
        LOG("[save] no commit after the last write: %s restored from the journal (%s)\n", to, ok ? "ok" : "FAILED");
    }
    for (size_t i = 0; i < count; i++) free(entries[i]);
    free(entries);
    return ok && rm_rf(dir, false) == 0;  // keep failed journals for the next mount attempt
}
typedef struct { DIR *d; char path[1024]; int mode; } HostDir;

static const char *in_path(IpcReq *req, int i) {
    if (i < req->nx) return (const char *)(uintptr_t)req->x[i].addr;
    if (i < req->na) return (const char *)(uintptr_t)req->a[i].addr;
    return "";
}

static bool host_link(const char *p) {
#ifdef _WIN32
    DWORD a = GetFileAttributesA(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    struct stat st;
    return lstat(p, &st) == 0 && S_ISLNK(st.st_mode);
#endif
}

static bool host_path(HostFs *fs, const char *p, char *out, size_t n) {
    if (!p || host_link(fs->root)) return false;
    while (*p == '/') p++;  // Switch paths are root-relative and commonly begin with '/'.
    if (*p == '\\' || (p[0] && p[1] == ':')) return false;
    // Build one canonical path so aliases like a//b and a/./b share one snapshot.
    size_t used = strlcpy(out, fs->root, n);
    if (used >= n) return false;
    for (const char *q = p; *q;) {
        while (*q == '/' || *q == '\\') q++;
        const char *start = q;
        while (*q && *q != '/' && *q != '\\') q++;
        size_t len = (size_t)(q - start);
        if (!len || (len == 1 && *start == '.')) continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') return false;
#ifdef _WIN32
        if (q[-1] == ' ' || q[-1] == '.' || memchr(start, ':', len)) return false;
#endif
        if (used + 1 + len >= n) return false;
        out[used++] = '/';
        memcpy(out + used, start, len);
        used += len;
        out[used] = 0;
        // Do not let a link inside save/ or sdcard/ redirect a guest path outside its mounted root.
        struct stat st;
        if (host_link(out)) return false;
        if (stat(out, &st) && errno != ENOENT && errno != ENOTDIR) return false;
    }
    return true;
}

static uint32_t errno_result(void) {
    if (errno == ENOENT || errno == ENOTDIR) return FS_PATH_NOT_FOUND;
    if (errno == EEXIST) return FS_PATH_EXISTS;
    if (errno == ENOTEMPTY) return FS_NOT_EMPTY;
    return MAKE_RESULT(2, 4000);
}

// Take the snapshot at mutation time. A single open descriptor can span several commits.
static bool journal_snapshot(HostFs *fs, const char *path, SaveEntry kind) {
    char dir[1100], j[2200], marker[2210], folder[2210];
    if (!strcmp(fs->root, path) || !journal_path(fs, path, j, sizeof j)) return false;
    snprintf(dir, sizeof dir, "%s.journal", fs->root);
    snprintf(marker, sizeof marker, "%s/.new-%s", dir, j + strlen(dir) + 1);
    snprintf(folder, sizeof folder, "%s/.dir-%s", dir, j + strlen(dir) + 1);
    if (host_link(dir) || (mkdir(dir, 0755) && errno != EEXIST) ||
        host_link(j) || host_link(marker) || host_link(folder)) return false;
    struct stat st;
    if (stat(j, &st) == 0) return S_ISREG(st.st_mode);
    if (errno != ENOENT) return false;
    if (stat(marker, &st) == 0) return S_ISREG(st.st_mode) && !st.st_size;
    if (errno != ENOENT) return false;
    if (stat(folder, &st) == 0) return S_ISREG(st.st_mode) && !st.st_size;
    if (errno != ENOENT) return false;
    if (kind == SAVE_FILE) return stat(path, &st) == 0 && S_ISREG(st.st_mode) && copy_file_atomic(path, j, dir);
    int fd = open(kind == SAVE_DIR ? folder : marker, O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd < 0) return false;
    bool ok = fsync(fd) == 0;
    return close(fd) == 0 && ok;
}

// A handle can follow a rename of the file or a parent. Never journal a
// replacement at its old name while modifying the moved, committed file.
static bool same_open_file(int fd, const char *path) {
#ifdef _WIN32
    BY_HANDLE_FILE_INFORMATION a, b;
    if (!GetFileInformationByHandle((HANDLE)_get_osfhandle(fd), &a)) return false;
    HANDLE h = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool same = GetFileInformationByHandle(h, &b) && a.dwVolumeSerialNumber == b.dwVolumeSerialNumber &&
                a.nFileIndexHigh == b.nFileIndexHigh && a.nFileIndexLow == b.nFileIndexLow;
    CloseHandle(h);
    return same;
#else
    struct stat a, b;
    return !fstat(fd, &a) && !stat(path, &b) && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
#endif
}

static bool journal_preserve(HostFile *f) {
    HostFs *fs = &f->save;
    char path[2048];
    if (!host_path(fs, f->path + strlen(fs->root), path, sizeof path)) return false;
    if (f->checked_rename != save_renames) {
        if (!same_open_file(f->fd, path)) return false;
        f->checked_rename = save_renames;
    }
    return journal_snapshot(fs, path, SAVE_FILE);
}

// Snapshot the whole source before destructive operations. For a move the destination
// starts absent, so also record every incoming path there. Earlier snapshots always win.
static bool journal_tree(HostFs *fs, const char *path, const char *dest) {
    struct stat st;
    if (host_link(path) || stat(path, &st)) return false;
    bool directory = S_ISDIR(st.st_mode);
    if (!directory && !S_ISREG(st.st_mode)) return false;
    if (strcmp(path, fs->root) && !journal_snapshot(fs, path, directory ? SAVE_DIR : SAVE_FILE)) return false;
    if (dest && !journal_snapshot(fs, dest, SAVE_ABSENT)) return false;
    if (!directory) return true;
    DIR *d = opendir(path);
    if (!d) return false;
    bool ok = false;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) { ok = !errno; break; }
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char child[2048], moved[2048];
        if (strchr(e->d_name, '\\')) break;
        int n = snprintf(child, sizeof child, "%s/%s", path, e->d_name);
        if (n < 0 || n >= (int)sizeof child) break;
        if (dest) {
            n = snprintf(moved, sizeof moved, "%s/%s", dest, e->d_name);
            if (n < 0 || n >= (int)sizeof moved) break;
        }
        if (!journal_tree(fs, child, dest ? moved : NULL)) break;
    }
    return closedir(d) == 0 && ok;
}

static void file(Service *s, IpcReq *req, IpcResp *resp) {
    HostFile *f = s->state;
    bool lock = f->save.journal && (req->cmd == 1 || req->cmd == 2 || req->cmd == 3);
    if (lock) pthread_mutex_lock(&save_lock);
    switch (req->cmd) {
    case 0: {  // Read(option, offset, size) -> B
        int64_t off = IN(int64_t, 8), size = IN(int64_t, 16);
        IpcBuf *b = out_buf(req, 0);
        if (!b || off < 0 || size < 0) { resp->result = MAKE_RESULT(2, 4000); break; }
        if ((uint64_t)size > b->size) size = (int64_t)b->size;
        ssize_t n = pread(f->fd, (void *)(uintptr_t)b->addr, (size_t)size, off);
        if (strstr(f->path, "savedata"))
            LOG("[save] read %s off %lld size %lld -> guest %llx\n", f->path, (long long)off, (long long)size, (unsigned long long)b->addr);
        if (n < 0) { resp->result = MAKE_RESULT(2, 4000); break; }
        OUT(int64_t, 0) = n;
        resp_size(resp, 8);
        break;
    }
    case 1: {  // Write(option, offset, size) <- A
        int64_t off = IN(int64_t, 8), size = IN(int64_t, 16);
        IpcBuf *a = in_buf(req, 0);
        if (!a) { resp->result = MAKE_RESULT(2, 4000); break; }
        if (strstr(f->path, "savedata"))
            LOG("[save] write %s off %lld size %lld <- guest %llx\n", f->path, (long long)off, (long long)size, (unsigned long long)a->addr);
        if (off < 0 || size < 0 || (uint64_t)size > a->size || off > INT64_MAX - size ||
            (size && f->save.journal && !journal_preserve(f))) {
            resp->result = MAKE_RESULT(2, 4000);
            break;
        }
        ssize_t wrote = 0;
        while (wrote < size) {
            ssize_t n = pwrite(f->fd, (void *)(uintptr_t)(a->addr + wrote), (size_t)(size - wrote), off + wrote);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { resp->result = errno_result(); break; }
            wrote += n;
        }
        break;
    }
    case 2: {  // Flush (save data: the game's autosave)
        uint64_t t0 = plat_now_ns();
        if (fsync(f->fd)) resp->result = errno_result();
        uint64_t ms = (plat_now_ns() - t0) / 1000000;
        if (ms >= 20) LOG("[fs] flush %s took %llu ms\n", f->path, (unsigned long long)ms);
        break;
    }
    case 3: {
        int64_t size = IN(int64_t, 0);
        if (size < 0 || (f->save.journal && !journal_preserve(f))) resp->result = MAKE_RESULT(2, 4000);
        else if (ftruncate(f->fd, size)) resp->result = errno_result();
        break;
    }
    case 4: {
        struct stat sb;
        if (fstat(f->fd, &sb)) { resp->result = errno_result(); break; }
        OUT(int64_t, 0) = sb.st_size;
        resp_size(resp, 8);
        break;
    }
    default: LOG("[fs] IFile cmd %u (ok)\n", req->cmd);
    }
    if (lock) pthread_mutex_unlock(&save_lock);
}

static void directory(Service *s, IpcReq *req, IpcResp *resp) {
    HostDir *d = s->state;
    switch (req->cmd) {
    case 0: {  // Read -> B buffer of 0x310-byte entries
        IpcBuf *b = out_buf(req, 0);
        uint8_t *out = (uint8_t *)(uintptr_t)b->addr;
        int64_t max = (int64_t)(b->size / 0x310), n = 0;
        struct dirent *e;
        while (n < max && (e = readdir(d->d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
#ifdef _WIN32  // no d_type
            char full[2048];
            struct stat es;
            snprintf(full, sizeof full, "%s/%s", d->path, e->d_name);
            bool isdir = !stat(full, &es) && S_ISDIR(es.st_mode);
#else
            bool isdir = e->d_type == DT_DIR;
#endif
            if ((isdir && !(d->mode & 1)) || (!isdir && !(d->mode & 2))) continue;
            uint8_t *ent = out + n * 0x310;
            memset(ent, 0, 0x310);
            strncpy((char *)ent, e->d_name, 0x300);
            ent[0x304] = isdir ? 0 : 1;
            if (!isdir) {
                char p[2048];
                struct stat sb;
                snprintf(p, sizeof p, "%s/%s", d->path, e->d_name);
                if (!stat(p, &sb)) *(int64_t *)(ent + 0x308) = sb.st_size;
            }
            n++;
        }
        OUT(int64_t, 0) = n;
        resp_size(resp, 8);
        break;
    }
    case 1: {  // GetEntryCount
        long pos = telldir(d->d);
        rewinddir(d->d);
        int64_t n = 0;
        struct dirent *e;
        while ((e = readdir(d->d)))
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) n++;
        seekdir(d->d, pos);
        OUT(int64_t, 0) = n;
        resp_size(resp, 8);
        break;
    }
    }
}

// The game's IFile / IDirectory closed: the host's handle too (they stayed open: on Windows a save file kept open can't
// be deleted or renamed, and every open took one of the C runtime's file descriptors).
static void file_close(Service *s) { HostFile *f = s->state; close(f->fd); free(f); s->state = NULL; }
static void dir_close(Service *s) { HostDir *d = s->state; closedir(d->d); free(d); s->state = NULL; }

static int rm_rf(const char *p, bool keep_root) {
    struct stat st;
    if (host_link(p)) {
#ifdef _WIN32
        DWORD a = GetFileAttributesA(p);
        return (a & FILE_ATTRIBUTE_DIRECTORY) ? (RemoveDirectoryA(p) ? 0 : -1) : (DeleteFileA(p) ? 0 : -1);
#else
        return unlink(p);
#endif
    }
    if (stat(p, &st)) return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode)) return unlink(p);
    DIR *d = opendir(p);
    if (!d) return -1;
    int ok = 1;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char c[2048];
        int n = snprintf(c, sizeof c, "%s/%s", p, e->d_name);
        if (n < 0 || n >= (int)sizeof c) { ok = 0; continue; }
        if (rm_rf(c, false)) ok = 0;
    }
    closedir(d);
    if (!ok) return -1;
    return keep_root ? 0 : rmdir(p);
}

static void filesystem_request(Service *s, IpcReq *req, IpcResp *resp) {
    HostFs *fs = s->state;
    char p[2048], p2[2048];
    if (!host_path(fs, in_path(req, 0), p, sizeof p)) { resp->result = FS_PATH_NOT_FOUND; return; }
    switch (req->cmd) {
    case 0: case 2: {  // CreateFile(option, size), CreateDirectory
        int64_t size = req->cmd == 0 ? IN(int64_t, 8) : 0;
        if (size < 0) { resp->result = MAKE_RESULT(2, 4000); break; }
        if (fs->journal) {
            // Under save_lock, record absence before publishing even an empty file.
            struct stat st;
            if (!stat(p, &st)) { resp->result = FS_PATH_EXISTS; break; }
            if (errno != ENOENT) { resp->result = errno_result(); break; }
            if (!journal_snapshot(fs, p, SAVE_ABSENT)) { resp->result = MAKE_RESULT(2, 4000); break; }
        }
        if (req->cmd == 2) { if (mkdir(p, 0755)) resp->result = errno_result(); break; }
        int fd = open(p, O_CREAT | O_EXCL | O_RDWR, 0644);
        if (fd < 0) { resp->result = errno_result(); break; }
        if (ftruncate(fd, size)) { resp->result = errno_result(); close(fd); unlink(p); break; }
        close(fd);
        break;
    }
    case 1:
        if ((fs->journal && !journal_snapshot(fs, p, SAVE_FILE)) || unlink(p)) resp->result = errno_result();
        break;
    case 3: case 4: case 13:  // DeleteDirectory, DeleteDirectoryRecursively, CleanDirectoryRecursively
        if (fs->journal) {
            struct stat st;
            if ((req->cmd != 13 && !strcmp(p, fs->root)) || stat(p, &st) || !S_ISDIR(st.st_mode)) {
                resp->result = FS_PATH_NOT_FOUND; break;
            }
            if (!(req->cmd == 3 ? journal_snapshot(fs, p, SAVE_DIR) : journal_tree(fs, p, NULL))) {
                resp->result = MAKE_RESULT(2, 4000); break;
            }
        }
        if (req->cmd == 3 ? rmdir(p) : rm_rf(p, req->cmd == 13)) resp->result = errno_result();
        break;
    case 5: case 6:
        if (!host_path(fs, in_path(req, 1), p2, sizeof p2)) { resp->result = FS_PATH_NOT_FOUND; break; }
        if (fs->journal) {
            struct stat st;
            if (!strcmp(p, fs->root) || stat(p, &st) ||
                (req->cmd == 5 ? !S_ISREG(st.st_mode) : !S_ISDIR(st.st_mode))) {
                resp->result = FS_PATH_NOT_FOUND; break;
            }
            bool absent = stat(p2, &st) != 0;
            if (absent && errno != ENOENT) { resp->result = errno_result(); break; }
            if (req->cmd == 6) {
                if (!absent) { resp->result = FS_PATH_EXISTS; break; }
                if (!journal_tree(fs, p, p2)) { resp->result = MAKE_RESULT(2, 4000); break; }
            } else if (!journal_snapshot(fs, p, SAVE_FILE) ||
                       !journal_snapshot(fs, p2, absent ? SAVE_ABSENT : SAVE_FILE)) {
                resp->result = errno_result(); break;
            }
        }
        if (rename(p, p2)) resp->result = errno_result();
        else if (fs->journal) save_renames++;
        break;
    case 7: {  // GetEntryType
        struct stat sb;
        if (stat(p, &sb)) { resp->result = FS_PATH_NOT_FOUND; break; }
        OUT(uint32_t, 0) = S_ISDIR(sb.st_mode) ? 0 : 1;
        resp_size(resp, 4);
        break;
    }
    case 8: {  // OpenFile(mode)
        uint32_t mode = IN(uint32_t, 0);
        int fd = open(p, (mode & 2) ? O_RDWR : O_RDONLY);
        if (fd < 0) { resp->result = errno_result(); break; }
        HostFile *f = calloc(1, sizeof *f);
        f->fd = fd;
        strlcpy(f->path, p, sizeof f->path);
        if (mode & 2) f->save = *fs;  // IFile may outlive the filesystem service
        if (fs->journal) f->checked_rename = save_renames;
        Service *sv = service_new("IFile", file, f);
        sv->on_close = file_close;
        ipc_return_object(resp, sv);
        break;
    }
    case 9: {  // OpenDirectory(mode)
        DIR *d = opendir(p);
        if (!d) { resp->result = errno_result(); break; }
        HostDir *hd = calloc(1, sizeof *hd);
        hd->d = d;
        hd->mode = (int)IN(uint32_t, 0);
        snprintf(hd->path, sizeof hd->path, "%s", p);
        Service *sv = service_new("IDirectory", directory, hd);
        sv->on_close = dir_close;
        ipc_return_object(resp, sv);
        break;
    }
    case 10: {  // Commit (CommitSaveData): the written state is the committed one now
        char dir[1100], done[1140];
        snprintf(dir, sizeof dir, "%s.journal", fs->root);
        snprintf(done, sizeof done, "%s.committed", dir);
        if (fs->journal) {
            struct stat st;
            if (host_link(dir)) { resp->result = MAKE_RESULT(2, 4000); break; }
            if (stat(dir, &st)) { if (errno != ENOENT) resp->result = errno_result(); break; }
            if (!S_ISDIR(st.st_mode)) { resp->result = MAKE_RESULT(2, 4000); break; }
            if (rm_rf(done, false)) { resp->result = errno_result(); break; }
            if (rename(dir, done)) resp->result = errno_result();
            else if (rm_rf(done, false)) LOG("[save] committed; journal cleanup deferred\n");
            else LOG("[save] committed\n");
        }
        break;
    }
    case 11: case 12: OUT(int64_t, 0) = 0x40000000; resp_size(resp, 8); break;
    case 14: memset(resp->data, 0, 0x20); resp_size(resp, 0x20); break;
    default: LOG("[fs] IFileSystem cmd %u (ok)\n", req->cmd);
    }
}

static void filesystem(Service *s, IpcReq *req, IpcResp *resp) {
    HostFs *fs = s->state;
    if (fs->journal) pthread_mutex_lock(&save_lock);
    filesystem_request(s, req, resp);
    if (fs->journal) pthread_mutex_unlock(&save_lock);
}

static void open_host_fs(IpcResp *resp, const char *sub, int type) {
    pthread_mutex_lock(&save_lock);
    HostFs *fs = calloc(1, sizeof *fs);
    if (getenv("ODYSSEY_SAVE_DIR")) g_save_dir = getenv("ODYSSEY_SAVE_DIR");  // test runs use a scratch copy
    int n = snprintf(fs->root, sizeof fs->root, "%s/%s", g_save_dir, sub);
    if (n < 0 || n >= (int)sizeof fs->root) goto fail;
    char cmd[1200];
    snprintf(cmd, sizeof cmd, "%s", fs->root);
    for (char *q = cmd + 1; *q; q++)
        if (*q == '/') { *q = 0; mkdir(cmd, 0755); *q = '/'; }
    struct stat st;
    if ((mkdir(cmd, 0755) && errno != EEXIST) || host_link(cmd) ||
        stat(cmd, &st) || !S_ISDIR(st.st_mode)) goto fail;
    fs->journal = type >= 0;
    if (fs->journal && !restored[type]) {
        char committed[1140];
        snprintf(committed, sizeof committed, "%s.journal.committed", fs->root);
        if (rm_rf(committed, false)) LOG("[save] committed journal cleanup deferred\n");
        if (!journal_restore(fs)) goto fail;
        restored[type] = true;
    }
    LOG("[fs] mounted host directory %s\n", fs->root);
    Service *svc = service_new("IFileSystem", filesystem, fs);
    svc->on_close = fs_state_close;
    ipc_return_object(resp, svc);
    pthread_mutex_unlock(&save_lock);
    return;
fail:
    LOG("[fs] mount or recovery failed for %s\n", fs->root);
    free(fs);
    resp->result = MAKE_RESULT(2, 4000);
    pthread_mutex_unlock(&save_lock);
}

// ------------------------------------------------------------------ fsp-srv
SERVICE("fsp-srv", fsp_srv) {
    (void)s;
    switch (req->cmd) {
    case 1: break;  // SetCurrentProcess
    case 18: open_host_fs(resp, "sdcard", -1); break;
    case 22: break;  // CreateSaveDataFileSystem
    case 51: case 53: {  // OpenSaveDataFileSystem(space, attribute)
        uint8_t type = IN(uint8_t, 0x8 + 0x18);  // attribute.type
        char sub[64];
        snprintf(sub, sizeof sub, "save_%u", type);
        open_host_fs(resp, sub, type);
        break;
    }
    case 200: ipc_return_object(resp, open_romfs_storage()); break;  // OpenDataStorageByCurrentProcess
    case 202:  // OpenDataStorageByDataId (system data archives)
        LOG("[fs] OpenDataStorageByDataId %llx (not available)\n", IN(uint64_t, 8));
        resp->result = MAKE_RESULT(2, 1001);
        break;
    case 1005: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // GetGlobalAccessLogMode
    case 1003: case 1004: case 1006: break;
    case 1011: memset(resp->data, 0, 0x10); resp_size(resp, 0x10); break;
    default: LOG("[fs] fsp-srv cmd %u (ok)\n", req->cmd);
    }
}
