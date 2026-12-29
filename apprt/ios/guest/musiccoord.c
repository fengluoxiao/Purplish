// Running-import coordinator for the iOS 7-10 music-only helpers (musicimportd on arm64, appinstalld in music-only
// mode on armv7). It briefly stops medialibraryd/Music so the host can safely write MediaLibrary.sqlitedb, then
// reloads medialibraryd. It also cancels the old failed StoreServices song downloads left by earlier builds.
#include "musiccoord.h"

typedef struct DIR DIR;
struct dirent { unsigned long long d_ino, d_seekoff; unsigned short d_reclen, d_namlen; unsigned char d_type; char d_name[1024]; };
int open(const char*, int, ...); int close(int); long read(int, void*, unsigned long); long write(int, const void*, unsigned long);
int rename(const char*, const char*); int unlink(const char*); int mkdir(const char*, unsigned short); int chmod(const char*, unsigned short);
DIR* opendir(const char*); struct dirent* readdir(DIR*); int closedir(DIR*);
unsigned long strlen(const char*); int strcmp(const char*, const char*); int memcmp(const void*, const void*, unsigned long);
char* strchr(const char*, int); char* strrchr(const char*, int); char* strstr(const char*, const char*);
void* memset(void*, int, unsigned long);
int snprintf(char*, unsigned long, const char*, ...); int usleep(unsigned); int getpid(void); int kill(int, int);
int fork(void); int execv(const char*, char* const*); int waitpid(int, int*, int); void _exit(int);
void* dlopen(const char*, int); void* dlsym(void*, const char*);
void* objc_getClass(const char*); void* sel_registerName(const char*); void* objc_msgSend(void*, void*, ...);

#define DIRP "/private/var/mobile/Media/Purplish"
#define O_WRONLY 1
#define O_CREAT 0x200
#define O_TRUNC 0x400
#define O_APPEND 8
#define SIGTERM 15
#define SIGKILL 9

static void* mc_msg0(void* o, const char* sel) { return ((void* (*)(void*, void*))objc_msgSend)(o, sel_registerName(sel)); }
static void* mc_msg1(void* o, const char* sel, const void* a) { return ((void* (*)(void*, void*, const void*))objc_msgSend)(o, sel_registerName(sel), a); }

static int mc_exists(const char* path) { int fd = open(path, 0); if (fd < 0) return 0; close(fd); return 1; }

static int mc_read_small(const char* path, char* out, long n) {
    out[0] = 0;
    int fd = open(path, 0);
    if (fd < 0) return 0;
    long r = read(fd, out, (unsigned long)(n - 1));
    close(fd);
    if (r <= 0) return 0;
    out[r] = 0;
    for (long i = 0; i < r; i++) if (out[i] == '\n' || out[i] == '\r') { out[i] = 0; break; }
    return 1;
}

static int mc_write_atomic(const char* path, const char* text) {
    char tmp[600];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return 0;
    long n = (long)strlen(text);
    long w = write(fd, text, (unsigned long)n);
    close(fd);
    if (w != n) { unlink(tmp); return 0; }
    if (rename(tmp, path) != 0) { unlink(tmp); return 0; }
    return 1;
}

