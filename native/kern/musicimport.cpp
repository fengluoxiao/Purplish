#include "kern/musicimport.h"

#include "kern/guestfs.h"
#include "kern/musicdb.h"

#include <sqlite3.h>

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

// Size of one file in a guest directory, read without opening the file itself (the copy can be large).
bool guest_file_size(const char* root, const char* overlay, const std::string& dir, const std::string& name, uint64_t& size) {
    char* buf = nullptr;
    size_t len = 0;
    if (purplish_fs_list(root, overlay, dir.c_str(), &buf, &len) != 0) return false;
    bool found = false;
    size_t pos = 0;
    while (pos < len) {
        const char* rec = buf + pos;
        const size_t rlen = std::strlen(rec);
        if (rlen) {
            const std::string s(rec, rlen);
            std::vector<std::string> f;
            size_t start = 0;
            while (f.size() < 5) {
                const size_t t = s.find('\t', start);
                if (t == std::string::npos) { f.push_back(s.substr(start)); break; }
                f.push_back(s.substr(start, t - start));
                start = t + 1;
            }
            if (f.size() >= 5 && f[4] == name) {
                size = std::strtoull(f[1].c_str(), nullptr, 10);
                found = true;
                break;
            }
        }
        pos += rlen + 1;
    }
    purplish_fs_free(buf);
    return found;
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

static int music_queue_store(const char* root, const char* overlay, const char* os_version,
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

// The iOS 7-10 daemon imports tracks through its own ML3ImportSession when MLMediaLibraryService is asked to
// performImport:fromSource:5. We keep the direct database rows (so titles and artwork are immediately visible) and
// also stage an insert_track operation per song. The import session matches our item_store.sync_id (= item_pid) and
// updates the existing row, then _recoverExistingAsset:forTrackId: checks /var/mobile/Media/<location> and calls
// populateLocationPropertiesWithPath: on the track. That is the step that makes the file playable.
static std::string xml_escape(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    for (unsigned char c : s) {
        switch (c) {
            case '&': o += "&amp;"; break;
            case '<': o += "&lt;"; break;
            case '>': o += "&gt;"; break;
            case '"': o += "&quot;"; break;
            case '\'': o += "&apos;"; break;
            default: o += (char)c; break;
        }
    }
    return o;
}

static std::string sync_track_xml(const kern::musicdb::Track& t, const kern::musicdb::ImportedTrack& imp) {
    std::string x;
    auto key = [&](const char* k) { x += "<key>"; x += k; x += "</key>"; };
    auto str = [&](const char* k, const std::string& v) {
        if (v.empty()) return;
        key(k); x += "<string>"; x += xml_escape(v); x += "</string>\n";
    };
    auto num = [&](const char* k, long long v) {
        key(k); x += "<integer>"; x += std::to_string(v); x += "</integer>\n";
    };
    auto real = [&](const char* k, double v) {
        key(k); x += "<real>"; x += std::to_string(v); x += "</real>\n";
    };
    auto boolean = [&](const char* k, bool v) {
        key(k); x += v ? "<true/>\n" : "<false/>\n";
    };
    std::string format;
    long long codec = 0;
    if (t.extension == "mp3") { format = "MP3"; codec = 0x2e6d7033LL; }
    else if (t.extension == "m4a" || t.extension == "m4b") { format = "m4a"; codec = 0x6d703461LL; }

    x += "<dict>\n";
    key("operation"); x += "<string>insert_track</string>\n";
    key("pid"); x += "<integer>"; x += std::to_string(imp.item_pid); x += "</integer>\n";
    key("location"); x += "<string>"; x += xml_escape("iTunes_Control/Music/" + t.location); x += "</string>\n";
    key("file_size"); x += "<integer>"; x += std::to_string(t.file_size); x += "</integer>\n";

    key("item"); x += "<dict>\n";
    str("title", t.title);
    str("artist", t.artist);
    str("album", t.album);
    str("genre", t.genre);
    str("album_artist", t.album_artist);
    str("sort_name", t.title);
    str("sort_artist", t.artist);
    str("sort_album", t.album);
    str("sort_album_artist", t.album_artist);
    num("track_number", t.track);
    num("track_count", t.track_count);
    num("disc_number", t.disc);
    num("disc_count", t.disc_count);
    num("total_time_ms", t.duration_ms);
    num("year", t.year);
    boolean("is_song", true);
    boolean("is_compilation", false);
    boolean("remember_bookmark", false);
    boolean("exclude_from_shuffle", false);
    boolean("show_composer", false);
    num("content_rating", 0);
    real("relative_volume", 0.0);
    real("start_time_ms", 0.0);
    real("stop_time_ms", 0.0);
    if (!format.empty()) {
        str("format", format);
        num("codec_type", codec);
        num("codec_subtype", 0);
        num("data_kind", 0);
        boolean("has_video", false);
    }
    if (imp.artwork_cache_id > 0) num("artwork_cache_id", imp.artwork_cache_id);
    x += "</dict>\n";

    key("item_stats"); x += "<dict>\n";
    boolean("has_been_played", false);
    num("play_count_user", 0);
    num("play_count_recent", 0);
    num("skip_count_user", 0);
    num("skip_count_recent", 0);
    num("bookmark_time_ms", 0);
    num("user_rating", 0);
    x += "</dict>\n";

    key("avformat_info"); x += "<dict>\n";
    num("audio_format", t.audio_format);
    num("bit_rate", t.bit_rate);
    real("sample_rate", (double)t.sample_rate);
    num("duration", t.duration_frames);
    num("gapless_heuristic_info", t.gapless_heuristic);
    num("gapless_encoding_delay", t.gapless_delay);
    num("gapless_encoding_drain", t.gapless_drain);
    num("gapless_last_frame_resynch", t.gapless_resynch);
    num("volume_normalization_energy", 0);
    x += "</dict>\n";

    x += "</dict>\n";
    return x;
}

static bool write_sync_plist(const char* root, const char* overlay, const std::string& home,
                             const std::vector<kern::musicdb::Track>& metas,
                             const std::vector<kern::musicdb::ImportedTrack>& imported,
                             std::string& error) {
    if (metas.size() != imported.size()) {
        error = "the music import returned an unexpected track count";
        return false;
    }
    std::string xml;
    xml += "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    xml += "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n";
    xml += "<plist version=\"1.0\">\n<dict>\n<key>operations</key>\n<array>\n";
    for (size_t i = 0; i < metas.size(); ++i) xml += sync_track_xml(metas[i], imported[i]);
    xml += "</array>\n</dict>\n</plist>\n";

    const std::string sync = home + "/iTunes_Control/Sync";
    const std::string media = sync + "/Media";
    purplish_fs_mkdir(root, overlay, sync.c_str());
    purplish_fs_mkdir(root, overlay, media.c_str());
    const std::string path = media + "/Sync_00000000.plist";
    int e = purplish_fs_write(root, overlay, path.c_str(), xml.data(), xml.size());
    if (e != 0) {
        error = std::strerror(e);
        return false;
    }
    return true;
}

static int music_import_common(const char* root, const char* overlay, const char* os_version,
                               const PurplishMusicTrack* tracks, int count,
                               char* report, size_t report_len, bool hot) {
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
            rep.line(hot ? "The Music library is not ready yet. Open Music once, then try again."
                         : "This iOS has not been started yet. Start it once, turn it off, then import music.");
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
        rep.line(hot ? "This iOS has no music library yet. Open Music once, then try again."
                     : "This iOS has no music library yet. Start it, open the Music app once, turn it off, then import again.");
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
    const std::string purplish = home + "/Purplish";
    const std::string staging = purplish + "/music-work";
    std::vector<kern::musicdb::Track> metas;
    std::vector<std::string> copied;
    std::vector<std::pair<std::string, std::string>> moves;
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
        const std::string dir = hot ? staging : f00;
        int e = purplish_fs_mkdir(root, overlay, dir.c_str());
        if (e != 0 && e != EEXIST) {
            rep.line("Skipped " + label + ": the " + (hot ? "staging" : "Music") + " folder is not ready.");
            continue;
        }
        const std::string name = hex_name() + "." + ext;
        const std::string final_guest = f00 + "/" + name;
        const std::string guest = (hot ? staging : f00) + "/" + name;
        e = purplish_fs_import(root, overlay, host.c_str(), guest.c_str());
        if (e != 0) {
            rep.line("Skipped " + label + ": " + std::string(std::strerror(e)));
            continue;
        }
        uint64_t guest_size = 0;
        if (!guest_file_size(root, overlay, dir, name, guest_size) || guest_size != (uint64_t)host_size) {
            rep.line("Skipped " + label + ": the copied audio is incomplete (" + std::to_string((unsigned long long)guest_size) +
                     " of " + std::to_string((unsigned long long)host_size) + " bytes).");
            purplish_fs_remove(root, overlay, guest.c_str());
            continue;
        }
        copied.push_back(guest);
        if (hot) moves.push_back({guest, final_guest});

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
        m.audio_format = t.audio_format;
        m.sample_rate = t.sample_rate;
        m.bit_rate = t.bit_rate;
        m.duration_frames = t.duration_frames;
        m.gapless_heuristic = t.gapless_heuristic;
        m.gapless_delay = t.gapless_delay;
        m.gapless_drain = t.gapless_drain;
        m.gapless_resynch = t.gapless_resynch;
        m.location = "F00/" + name;
        m.extension = ext;
        m.file_size = (long long)host_size;
        m.artwork_path = t.artwork_path ? t.artwork_path : "";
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
    std::vector<kern::musicdb::ArtworkCopy> artwork_copies;
    std::vector<kern::musicdb::ImportedTrack> imported;
    if (!kern::musicdb::import_tracks(tmp_db.string(), metas, error, &artwork_copies, &imported)) {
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

    // The database rows point at the artwork originals. For a running import, stage the JPEGs and let the guest
    // helper move them into the rootfs Artwork directory (the guest Vfs then sees the new directory entries).
    int artwork_failed = 0;
    const std::string artwork_root = home + "/iTunes_Control/iTunes/Artwork";
    const std::string originals = artwork_root + "/Originals";
    int art_stage_index = 0;
    for (const kern::musicdb::ArtworkCopy& a : artwork_copies) {
        if (a.host_path.empty() || a.relative_path.size() < 4) continue;
        std::error_code aec;
        if (!fs::is_regular_file(a.host_path, aec) || aec) { artwork_failed++; continue; }
        // iOS 9's ML3Artwork appends ".jpeg" to artwork.relative_path when opening the original/cache files.
        // Keep the database relative_path extensionless and write the actual image as <relative_path>.jpeg.
        const std::string dest = originals + "/" + a.relative_path + ".jpeg";
        std::string copy_to = dest;
        if (hot) {
            copy_to = staging + "/artwork-" + std::to_string(art_stage_index++);
        } else {
            const std::string sub = originals + "/" + a.relative_path.substr(0, 2);
            bool dirs_ok = true;
            for (const std::string& d : {artwork_root, originals, sub}) {
                int r = purplish_fs_mkdir(root, overlay, d.c_str());
                if (r != 0 && r != EEXIST) { dirs_ok = false; break; }
            }
            if (!dirs_ok) { artwork_failed++; continue; }
        }
        if (purplish_fs_import(root, overlay, a.host_path.c_str(), copy_to.c_str()) != 0) { artwork_failed++; continue; }
        const uintmax_t art_host_size = fs::file_size(a.host_path, aec);
        const size_t copy_slash = copy_to.rfind('/');
        uint64_t art_guest_size = 0;
        if (aec || copy_slash == std::string::npos ||
            !guest_file_size(root, overlay, copy_to.substr(0, copy_slash), copy_to.substr(copy_slash + 1), art_guest_size) ||
            art_guest_size != (uint64_t)art_host_size) {
            artwork_failed++;
            purplish_fs_remove(root, overlay, copy_to.c_str());
            continue;
        }
        if (hot) moves.push_back({copy_to, dest});
    }

    // The helper reads this manifest after the host signals done: it moves the staged audio/artwork into the final
    // directories with guest syscalls, so the running guest's Vfs sees the new entries before medialibraryd starts.
    if (hot && !moves.empty()) {
        const std::string manifest = purplish + "/music-moves";
        std::string body;
        for (const auto& m : moves) body += m.first + "\t" + m.second + "\n";
        int me = purplish_fs_write(root, overlay, manifest.c_str(), body.data(), body.size());
        if (me != 0) {
            artwork_failed++;
            rep.line("Could not write the file move manifest: " + std::string(std::strerror(me)));
        }
    }

    // The direct database rows make the songs visible, but medialibraryd owns the final asset location and playback
    // metadata. For a running import, stage an iTunes-sync insert_track plist and let the daemon's own
    // ML3ImportSession update the existing rows (matched by item_store.sync_id = item_pid) and recover the asset
    // with populateLocationPropertiesWithPath:.
    if (hot) {
        std::string sync_error;
        if (!write_sync_plist(root, overlay, home, metas, imported, sync_error))
            rep.line("Could not write the Music import operation: " + sync_error);
    }

    rep.line("Added " + std::to_string(metas.size()) + (metas.size() == 1 ? " song." : " songs."));
    if (artwork_failed) rep.line("Some album covers could not be copied.");
    return (int)metas.size();
}

static std::string trim_ws(std::string s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    const size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static bool helper_pid_now(const char* root, const char* overlay, std::string& pid) {
    const std::string purplish = "/private/var/mobile/Media/Purplish";
    int e = 0;
    if (read_guest(root, overlay, purplish + "/appinstalld.pid", pid, e)) {
        pid = trim_ws(pid);
        return !pid.empty();
    }
    if (e == ENXIO) return false;
    e = 0;
    if (read_guest(root, overlay, purplish + "/musicimportd.pid", pid, e)) {
        pid = trim_ws(pid);
        return !pid.empty();
    }
    return false;
}

static bool write_guest_atomic(const char* root, const char* overlay, const std::string& path, const std::string& body) {
    const std::string tmp = path + ".tmp";
    int e = purplish_fs_write(root, overlay, tmp.c_str(), body.data(), body.size());
    if (e != 0) return false;
    e = purplish_fs_move(root, overlay, tmp.c_str(), path.c_str());
    if (e != 0) purplish_fs_remove(root, overlay, tmp.c_str());
    return e == 0;
}

// iOS 7-10 hot import: the music-only helper stops medialibraryd and Music, then the host writes the library with
// the same importer the offline path uses. The helper restarts medialibraryd after the host signals completion. The
// songs are in "My Music" as soon as Music is reopened; no iOS restart and no StoreServices download are involved.
static int music_queue_direct(const char* root, const char* overlay, const char* os_version,
                              const PurplishMusicTrack* tracks, int count,
                              char* report, size_t report_len) {
    Report rep(report, report_len);
    int valid = 0;
    for (int i = 0; i < count; ++i) {
        const PurplishMusicTrack& t = tracks[i];
        const std::string host = t.host_path ? t.host_path : "";
        if (host.empty()) continue;
        std::error_code ec;
        if (!fs::is_regular_file(host, ec) || ec) continue;
        std::string ext = fs::path(host).extension().string();
        if (!ext.empty() && ext[0] == '.') ext.erase(0, 1);
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        if (ext == "mp3" || ext == "m4a") valid++;
    }
    if (valid == 0) { rep.line("No songs were added."); return 0; }

    std::string pid;
    bool helper = helper_pid_now(root, overlay, pid);
    if (!helper) {
        for (int attempt = 0; attempt < 8 && !helper; ++attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            helper = helper_pid_now(root, overlay, pid);
        }
    }
    if (!helper) {
        rep.line("The music import helper is not running. Start iOS, wait for it to finish booting, then try again.");
        return -ENOENT;
    }
    const std::string purplish = "/private/var/mobile/Media/Purplish";
    bool helper_ready = false;
    for (int attempt = 0; attempt < 150 && !helper_ready; ++attempt) {
        std::string r;
        int e = 0;
        if (read_guest(root, overlay, purplish + "/music-helper-ready", r, e) && trim_ws(r) == pid) helper_ready = true;
        if (!helper_ready) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!helper_ready) {
        rep.line("The music helper is still starting. Wait a few seconds and try again.");
        return -EAGAIN;
    }

    const std::string music_dir = "/private/var/mobile/Media/iTunes_Control/Music";
    const std::string f00 = music_dir + "/F00";
    for (const std::string& d : {music_dir, f00}) {
        int r = purplish_fs_mkdir(root, overlay, d.c_str());
        if (r != 0 && r != EEXIST) {
            rep.line("The Music folder is not ready yet. Open Music once, then try again.");
            return -EIO;
        }
    }

    const std::string request = purplish + "/music-import-request";
    const std::string ready = purplish + "/music-import-ready";
    const std::string done = purplish + "/music-import-done";
    const std::string errorf = purplish + "/music-import-error";
    const std::string status = purplish + "/music-status";
    const std::string moves_file = purplish + "/music-moves";
    const std::string sync_status_file = purplish + "/music-sync-status";
    for (const std::string& p : {request, ready, done, errorf, status, moves_file, sync_status_file}) purplish_fs_remove(root, overlay, p.c_str());

    const std::string id = hex_name();
    if (!write_guest_atomic(root, overlay, request, id + "\n")) {
        rep.line("Could not start the music import.");
        return -EIO;
    }

    bool ready_ok = false, error_ok = false;
    for (int attempt = 0; attempt < 200; ++attempt) {
        std::string s;
        int e = 0;
        if (read_guest(root, overlay, ready, s, e) && trim_ws(s) == id) { ready_ok = true; break; }
        e = 0;
        if (read_guest(root, overlay, errorf, s, e) && trim_ws(s) == id) { error_ok = true; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!ready_ok) {
        purplish_fs_remove(root, overlay, request.c_str());
        rep.line(error_ok ? "The music helper could not stop the Music library service."
                          : "The music helper did not prepare the Music library in time.");
        return -EIO;
    }

    char imp[8192] = {0};
    const int added = music_import_common(root, overlay, os_version, tracks, count, imp, sizeof imp, true);
    rep.text += imp;

    write_guest_atomic(root, overlay, done, id + "\n");

    bool helper_done = false;
    const std::string done_prefix = "done\t" + id + "\t";
    const std::string fail_prefix = "failed\t" + id + "\t";
    for (int attempt = 0; attempt < 200; ++attempt) {   // artwork generation plus a short system-import head start
        std::string s;
        int e = 0;
        if (read_guest(root, overlay, status, s, e) &&
            (s.rfind(done_prefix, 0) == 0 || s.rfind(fail_prefix, 0) == 0)) {
            helper_done = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    for (const std::string& p : {request, ready, done, errorf}) purplish_fs_remove(root, overlay, p.c_str());
    if (helper_done) {
        std::string ss;
        int se = 0;
        for (int attempt = 0; attempt < 20; ++attempt) {
            if (read_guest(root, overlay, sync_status_file, ss, se)) {
                std::string t = trim_ws(ss);
                if (!t.empty() && t.rfind("started", 0) != 0) break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (read_guest(root, overlay, sync_status_file, ss, se)) {
            std::string t = trim_ws(ss);
            if (!t.empty()) {
                for (char& c : t) if (c == '\t') c = ' ';
                rep.line("System import: " + t);
            }
        }
    }
    if (added > 0) rep.line("Reopen Music to see the songs.");
    if (!helper_done) rep.line("The music helper did not report completion; reopen Music to check.");
    return added;
}

extern "C" int purplish_music_import(const char* root, const char* overlay, const char* os_version,
                                     const PurplishMusicTrack* tracks, int count,
                                     char* report, size_t report_len) {
    return music_import_common(root, overlay, os_version, tracks, count, report, report_len, false);
}

extern "C" int purplish_music_queue(const char* root, const char* overlay, const char* os_version,
                                    const PurplishMusicTrack* tracks, int count,
                                    char* report, size_t report_len) {
    const int major = os_version ? std::atoi(os_version) : 0;
    // iOS 5 and later: queue the songs through StoreServices and let itunesstored/the system Music importer write
    // the library. Direct MediaLibrary.sqlitedb writes are not an official import path and the daemon later clears
    // the location; keep the direct path only for the old iPod-library versions.
    if (major >= 5) return music_queue_store(root, overlay, os_version, tracks, count, report, report_len);
    return music_queue_direct(root, overlay, os_version, tracks, count, report, report_len);
}

// Read-only summary of the running library, for the Import Music result: the count and the newest items with their
// in_my_library / item_store state. This tells the user (and the next bug report) whether StoreServices inserted the
// song at all and whether iOS marked it as part of the library.
extern "C" int purplish_music_summary(const char* root, const char* overlay, char* out, size_t out_len) {
    if (!out || out_len == 0 || !root || !overlay) return EINVAL;
    out[0] = 0;
    const std::string db_guest = "/private/var/mobile/Media/iTunes_Control/iTunes/MediaLibrary.sqlitedb";
    std::string db_bytes;
    int e = 0;
    if (!read_guest(root, overlay, db_guest, db_bytes, e)) return e ? e : -ENOENT;
    const fs::path tmp = make_temp_dir();
    if (tmp.empty()) return -EIO;
    struct Cleanup {
        fs::path p;
        ~Cleanup() { std::error_code ec; fs::remove_all(p, ec); }
    } cleanup{tmp};
    if (!write_host_file(tmp / "MediaLibrary.sqlitedb", db_bytes)) return -EIO;
    for (const char* suffix : {"-wal", "-journal"}) {
        std::string side;
        int se = 0;
        if (read_guest(root, overlay, db_guest + suffix, side, se))
            write_host_file(tmp / (std::string("MediaLibrary.sqlitedb") + suffix), side);
    }
    sqlite3* db = nullptr;
    if (sqlite3_open_v2((tmp / "MediaLibrary.sqlitedb").string().c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return -EIO;
    }
    auto scalar = [&](const char* sql) -> long long {
        sqlite3_stmt* st = nullptr;
        long long v = -1;
        if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
            if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
            sqlite3_finalize(st);
        }
        return v;
    };
    auto file_state = [&](const std::string& path) -> int {
        char* b = nullptr;
        size_t l = 0;
        int fe = purplish_fs_read(root, overlay, path.c_str(), 1, &b, &l);
        if (b) purplish_fs_free(b);
        if (fe == 0 || fe == EFBIG) return 1;   // exists (possibly larger than one byte)
        if (fe == ENOENT) return 0;
        return -1;
    };
    sqlite3_stmt* probe = nullptr;
    const bool have_flags = sqlite3_prepare_v2(db, "SELECT in_my_library, remote_location_id FROM item LIMIT 0", -1, &probe, nullptr) == SQLITE_OK;
    if (probe) sqlite3_finalize(probe);
    const long long items = scalar("SELECT count(*) FROM item");
    const long long in_library = have_flags ? scalar("SELECT count(*) FROM item WHERE in_my_library=1") : -1;
    const long long store_rows = scalar("SELECT count(*) FROM item_store");
    const long long playback_rows = scalar("SELECT count(*) FROM item_playback");
    const long long artwork_rows = scalar("SELECT count(*) FROM artwork");
    const long long artwork_token_rows = scalar("SELECT count(*) FROM artwork_token");
    const long long best_art_rows = scalar("SELECT count(*) FROM best_artwork_token");
    std::string s = "Library: " + std::to_string(items) + " items";
    if (have_flags) s += ", " + std::to_string(in_library) + " in My Music";
    s += ", " + (store_rows >= 0 ? std::to_string(store_rows) : std::string("no")) + " item_store rows, " +
         (playback_rows >= 0 ? std::to_string(playback_rows) : std::string("no")) + " item_playback rows, " +
         (artwork_rows >= 0 ? std::to_string(artwork_rows) : std::string("no")) + " artwork rows, " +
         (artwork_token_rows >= 0 ? std::to_string(artwork_token_rows) : std::string("no")) + " artwork_token rows, " +
         (best_art_rows >= 0 ? std::to_string(best_art_rows) : std::string("no")) + " best_artwork rows.";
    sqlite3_stmt* st = nullptr;
    const char* q = "SELECT e.title, i.in_my_library, i.remote_location_id, "
                    "(SELECT count(*) FROM item_store s WHERE s.item_pid=i.item_pid), e.location_kind_id, "
                    "(SELECT audio_format FROM item_playback p WHERE p.item_pid=i.item_pid), "
                    "(SELECT duration FROM item_playback p WHERE p.item_pid=i.item_pid), "
                    "(IFNULL((SELECT b.path FROM base_location b WHERE b.base_location_id=i.base_location_id), '') || '/' || e.location), e.file_size, "
                    "length(e.integrity), (SELECT bit_rate FROM item_playback p WHERE p.item_pid=i.item_pid), "
                    "(SELECT sample_rate FROM item_playback p WHERE p.item_pid=i.item_pid) "
                    "FROM item i JOIN item_extra e ON e.item_pid=i.item_pid "
                    "ORDER BY i.date_added DESC LIMIT 3";
    if (have_flags && sqlite3_prepare_v2(db, q, -1, &st, nullptr) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* title = sqlite3_column_text(st, 0);
            std::string t = title ? (const char*)title : "";
            for (char& c : t) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
            s += " Newest: " + t + " (in_my_library=" + std::to_string((int)sqlite3_column_int64(st, 1)) +
                 ", remote=" + std::to_string((long long)sqlite3_column_int64(st, 2)) +
                 ", store_rows=" + std::to_string((long long)sqlite3_column_int64(st, 3)) +
                 ", kind=" + std::to_string((int)sqlite3_column_int64(st, 4)) +
                 ", audio_format=" + (sqlite3_column_type(st, 5) == SQLITE_NULL ? std::string("none") : std::to_string((int)sqlite3_column_int64(st, 5))) +
                 ", duration=" + (sqlite3_column_type(st, 6) == SQLITE_NULL ? std::string("none") : std::to_string((long long)sqlite3_column_int64(st, 6))) + ").";
            const unsigned char* loc = sqlite3_column_text(st, 7);
            const std::string location = loc ? (const char*)loc : "";
            const long long expected_size = sqlite3_column_int64(st, 8);
            const long long integrity_len = sqlite3_column_int64(st, 9);
            const long long bit_rate = sqlite3_column_type(st, 10) == SQLITE_NULL ? -1 : sqlite3_column_int64(st, 10);
            const long long sample_rate = sqlite3_column_type(st, 11) == SQLITE_NULL ? -1 : (long long)sqlite3_column_double(st, 11);
            std::string audio_state = "location empty";
            if (!location.empty()) {
                const std::string full = "/private/var/mobile/Media/" + location;
                const size_t slash = full.rfind('/');
                uint64_t gsize = 0;
                if (slash == std::string::npos ||
                    !guest_file_size(root, overlay, full.substr(0, slash), full.substr(slash + 1), gsize)) {
                    audio_state = "missing";
                } else if (expected_size > 0 && gsize != (uint64_t)expected_size) {
                    audio_state = "size mismatch " + std::to_string((unsigned long long)gsize) + "/" +
                                  std::to_string(expected_size);
                } else {
                    audio_state = "present";
                }
            }
            s += " [audio: " + audio_state + "]";
            s += " [bit_rate=" + (bit_rate < 0 ? std::string("none") : std::to_string(bit_rate)) +
                 ", sample_rate=" + (sample_rate < 0 ? std::string("none") : std::to_string(sample_rate)) +
                 ", integrity=" + std::to_string(integrity_len) + "]";
        }
        sqlite3_finalize(st);
    } else {
        st = nullptr;
        const char* q2 = "SELECT e.title FROM item i JOIN item_extra e ON e.item_pid=i.item_pid ORDER BY i.rowid DESC LIMIT 3";
        if (sqlite3_prepare_v2(db, q2, -1, &st, nullptr) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                const unsigned char* title = sqlite3_column_text(st, 0);
                std::string t = title ? (const char*)title : "";
                for (char& c : t) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
                s += " Newest: " + t + ".";
            }
            sqlite3_finalize(st);
        }
    }
    int art_total = 0, art_present = 0;
    sqlite3_stmt* ast = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT relative_path FROM artwork", -1, &ast, nullptr) == SQLITE_OK) {
        while (sqlite3_step(ast) == SQLITE_ROW) {
            const unsigned char* rel = sqlite3_column_text(ast, 0);
            if (!rel || !*rel) continue;
            art_total++;
            const std::string p = "/private/var/mobile/Media/iTunes_Control/iTunes/Artwork/Originals/" +
                                  std::string((const char*)rel) + ".jpeg";
            if (file_state(p) == 1) art_present++;
        }
        sqlite3_finalize(ast);
    }
    if (art_total > 0) s += " Artwork originals: " + std::to_string(art_present) + "/" + std::to_string(art_total) + " present (.jpeg).";
    sqlite3_close(db);
    const size_t n = std::min(s.size(), out_len - 1);
    std::memcpy(out, s.data(), n);
    out[n] = 0;
    return 0;
}
