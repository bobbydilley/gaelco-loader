#ifndef VFS_H
#define VFS_H

#include <dirent.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>

/*
 * Running a game straight from its CHD: the launcher sets GAELCO_CHD (the
 * image), GAELCO_SAVE_DIR (where writes go) and GAELCO_CWD (the cabinet's
 * working directory). Paths under /home are then the cabinet's: reads come
 * from the CHD (or a saved copy), writes go to the save directory.
 *
 * Each call returns 0 when the path is not one of the game's (the caller
 * falls through to the real function), else 1 with the result in *ret.
 */

int vfs_active(void);
int vfs_open(const char *path, int flags, mode_t mode, int *ret);
int vfs_fopen(const char *path, const char *mode, FILE **ret);
int vfs_stat(const char *path, struct stat *st, int *ret);
int vfs_mkdir(const char *path, mode_t mode, int *ret);
int vfs_unlink(const char *path, int *ret);
int vfs_scandir(const char *dir, struct dirent ***namelist,
                int (*filter)(const struct dirent *),
                int (*compar)(const struct dirent **, const struct dirent **), int *ret);

#endif