static void mc_log(const char* line) {
    int fd = open(DIRP "/music-log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) { write(fd, line, strlen(line)); write(fd, "\n", 1); close(fd); }
}

static void mc_status(const char* state, const char* name, const char* detail) {
    char b[900];
    int n = snprintf(b, sizeof b, "%s\t%s\t%s\n", state, name, detail);
    int fd = open(DIRP "/music-status.tmp", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { write(fd, b, (unsigned long)n); close(fd); chmod(DIRP "/music-status.tmp", 0644); rename(DIRP "/music-status.tmp", DIRP "/music-status"); }
    fd = open(DIRP "/music-log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) { write(fd, b, (unsigned long)n); close(fd); }
}

// ---- old StoreServices song downloads (from builds that used the download queue) ----
static void* mc_ensure_queue(void) {
    static void* q;
    if (q) return q;
    dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", 1);
    void* ss = dlopen("/System/Library/PrivateFrameworks/StoreServices.framework/StoreServices", 1);
    if (!ss) return 0;
    void* c_q = objc_getClass("SSDownloadQueue");
    if (!c_q) return 0;
    void* kinds = ((void* (*)(void*, void*))objc_msgSend)(c_q, sel_registerName("mediaDownloadKinds"));
    if (!kinds) return 0;
    void* alloc = ((void* (*)(void*, void*))objc_msgSend)(c_q, sel_registerName("alloc"));
    q = ((void* (*)(void*, void*, void*))objc_msgSend)(alloc, sel_registerName("initWithDownloadKinds:"), kinds);
    return q;
}

static void mc_cancel_old_downloads(void) {
    void* q = mc_ensure_queue();
    if (!q) { mc_log("music cleanup: StoreServices unavailable"); return; }
    void* pool = 0;
    void* c_pool = objc_getClass("NSAutoreleasePool");
    if (c_pool) pool = mc_msg0(mc_msg0(c_pool, "alloc"), "init");
    void* arr = mc_msg0(q, "downloads");
    int total = 0, cancelled = 0;
    if (arr) {
        unsigned long n = ((unsigned long (*)(void*, void*))objc_msgSend)(arr, sel_registerName("count"));
        total = (int)n;
        for (unsigned long i = 0; i < n; i++) {
            void* d = ((void* (*)(void*, void*, unsigned long))objc_msgSend)(arr, sel_registerName("objectAtIndex:"), i);
            if (!d) continue;
            void* md = mc_msg0(d, "metadata");
            int ours = 0;
            if (md) {
                void* cp = mc_msg0(md, "copyright");
                if (cp) {
                    const char* cs = ((const char* (*)(void*, void*))objc_msgSend)(cp, sel_registerName("UTF8String"));
                    if (cs && strcmp(cs, "Added with Purplish") == 0) ours = 1;
                }
                if (!ours) {
                    void* u = mc_msg0(md, "primaryAssetURL");
                    if (u) {
                        void* us = mc_msg0(u, "absoluteString");
                        if (us) {
                            const char* s = ((const char* (*)(void*, void*))objc_msgSend)(us, sel_registerName("UTF8String"));
                            if (s && strstr(s, "/music/")) ours = 1;
                        }
                    }
                }
            }
            if (ours) {
                if (((int (*)(void*, void*, void*))objc_msgSend)(q, sel_registerName("cancelDownload:"), d) & 0xff) cancelled++;
            }
        }
    }
    char line[200];
    snprintf(line, sizeof line, "music cleanup: %d pending downloads, cancelled %d", total, cancelled);
    mc_log(line);
    if (pool) ((void (*)(void*, void*))objc_msgSend)(pool, sel_registerName("drain"));
}

// ---- process lookup (libproc first, then sysctl with the XNU 3248 kinfo_proc offsets) ----
static int mc_libproc_pid(const char* name) {
    void* lp = dlopen("/usr/lib/libproc.dylib", 1);
    if (!lp) return 0;
    int (*listall)(void*, int) = (int (*)(void*, int))dlsym(lp, "proc_listallpids");
    int (*pname)(int, void*, unsigned) = (int (*)(int, void*, unsigned))dlsym(lp, "proc_name");
    if (!listall || !pname) return 0;
    int n = listall(0, 0);
    if (n <= 0) return 0;
    int pids[2048];
    int m = listall(pids, (int)sizeof pids);
    if (m <= 0) return 0;
    for (int i = 0; i < m; i++) {
        char b[64];
        if (pname(pids[i], b, sizeof b) > 0 && strcmp(b, name) == 0) return pids[i];
    }
    return 0;
}

static int mc_sysctl_pid(const char* name) {
    static int (*sc)(int*, unsigned, void*, unsigned long*, void*, unsigned long);
    static unsigned char buf[512 * 1024];
    if (!sc) { void* ls = dlopen("/usr/lib/libSystem.B.dylib", 1); sc = ls ? (int (*)(int*, unsigned, void*, unsigned long*, void*, unsigned long))dlsym(ls, "sysctl") : 0; }
    if (!sc) return -1;
    int mib[3] = {1, 14, 0};
    unsigned long n = sizeof buf;
    if (sc(mib, 3, buf, &n, 0, 0) != 0) return -1;
    const unsigned long l = strlen(name);
#if defined(__arm64__)
    const unsigned long delta = 203;
#else
    const unsigned long delta = 139;
#endif
    for (unsigned long o = 0; o + l + 1 <= n; o++) {
        if (buf[o] == (unsigned char)name[0] && memcmp(buf + o, name, l) == 0 && buf[o + l] == 0) {
            int pad = 1;
            for (unsigned long k = 1; k < 17 - l && o + l + k < n; k++) if (buf[o + l + k] != 0) { pad = 0; break; }
            if (!pad) continue;
            if (o >= delta) {
                int pid = *(int*)(buf + o - delta);
                if (pid > 0 && pid < 1000000) return pid;
            }
        }
    }
    return 0;
}

static int mc_pid_of(const char* name) {
    int p = mc_libproc_pid(name);
    if (p > 0) return p;
    return mc_sysctl_pid(name);
}

static int mc_killall(const char* name, int sig) {
    static int (*ka)(const char*, int);
    static int tried;
    if (!tried) { tried = 1; void* ls = dlopen("/usr/lib/libSystem.B.dylib", 1); ka = ls ? (int (*)(const char*, int))dlsym(ls, "killall") : 0; }
    if (ka) return ka(name, sig);
    int pid = mc_pid_of(name);
    if (pid > 0) return kill(pid, sig);
    return 0;
}

// ---- launchctl ----
static int mc_find_plist(char* out, unsigned long n) {
    const char* known[] = {
        "/System/Library/LaunchDaemons/com.apple.medialibraryd.plist",
        "/Library/LaunchDaemons/com.apple.medialibraryd.plist",
        "/System/Library/LaunchDaemons/com.apple.MusicLibrary.plist",
        0
    };
    for (int i = 0; known[i]; i++) if (mc_exists(known[i])) { snprintf(out, n, "%s", known[i]); return 1; }
    DIR* d = opendir("/System/Library/LaunchDaemons");
    if (!d) return 0;
    for (struct dirent* e; (e = readdir(d));) {
        unsigned long l = strlen(e->d_name);
        if (l < 6 || strcmp(e->d_name + l - 6, ".plist") != 0) continue;
        char path[600];
        snprintf(path, sizeof path, "/System/Library/LaunchDaemons/%s", e->d_name);
        int fd = open(path, 0);
        if (fd < 0) continue;
        char buf[4096];
        long r = read(fd, buf, sizeof buf - 1);
        close(fd);
        if (r <= 0) continue;
        buf[r] = 0;
        if (strstr(buf, "medialibraryd")) { snprintf(out, n, "%s", path); closedir(d); return 1; }
    }
    closedir(d);
    return 0;
}

static int mc_launchctl(const char* action, const char* arg) {
    const char* paths[] = {"/bin/launchctl", "/sbin/launchctl", "/usr/bin/launchctl", 0};
    const char* bin = 0;
    for (int i = 0; paths[i]; i++) if (mc_exists(paths[i])) { bin = paths[i]; break; }
    if (!bin) return -1;
    int pid = fork();
    if (pid == 0) {
        char* a[] = {(char*)bin, (char*)action, (char*)arg, 0};
        execv(bin, a);
        _exit(127);
    }
    if (pid < 0) return -1;
    int st = -1;
    waitpid(pid, &st, 0);
    return st;
}

static int mc_stop_services(char* plist, unsigned long plist_n) {
    const int found = mc_find_plist(plist, plist_n);
    char line[700];
    if (found) {
        int rc = mc_launchctl("unload", plist);
        snprintf(line, sizeof line, "stop: unload %s -> %d", plist, rc);
        mc_log(line);
        if (rc != 0) {
            int rc2 = mc_launchctl("remove", "com.apple.medialibraryd");
            snprintf(line, sizeof line, "stop: remove com.apple.medialibraryd -> %d", rc2);
            mc_log(line);
        }
    } else {
        mc_log("stop: medialibraryd plist not found");
    }
    for (int i = 0; i < 10; i++) {
        int pid = mc_pid_of("medialibraryd");
        if (pid == 0) break;
        if (pid < 0) {
            mc_log("stop: cannot tell whether medialibraryd is running");
            return 0;
        }
        if (i == 0) mc_killall("medialibraryd", SIGTERM);
        else if (i == 5) mc_killall("medialibraryd", SIGKILL);
        usleep(300000);
    }
    const int pid = mc_pid_of("medialibraryd");
    if (pid != 0) {
        snprintf(line, sizeof line, "stop: medialibraryd still running pid %d", pid);
        mc_log(line);
        return 0;
    }
    mc_killall("Music", SIGTERM);
    mc_killall("Music~iphone", SIGTERM);
    mc_log("stop: medialibraryd stopped; Music asked to quit");
    return 1;
}

static void mc_start_services(const char* plist, int found) {
    char line[700];
    if (found) {
        int rc = mc_launchctl("load", plist);
        snprintf(line, sizeof line, "start: load %s -> %d", plist, rc);
        mc_log(line);
        for (int i = 0; i < 20; i++) { if (mc_pid_of("medialibraryd") > 0) break; usleep(200000); }
        if (mc_pid_of("medialibraryd") <= 0) {
            int rc2 = mc_launchctl("start", "com.apple.medialibraryd");
            snprintf(line, sizeof line, "start: start com.apple.medialibraryd -> %d", rc2);
            mc_log(line);
        }
    } else {
        int rc = mc_launchctl("start", "com.apple.medialibraryd");
        snprintf(line, sizeof line, "start: start com.apple.medialibraryd -> %d", rc);
        mc_log(line);
    }
    mc_killall("Music", SIGTERM);
    mc_killall("Music~iphone", SIGTERM);
    mc_log("start: medialibraryd requested; Music will reload on next open");
}

static int mc_responds(void* obj, const char* sel) {
    int (*responds)(void*, void*, void*) = (int (*)(void*, void*, void*))objc_msgSend;
    return responds(obj, sel_registerName("respondsToSelector:"), sel_registerName(sel)) & 0xff;
}

// The direct database import now writes the canonical base_location.path and item_extra.location, so
// ML3Track absoluteFilePath resolves without this step. Do not call populateLocationPropertiesWithPath::
// it clears the location when its file check fails, and it does not fill item_playback.format/codec_type.
static void mc_populate_tracks(void) {
    unlink(DIRP "/music-populate");
}

static volatile int g_sync_done;
static volatile int g_sync_ok;
static volatile long long g_sync_error_code;
static char g_sync_error[200];
static void* g_sync_svc;
static void* g_sync_imp;
static int g_sync_svc_owned;
#if defined(__clang__)
typedef void (^McSyncCompletion)(void*, void*);
#else
typedef void* McSyncCompletion;
#endif

static void mc_set_bool(void* obj, const char* sel, int value) {
    if (mc_responds(obj, sel)) ((void (*)(void*, void*, int))objc_msgSend)(obj, sel_registerName(sel), value);
}

static void mc_sync_status(const char* state, int ok, int attempts) {
    char b[400];
    snprintf(b, sizeof b, "%s\t%d\t%d\t%lld\t%s\n", state, ok, attempts, g_sync_error_code, g_sync_error);
    mc_write_atomic(DIRP "/music-sync-status", b);
    mc_log(b);
}

// Ask the running medialibraryd to run its own iTunes-sync import session for the staged Sync_*.plist. The host has
// already written the direct database rows and the audio files. Each insert_track carries our item_pid as pid and
static int mc_sync_import(void) {
    const char* plist = "/private/var/mobile/Media/iTunes_Control/Sync/Media/Sync_00000000.plist";
    g_sync_error_code = 0;
    g_sync_error[0] = 0;
    if (!mc_exists(plist)) { mc_sync_status("skipped", 0, 0); return 0; }
    dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", 1);
    void* ml = dlopen("/System/Library/PrivateFrameworks/MusicLibrary.framework/MusicLibrary", 1);
    void* c_service = objc_getClass("MLMediaLibraryService");
    void* c_import = objc_getClass("ML3MutableDatabaseImport");
    void* c_nsstr = objc_getClass("NSString");
    void* c_pool = objc_getClass("NSAutoreleasePool");
    if (!ml || !c_service || !c_import || !c_nsstr) {
        snprintf(g_sync_error, sizeof g_sync_error, "%s", "MusicLibrary classes unavailable");
        mc_sync_status("failed", 0, 0);
        return 0;
    }
    void* pool = c_pool ? mc_msg0(mc_msg0(c_pool, "alloc"), "init") : 0;
    void* dbpath = mc_msg1(c_nsstr, "stringWithUTF8String:", "/var/mobile/Media/iTunes_Control/iTunes/MediaLibrary.sqlitedb");
    void* alloc = mc_msg0(c_import, "alloc");
    void* imp = alloc ? ((void* (*)(void*, void*, void*, void*, void*))objc_msgSend)(
        alloc, sel_registerName("initWithLibraryPath:trackData:playlistData:"), dbpath, 0, 0) : 0;
    if (!imp) {
        snprintf(g_sync_error, sizeof g_sync_error, "%s", "cannot create ML3MutableDatabaseImport");
        mc_sync_status("failed", 0, 0);
        if (pool) mc_msg0(pool, "drain");
        return 0;
    }
    mc_set_bool(imp, "setIsResetSync:", 0);
    mc_set_bool(imp, "setIsSagaEnabled:", 0);
    mc_set_bool(imp, "setTracksAreLibraryOwnedContent:", 0);
    mc_set_bool(imp, "setPlaylistsAreLibraryOwnedContent:", 0);
    mc_set_bool(imp, "setIsPendingMatch:", 0);
    mc_set_bool(imp, "setIsServerImport:", 0);
    void* svc = 0;
    g_sync_svc_owned = 0;
    if (mc_responds(c_service, "sharedMediaLibraryService")) {
        svc = mc_msg0(c_service, "sharedMediaLibraryService");
    } else {
        svc = mc_msg0(mc_msg0(c_service, "alloc"), "init");
        g_sync_svc_owned = 1;
    }
    if (!svc) {
        snprintf(g_sync_error, sizeof g_sync_error, "%s", "cannot create MLMediaLibraryService");
        mc_sync_status("failed", 0, 0);
        mc_msg0(imp, "release");
        if (pool) mc_msg0(pool, "drain");
        return 0;
    }
    g_sync_done = 0;
    g_sync_ok = 0;
    g_sync_svc = svc;
    g_sync_imp = imp;
    mc_sync_status("started", 0, 1);
#if defined(__clang__)
    McSyncCompletion done = ^(void* result, void* error) {
        g_sync_ok = (error == 0);
        g_sync_done = 1;
        if (error) {
            g_sync_error_code = (long long)((long long (*)(void*, void*))objc_msgSend)(error, sel_registerName("code"));
            void* desc = mc_msg0(error, "localizedDescription");
            if (desc) {
                const char* s = ((const char* (*)(void*, void*))objc_msgSend)(desc, sel_registerName("UTF8String"));
                if (s) snprintf(g_sync_error, sizeof g_sync_error, "%s", s);
            }
        }
        mc_sync_status(g_sync_ok ? "ok" : "failed", g_sync_ok, 1);
        if (g_sync_svc && g_sync_svc_owned) mc_msg0(g_sync_svc, "release");
        g_sync_svc = 0;
        if (g_sync_imp) { mc_msg0(g_sync_imp, "release"); g_sync_imp = 0; }
    };
#else
    McSyncCompletion done = 0;
#endif
    ((void (*)(void*, void*, void*, unsigned long long, void*, McSyncCompletion))objc_msgSend)(
        svc, sel_registerName("performImport:fromSource:withProgressBlock:completionHandler:"),
        imp, 5ULL, 0, done);
    // Do not hold the import dialog for the daemon's whole import. Give it a short head start; if it is still running,
    // the helper reports done and the daemon finishes in the background. The completion block keeps svc/imp alive.
    for (int i = 0; i < 30 && !g_sync_done; ++i) usleep(100000);   // at most 3 s
    if (pool) mc_msg0(pool, "drain");
    if (g_sync_done) unlink(plist);
    return (g_sync_done && g_sync_ok) ? 1 : 0;
}

// Compute item_extra.integrity with a local ML3DatabaseConnection before medialibraryd starts. If the daemon starts
// first, it can clear a track's location while integrity is still NULL.
static void mc_update_integrity_local(void) {
    dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", 1);
    void* ml = dlopen("/System/Library/PrivateFrameworks/MusicLibrary.framework/MusicLibrary", 1);
    if (!ml) { mc_log("integrity: MusicLibrary unavailable"); return; }
    void* c_lib = objc_getClass("ML3MusicLibrary");
    void* c_conn = objc_getClass("ML3DatabaseConnection");
    void* c_nsstr = objc_getClass("NSString");
    void* c_pool = objc_getClass("NSAutoreleasePool");
    if (!c_lib || !c_conn || !c_nsstr) { mc_log("integrity: ML3 classes missing"); return; }
    void* pool = c_pool ? mc_msg0(mc_msg0(c_pool, "alloc"), "init") : 0;
    void* path = mc_msg1(c_nsstr, "stringWithUTF8String:", "/var/mobile/Media/iTunes_Control/iTunes/MediaLibrary.sqlitedb");
    void* conn = 0;
    if (path && mc_responds(c_conn, "alloc")) {
        void* alloc = mc_msg0(c_conn, "alloc");
        if (alloc && mc_responds(alloc, "initWithDatabasePath:")) conn = mc_msg1(alloc, "initWithDatabasePath:", path);
    }
    if (!conn) {
        mc_log("integrity: no local database connection");
        if (pool) mc_msg0(pool, "drain");
        return;
    }
    if (mc_responds(conn, "open")) mc_msg0(conn, "open");
    if (mc_responds(c_lib, "updateTrackIntegrityOnConnection:")) {
        int ok = ((int (*)(void*, void*, void*))objc_msgSend)(c_lib, sel_registerName("updateTrackIntegrityOnConnection:"), conn) & 0xff;
        char msg[80];
        snprintf(msg, sizeof msg, "integrity: local update returned %d", ok);
        mc_log(msg);
    } else {
        mc_log("integrity: updateTrackIntegrityOnConnection unavailable");
    }
    if (mc_responds(conn, "close")) mc_msg0(conn, "close");
    if (pool) mc_msg0(pool, "drain");
}

// Ask the phone's own ML3MusicLibrary to create the Artwork/Caches renditions for the originals we just wrote.
// The Music app reads those renditions; a direct database import has the originals and tokens but not the caches.
static void mc_generate_artwork(void) {
    dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", 1);
    void* ml = dlopen("/System/Library/PrivateFrameworks/MusicLibrary.framework/MusicLibrary", 1);
    if (!ml) { mc_log("artwork: MusicLibrary unavailable"); return; }
    void* c_lib = objc_getClass("ML3MusicLibrary");
    void* c_nsstr = objc_getClass("NSString");
    void* c_pool = objc_getClass("NSAutoreleasePool");
    if (!c_lib || !c_nsstr) { mc_log("artwork: ML3MusicLibrary missing"); return; }
    void* pool = c_pool ? mc_msg0(mc_msg0(c_pool, "alloc"), "init") : 0;
    void* path = mc_msg1(c_nsstr, "stringWithUTF8String:", "/var/mobile/Media/iTunes_Control/iTunes/MediaLibrary.sqlitedb");
    void* lib = 0;
    if (path && mc_responds(c_lib, "alloc")) {
        void* alloc = mc_msg0(c_lib, "alloc");
        if (alloc && mc_responds(alloc, "initWithPath:")) lib = mc_msg1(alloc, "initWithPath:", path);
    }
    if (!lib) {
        mc_log("artwork: cannot open ML3MusicLibrary");
        if (pool) mc_msg0(pool, "drain");
        return;
    }
    if (!mc_responds(lib, "checkoutWriterConnection") ||
        !mc_responds(lib, "autogenerateSupportedSizesForAllOriginalArtworkWithConnection:")) {
        mc_log("artwork: autogenerate unavailable");
        if (pool) mc_msg0(pool, "drain");
        return;
    }
    void* conn = mc_msg0(lib, "checkoutWriterConnection");
    if (conn) {
        if (mc_responds(c_lib, "updateTrackIntegrityOnConnection:")) {
            ((int (*)(void*, void*, void*))objc_msgSend)(c_lib, sel_registerName("updateTrackIntegrityOnConnection:"), conn);
            mc_log("library: updateTrackIntegrity requested");
        }
        mc_msg1(lib, "autogenerateSupportedSizesForAllOriginalArtworkWithConnection:", conn);
        if (mc_responds(lib, "checkInDatabaseConnection:")) mc_msg1(lib, "checkInDatabaseConnection:", conn);
        mc_log("artwork: autogenerate requested");
        // The class method with a distant connection may return NO; the instance method uses the library's own pool.
        if (mc_responds(lib, "updateTrackIntegrity")) {
            mc_msg0(lib, "updateTrackIntegrity");
            mc_log("library: updateTrackIntegrity instance requested");
            usleep(500000);
        }
    } else {
        mc_log("artwork: no writer connection");
    }
    mc_killall("Music", SIGTERM);
    mc_killall("Music~iphone", SIGTERM);
    if (pool) mc_msg0(pool, "drain");
}

static void mc_mkdirs(const char* path) {
    char b[700];
    snprintf(b, sizeof b, "%s", path);
    for (char* p = b + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(b, 0755);
            *p = '/';
        }
    }
}

static int mc_copy_file(const char* src, const char* dst) {
    int in = open(src, 0);
    if (in < 0) return 0;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) { close(in); return 0; }
    char buf[65536];
    int ok = 1;
    for (;;) {
        long r = read(in, buf, sizeof buf);
        if (r < 0) { ok = 0; break; }
        if (r == 0) break;
        long off = 0;
        while (off < r) {
            long w = write(out, buf + off, (unsigned long)(r - off));
            if (w <= 0) { ok = 0; break; }
            off += w;
        }
        if (!ok) break;
    }
    close(in);
    close(out);
    if (ok) unlink(src);
    else unlink(dst);
    return ok;
}

// The host staged the audio and artwork under Purplish/music-work because files created directly in the rootfs Music
// directory while the guest is running were not visible to medialibraryd. Move them with guest syscalls after the
// host has written the database and before medialibraryd starts.
static void mc_apply_moves(void) {
    static char buf[256 * 1024];
    int fd = open(DIRP "/music-moves", 0);
    if (fd < 0) return;
    long n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) { unlink(DIRP "/music-moves"); return; }
    buf[n] = 0;
    int ok = 0, failed = 0;
    char* line = buf;
    while (line && *line) {
        char* nl = strchr(line, '\n');
        if (nl) *nl = 0;
        char* tab = strchr(line, '\t');
        if (tab) {
            *tab = 0;
            const char* staging = line;
            const char* final = tab + 1;
            mc_mkdirs(final);
            if (rename(staging, final) == 0) ok++;
            else if (mc_copy_file(staging, final)) ok++;
            else failed++;
        }
        line = nl ? nl + 1 : 0;
    }
    char logline[160];
    snprintf(logline, sizeof logline, "moves: %d ok, %d failed", ok, failed);
    mc_log(logline);
    unlink(DIRP "/music-moves");
}

