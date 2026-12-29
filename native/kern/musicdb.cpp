#include "kern/musicdb.h"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace kern { namespace musicdb {
namespace {

struct Value {
    enum Kind { Int, Real, Text, Blob } kind = Int;
    long long i = 0;
    double r = 0;
    std::string s;
    static Value integer(long long v) { Value x; x.kind = Int; x.i = v; return x; }
    static Value real(double v) { Value x; x.kind = Real; x.r = v; return x; }
    static Value text(std::string v) { Value x; x.kind = Text; x.s = std::move(v); return x; }
    static Value blob(std::string v) { Value x; x.kind = Blob; x.s = std::move(v); return x; }
};

struct Column {
    std::string name, type;
    bool notnull = false, has_default = false, pk = false;
};

std::string lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// item_extra.location_kind_id values the Music library uses on iOS 9 (chapter 06 of the rustunes notes):
// ALAC 26, AAC 12, MPEG audio 42, AIFF 44, WAV 45, FLAC 0.
int location_kind_for_audio(int audio_format, const std::string& ext) {
    if (audio_format == 601) return 26;
    if (audio_format == 502 || audio_format == 508 || audio_format == 509 || audio_format == 1001) return 12;
    if (audio_format == 301 || audio_format == 302 || audio_format == 303) return 42;
    if (audio_format == 602) return 0;
    if (audio_format == 701) return ext == "aiff" || ext == "aif" ? 44 : 45;
    if (ext == "mp3") return 42;
    if (ext == "m4a" || ext == "m4b") return 12;
    return 0;
}

std::string quote(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"') out += "\"\"";
        else out += c;
    }
    out += "\"";
    return out;
}

uint32_t rotl32(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

// SHA-1 of the artwork token: the Music library names an original by the hash split as "xx/<38 hex>".
std::string sha1_hex(const std::string& s) {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    std::string msg = s;
    const uint64_t bitlen = (uint64_t)msg.size() * 8;
    msg.push_back((char)0x80);
    while (msg.size() % 64 != 56) msg.push_back(0);
    for (int i = 7; i >= 0; --i) msg.push_back((char)((bitlen >> (i * 8)) & 0xFF));
    for (size_t off = 0; off < msg.size(); off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = ((uint32_t)(uint8_t)msg[off + i * 4] << 24) |
                   ((uint32_t)(uint8_t)msg[off + i * 4 + 1] << 16) |
                   ((uint32_t)(uint8_t)msg[off + i * 4 + 2] << 8) |
                   (uint32_t)(uint8_t)msg[off + i * 4 + 3];
        }
        for (int i = 16; i < 80; ++i) w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
            uint32_t temp = rotl32(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rotl32(b, 30); b = a; a = temp;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    char out[41];
    for (int i = 0; i < 5; ++i) std::snprintf(out + i * 8, 9, "%08x", h[i]);
    out[40] = 0;
    return std::string(out, 40);
}

std::string artwork_relative_path(const std::string& token) {
    const std::string h = sha1_hex(token);
    return h.substr(0, 2) + "/" + h.substr(2);
}

std::vector<Column> columns(sqlite3* db, const std::string& table) {
    std::vector<Column> out;
    std::string sql = "PRAGMA table_info(" + quote(table) + ")";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return out;
    while (sqlite3_step(st) == SQLITE_ROW) {
        Column c;
        const unsigned char* n = sqlite3_column_text(st, 1);
        const unsigned char* t = sqlite3_column_text(st, 2);
        c.name = n ? (const char*)n : "";
        c.type = t ? (const char*)t : "";
        c.notnull = sqlite3_column_int(st, 3) != 0;
        c.has_default = sqlite3_column_type(st, 4) != SQLITE_NULL;
        c.pk = sqlite3_column_int(st, 5) != 0;
        out.push_back(c);
    }
    sqlite3_finalize(st);
    return out;
}

bool has_column(const std::vector<Column>& cols, const char* name) {
    for (const Column& c : cols)
        if (c.name == name) return true;
    return false;
}

bool table_exists(sqlite3* db, const std::string& table) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM sqlite_master WHERE type IN ('table','view') AND name=?1", -1, &st, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(st, 1, table.c_str(), -1, SQLITE_TRANSIENT);
    bool found = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return found;
}

// Inserts one row, filling the columns this importer knows and letting every other nullable/defaulted column take
// its default. Unknown NOT NULL columns without a default get the type's empty value, so a newer iOS schema with
// extra columns still accepts the row.
bool insert_row(sqlite3* db, const std::string& table, const std::vector<Column>& cols,
                const std::map<std::string, Value>& known, std::string& error, bool replace = false) {
    std::vector<std::pair<Column, Value>> use;
    for (const Column& c : cols) {
        auto it = known.find(c.name);
        if (it != known.end()) {
            use.push_back({c, it->second});
            continue;
        }
        if (c.pk && c.type.find("INT") != std::string::npos) continue;   // INTEGER PRIMARY KEY assigns itself
        if (!c.notnull || c.has_default) continue;
        std::string t = c.type;
        for (char& ch : t) ch = (char)std::toupper((unsigned char)ch);
        Value v;
        if (t.find("INT") != std::string::npos || t.find("REAL") != std::string::npos ||
            t.find("FLOA") != std::string::npos || t.find("DOUB") != std::string::npos ||
            t.find("NUM") != std::string::npos || t.find("BOOL") != std::string::npos)
            v = Value::integer(0);
        else if (t.find("BLOB") != std::string::npos)
            v = Value::blob(std::string());
        else
            v = Value::text(std::string());
        use.push_back({c, v});
    }
    if (use.empty()) return true;

    std::string sql = (replace ? "INSERT OR REPLACE INTO " : "INSERT INTO ") + quote(table) + " (";
    for (size_t i = 0; i < use.size(); ++i) {
        if (i) sql += ",";
        sql += quote(use[i].first.name);
    }
    sql += ") VALUES (";
    for (size_t i = 0; i < use.size(); ++i) {
        if (i) sql += ",";
        sql += "?";
    }
    sql += ")";

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
        error = table + ": " + sqlite3_errmsg(db);
        return false;
    }
    for (size_t i = 0; i < use.size(); ++i) {
        int p = (int)i + 1;
        const Value& v = use[i].second;
        int rc = SQLITE_OK;
        switch (v.kind) {
            case Value::Int: rc = sqlite3_bind_int64(st, p, v.i); break;
            case Value::Real: rc = sqlite3_bind_double(st, p, v.r); break;
            case Value::Text: rc = sqlite3_bind_text(st, p, v.s.c_str(), (int)v.s.size(), SQLITE_TRANSIENT); break;
            case Value::Blob: rc = sqlite3_bind_blob(st, p, v.s.data(), (int)v.s.size(), SQLITE_TRANSIENT); break;
        }
        if (rc != SQLITE_OK) {
            error = table + ": " + sqlite3_errmsg(db);
            sqlite3_finalize(st);
            return false;
        }
    }
    int rc = sqlite3_step(st);
    if (rc != SQLITE_DONE) {
        error = table + ": " + sqlite3_errmsg(db);
        sqlite3_finalize(st);
        return false;
    }
    sqlite3_finalize(st);
    return true;
}

