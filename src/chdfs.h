#ifndef CHDFS_H
#define CHDFS_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/*
 * Read-only access to the Linux filesystem inside a Gaelco PC game CHD:
 * libchdr for the compressed disk, an MBR (or a bare filesystem) for the
 * partitions, ext2 for the files, and the cabinet's own /etc/fstab to join
 * the partitions into one path namespace.
 */

typedef struct chdfs chdfs;

typedef struct
{
    int part;          /* partition index */
    uint32_t ino;      /* inode within that partition */
    uint16_t mode;     /* st_mode bits (type + permissions) */
    uint64_t size;
    uint32_t mtime;
    uint16_t nlink;
} chdfs_stat;

chdfs *chdfs_open(const char *chd_path);
void chdfs_close(chdfs *fs);

/* Resolve an absolute path (following symlinks); 0 on success, -errno. */
int chdfs_stat_path(chdfs *fs, const char *path, chdfs_stat *st);

/* Read file data; returns bytes read or -errno. */
ssize_t chdfs_pread(chdfs *fs, const chdfs_stat *st, void *buf, size_t n, uint64_t off);

/* Call cb for each entry of a directory ("." and ".." included); stops and
 * returns cb's value when it is non-zero. */
int chdfs_readdir(chdfs *fs, const chdfs_stat *dir,
                  int (*cb)(void *ud, const char *name, const chdfs_stat *st), void *ud);

#endif