static void mc_handle_request(const char* id) {
    char plist[600];
    plist[0] = 0;
    mc_status("stopping", id, "preparing the Music library");
    if (!mc_stop_services(plist, sizeof plist)) {
        mc_write_atomic(DIRP "/music-import-error", id);
        mc_status("failed", id, "could not stop medialibraryd");
        unlink(DIRP "/music-import-request");
        return;
    }
    mc_write_atomic(DIRP "/music-import-ready", id);
    mc_status("importing", id, "writing the Music library");
    int done = 0;
    for (int i = 0; i < 1200; i++) {   // 120 s
        char did[128];
        if (mc_read_small(DIRP "/music-import-done", did, sizeof did) && strcmp(did, id) == 0) { done = 1; break; }
        if (!mc_exists(DIRP "/music-import-request")) break;
        usleep(100000);
    }
    if (done) mc_apply_moves();
    if (done) mc_populate_tracks();
    if (done) mc_update_integrity_local();
    mc_start_services(plist, plist[0] != 0);
    if (done) mc_generate_artwork();
    if (done) mc_sync_import();
    if (done) mc_status("done", id, "Music library updated; open Music");
    else mc_status("failed", id, "the host did not finish the import");
    unlink(DIRP "/music-import-request");
    unlink(DIRP "/music-import-ready");
    unlink(DIRP "/music-import-done");
    unlink(DIRP "/music-import-error");
}

