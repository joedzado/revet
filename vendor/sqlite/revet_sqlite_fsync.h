/* Force-included into the bundled SQLite on Apple platforms (cmake/sqlite_bundled.cmake).
 *
 * SQLite's "full" sync (WAL checkpoints, PRAGMA fullfsync) calls fcntl(F_FULLFSYNC), which flushes
 * the drive's whole write cache. F_BARRIERFSYNC instead orders this file's writes ahead of any
 * later ones on stable storage: a power cut can lose the newest commits but cannot reorder or
 * corrupt them. On revet_perf's 2-update write transaction it takes 26.3 us down to 14.7 us
 * (the system library: 10.6 us; the one-write WAL frame in sqlite_bundled.cmake closes the rest). */
#include <fcntl.h>
#if defined(__APPLE__) && defined(F_BARRIERFSYNC)
#undef F_FULLFSYNC
#define F_FULLFSYNC F_BARRIERFSYNC
#endif