struct NamedTable {
    std::string table, id_col, name_col;
    bool exists = false;
    std::vector<Column> cols;
    std::map<std::string, long long> ids;
    std::set<long long> used;
};

bool load_named(sqlite3* db, NamedTable& t, std::string& error) {
    t.exists = table_exists(db, t.table);
    if (!t.exists) return true;
    t.cols = columns(db, t.table);
    std::string sql = "SELECT " + quote(t.id_col) + "," + quote(t.name_col) + " FROM " + quote(t.table);
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
        error = t.table + ": " + sqlite3_errmsg(db);
        return false;
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
        long long id = sqlite3_column_int64(st, 0);
        const unsigned char* n = sqlite3_column_text(st, 1);
        std::string name = n ? (const char*)n : "";
        t.used.insert(id);
        if (!t.ids.count(name)) t.ids[name] = id;
    }
    sqlite3_finalize(st);
    return true;
}

std::set<long long> load_ids(sqlite3* db, const std::string& table, const std::string& id_col) {
    std::set<long long> out;
    std::string sql = "SELECT " + quote(id_col) + " FROM " + quote(table);
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) out.insert(sqlite3_column_int64(st, 0));
    }
    if (st) sqlite3_finalize(st);
    return out;
}

long long next_id(std::set<long long>& used) {
    static std::mt19937_64 rng((uint64_t)std::random_device{}() ^ ((uint64_t)std::time(nullptr) << 32));
    for (;;) {
        long long v = (long long)(rng() & ((1ULL << 62) - 1));
        if (v > 0 && used.insert(v).second) return v;
    }
}

struct SortMap {
    sqlite3* db = nullptr;
    bool exists = false;
    std::vector<Column> cols;
    std::map<std::string, long long> orders;
    long long next_order = 1;
};

bool load_sort_map(sqlite3* db, SortMap& sm, std::string& error) {
    sm.db = db;
    sm.exists = table_exists(db, "sort_map");
    if (!sm.exists) return true;
    sm.cols = columns(db, "sort_map");
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT name,name_order FROM sort_map", -1, &st, nullptr) != SQLITE_OK) {
        error = std::string("sort_map: ") + sqlite3_errmsg(db);
        return false;
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char* n = sqlite3_column_text(st, 0);
        if (!n) continue;
        long long order = sqlite3_column_int64(st, 1);
        sm.orders[(const char*)n] = order;
        if (order >= sm.next_order) sm.next_order = order + 1;
    }
    sqlite3_finalize(st);
    return true;
}

