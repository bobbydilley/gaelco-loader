#define _GNU_SOURCE

#include "chdfs.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <chd.h>

#define CHDFS_MAX_PARTS 8
#define CHDFS_CACHE     64
#define EXT2_MAGIC      0xEF53
#define EXT2_ROOT_INO   2

typedef struct
{
    uint64_t off;           /* byte offset of the partition on the disk */
    uint32_t bs;            /* block size */
    uint32_t first_data_block, ipg, inode_size, ngroups;
    uint32_t *itable;       /* inode table block, per group */
} part_t;

typedef struct
{
    char path[256];         /* mount point, no trailing slash ("" = root) */
    int part;
} mount_t;

struct chdfs
{
    chd_file *chd;
    uint32_t hunkbytes;
    uint64_t logical;
    pthread_mutex_t lock;
    struct { int64_t hunk; uint64_t used; uint8_t *data; } cache[CHDFS_CACHE];
    uint64_t tick;
    part_t parts[CHDFS_MAX_PARTS];
    int nparts;
    mount_t mounts[CHDFS_MAX_PARTS];
    int nmounts;
};

/* ---- disk ------------------------------------------------------------ */

static const uint8_t *hunk_get(chdfs *fs, int64_t hunk)
{
    int victim = 0;
    for (int i = 0; i < CHDFS_CACHE; i++)
    {
        if (fs->cache[i].hunk == hunk) { fs->cache[i].used = ++fs->tick; return fs->cache[i].data; }
        if (fs->cache[i].used < fs->cache[victim].used) victim = i;
    }
    if (!fs->cache[victim].data && !(fs->cache[victim].data = malloc(fs->hunkbytes))) return NULL;
    if (chd_read(fs->chd, (uint32_t)hunk, fs->cache[victim].data) != CHDERR_NONE)
    {
        fs->cache[victim].hunk = -1;
        return NULL;
    }
    fs->cache[victim].hunk = hunk;
    fs->cache[victim].used = ++fs->tick;
    return fs->cache[victim].data;
}

static int disk_read(chdfs *fs, uint64_t off, void *buf, size_t n)
{
    uint8_t *out = buf;
    if (off + n > fs->logical) return -EIO;
    pthread_mutex_lock(&fs->lock);
    while (n)
    {
        int64_t hunk = (int64_t)(off / fs->hunkbytes);
        uint32_t within = (uint32_t)(off % fs->hunkbytes);
        size_t take = fs->hunkbytes - within;
        if (take > n) take = n;
        const uint8_t *h = hunk_get(fs, hunk);
        if (!h) { pthread_mutex_unlock(&fs->lock); return -EIO; }
        memcpy(out, h + within, take);
        out += take; off += take; n -= take;
    }
    pthread_mutex_unlock(&fs->lock);
    return 0;
}

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* out = a + sep + b + c (sep skipped when 0); -ENAMETOOLONG if it won't fit. */
static int join(char *out, size_t cap, const char *a, char sep, const char *b, const char *c)
{
    size_t la = strlen(a), lb = strlen(b), lc = strlen(c), n = la + (sep ? 1 : 0) + lb + lc;
    if (n >= cap) return -ENAMETOOLONG;
    char tmp[1024];
    if (n >= sizeof tmp) return -ENAMETOOLONG;
    memcpy(tmp, a, la);
    if (sep) tmp[la++] = sep;
    memcpy(tmp + la, b, lb);
    memcpy(tmp + la + lb, c, lc);
    tmp[n] = 0;
    memcpy(out, tmp, n + 1);
    return 0;
}

/* ---- ext2 ------------------------------------------------------------ */

static int part_init(chdfs *fs, uint64_t off)
{
    uint8_t sb[1024];
    if (fs->nparts >= CHDFS_MAX_PARTS || disk_read(fs, off + 1024, sb, sizeof sb)) return -1;
    if (le16(sb + 56) != EXT2_MAGIC) return -1;
    part_t *p = &fs->parts[fs->nparts];
    p->off = off;
    p->bs = 1024u << le32(sb + 24);
    p->first_data_block = le32(sb + 20);
    uint32_t blocks = le32(sb + 4), bpg = le32(sb + 32);
    p->ipg = le32(sb + 40);
    p->inode_size = le32(sb + 76) >= 1 ? le16(sb + 88) : 128;
    if (!p->inode_size) p->inode_size = 128;
    p->ngroups = (blocks - p->first_data_block + bpg - 1) / bpg;
    p->itable = calloc(p->ngroups, sizeof *p->itable);
    if (!p->itable) return -1;
    uint64_t gdt = off + (uint64_t)(p->first_data_block + 1) * p->bs;
    for (uint32_t g = 0; g < p->ngroups; g++)
    {
        uint8_t gd[32];
        if (disk_read(fs, gdt + g * 32u, gd, sizeof gd)) return -1;
        p->itable[g] = le32(gd + 8);
    }
    fs->nparts++;
    return 0;
}

