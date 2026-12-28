// Running-import coordinator shared by the iOS 7-10 music helpers. The host writes music-import-request; the helper
// stops medialibraryd (and Music), signals music-import-ready, waits for the host to write the library and signal
// music-import-done, then reloads medialibraryd. No iOS restart is involved.
#pragma once
void music_coord_init(void);
void music_coord_poll(void);