long long sort_order(SortMap& sm, const std::string& name, std::string& error) {
    if (!sm.exists || name.empty()) return 0;
    auto it = sm.orders.find(name);
    if (it != sm.orders.end()) return it->second;
    long long order = sm.next_order++;
    std::map<std::string, Value> v;
    v["name"] = Value::text(name);
    v["name_order"] = Value::integer(order);
    v["name_section"] = Value::integer(0);
    v["sort_key"] = Value::blob(lower(name));
    if (!insert_row(sm.db, "sort_map", sm.cols, v, error)) return -1;
    sm.orders[name] = order;
    return order;
}

// The phone stores one base_location row per Music subfolder: (id, "iTunes_Control/Music/F00").
// item_extra.location is the file name only. find_or_create_base_location mirrors that.
bool find_or_create_base_location(sqlite3* db, std::vector<Column>& cols, const std::string& folder,
                                  long long& out, std::string& error) {
    out = 0;
    if (!table_exists(db, "base_location")) return true;
    if (cols.empty()) cols = columns(db, "base_location");
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT base_location_id FROM base_location WHERE path=?", -1, &st, nullptr) != SQLITE_OK) {
        error = std::string("base_location: ") + sqlite3_errmsg(db);
        return false;
    }
    sqlite3_bind_text(st, 1, folder.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_ROW) {
        out = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        return true;
    }
    sqlite3_finalize(st);
    long long next = 0;
    if (sqlite3_prepare_v2(db, "SELECT COALESCE(MAX(base_location_id), -1) + 1 FROM base_location", -1, &st, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) next = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    std::map<std::string, Value> v;
    v["base_location_id"] = Value::integer(next);
    v["path"] = Value::text(folder);
    if (!insert_row(db, "base_location", cols, v, error)) return false;
    out = next;
    return true;
}