typedef struct { uint16_t mode, links; uint64_t size; uint32_t mtime; uint32_t block[15]; } inode_t;

static int inode_read(chdfs *fs, int part, uint32_t ino, inode_t *in)
{
    part_t *p = &fs->parts[part];
    if (!ino) return -ENOENT;
    uint32_t g = (ino - 1) / p->ipg, idx = (ino - 1) % p->ipg;
    if (g >= p->ngroups) return -EIO;
    uint8_t raw[128];
    if (disk_read(fs, p->off + (uint64_t)p->itable[g] * p->bs + (uint64_t)idx * p->inode_size, raw, sizeof raw)) return -EIO;
    in->mode = le16(raw + 0);
    in->size = le32(raw + 4) | ((in->mode & S_IFMT) == S_IFREG ? (uint64_t)le32(raw + 108) << 32 : 0);
    in->mtime = le32(raw + 16);
    in->links = le16(raw + 26);
    for (int i = 0; i < 15; i++) in->block[i] = le32(raw + 40 + 4 * i);
    return 0;
}

/* Logical file block -> disk block (0 = hole). */
static int64_t bmap(chdfs *fs, int part, const inode_t *in, uint64_t lb)
{
    part_t *p = &fs->parts[part];
    uint64_t per = p->bs / 4;
    uint32_t blk;
    if (lb < 12) return in->block[lb];
    lb -= 12;
    int depth;
    if (lb < per) { depth = 1; blk = in->block[12]; }
    else if ((lb -= per) < per * per) { depth = 2; blk = in->block[13]; }
    else { lb -= per * per; depth = 3; blk = in->block[14]; }
    for (int d = depth; d > 0; d--)
    {
        if (!blk) return 0;
        uint64_t span = 1;
        for (int i = 1; i < d; i++) span *= per;
        uint8_t e[4];
        if (disk_read(fs, p->off + (uint64_t)blk * p->bs + (lb / span) * 4, e, 4)) return -EIO;
        blk = le32(e);
        lb %= span;
    }
    return blk;
}

static ssize_t ino_pread(chdfs *fs, int part, const inode_t *in, void *buf, size_t n, uint64_t off)
{
    part_t *p = &fs->parts[part];
    if (off >= in->size) return 0;
    if (n > in->size - off) n = (size_t)(in->size - off);
    uint8_t *out = buf;
    size_t done = 0;
    while (done < n)
    {
        uint64_t lb = (off + done) / p->bs;
        uint32_t within = (uint32_t)((off + done) % p->bs);
        size_t take = p->bs - within;
        if (take > n - done) take = n - done;
        int64_t pb = bmap(fs, part, in, lb);
        if (pb < 0) return pb;
        if (pb == 0) memset(out + done, 0, take);
        else if (disk_read(fs, p->off + (uint64_t)pb * p->bs + within, out + done, take)) return -EIO;
        done += take;
    }
    return (ssize_t)done;
}

/* Look a name up in a directory inode; returns the inode number or 0. */
static uint32_t dir_find(chdfs *fs, int part, const inode_t *dir, const char *name, size_t len)
{
    part_t *p = &fs->parts[part];
    uint8_t *blk = malloc(p->bs);
    uint32_t found = 0;
    if (!blk) return 0;
    for (uint64_t off = 0; off < dir->size && !found; off += p->bs)
    {
        if (ino_pread(fs, part, dir, blk, p->bs, off) <= 0) break;
        for (uint32_t pos = 0; pos + 8 <= p->bs;)
        {
            uint32_t ino = le32(blk + pos);
            uint16_t rec = le16(blk + pos + 4);
            uint8_t nl = blk[pos + 6];
            if (rec < 8) break;
            if (ino && nl == len && pos + 8 + nl <= p->bs && !memcmp(blk + pos + 8, name, len)) { found = ino; break; }
            pos += rec;
        }
    }
    free(blk);
    return found;
}

/* ---- namespace ------------------------------------------------------- */

static int mount_for(chdfs *fs, const char *abs, size_t len)
{
    for (int i = 0; i < fs->nmounts; i++)
        if (strlen(fs->mounts[i].path) == len && !strncmp(fs->mounts[i].path, abs, len)) return fs->mounts[i].part;
    return -1;
}