void music_coord_init(void) {
    mkdir(DIRP, 0755);
    mkdir(DIRP "/music-inbox", 0777);
    mkdir(DIRP "/music-work", 0755);
    unlink(DIRP "/music-import-request");
    unlink(DIRP "/music-import-ready");
    unlink(DIRP "/music-import-done");
    unlink(DIRP "/music-import-error");
    unlink(DIRP "/music-helper-ready");
    unlink(DIRP "/music-moves");
    unlink(DIRP "/music-populate");
    unlink("/private/var/mobile/Media/iTunes_Control/Sync/Media/Sync_00000000.plist");
    DIR* d = opendir(DIRP "/music-inbox");
    if (d) {
        for (struct dirent* e; (e = readdir(d));) {
            if (e->d_name[0] == '.') continue;
            char p[600];
            snprintf(p, sizeof p, DIRP "/music-inbox/%s", e->d_name);
            unlink(p);
        }
        closedir(d);
    }
    DIR* w = opendir(DIRP "/music-work");
    if (w) {
        for (struct dirent* e; (e = readdir(w));) {
            if (e->d_name[0] == '.') continue;
            char p[600];
            snprintf(p, sizeof p, DIRP "/music-work/%s", e->d_name);
            unlink(p);
        }
        closedir(w);
    }
    char b[32];
    snprintf(b, sizeof b, "%d\n", getpid());
    mc_write_atomic(DIRP "/music-helper-ready", b);
    mc_status("ready", "", "music helper ready");
}

void music_coord_poll(void) {
    static int idle_ticks;
    char id[128];
    if (mc_read_small(DIRP "/music-import-request", id, sizeof id) && id[0]) {
        mc_handle_request(id);
        idle_ticks = 0;
        return;
    }
    // itunesstored may not be ready when the helper starts; retry the old-download cleanup once after ~10 s.
    if (idle_ticks >= 0 && ++idle_ticks >= 40) {
        mc_cancel_old_downloads();
        idle_ticks = -1;
    }
}
