#include "dc_storage.h"
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

int dc_storage_commit(const char *temporary, const char *destination)
{
    char backup[256];
    struct stat info;
    int had_previous;
    if (!temporary || !destination ||
        snprintf(backup, sizeof(backup), "%s.bak", destination) >= (int)sizeof(backup))
        return -1;
    /* Never move a directory aside to make room for a save file. */
    if (stat(temporary, &info) != 0 || !S_ISREG(info.st_mode)) return -1;
    had_previous = stat(destination, &info) == 0;
    if (had_previous && !S_ISREG(info.st_mode)) return -1;
    /* POSIX filesystems can replace the destination in one operation. */
    if (rename(temporary, destination) == 0) return 0;
    if (!had_previous) return -1;
    /* FAT may require moving the previous file first. A recovery copy left by
       an interrupted commit is older than the intact destination, so drop it
       rather than blocking every later save of this file. */
    if (stat(backup, &info) == 0 &&
        (!S_ISREG(info.st_mode) || remove(backup) != 0)) return -1;
    if (rename(destination, backup) != 0) return -1;
    if (rename(temporary, destination) != 0) {
        (void)rename(backup, destination);
        return -1;
    }
    (void)remove(backup);
    return 0;
}
