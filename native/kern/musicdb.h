// The music library's SQLite database (MediaLibrary.sqlitedb, iOS 5+): adds tracks to the item tables the built-in
// Music / iTunes app reads. The host app calls this from musicimport.cpp; it works on a host copy of the database
// while iOS is off, so it never races the guest's own SQLite connection.
#pragma once
#include <string>
#include <vector>

namespace kern { namespace musicdb {

struct Track {
    std::string title, artist, album, album_artist, genre;
    int year = 0, track = 0, track_count = 0, disc = 0, disc_count = 0;
    long long duration_ms = 0;
    int audio_format = 0, sample_rate = 0, bit_rate = 0;
    long long duration_frames = 0;
    int gapless_heuristic = 0, gapless_delay = 0, gapless_drain = 0, gapless_resynch = 0;
    std::string location;    // relative to iTunes_Control/Music, e.g. "F00/1A2B3C4D.mp3"
    std::string extension;   // "mp3" or "m4a"
    long long file_size = 0;
    std::string artwork_path; // optional host JPEG for the album cover
};

struct ArtworkCopy {
    std::string host_path;       // the JPEG on the host
    std::string relative_path;   // below iTunes_Control/iTunes/Artwork/Originals (xx/<38 hex>)
};

struct ImportedTrack {
    long long item_pid = 0;
    std::string location;        // relative to iTunes_Control/Music, e.g. "F00/1A2B3C4D.mp3"
    long long artwork_cache_id = 0;
};

// Opens the SQLite file and inserts the tracks in one transaction. On failure the database is left unchanged and
// `error` says what went wrong. Returns true on success. `artwork`, when given, receives the host artwork files the
// caller must copy to the guest's Artwork/Originals folder (the rows in the database already point at them).
bool import_tracks(const std::string& db_path, const std::vector<Track>& tracks, std::string& error,
                   std::vector<ArtworkCopy>* artwork = nullptr,
                   std::vector<ImportedTrack>* imported = nullptr);

}}  // namespace kern::musicdb