// Older Purplish builds stored item_extra.location as "F00/name" and pointed base_location at the parent (or an
// empty row). Canonicalize those rows to base_location "iTunes_Control/Music/F00" + location "name".
bool repair_legacy_locations(sqlite3* db, std::vector<Column>& base_cols, std::string& error) {
    if (!table_exists(db, "base_location")) return true;
    base_cols = columns(db, "base_location");
    sqlite3_stmt* st = nullptr;
    const char* q = "SELECT i.item_pid, e.location FROM item i JOIN item_extra e ON e.item_pid=i.item_pid "
                    "WHERE e.location LIKE '%/%'";
    if (sqlite3_prepare_v2(db, q, -1, &st, nullptr) != SQLITE_OK) {
        error = std::string("item_extra: ") + sqlite3_errmsg(db);
        return false;
    }
    std::vector<std::pair<long long, std::string>> rows;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char* loc = sqlite3_column_text(st, 1);
        if (loc && *loc) rows.push_back({sqlite3_column_int64(st, 0), (const char*)loc});
    }
    sqlite3_finalize(st);
    for (const auto& r : rows) {
        const std::string& loc = r.second;
        const size_t slash = loc.rfind('/');
        if (slash == std::string::npos || slash + 1 >= loc.size()) continue;
        std::string dir = loc.substr(0, slash);
        std::string file = loc.substr(slash + 1);
        std::string folder = dir;
        if (folder.rfind("iTunes_Control/Music/", 0) != 0) folder = "iTunes_Control/Music/" + folder;
        long long id = 0;
        if (!find_or_create_base_location(db, base_cols, folder, id, error)) return false;
        std::string usql = "UPDATE item_extra SET location=" + quote(file) + " WHERE item_pid=" + std::to_string(r.first);
        if (sqlite3_exec(db, usql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
            error = std::string("item_extra: ") + sqlite3_errmsg(db);
            return false;
        }
        std::string isql = "UPDATE item SET base_location_id=" + std::to_string(id) + " WHERE item_pid=" + std::to_string(r.first);
        if (sqlite3_exec(db, isql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
            error = std::string("item: ") + sqlite3_errmsg(db);
            return false;
        }
    }
    // Tracks with a bare filename but no folder (a partially completed import) go into F00, the only folder this
    // importer creates.
    const char* q2 = "SELECT i.item_pid, e.location FROM item i JOIN item_extra e ON e.item_pid=i.item_pid "
                     "WHERE i.base_location_id=0 AND e.location<>'' AND e.location NOT LIKE '%/%'";
    if (sqlite3_prepare_v2(db, q2, -1, &st, nullptr) == SQLITE_OK) {
        rows.clear();
        while (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* loc = sqlite3_column_text(st, 1);
            if (loc && *loc) rows.push_back({sqlite3_column_int64(st, 0), (const char*)loc});
        }
        sqlite3_finalize(st);
        long long id = 0;
        if (!rows.empty() && !find_or_create_base_location(db, base_cols, "iTunes_Control/Music/F00", id, error)) return false;
        for (const auto& r : rows) {
            std::string isql = "UPDATE item SET base_location_id=" + std::to_string(id) + " WHERE item_pid=" + std::to_string(r.first);
            if (sqlite3_exec(db, isql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
                error = std::string("item: ") + sqlite3_errmsg(db);
                return false;
            }
        }
    }
    return true;
}

}  // namespace

bool import_tracks(const std::string& db_path, const std::vector<Track>& tracks, std::string& error,
                   std::vector<ArtworkCopy>* artwork_out, std::vector<ImportedTrack>* imported) {
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(db_path.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
        error = db ? sqlite3_errmsg(db) : "cannot open the music library";
        if (db) sqlite3_close(db);
        return false;
    }
    struct Closer {
        sqlite3* db;
        ~Closer() { sqlite3_close(db); }
    } closer{db};

    sqlite3_busy_timeout(db, 5000);
    // Work on a single self-contained file: the copy may carry a WAL from the guest.
    sqlite3_exec(db, "PRAGMA journal_mode=DELETE", nullptr, nullptr, nullptr);

    if (!table_exists(db, "item") || !table_exists(db, "item_extra")) {
        error = "this iOS has no MediaLibrary music database yet";
        return false;
    }
    std::vector<Column> item_cols = columns(db, "item");
    std::vector<Column> extra_cols = columns(db, "item_extra");
    if (!has_column(item_cols, "item_pid") || !has_column(extra_cols, "item_pid") ||
        !has_column(extra_cols, "title") || !has_column(extra_cols, "location")) {
        error = "this iOS's music database has an unknown layout";
        return false;
    }

    std::vector<Column> stats_cols;
    bool stats_exists = table_exists(db, "item_stats");
    if (stats_exists) stats_cols = columns(db, "item_stats");
    std::vector<Column> search_cols;
    bool search_exists = table_exists(db, "item_search");
    if (search_exists) search_cols = columns(db, "item_search");
    std::vector<Column> playback_cols;
    const bool playback_exists = table_exists(db, "item_playback");
    if (playback_exists) playback_cols = columns(db, "item_playback");
    std::vector<Column> store_cols;
    const bool store_exists = table_exists(db, "item_store");
    if (store_exists) store_cols = columns(db, "item_store");
    std::vector<Column> art_cols, art_token_cols, best_art_cols;
    const bool art_exists = table_exists(db, "artwork");
    const bool art_token_exists = table_exists(db, "artwork_token");
    const bool best_art_exists = table_exists(db, "best_artwork_token");
    if (art_exists) art_cols = columns(db, "artwork");
    if (art_token_exists) art_token_cols = columns(db, "artwork_token");
    if (best_art_exists) best_art_cols = columns(db, "best_artwork_token");

    NamedTable artists, album_artists, albums, genres;
    artists.table = "item_artist"; artists.id_col = "item_artist_pid"; artists.name_col = "item_artist";
    album_artists.table = "album_artist"; album_artists.id_col = "album_artist_pid"; album_artists.name_col = "album_artist";
    albums.table = "album"; albums.id_col = "album_pid"; albums.name_col = "album";
    genres.table = "genre"; genres.id_col = "genre_id"; genres.name_col = "genre";
    if (!load_named(db, artists, error) || !load_named(db, album_artists, error) ||
        !load_named(db, albums, error) || !load_named(db, genres, error))
        return false;

    SortMap sort_map;
    if (!load_sort_map(db, sort_map, error)) return false;

    std::vector<Column> base_cols;
    if (!repair_legacy_locations(db, base_cols, error)) return false;

    std::set<long long> item_pids = load_ids(db, "item", "item_pid");
    const long long now = (long long)std::time(nullptr) - 978307200;

    auto ensure_named = [&](NamedTable& nt, const std::string& name, long long& out,
                            const std::function<void(std::map<std::string, Value>&)>& fill) -> bool {
        out = 0;
        if (!nt.exists) return true;
        auto it = nt.ids.find(name);
        if (it != nt.ids.end()) {
            out = it->second;
            return true;
        }
        long long id = next_id(nt.used);
        std::map<std::string, Value> v;
        v[nt.id_col] = Value::integer(id);
        v[nt.name_col] = Value::text(name);
        fill(v);
        if (!insert_row(db, nt.table, nt.cols, v, error)) return false;
        nt.ids[name] = id;
        out = id;
        return true;
    };

        long long next_art = 100;
    if (art_exists || art_token_exists) {
        sqlite3_stmt* st = nullptr;
        const char* qs[] = {
            "SELECT artwork_token FROM artwork WHERE artwork_source_type=300",
            "SELECT artwork_token FROM artwork_token WHERE artwork_source_type=300"
        };
        for (const char* q : qs) {
            if (sqlite3_prepare_v2(db, q, -1, &st, nullptr) != SQLITE_OK) continue;
            while (sqlite3_step(st) == SQLITE_ROW) {
                const unsigned char* t = sqlite3_column_text(st, 0);
                if (!t) continue;
                char* end = nullptr;
                const unsigned long long v = std::strtoull((const char*)t, &end, 10);
                if (end && *end == 0 && v > 0 && v <= 0xffffffffULL && (long long)v >= next_art) next_art = (long long)v + 1;
            }
            sqlite3_finalize(st);
            st = nullptr;
        }
    }

    auto add_item_store = [&](long long ipid) -> bool {
        if (!store_exists) return true;
        std::map<std::string, Value> sv;
        sv["item_pid"] = Value::integer(ipid);
        sv["sync_id"] = Value::integer(ipid);
        sv["sync_in_my_library"] = Value::integer(1);
        sv["sync_redownload_params"] = Value::text("local");
        sv["cloud_in_my_library"] = Value::integer(0);
        sv["playback_endpoint_type"] = Value::integer(0);
        if (!insert_row(db, "item_store", store_cols, sv, error)) return false;
        // The item_store triggers set these on iOS 9; write them explicitly for schemas without the trigger.
        if (has_column(item_cols, "in_my_library")) {
            if (sqlite3_exec(db, ("UPDATE item SET in_my_library=1 WHERE item_pid=" + std::to_string(ipid)).c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
                error = sqlite3_errmsg(db);
                return false;
            }
        }
        if (has_column(item_cols, "remote_location_id")) {
            if (sqlite3_exec(db, ("UPDATE item SET remote_location_id=10 WHERE item_pid=" + std::to_string(ipid)).c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
                error = sqlite3_errmsg(db);
                return false;
            }
        }
        return true;
    };

    auto add_item_playback = [&](long long ipid, const Track& t) -> bool {
        if (!playback_exists) return true;
        std::map<std::string, Value> pv;
        pv["item_pid"] = Value::integer(ipid);
        pv["audio_format"] = Value::integer(t.audio_format);
        pv["bit_rate"] = Value::integer(t.bit_rate);
        pv["sample_rate"] = Value::real(t.sample_rate > 0 ? (double)t.sample_rate : 44100.0);
        pv["duration"] = Value::integer(t.duration_frames);
        pv["data_kind"] = Value::integer(0);
        pv["codec_subtype"] = Value::integer(0);
        pv["has_video"] = Value::integer(0);
        if (t.extension == "mp3") {
            pv["format"] = Value::text("MP3");
            pv["codec_type"] = Value::integer(0x2e6d7033LL);
        } else if (t.extension == "m4a" || t.extension == "m4b") {
            pv["format"] = Value::text("m4a");
            pv["codec_type"] = Value::integer(0x6d703461LL);
        }
        pv["gapless_heuristic_info"] = Value::integer(t.gapless_heuristic);
        pv["gapless_encoding_delay"] = Value::integer(t.gapless_delay);
        pv["gapless_encoding_drain"] = Value::integer(t.gapless_drain);
        pv["gapless_last_frame_resynch"] = Value::integer(t.gapless_resynch);
        pv["volume_normalization_energy"] = Value::integer(0);
        pv["relative_volume"] = Value::real(0.0);
        pv["start_time_ms"] = Value::real(0.0);
        pv["stop_time_ms"] = Value::real(0.0);
        pv["progression_direction"] = Value::integer(0);
        return insert_row(db, "item_playback", playback_cols, pv, error);
    };

    auto add_artwork = [&](long long ipid, long long album_pid, const std::string& host_path,
                           long long* track_id_out, long long* album_id_out) -> bool {
        if (track_id_out) *track_id_out = 0;
        if (album_id_out) *album_id_out = 0;
        if (host_path.empty() || !art_exists || !art_token_exists) return true;
        if (next_art <= 0 || next_art > 0xffffffffLL) next_art = 100;
        const long long track_id = next_art++;
        long long album_id = next_art++;
        if (album_id > 0xffffffffLL) {
            next_art = 100;
            album_id = next_art++;
        }
        const std::string track_token = std::to_string(track_id);
        const std::string album_token = std::to_string(album_id);
        if (track_id_out) *track_id_out = track_id;
        if (album_id_out) *album_id_out = album_id;
        const std::string track_rel = artwork_relative_path(track_token);
        const std::string album_rel = artwork_relative_path(album_token);
        std::map<std::string, Value> av;
        av["artwork_token"] = Value::text(track_token);
        av["artwork_source_type"] = Value::integer(300);
        av["relative_path"] = Value::text(track_rel);
        av["artwork_type"] = Value::integer(1);
        if (!insert_row(db, "artwork", art_cols, av, error, true)) return false;
        av["artwork_token"] = Value::text(album_token);
        av["relative_path"] = Value::text(album_rel);
        av["artwork_type"] = Value::integer(6);
        if (!insert_row(db, "artwork", art_cols, av, error, true)) return false;
        std::map<std::string, Value> tv;
        tv["artwork_token"] = Value::text(track_token);
        tv["artwork_source_type"] = Value::integer(300);
        tv["artwork_type"] = Value::integer(1);
        tv["entity_pid"] = Value::integer(ipid);
        tv["entity_type"] = Value::integer(0);
        if (!insert_row(db, "artwork_token", art_token_cols, tv, error, true)) return false;
        tv["artwork_token"] = Value::text(album_token);
        tv["artwork_type"] = Value::integer(6);
        tv["entity_pid"] = Value::integer(album_pid);
        tv["entity_type"] = Value::integer(4);
        if (!insert_row(db, "artwork_token", art_token_cols, tv, error, true)) return false;
        if (best_art_exists) {
            std::map<std::string, Value> bv;
            bv["entity_pid"] = Value::integer(ipid);
            bv["entity_type"] = Value::integer(0);
            bv["artwork_type"] = Value::integer(1);
            bv["available_artwork_token"] = Value::text(track_token);
            bv["fetchable_artwork_token"] = Value::text(track_token);
            bv["fetchable_artwork_source_type"] = Value::integer(300);
            if (!insert_row(db, "best_artwork_token", best_art_cols, bv, error, true)) return false;
            bv["entity_pid"] = Value::integer(album_pid);
            bv["entity_type"] = Value::integer(4);
            bv["artwork_type"] = Value::integer(6);
            bv["available_artwork_token"] = Value::text(album_token);
            bv["fetchable_artwork_token"] = Value::text(album_token);
            if (!insert_row(db, "best_artwork_token", best_art_cols, bv, error, true)) return false;
        }
        if (artwork_out) {
            artwork_out->push_back({host_path, track_rel});
            artwork_out->push_back({host_path, album_rel});
        }
        return true;
    };

    bool ok = true;
    std::vector<ImportedTrack> imported_out;

    if (sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK) {
        error = sqlite3_errmsg(db);
        return false;
    }

    // Existing local items written before item_store existed are not in "My Music" (in_my_library = 0). Add the
    // local-sync store row so iOS 9's trigger marks them as library items, and give them the audio side row too.
    if (store_exists && has_column(item_cols, "in_my_library") && has_column(item_cols, "remote_location_id")) {
        sqlite3_stmt* st = nullptr;
        const char* q = "SELECT i.item_pid FROM item i JOIN item_extra e ON e.item_pid=i.item_pid "
                        "LEFT JOIN item_store s ON s.item_pid=i.item_pid "
                        "WHERE s.item_pid IS NULL AND i.media_type=8 AND e.location<>'' AND i.remote_location_id=0 AND i.in_my_library=0";
        if (sqlite3_prepare_v2(db, q, -1, &st, nullptr) == SQLITE_OK) {
            std::vector<long long> ids;
            while (sqlite3_step(st) == SQLITE_ROW) ids.push_back(sqlite3_column_int64(st, 0));
            sqlite3_finalize(st);
            for (long long id : ids) {
                if (!add_item_store(id)) { ok = false; break; }
            }
        }
    }
    if (ok && playback_exists) {
        sqlite3_stmt* st = nullptr;
        const char* q = "SELECT i.item_pid, e.location FROM item i JOIN item_extra e ON e.item_pid=i.item_pid "
                        "LEFT JOIN item_playback p ON p.item_pid=i.item_pid "
                        "WHERE p.item_pid IS NULL AND i.media_type=8 AND e.location<>''";
        if (sqlite3_prepare_v2(db, q, -1, &st, nullptr) == SQLITE_OK) {
            std::vector<std::pair<long long, std::string>> rows;
            while (sqlite3_step(st) == SQLITE_ROW) {
                const unsigned char* loc = sqlite3_column_text(st, 1);
                rows.push_back({sqlite3_column_int64(st, 0), loc ? (const char*)loc : ""});
            }
            sqlite3_finalize(st);
            for (const auto& r : rows) {
                std::string ext;
                const size_t dot = r.second.rfind('.');
                if (dot != std::string::npos) ext = lower(r.second.substr(dot + 1));
                Track def;
                def.extension = ext;
                def.sample_rate = 44100;
                if (!add_item_playback(r.first, def)) { ok = false; break; }
            }
        }
    }


    // New names take the next sort_map orders. Give them alphabetical ones so a fresh library lists in order.
    std::vector<Track> ordered = tracks;
    std::stable_sort(ordered.begin(), ordered.end(), [](const Track& a, const Track& b) {
        const std::string at = lower(a.title), bt = lower(b.title);
        if (at != bt) return at < bt;
        const std::string aa = lower(a.artist), ba = lower(b.artist);
        if (aa != ba) return aa < ba;
        return lower(a.album) < lower(b.album);
    });

    for (const Track& t : ordered) {
        const std::string title = t.title.empty() ? "Unknown Title" : t.title;
        const std::string artist = t.artist.empty() ? "Unknown Artist" : t.artist;
        const std::string album = t.album.empty() ? "Unknown Album" : t.album;
        const std::string album_artist = t.album_artist.empty() ? artist : t.album_artist;
        const std::string genre = t.genre.empty() ? "Unknown Genre" : t.genre;
        const long long ipid = next_id(item_pids);

        long long base_id = 0;
        std::string db_location = t.location;
        if (!base_cols.empty()) {
            const size_t slash = t.location.rfind('/');
            const std::string dir = slash == std::string::npos ? "" : t.location.substr(0, slash);
            const std::string file = slash == std::string::npos ? t.location : t.location.substr(slash + 1);
            std::string folder = "iTunes_Control/Music";
            if (!dir.empty()) folder += "/" + dir;
            if (!find_or_create_base_location(db, base_cols, folder, base_id, error)) { ok = false; break; }
            db_location = file;
        }

        long long artist_pid = 0, album_artist_pid = 0, album_pid = 0, genre_id = 0;
        if (!ensure_named(artists, artist, artist_pid, [&](std::map<std::string, Value>& v) {
                v["sort_item_artist"] = Value::text(artist);
                v["series_name"] = Value::text("");
                v["grouping_key"] = Value::text(lower(artist));
                v["cloud_status"] = Value::integer(0);
                v["representative_item_pid"] = Value::integer(ipid);
            })) { ok = false; break; }
        if (!ensure_named(album_artists, album_artist, album_artist_pid, [&](std::map<std::string, Value>& v) {
                v["sort_album_artist"] = Value::text(album_artist);
                v["grouping_key"] = Value::text(lower(album_artist));
                v["cloud_status"] = Value::integer(0);
                v["artwork_cache_id"] = Value::integer(0);
                v["representative_item_pid"] = Value::integer(ipid);
            })) { ok = false; break; }
        if (!ensure_named(albums, album, album_pid, [&](std::map<std::string, Value>& v) {
                v["sort_album"] = Value::text(album);
                v["album_artist_pid"] = Value::integer(album_artist_pid);
                v["representative_item_pid"] = Value::integer(ipid);
                v["grouping_key"] = Value::text(lower(album));
                v["cloud_status"] = Value::integer(0);
                v["artwork_cache_id"] = Value::integer(0);
                v["user_rating"] = Value::integer(0);
                v["all_compilations"] = Value::integer(0);
            })) { ok = false; break; }
        if (!genre.empty() && !ensure_named(genres, genre, genre_id, [&](std::map<std::string, Value>& v) {
                v["grouping_key"] = Value::text(lower(genre));
                v["cloud_status"] = Value::integer(0);
                v["representative_item_pid"] = Value::integer(ipid);
            })) { ok = false; break; }

        long long o_title = sort_order(sort_map, title, error);
        long long o_artist = sort_order(sort_map, artist, error);
        long long o_album = sort_order(sort_map, album, error);
        long long o_album_artist = sort_order(sort_map, album_artist, error);
        long long o_genre = genre.empty() ? 0 : sort_order(sort_map, genre, error);
        if (o_title < 0 || o_artist < 0 || o_album < 0 || o_album_artist < 0 || o_genre < 0) { ok = false; break; }

        std::map<std::string, Value> iv;
        iv["item_pid"] = Value::integer(ipid);
        iv["media_type"] = Value::integer(8);
        iv["title_order"] = Value::integer(o_title);
        iv["title_order_section"] = Value::integer(0);
        iv["item_artist_pid"] = Value::integer(artist_pid);
        iv["item_artist_order"] = Value::integer(o_artist);
        iv["item_artist_order_section"] = Value::integer(0);
        iv["series_name_order"] = Value::integer(0);
        iv["series_name_order_section"] = Value::integer(0);
        iv["album_pid"] = Value::integer(album_pid);
        iv["album_order"] = Value::integer(o_album);
        iv["album_order_section"] = Value::integer(0);
        iv["album_artist_pid"] = Value::integer(album_artist_pid);
        iv["album_artist_order"] = Value::integer(o_album_artist);
        iv["album_artist_order_section"] = Value::integer(0);
        iv["composer_pid"] = Value::integer(0);
        iv["composer_order"] = Value::integer(0);
        iv["composer_order_section"] = Value::integer(0);
        iv["genre_id"] = Value::integer(genre_id);
        iv["genre_order"] = Value::integer(o_genre);
        iv["genre_order_section"] = Value::integer(0);
        iv["disc_number"] = Value::integer(t.disc > 0 ? t.disc : 1);
        iv["track_number"] = Value::integer(t.track > 0 ? t.track : 1);
        iv["location_kind_id"] = Value::integer(1);
        iv["store_link_id"] = Value::integer(0);
        iv["category_id"] = Value::integer(0);
        iv["base_location_id"] = Value::integer(base_id);
        iv["exclude_from_shuffle"] = Value::integer(0);
        iv["date_added"] = Value::integer(now);
        iv["date_downloaded"] = Value::integer(now);
        iv["date_modified"] = Value::integer(now);
        if (!insert_row(db, "item", item_cols, iv, error)) { ok = false; break; }

        long long ext = 0;
        if (t.extension == "mp3") ext = 3;
        else if (t.extension == "m4a" || t.extension == "m4b") ext = 2;

        std::map<std::string, Value> ev;
        ev["item_pid"] = Value::integer(ipid);
        ev["title"] = Value::text(title);
        ev["sort_title"] = Value::text(title);
        ev["disc_count"] = Value::integer(t.disc_count > 0 ? t.disc_count : 1);
        ev["track_count"] = Value::integer(t.track_count > 0 ? t.track_count : 1);
        ev["artwork_cache_id"] = Value::integer(0);
        ev["location_type"] = Value::integer(0);
        ev["location"] = Value::text(db_location);
        ev["location_kind_id"] = Value::integer(location_kind_for_audio(t.audio_format, t.extension));
        ev["extension"] = Value::integer(ext);
        ev["date_created"] = Value::integer(now);
        ev["file_size"] = Value::integer(t.file_size);
        ev["file_creator"] = Value::integer(0);
        ev["file_type"] = Value::integer(0);
        ev["num_dir_levels_file"] = Value::integer(2);
        ev["num_dir_levels_lib"] = Value::integer(2);
        ev["media_kind"] = Value::integer(1);
        ev["date_modified"] = Value::integer(now);
        ev["total_time_ms"] = Value::integer(t.duration_ms);
        ev["store_item_id"] = Value::integer(0);
        ev["year"] = Value::integer(t.year);
        if (!insert_row(db, "item_extra", extra_cols, ev, error)) { ok = false; break; }

        if (!add_item_store(ipid)) { ok = false; break; }
        if (!add_item_playback(ipid, t)) { ok = false; break; }
        long long art_track = 0, art_album = 0;
        if (!add_artwork(ipid, album_pid, t.artwork_path, &art_track, &art_album)) { ok = false; break; }
        if (art_track > 0 && has_column(extra_cols, "artwork_cache_id")) {
            const std::string sql = "UPDATE item_extra SET artwork_cache_id=" + std::to_string(art_track) +
                                    " WHERE item_pid=" + std::to_string(ipid);
            if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) { error = sqlite3_errmsg(db); ok = false; break; }
        }
        if (art_album > 0 && has_column(albums.cols, "artwork_cache_id")) {
            const std::string sql = "UPDATE album SET artwork_cache_id=" + std::to_string(art_album) +
                                    " WHERE album_pid=" + std::to_string(album_pid);
            if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) { error = sqlite3_errmsg(db); ok = false; break; }
        }

        if (stats_exists) {
            std::map<std::string, Value> sv;
            sv["item_pid"] = Value::integer(ipid);
            sv["has_been_played"] = Value::integer(0);
            sv["play_count_user"] = Value::integer(0);
            sv["play_count_recent"] = Value::integer(0);
            sv["skip_count_user"] = Value::integer(0);
            sv["skip_count_recent"] = Value::integer(0);
            sv["bookmark_time_ms"] = Value::integer(0);
            sv["user_rating"] = Value::integer(0);
            sv["hidden"] = Value::integer(0);
            if (!insert_row(db, "item_stats", stats_cols, sv, error)) { ok = false; break; }
        }
        if (search_exists) {
            std::map<std::string, Value> sv;
            sv["item_pid"] = Value::integer(ipid);
            sv["search_title"] = Value::integer(o_title);
            sv["search_album"] = Value::integer(o_album);
            sv["search_artist"] = Value::integer(o_artist);
            sv["search_composer"] = Value::integer(0);
            sv["search_album_artist"] = Value::integer(o_album_artist);
            if (!insert_row(db, "item_search", search_cols, sv, error)) { ok = false; break; }
        }
        imported_out.push_back({ipid, t.location, art_track});
    }

    if (ok) {
        if (sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) {
            error = sqlite3_errmsg(db);
            sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
            ok = false;
        }
    } else {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    }
    if (ok && imported) *imported = imported_out;
    return ok;
}

}}  // namespace kern::musicdb