int chdfs_stat_path(chdfs *fs, const char *path, chdfs_stat *st)
{
    char work[1024], cur[1024];
    int hops = 0;
    if (!path || path[0] != '/' || strlen(path) >= sizeof work) return -ENOENT;
    snprintf(work, sizeof work, "%s", path);
restart:
    cur[0] = 0;
    int part = mount_for(fs, "", 0);
    if (part < 0) return -ENOENT;
    uint32_t ino = EXT2_ROOT_INO;
    inode_t in;
    if (inode_read(fs, part, ino, &in)) return -EIO;
    const char *s = work;
    while (*s)
    {
        while (*s == '/') s++;
        if (!*s) break;
        const char *e = s;
        while (*e && *e != '/') e++;
        size_t len = (size_t)(e - s);
        if (len == 1 && s[0] == '.') { s = e; continue; }
        if (len == 2 && s[0] == '.' && s[1] == '.')
        {
            char *slash = strrchr(cur, '/');
            if (slash) *slash = 0;
            int jr = join(work, sizeof work, cur, 0, e, "");
            if (jr) return jr;
            if (!work[0]) { work[0] = '/'; work[1] = 0; }
            if (++hops > 64) return -ELOOP;
            goto restart;
        }
        if ((in.mode & S_IFMT) != S_IFDIR) return -ENOTDIR;
        uint32_t child = dir_find(fs, part, &in, s, len);
        if (!child) return -ENOENT;
        size_t cl = strlen(cur);
        if (cl + 1 + len >= sizeof cur) return -ENAMETOOLONG;
        cur[cl] = '/';
        memcpy(cur + cl + 1, s, len);
        cur[cl + 1 + len] = 0;
        int mp = mount_for(fs, cur, cl + 1 + len);
        if (mp >= 0) { part = mp; child = EXT2_ROOT_INO; }
        if (inode_read(fs, part, child, &in)) return -EIO;
        if ((in.mode & S_IFMT) == S_IFLNK)
        {
            char target[1024];
            if (in.size >= sizeof target) return -ENAMETOOLONG;
            if (in.size < 60) memcpy(target, in.block, in.size);
            else if (ino_pread(fs, part, &in, target, in.size, 0) != (ssize_t)in.size) return -EIO;
            target[in.size] = 0;
            *strrchr(cur, '/') = 0;
            int jr = target[0] == '/' ? join(work, sizeof work, "", 0, target, e) : join(work, sizeof work, cur, '/', target, e);
            if (jr) return jr;
            if (++hops > 64) return -ELOOP;
            goto restart;
        }
        ino = child;
        s = e;
    }
    st->part = part;
    st->ino = ino;
    st->mode = in.mode;
    st->size = in.size;
    st->mtime = in.mtime;
    st->nlink = in.links;
    return 0;
}

ssize_t chdfs_pread(chdfs *fs, const chdfs_stat *st, void *buf, size_t n, uint64_t off)
{
    inode_t in;
    if (inode_read(fs, st->part, st->ino, &in)) return -EIO;
    if ((in.mode & S_IFMT) == S_IFDIR) return -EISDIR;
    return ino_pread(fs, st->part, &in, buf, n, off);
}

int chdfs_readdir(chdfs *fs, const chdfs_stat *dst,
                  int (*cb)(void *ud, const char *name, const chdfs_stat *st), void *ud)
{
    inode_t dir;
    if (inode_read(fs, dst->part, dst->ino, &dir)) return -EIO;
    if ((dir.mode & S_IFMT) != S_IFDIR) return -ENOTDIR;
    part_t *p = &fs->parts[dst->part];
    uint8_t *blk = malloc(p->bs);
    int ret = 0;
    if (!blk) return -ENOMEM;
    for (uint64_t off = 0; off < dir.size && !ret; off += p->bs)
    {
        if (ino_pread(fs, dst->part, &dir, blk, p->bs, off) <= 0) break;
        for (uint32_t pos = 0; pos + 8 <= p->bs && !ret;)
        {
            uint32_t ino = le32(blk + pos);
            uint16_t rec = le16(blk + pos + 4);
            uint8_t nl = blk[pos + 6];
            if (rec < 8) break;
            if (ino && pos + 8 + nl <= p->bs)
            {
                char name[256];
                memcpy(name, blk + pos + 8, nl);
                name[nl] = 0;
                inode_t in;
                if (!inode_read(fs, dst->part, ino, &in))
                {
                    chdfs_stat st = { dst->part, ino, in.mode, in.size, in.mtime, in.links };
                    ret = cb(ud, name, &st);
                }
            }
            pos += rec;
        }
    }
    free(blk);
    return ret;
}

