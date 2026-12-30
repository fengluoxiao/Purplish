#include "musiccoord.h"

// musicimportd: the native arm64 music-only helper for iOS 7-10 64-bit guests. It coordinates the running import:
// the host writes MediaLibrary.sqlitedb while this helper briefly stops medialibraryd/Music, then the helper reloads
// medialibraryd. The older StoreServices queue code below is no longer called on iOS 7+ (iOS 5/6 use the armv7
// appinstalld helper's own copy). It is a small standalone daemon, started at boot by syslogd-wrap-arm64.
// Built by apprt/ios/guest/build.sh for arm64; signed with appinstalld.entitlements (itunesstored.private).
typedef const void* CFTypeRef; typedef CFTypeRef CFStringRef, CFDictionaryRef, CFAllocatorRef, CFNumberRef;
typedef struct DIR DIR;
struct dirent { unsigned long long d_ino, d_seekoff; unsigned short d_reclen, d_namlen; unsigned char d_type; char d_name[1024]; };
int open(const char*, int, ...); int close(int); long read(int, void*, unsigned long); long write(int, const void*, unsigned long);
int rename(const char*, const char*); int unlink(const char*); int mkdir(const char*, unsigned short); int chmod(const char*, unsigned short);
DIR* opendir(const char*); struct dirent* readdir(DIR*); int closedir(DIR*);
unsigned long strlen(const char*); int strcmp(const char*, const char*); int memcmp(const void*, const void*, unsigned long);
char* strchr(const char*, int); char* strrchr(const char*, int); char* strstr(const char*, const char*); void* memset(void*, int, unsigned long);
int snprintf(char*, unsigned long, const char*, ...); int usleep(unsigned); int getpid(void); int kill(int, int);
void* dlopen(const char*, int); void* dlsym(void*, const char*);
void* objc_getClass(const char*); void* sel_registerName(const char*); void* objc_msgSend(void*, void*, ...);

#define DIRP "/private/var/mobile/Media/Purplish"
#define O_WRONLY 1
#define O_CREAT 0x200
#define O_TRUNC 0x400
#define O_EXCL 0x800
#define O_APPEND 8

static CFStringRef (*mkstr)(CFAllocatorRef, const char*, unsigned);
static void* g_song_queue;
static void* g_current_download;   // the SSDownload being monitored (one song at a time)
static char g_current_name[256];
static int g_poll_ticks, g_done_ticks, g_seen_in_queue;
static void* msg0(void* o, const char* sel) { return ((void* (*)(void*, void*))objc_msgSend)(o, sel_registerName(sel)); }
static void* msg1(void* o, const char* sel, const void* a) { return ((void* (*)(void*, void*, const void*))objc_msgSend)(o, sel_registerName(sel), a); }
static void* msg2(void* o, const char* sel, const void* a, const void* b) { return ((void* (*)(void*, void*, const void*, const void*))objc_msgSend)(o, sel_registerName(sel), a, b); }

