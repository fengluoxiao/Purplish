#include "kern/musicimport.h"

#include "kern/guestfs.h"
#include "kern/musicdb.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;

// Collects the human-readable report and copies it into the caller's buffer at the end.
struct Report {
    char* buf;
    size_t cap;
    std::string text;
    Report(char* b, size_t c) : buf(b), cap(c) {}
    ~Report() {
        if (buf && cap) {
            size_t n = std::min(text.size(), cap - 1);
            std::memcpy(buf, text.data(), n);
            buf[n] = 0;
        }
    }
    void line(const std::string& s) { text += s; text += '\n'; }
};

bool read_guest(const char* root, const char* overlay, const std::string& path, std::string& out, int& err) {
    char* buf = nullptr;
    size_t len = 0;
    int e = purplish_fs_read(root, overlay, path.c_str(), 512u << 20, &buf, &len);
    if (e != 0) { err = e; return false; }
    out.assign(buf ? buf : "", len);
    purplish_fs_free(buf);
    return true;
}

bool write_host_file(const fs::path& path, const std::string& data) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(data.data(), (std::streamsize)data.size());
    return (bool)f;
}

bool read_host_file(const fs::path& path, std::string& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

fs::path make_temp_dir() {
    std::error_code ec;
    fs::path base = fs::temp_directory_path(ec);
    if (ec || base.empty()) base = "/tmp";
    std::random_device rd;
    for (int i = 0; i < 100; ++i) {
        char name[64];
        std::snprintf(name, sizeof name, "purplish-music-%08x%08x", (unsigned)rd(), (unsigned)rd());
        fs::path p = base / name;
        if (fs::create_directory(p, ec)) return p;
    }
    return {};
}

std::string hex_name() {
    static std::mt19937_64 rng((uint64_t)std::random_device{}() ^ ((uint64_t)std::time(nullptr) << 32));
    char b[40];
    std::snprintf(b, sizeof b, "%08llX%08llX", (unsigned long long)(rng() & 0xffffffffu),
                  (unsigned long long)(rng() & 0xffffffffu));
    return b;
}

std::string pct_enc(const std::string& s) {
    static const char h[] = "0123456789ABCDEF";
    std::string o;
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')
            o += (char)c;
        else { o += '%'; o += h[c >> 4]; o += h[c & 15]; }
    }
    return o;
}

}  // namespace

