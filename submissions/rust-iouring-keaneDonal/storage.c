/* Application translation unit. vendor/sqlite3.c is the verified, unedited
 * SQLite distribution. No engine function is intercepted or redefined. */
#define _GNU_SOURCE 1
#include "vendor/sqlite3.c"
#if SQLITE_VERSION_NUMBER != 3054001
#error This adapter requires SQLite 3.54.1
#endif
#include "cursor.c"
#include "vfs.c"