// <state>\t<file>\t<detail>; music-log keeps every line for the host's diagnostics.
static void put_music_status(const char* state, const char* name, const char* detail) {
    char b[700];
    int n = snprintf(b, sizeof b, "%s\t%s\t%s\n", state, name, detail);
    int fd = open(DIRP "/music-status.tmp", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { write(fd, b, (unsigned long)n); close(fd); chmod(DIRP "/music-status.tmp", 0644); rename(DIRP "/music-status.tmp", DIRP "/music-status"); }
    fd = open(DIRP "/music-log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) { write(fd, b, (unsigned long)n); close(fd); }
}
static void put_music_log(const char* line) {
    int fd = open(DIRP "/music-log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) { write(fd, line, strlen(line)); write(fd, "\n", 1); close(fd); }
}
static int ends_with(const char* s, const char* suf) {
    unsigned long a = strlen(s), b = strlen(suf);
    return a >= b && !strcmp(s + a - b, suf);
}
static int read_small(const char* path, char* out, long n) {
    out[0] = 0;
    int fd = open(path, 0);
    if (fd < 0) return 0;
    long r = read(fd, out, n - 1);
    close(fd);
    if (r <= 0) return 0;
    out[r] = 0;
    return 1;
}
static int exists(const char* path) { int fd = open(path, 0); if (fd < 0) return 0; close(fd); return 1; }

struct SongMeta {
    char title[256], artist[256], album[256], album_artist[256], genre[128];
    char artwork[128];
    int year, track, disc;
    int duration_ms;
};
static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static void pct_dec(const char* in, char* out, long n) {
    long j = 0;
    for (const char* p = in; *p && j < n - 1; p++) {
        if (*p == '%' && p[1] && p[2]) {
            int a = hexval(p[1]), b = hexval(p[2]);
            if (a >= 0 && b >= 0) { out[j++] = (char)(a * 16 + b); p += 2; continue; }
        }
        out[j++] = *p;
    }
    out[j] = 0;
}
static int parse_int(const char* s) {
    int v = 0; int neg = 0;
    if (!s) return 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; }
    return neg ? -v : v;
}
// The host writes nine percent-encoded tab-separated fields, then a newline:
// title artist album album_artist genre year track disc duration_ms
static int read_song_meta(const char* path, struct SongMeta* m) {
    char b[4096];
    if (!read_small(path, b, sizeof b)) return 0;
    char* f[10]; int nf = 0; char* p = b;
    while (nf < 10) {
        f[nf++] = p;
        if (nf == 10) break;
        char* t = strchr(p, '\t');
        if (!t) break;
        *t = 0;
        p = t + 1;
    }
    if (nf < 9) return 0;
    char* nl = strchr(f[nf - 1], '\n'); if (nl) *nl = 0;
    memset(m, 0, sizeof *m);
    pct_dec(f[0], m->title, sizeof m->title);
    pct_dec(f[1], m->artist, sizeof m->artist);
    pct_dec(f[2], m->album, sizeof m->album);
    pct_dec(f[3], m->album_artist, sizeof m->album_artist);
    pct_dec(f[4], m->genre, sizeof m->genre);
    m->year = parse_int(f[5]);
    m->track = parse_int(f[6]);
    m->disc = parse_int(f[7]);
    m->duration_ms = parse_int(f[8]);
    if (nf >= 10) pct_dec(f[9], m->artwork, sizeof m->artwork);
    return 1;
}
// The host's loopback HTTP server (Purplish/server) serves music-work at /music/<name>. itunesstored wants an HTTP
// asset; fall back to the local file when there is no server.
static void* url_for_music(const char* name, const char* file_path) {
    void* c_url = objc_getClass("NSURL");
    char base[200];
    if (read_small(DIRP "/server", base, sizeof base)) {
        for (char* p = base; *p; p++) if (*p == '\n' || *p == '\r') *p = 0;
        if (base[0]) {
            char url[1400];
            snprintf(url, sizeof url, "%s/music/%s", base, name);
            void* u = msg1(c_url, "URLWithString:", mkstr(0, url, 0x08000100));
            if (u) return u;
        }
    }
    return msg1(c_url, "fileURLWithPath:", mkstr(0, file_path, 0x08000100));
}

// Queue one song through StoreServices (the path libipodimport used on iOS 5/6). itunesstored imports the local
// file into the Music library; the Music app then sees it through the normal media-library update path.
static int store_import_song(const char* name) {
    char path[500], meta_path[520];
    snprintf(path, sizeof path, DIRP "/music-work/%s", name);
    snprintf(meta_path, sizeof meta_path, DIRP "/music-work/%s.meta", name);
    struct SongMeta m;
    if (!read_song_meta(meta_path, &m)) { put_music_status("failed", name, "bad metadata"); return 0; }
    if (!mkstr) { put_music_status("failed", name, "CoreFoundation not available"); return 0; }
    void* fw = dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", 1);
    void* ss = dlopen("/System/Library/PrivateFrameworks/StoreServices.framework/StoreServices", 1);
    void* c_md = ss ? objc_getClass("SSDownloadMetadata") : 0;
    void* c_dl = ss ? objc_getClass("SSDownload") : 0;
    void* c_q = ss ? objc_getClass("SSDownloadQueue") : 0;
    void* c_url = fw ? objc_getClass("NSURL") : 0;
    void* c_date = fw ? objc_getClass("NSDate") : 0;
    void* c_num = fw ? objc_getClass("NSNumber") : 0;
    void* c_mdict = fw ? objc_getClass("NSMutableDictionary") : 0;
    if (!c_md || !c_dl || !c_q || !c_url || !c_date || !c_num || !c_mdict) {
        put_music_status("failed", name, "StoreServices not available"); return 0;
    }
    void* pool = msg0(msg0(objc_getClass("NSAutoreleasePool"), "alloc"), "init");
    (void)pool;
    void* dict = msg0(c_mdict, "dictionary");
    void* zero = ((void* (*)(void*, void*, int))objc_msgSend)(c_num, sel_registerName("numberWithInt:"), 0);
    ((void (*)(void*, void*, void*, void*))objc_msgSend)(dict, sel_registerName("setObject:forKey:"),
        zero, mkstr(0, "is-in-queue", 0x08000100));
    void* md = msg1(msg0(c_md, "alloc"), "initWithDictionary:", dict);
    if (!md) { put_music_status("failed", name, "no download metadata"); return 0; }
    void* fileURL = url_for_music(name, path);
    msg1(md, "setCopyright:", mkstr(0, "Added with Purplish", 0x08000100));
    msg1(md, "setPurchaseDate:", msg0(c_date, "date"));
    msg1(md, "setPrimaryAssetURL:", fileURL);
    msg1(md, "setReleaseDate:", msg0(c_date, "date"));
    msg1(md, "setKind:", mkstr(0, "song", 0x08000100));
    msg1(md, "setTitle:", mkstr(0, m.title[0] ? m.title : name, 0x08000100));
    msg1(md, "setArtistName:", mkstr(0, m.artist[0] ? m.artist : "Unknown Artist", 0x08000100));
    msg1(md, "setCollectionName:", mkstr(0, m.album[0] ? m.album : "Unknown Album", 0x08000100));
    msg1(md, "setGenre:", mkstr(0, m.genre, 0x08000100));
    void* dur = ((void* (*)(void*, void*, int))objc_msgSend)(c_num, sel_registerName("numberWithInt:"), m.duration_ms);
    msg1(md, "setDurationInMilliseconds:", dur);
    void* year = ((void* (*)(void*, void*, int))objc_msgSend)(c_num, sel_registerName("numberWithInt:"), m.year);
    msg1(md, "setReleaseYear:", year);
    if (m.artwork[0]) {
        char art_in[520], art_work[520];
        snprintf(art_in, sizeof art_in, DIRP "/music-inbox/%s", m.artwork);
        snprintf(art_work, sizeof art_work, DIRP "/music-work/%s", m.artwork);
        if (exists(art_in)) rename(art_in, art_work);
        if (exists(art_work)) {
            void* artURL = url_for_music(m.artwork, art_work);
            int (*responds)(void*, void*, void*) = (int (*)(void*, void*, void*))objc_msgSend;
            if (responds(md, sel_registerName("respondsToSelector:"), sel_registerName("setFullSizeImageURL:")) & 0xff)
                msg1(md, "setFullSizeImageURL:", artURL);
            if (responds(md, sel_registerName("respondsToSelector:"), sel_registerName("setThumbnailImageURL:")) & 0xff)
                msg1(md, "setThumbnailImageURL:", artURL);
        }
    }
    if (!g_song_queue) {
        void* kinds = msg0(c_q, "mediaDownloadKinds");
        if (!kinds) { put_music_status("failed", name, "no media download kinds"); return 0; }
        g_song_queue = msg1(msg0(c_q, "alloc"), "initWithDownloadKinds:", kinds);
    }
    if (!g_song_queue) { put_music_status("failed", name, "no media download queue"); return 0; }
    void* dl = msg1(msg0(c_dl, "alloc"), "initWithDownloadMetadata:", md);
    if (!dl) { put_music_status("failed", name, "no SSDownload"); return 0; }
    // Match libipodimport's server: let the queue finish the download itself and install a completion block.
    int (*responds)(void*, void*, void*) = (int (*)(void*, void*, void*))objc_msgSend;
    if (responds(g_song_queue, sel_registerName("respondsToSelector:"), sel_registerName("setShouldAutomaticallyFinishDownloads:")) & 0xff)
        ((void (*)(void*, void*, int))objc_msgSend)(g_song_queue, sel_registerName("setShouldAutomaticallyFinishDownloads:"), 1);
    if (responds(dl, sel_registerName("respondsToSelector:"), sel_registerName("setDownloadHandler:completionBlock:")) & 0xff) {
#if defined(__clang__)
        void (^cb)(void) = ^{};
        ((void (*)(void*, void*, void*, void (^)(void)))objc_msgSend)(dl, sel_registerName("setDownloadHandler:completionBlock:"), 0, cb);
#else
        ((void (*)(void*, void*, void*, void*))objc_msgSend)(dl, sel_registerName("setDownloadHandler:completionBlock:"), 0, 0);
#endif
    }
    // One call only: addDownload: can return NO after it has queued the download, and retrying enqueued the same
    // song twice. A real failure is reported; the user can import again.
    int ok = ((int (*)(void*, void*, void*))objc_msgSend)(g_song_queue, sel_registerName("addDownload:"), dl) & 0xff;
    if (!ok) { put_music_status("failed", name, "itunesstored refused the song"); return 0; }
    put_music_status("queued", name, m.title[0] ? m.title : name);
    return 1;
}
static void music_poll(void) {
    DIR* in = opendir(DIRP "/music-inbox");
    if (!in) return;
    char name[256] = "";
    for (struct dirent* e; (e = readdir(in));) {
        if (e->d_name[0] == '.' || strlen(e->d_name) >= sizeof name) continue;
        if (!ends_with(e->d_name, ".mp3") && !ends_with(e->d_name, ".m4a")) continue;
        char meta[400];
        snprintf(meta, sizeof meta, DIRP "/music-inbox/%s.meta", e->d_name);
        if (!exists(meta)) continue;
        snprintf(name, sizeof name, "%s", e->d_name);
        break;
    }
    closedir(in);
    if (!name[0]) return;
    char from[500], to[500], mfrom[520], mto[520];
    snprintf(from, sizeof from, DIRP "/music-inbox/%s", name);
    snprintf(to, sizeof to, DIRP "/music-work/%s", name);
    snprintf(mfrom, sizeof mfrom, DIRP "/music-inbox/%s.meta", name);
    snprintf(mto, sizeof mto, DIRP "/music-work/%s.meta", name);
    if (rename(mfrom, mto) != 0) return;
    if (rename(from, to) != 0) { rename(mto, mfrom); return; }
    put_music_status("importing", name, "queueing");
    store_import_song(name);
}
// One helper per boot. O_EXCL alone has a race: the winner creates the file before writing its pid, and a second
// start could read it empty and take over. Wait for the winner's pid before declaring the file stale.
static int claim_pid(const char* path) {
    for (int attempt = 0; attempt < 20; attempt++) {
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd >= 0) {
            char b[16]; int n = snprintf(b, sizeof b, "%d\n", getpid());
            write(fd, b, (unsigned long)n); close(fd); return 1;
        }
        char b[32] = {0};
        int r = open(path, 0);
        long n = r >= 0 ? read(r, b, sizeof b - 1) : 0;
        if (r >= 0) close(r);
        int pid = 0;
        for (long i = 0; i < n && b[i] >= '0' && b[i] <= '9'; i++) pid = pid * 10 + (b[i] - '0');
        if (pid > 0) {
            if (kill(pid, 0) == 0) return 0;
            unlink(path);
            continue;
        }
        usleep(50000);
    }
    unlink(path);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) return 0;
    char b[16]; int n = snprintf(b, sizeof b, "%d\n", getpid());
    write(fd, b, (unsigned long)n); close(fd);
    return 1;
}

int main(void) {
    mkdir(DIRP, 0755); mkdir(DIRP "/music-inbox", 0777); mkdir(DIRP "/music-work", 0755);
    // One helper per boot (the syslogd wrapper starts it).
    if (!claim_pid(DIRP "/musicimportd.pid")) return 0;
    // iOS 9 arm64: MImport (a tweak inside the Music app) does the import; this helper only keeps the pid
    // file the host's music queue waits for and reports where to import. Do not run the StoreServices poll
    // or the old coordinator here: that path crashes iOS 9's Music/itunesstored.
    if (exists(DIRP "/music-manual")) {
        put_music_status("ready", "", "Open Music, tap the import button (top right) and choose the song in music-inbox");
        for (;;) usleep(1000000);
    }
    void* cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 1);
    mkstr = cf ? dlsym(cf, "CFStringCreateWithCString") : 0;
    music_coord_init();
    for (;;) { music_poll(); usleep(250000); }
}