extern "C" int purplish_music_queue(const char* root, const char* overlay, const char* os_version,
                                    const PurplishMusicTrack* tracks, int count,
                                    char* report, size_t report_len) {
    (void)os_version;
    Report rep(report, report_len);
    if (!root || !overlay || !tracks || count <= 0) { rep.line("No songs to import."); return -EINVAL; }
    const std::string purplish = "/private/var/mobile/Media/Purplish";
    const std::string inbox = purplish + "/music-inbox";
    std::string pid;
    int e = 0;
    auto helper_running = [&]() -> bool {
        e = 0;
        if (read_guest(root, overlay, purplish + "/appinstalld.pid", pid, e)) return true;
        if (e == ENXIO) return false;
        e = 0;
        return read_guest(root, overlay, purplish + "/musicimportd.pid", pid, e);
    };
    bool helper = helper_running();
    // First boot: the helper may still be starting. Wait a few seconds for its pid file before giving up.
    if (!helper && e != ENXIO) {
        for (int attempt = 0; attempt < 8 && !helper; ++attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            helper = helper_running();
            if (e == ENXIO) break;
        }
    }
    if (!helper) {
        if (e == ENXIO) {
            rep.line("This iOS has not been started yet. Start it, wait for it to finish booting, then import music.");
            return -ENXIO;
        }
        rep.line("The music import helper is not running. Start iOS, wait for it to finish booting, then try again.");
        return -ENOENT;
    }
    for (const std::string& d : {purplish, inbox}) {
        int r = purplish_fs_mkdir(root, overlay, d.c_str());
        if (r != 0 && r != EEXIST) {
            rep.line("Could not create the music inbox: " + std::string(std::strerror(r)));
            return -EIO;
        }
    }
    int queued = 0;
    for (int i = 0; i < count; ++i) {
        const PurplishMusicTrack& t = tracks[i];
        const std::string host = t.host_path ? t.host_path : "";
        const std::string label = (t.title && *t.title) ? t.title : host.empty() ? "file" : fs::path(host).filename().string();
        if (host.empty()) { rep.line("Skipped " + label + ": no file."); continue; }
        std::error_code ec;
        const fs::path hp(host);
        if (!fs::is_regular_file(hp, ec) || ec) { rep.line("Skipped " + label + ": the file is not readable."); continue; }
        std::string ext = hp.extension().string();
        if (!ext.empty() && ext[0] == '.') ext.erase(0, 1);
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        if (ext != "mp3" && ext != "m4a") { rep.line("Skipped " + label + ": only MP3 and M4A files can be added."); continue; }
        const std::string name = hex_name() + "." + ext;
        const std::string sidecar = inbox + "/" + name + ".meta";
        // Album artwork: copy the host image (if any) before the song. The helper reads its name from the sidecar's
        // tenth field and gives the URL to StoreServices, which keeps it with the imported track.
        std::string art_name;
        const std::string art_host = t.artwork_path ? t.artwork_path : "";
        if (!art_host.empty()) {
            std::error_code aec;
            const fs::path ap(art_host);
            if (fs::is_regular_file(ap, aec) && !aec) {
                std::string aext = ap.extension().string();
                if (!aext.empty() && aext[0] == '.') aext.erase(0, 1);
                std::transform(aext.begin(), aext.end(), aext.begin(), [](unsigned char c) { return (char)std::tolower(c); });
                if (aext != "jpg" && aext != "jpeg" && aext != "png") aext = "img";
                const std::string an = name + ".art." + aext;
                const std::string apart = inbox + "/." + an + ".part";
                int ar = purplish_fs_import(root, overlay, art_host.c_str(), apart.c_str());
                if (ar == 0) {
                    ar = purplish_fs_move(root, overlay, apart.c_str(), (inbox + "/" + an).c_str());
                    if (ar != 0) purplish_fs_remove(root, overlay, apart.c_str());
                }
                if (ar == 0) art_name = an;
            }
        }
        std::string meta = pct_enc(t.title ? t.title : "") + "\t" + pct_enc(t.artist ? t.artist : "") + "\t" +
                           pct_enc(t.album ? t.album : "") + "\t" + pct_enc(t.album_artist ? t.album_artist : "") + "\t" +
                           pct_enc(t.genre ? t.genre : "") + "\t" + std::to_string(t.year) + "\t" +
                           std::to_string(t.track) + "\t" + std::to_string(t.disc) + "\t" +
                           std::to_string(t.duration_ms) + "\t" + pct_enc(art_name) + "\n";
        int r = purplish_fs_write(root, overlay, sidecar.c_str(), meta.data(), meta.size());
        if (r != 0) {
            if (!art_name.empty()) purplish_fs_remove(root, overlay, (inbox + "/" + art_name).c_str());
            rep.line("Skipped " + label + ": " + std::string(std::strerror(r)));
            continue;
        }
        const std::string guest = inbox + "/" + name;
        // Copy to a dot-name first and rename it into place: the guest helper only picks up final names, so it can
        // never see a half-copied song.
        const std::string part = inbox + "/." + name + ".part";
        r = purplish_fs_import(root, overlay, host.c_str(), part.c_str());
        if (r == 0) {
            r = purplish_fs_move(root, overlay, part.c_str(), guest.c_str());
            if (r != 0) purplish_fs_remove(root, overlay, part.c_str());
        }
        if (r != 0) {
            purplish_fs_remove(root, overlay, sidecar.c_str());
            if (!art_name.empty()) purplish_fs_remove(root, overlay, (inbox + "/" + art_name).c_str());
            rep.line("Skipped " + label + ": " + std::string(std::strerror(r)));
            continue;
        }
        queued++;
    }
    if (queued == 0) { rep.line("No songs were queued."); return 0; }
    rep.line("Queued " + std::to_string(queued) + (queued == 1 ? " song" : " songs") +
             " for the Music app. Open Music in a few seconds.");
    return queued;
}

