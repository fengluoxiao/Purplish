// Adds audio files from the host to the music library of a stopped guest (Settings > Import Music). iOS 5+ keeps the
// library in MediaLibrary.sqlitedb; iOS 1-4 use iTunesDB, which this importer does not write (the UI says so).
// The files land in iTunes_Control/Music/F00 like a sync puts them, and their rows go into the library database the
// Music / iTunes app reads. musicdb.cpp does the SQLite part; this file handles the guest filesystem and rollback.
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PurplishMusicTrack {
    const char* host_path;    // the audio file on the host (MP3 or M4A; the Swift side converts other formats)
    const char* title;
    const char* artist;
    const char* album;
    const char* album_artist; // may be NULL or empty: the artist
    const char* genre;
    int year, track, track_count, disc, disc_count;
    long long duration_ms;
} PurplishMusicTrack;

// root/overlay: the profile's dirs from purplish_fs_paths. os_version: "6.1.4". Stop iOS before calling. Returns the
// number of tracks added (>= 0), or a negative errno when nothing could be done. `report` (optional) gets a
// human-readable line per skipped file and a summary.
int purplish_music_import(const char* root, const char* overlay, const char* os_version,
                          const PurplishMusicTrack* tracks, int count,
                          char* report, size_t report_len);

#ifdef __cplusplus
}
#endif
