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
    const char* artwork_path; // optional host JPEG/PNG for the hot import's album artwork (may be NULL)
    // Audio descriptor for iOS 9's item_playback / location_kind_id (0 when the caller does not know it).
    int audio_format;          // 601 ALAC, 502 AAC-LC, 301/302/303 MPEG-1/2/2.5 Layer III, 602 FLAC, 701 PCM
    int sample_rate;           // Hz
    int bit_rate;              // kb/s
    long long duration_frames; // sample frames per channel
    int gapless_heuristic, gapless_delay, gapless_drain, gapless_resynch;
} PurplishMusicTrack;

// root/overlay: the profile's dirs from purplish_fs_paths. os_version: "6.1.4". Stop iOS before calling. Returns the
// number of tracks added (>= 0), or a negative errno when nothing could be done. `report` (optional) gets a
// human-readable line per skipped file and a summary.
int purplish_music_import(const char* root, const char* overlay, const char* os_version,
                          const PurplishMusicTrack* tracks, int count,
                          char* report, size_t report_len);

// Hot import while iOS runs. iOS 7-10: the guest helper briefly stops medialibraryd and Music, this function writes
// the library (the same database importer as the offline path) and the helper reloads medialibraryd. iOS 5/6 keeps
// the old StoreServices inbox queue. Returns the number added (iOS 7+) or queued (iOS 5/6), or a negative errno.
int purplish_music_queue(const char* root, const char* overlay, const char* os_version,
                         const PurplishMusicTrack* tracks, int count,
                         char* report, size_t report_len);

// The guest helper's last hot-import status line (state\tfile\tdetail), or an errno when there is none yet.
int purplish_music_status(const char* root, const char* overlay, char* out, size_t out_len);

// Read-only summary of the running library: item count, items marked in My Music, item_store/item_playback row
// counts, and the newest items with their in_my_library state. Used by the Import Music result to verify an import.
int purplish_music_summary(const char* root, const char* overlay, char* out, size_t out_len);

#ifdef __cplusplus
}
#endif