extern "C" int purplish_music_status(const char* root, const char* overlay, char* out, size_t out_len) {
    if (!out || out_len == 0) return EINVAL;
    out[0] = 0;
    std::string s;
    int e = 0;
    if (!read_guest(root, overlay, "/private/var/mobile/Media/Purplish/music-status", s, e)) return e;
    size_t n = std::min(s.size(), out_len - 1);
    std::memcpy(out, s.data(), n);
    out[n] = 0;
    return 0;
}

extern "C" int purplish_music_import(const char* root, const char* overlay, const char* os_version,
                                     const PurplishMusicTrack* tracks, int count,
                                     char* report, size_t report_len) {
    Report rep(report, report_len);
    if (!root || !overlay || !tracks || count <= 0) {
        rep.line("No songs to import.");
        return -EINVAL;
    }
    const int major = os_version ? std::atoi(os_version) : 0;

    // iOS 1.x keeps the same tree under root's home; iOS 2-4 under mobile's. iOS 5+ always has it under mobile.
    const std::string homes[2] = {"/private/var/mobile/Media", "/private/var/root/Media"};
    std::string home, db_guest, db_bytes;
    int last_err = ENOENT;
    for (const std::string& h : homes) {
        std::string p = h + "/iTunes_Control/iTunes/MediaLibrary.sqlitedb";
        int e = 0;
        if (read_guest(root, overlay, p, db_bytes, e)) {
            home = h;
            db_guest = p;
            break;
        }
        last_err = e;
    }
    if (home.empty()) {
        if (last_err == ENXIO) {
            rep.line("This iOS has not been started yet. Start it once, turn it off, then import music.");
            return -ENXIO;
        }
        if (last_err == EFBIG) {
            rep.line("The music library is too large to import into.");
            return -EFBIG;
        }
        if (major > 0 && major < 5) {
            rep.line("iOS " + std::string(os_version) +
                     " keeps its music in iTunesDB. Adding music to the built-in player on iOS 1-4 is not supported yet.");
            return -ENOTSUP;
        }
        rep.line("This iOS has no music library yet. Start it, open the Music app once, turn it off, then import again.");
        return -ENOENT;
    }

    fs::path tmp = make_temp_dir();
    if (tmp.empty()) {
        rep.line("Could not make a temporary folder on the host.");
        return -EIO;
    }
    struct Cleanup {
        fs::path p;
        ~Cleanup() {
            std::error_code ec;
            fs::remove_all(p, ec);
        }
    } cleanup{tmp};

    const fs::path tmp_db = tmp / "MediaLibrary.sqlitedb";
    if (!write_host_file(tmp_db, db_bytes)) {
        rep.line("Could not write a temporary copy of the music library.");
        return -EIO;
    }
    // Carry any WAL/journal along, so the copy includes rows the guest committed but had not checkpointed.
    struct Sidecar {
        std::string suffix, bytes;
    };
    std::vector<Sidecar> sidecars;
    for (const char* suffix : {"-wal", "-journal"}) {
        std::string side;
        int e = 0;
        if (read_guest(root, overlay, db_guest + suffix, side, e)) {
            if (write_host_file(tmp / (std::string("MediaLibrary.sqlitedb") + suffix), side))
                sidecars.push_back({suffix, std::move(side)});
        }
    }

    const std::string f00 = home + "/iTunes_Control/Music/F00";
    std::vector<kern::musicdb::Track> metas;
    std::vector<std::string> copied;
    for (int i = 0; i < count; ++i) {
        const PurplishMusicTrack& t = tracks[i];
        const std::string host = t.host_path ? t.host_path : "";
        const std::string label = (t.title && *t.title) ? t.title
                                  : host.empty() ? "file" : fs::path(host).filename().string();
        if (host.empty()) {
            rep.line("Skipped " + label + ": no file.");
            continue;
        }
        std::error_code host_ec;
        const fs::path host_path(host);
        if (!fs::is_regular_file(host_path, host_ec) || host_ec) {
            rep.line("Skipped " + label + ": the file is not readable.");
            continue;
        }
        const uintmax_t host_size = fs::file_size(host_path, host_ec);
        if (host_ec) {
            rep.line("Skipped " + label + ": the file is not readable.");
            continue;
        }
        std::string ext = fs::path(host).extension().string();
        if (!ext.empty() && ext[0] == '.') ext.erase(0, 1);
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        if (ext != "mp3" && ext != "m4a") {
            rep.line("Skipped " + label + ": only MP3 and M4A files can be added.");
            continue;
        }
        int e = purplish_fs_mkdir(root, overlay, f00.c_str());
        if (e != 0 && e != EEXIST) {
            rep.line("Skipped " + label + ": the Music folder is not there yet (start iOS and open Music once).");
            continue;
        }
        const std::string name = hex_name() + "." + ext;
        const std::string guest = f00 + "/" + name;
        e = purplish_fs_import(root, overlay, host.c_str(), guest.c_str());
        if (e != 0) {
            rep.line("Skipped " + label + ": " + std::string(std::strerror(e)));
            continue;
        }
        copied.push_back(guest);

        kern::musicdb::Track m;
        m.title = t.title ? t.title : "";
        m.artist = t.artist ? t.artist : "";
        m.album = t.album ? t.album : "";
        m.album_artist = t.album_artist ? t.album_artist : "";
        m.genre = t.genre ? t.genre : "";
        m.year = t.year;
        m.track = t.track;
        m.track_count = t.track_count;
        m.disc = t.disc;
        m.disc_count = t.disc_count;
        m.duration_ms = t.duration_ms;
        m.location = "F00/" + name;
        m.extension = ext;
        m.file_size = (long long)host_size;
        metas.push_back(std::move(m));
    }

    auto undo_files = [&] {
        for (const std::string& p : copied) purplish_fs_remove(root, overlay, p.c_str());
    };
    if (metas.empty()) {
        rep.line("No songs were added.");
        return 0;
    }

    std::string error;
    if (!kern::musicdb::import_tracks(tmp_db.string(), metas, error)) {
        rep.line("Could not update the music library: " + error);
        undo_files();
        return -EIO;
    }
    std::string new_db;
    if (!read_host_file(tmp_db, new_db) || new_db.empty()) {
        rep.line("Could not read the updated music library.");
        undo_files();
        return -EIO;
    }

    // The new file is a single self-contained database. Drop the old sidecars first; on failure put the original
    // database (and its sidecars) back and undo the copied audio files.
    for (const char* suffix : {"-wal", "-shm", "-journal"})
        purplish_fs_remove(root, overlay, (db_guest + suffix).c_str());
    int e = purplish_fs_write(root, overlay, db_guest.c_str(), new_db.data(), new_db.size());
    if (e != 0) {
        int r = purplish_fs_write(root, overlay, db_guest.c_str(), db_bytes.data(), db_bytes.size());
        for (const Sidecar& s : sidecars) {
            if (r == 0) r = purplish_fs_write(root, overlay, (db_guest + s.suffix).c_str(), s.bytes.data(), s.bytes.size());
        }
        rep.line(std::string("Could not save the music library: ") + std::strerror(e) +
                 (r ? " (and restoring the old library failed)" : ""));
        undo_files();
        return -EIO;
    }

    rep.line("Added " + std::to_string(metas.size()) + (metas.size() == 1 ? " song." : " songs."));
    return (int)metas.size();
}