/* ---- open ------------------------------------------------------------ */

/* Add a mount for device "hdaN"/"sdaN" (partition N-1) at mnt. */
static void mount_add(chdfs *fs, const char *dev, char *mnt)
{
    const char *d = strrchr(dev, '/');
    d = d ? d + 1 : dev;
    if (strlen(d) < 4 || (d[0] != 'h' && d[0] != 's') || d[1] != 'd') return;
    int n = atoi(d + 3);
    if (n < 1 || n > fs->nparts || !strcmp(mnt, "/") || fs->nmounts >= CHDFS_MAX_PARTS) return;
    size_t ml = strlen(mnt);
    while (ml > 1 && mnt[ml - 1] == '/') mnt[--ml] = 0;
    for (int i = 0; i < fs->nmounts; i++)
        if (!strcmp(fs->mounts[i].path, mnt)) return;
    snprintf(fs->mounts[fs->nmounts].path, sizeof fs->mounts[0].path, "%s", mnt);
    fs->mounts[fs->nmounts].part = n - 1;
    fs->nmounts++;
}

static char *read_all(chdfs *fs, const char *path)
{
    chdfs_stat st;
    if (chdfs_stat_path(fs, path, &st) || !S_ISREG(st.mode) || st.size > (1 << 20)) return NULL;
    char *buf = calloc(1, st.size + 1);
    if (buf && chdfs_pread(fs, &st, buf, st.size, 0) != (ssize_t)st.size) { free(buf); buf = NULL; }
    return buf;
}

/* Join the partitions as the cabinet did: its /etc/fstab, plus the
 * "mount /dev/hdaN dir" lines of the game's start script (Championship
 * Tuning Race mounts its working and save partitions there). Without an
 * fstab, the first partition is root. */
static void mounts_join(chdfs *fs)
{
    for (int root = 0; root < fs->nparts; root++)
    {
        fs->mounts[0].path[0] = 0;
        fs->mounts[0].part = root;
        fs->nmounts = 1;
        char *buf = read_all(fs, "/etc/fstab");
        if (!buf) continue;
        for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n"))
        {
            char dev[128], mnt[256], type[32];
            if (line[0] != '#' && sscanf(line, "%127s %255s %31s", dev, mnt, type) == 3 && !strncmp(type, "ext", 3))
                mount_add(fs, dev, mnt);
        }
        free(buf);
        if ((buf = read_all(fs, "/home/joc2001/inigame")))
        {
            for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n"))
            {
                char dev[128], mnt[256];
                if (sscanf(line, " mount %127s %255s", dev, mnt) == 2 && dev[0] == '/') mount_add(fs, dev, mnt);
            }
            free(buf);
        }
        return;
    }
    fs->mounts[0].path[0] = 0;
    fs->mounts[0].part = 0;
    fs->nmounts = fs->nparts ? 1 : 0;
}

chdfs *chdfs_open(const char *chd_path)
{
    chdfs *fs = calloc(1, sizeof *fs);
    if (!fs) return NULL;
    pthread_mutex_init(&fs->lock, NULL);
    for (int i = 0; i < CHDFS_CACHE; i++) fs->cache[i].hunk = -1;
    if (chd_open(chd_path, CHD_OPEN_READ, NULL, &fs->chd) != CHDERR_NONE) { free(fs); return NULL; }
    const chd_header *h = chd_get_header(fs->chd);
    fs->hunkbytes = h->hunkbytes;
    fs->logical = h->logicalbytes;

    uint8_t mbr[512];
    if (!disk_read(fs, 0, mbr, sizeof mbr) && le16(mbr + 510) == 0xAA55)
        for (int i = 0; i < 4; i++)
        {
            const uint8_t *e = mbr + 446 + 16 * i;
            if (e[4] == 0x83) part_init(fs, (uint64_t)le32(e + 8) * 512);
        }
    if (!fs->nparts) part_init(fs, 0);
    if (!fs->nparts) { chdfs_close(fs); return NULL; }
    mounts_join(fs);
    return fs;
}

void chdfs_close(chdfs *fs)
{
    if (!fs) return;
    for (int i = 0; i < fs->nparts; i++) free(fs->parts[i].itable);
    for (int i = 0; i < CHDFS_CACHE; i++) free(fs->cache[i].data);
    if (fs->chd) chd_close(fs->chd);
    pthread_mutex_destroy(&fs->lock);
    free(fs);
}
