#define _GNU_SOURCE

#include "vfs.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "chdfs.h"

static chdfs *vfs_fs;
static char vfs_save[PATH_MAX];
static char vfs_cwd[PATH_MAX];
static pthread_once_t vfs_once = PTHREAD_ONCE_INIT;
/* libchdr opens the image with fopen(), which lands back in our hooks while
 * vfs_init() is still running under pthread_once(); pass those through. */
static __thread int vfs_initialising;

static int (*real_open)(const char *, int, ...);
static int (*real_xstat)(int, const char *, struct stat *);
static int (*real_mkdir)(const char *, mode_t);
static int (*real_unlink)(const char *);
static int (*real_rmdir)(const char *);

static void vfs_init(void)
{
    const char *chd = getenv("GAELCO_CHD");
    const char *save = getenv("GAELCO_SAVE_DIR");
    const char *cwd = getenv("GAELCO_CWD");
    if (!chd || !*chd || !save || !*save) return;
    vfs_initialising = 1;
    real_open = (int (*)(const char *, int, ...))dlsym(RTLD_NEXT, "open");
    real_xstat = (int (*)(int, const char *, struct stat *))dlvsym(RTLD_NEXT, "__xstat", "GLIBC_2.0");
    real_mkdir = (int (*)(const char *, mode_t))dlsym(RTLD_NEXT, "mkdir");
    real_unlink = (int (*)(const char *))dlsym(RTLD_NEXT, "unlink");
    real_rmdir = (int (*)(const char *))dlsym(RTLD_NEXT, "rmdir");
    if (!real_open || !real_xstat || !real_mkdir || !real_unlink || !real_rmdir) { vfs_initialising = 0; return; }
    snprintf(vfs_save, sizeof vfs_save, "%s", save);
    snprintf(vfs_cwd, sizeof vfs_cwd, "%s", cwd && *cwd ? cwd : "/");
    vfs_fs = chdfs_open(chd);
    vfs_initialising = 0;
    if (!vfs_fs) fprintf(stderr, "[vfs] cannot read %s\n", chd);
}

int vfs_active(void)
{
    if (vfs_initialising) return 0;
    pthread_once(&vfs_once, vfs_init);
    return vfs_fs != NULL;
}

/* Absolute, normalised cabinet path for a game path; 0 if it isn't one. */
static int vfs_path(const char *path, char *out)
{
    if (!path || !vfs_active()) return 0;
    char tmp[PATH_MAX];
    if (path[0] == '/') snprintf(tmp, sizeof tmp, "%s", path);
    else if ((size_t)snprintf(tmp, sizeof tmp, "%s/%s", vfs_cwd, path) >= sizeof tmp) return 0;
    size_t n = 0;
    out[0] = 0;
    for (char *save = NULL, *c = strtok_r(tmp, "/", &save); c; c = strtok_r(NULL, "/", &save))
    {
        if (!strcmp(c, ".")) continue;
        if (!strcmp(c, "..")) { char *s = strrchr(out, '/'); if (s) *s = 0; n = strlen(out); continue; }
        size_t l = strlen(c);
        if (n + 1 + l >= PATH_MAX) return 0;
        out[n++] = '/';
        memcpy(out + n, c, l + 1);
        n += l;
    }
    if (!n) { out[0] = '/'; out[1] = 0; }
    return !strncmp(out, "/home", 5) && (out[5] == 0 || out[5] == '/');
}

static void save_path(const char *vpath, char *out)
{
    snprintf(out, PATH_MAX, "%s%s", vfs_save, vpath);
}

static int real_exists(const char *path, struct stat *st)
{
    struct stat tmp;
    return real_xstat(3, path, st ? st : &tmp) == 0;
}

/* mkdir -p the directory that holds path. */
static void make_parents(const char *path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++)
    {
        if (*p != '/') continue;
        *p = 0;
        real_mkdir(tmp, 0755);
        *p = '/';
    }
}

/* Copy a CHD file into a fresh memfd (or an open fd); -errno on failure. */
static int copy_out(const chdfs_stat *st, int fd)
{
    static char buf[1 << 16];
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    for (uint64_t off = 0; off < st->size;)
    {
        ssize_t n = chdfs_pread(vfs_fs, st, buf, sizeof buf, off);
        if (n <= 0 || write(fd, buf, (size_t)n) != n) { pthread_mutex_unlock(&lock); return n < 0 ? (int)n : -EIO; }
        off += (uint64_t)n;
    }
    pthread_mutex_unlock(&lock);
    return 0;
}

int vfs_open(const char *path, int flags, mode_t mode, int *ret)
{
    char vpath[PATH_MAX], spath[PATH_MAX];
    if (!vfs_path(path, vpath)) return 0;
    save_path(vpath, spath);
    chdfs_stat cst;
    int in_chd = chdfs_stat_path(vfs_fs, vpath, &cst) == 0;
    int writing = (flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC | O_APPEND));

    if (real_exists(spath, NULL) || (in_chd && S_ISDIR(cst.mode) && !writing))
    {
        if (!real_exists(spath, NULL)) { make_parents(spath); real_mkdir(spath, 0755); }
        *ret = real_open(spath, flags, mode);
        return 1;
    }
    if (writing)
    {
        make_parents(spath);
        if (in_chd && S_ISREG(cst.mode) && !(flags & O_TRUNC))
        {
            int fd = real_open(spath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) { copy_out(&cst, fd); close(fd); }
        }
        *ret = real_open(spath, flags, mode);
        return 1;
    }
    if (!in_chd) { errno = ENOENT; *ret = -1; return 1; }

    const char *base = strrchr(vpath, '/');
    int fd = memfd_create(base ? base + 1 : vpath, 0);
    if (fd < 0) { *ret = -1; return 1; }
    int r = copy_out(&cst, fd);
    if (r < 0) { close(fd); errno = -r; *ret = -1; return 1; }
    lseek(fd, 0, SEEK_SET);
    *ret = fd;
    return 1;
}

int vfs_fopen(const char *path, const char *mode, FILE **ret)
{
    int flags;
    int plus = strchr(mode, '+') != NULL;
    switch (mode[0])
    {
    case 'r': flags = plus ? O_RDWR : O_RDONLY; break;
    case 'w': flags = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC; break;
    case 'a': flags = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND; break;
    default: return 0;
    }
    int fd;
    if (!vfs_open(path, flags, 0666, &fd)) return 0;
    *ret = fd < 0 ? NULL : fdopen(fd, mode);
    if (fd >= 0 && !*ret) close(fd);
    return 1;
}

int vfs_stat(const char *path, struct stat *st, int *ret)
{
    char vpath[PATH_MAX], spath[PATH_MAX];
    if (!vfs_path(path, vpath)) return 0;
    save_path(vpath, spath);
    if (real_exists(spath, st)) { *ret = 0; return 1; }
    chdfs_stat cst;
    int r = chdfs_stat_path(vfs_fs, vpath, &cst);
    if (r) { errno = -r; *ret = -1; return 1; }
    memset(st, 0, sizeof *st);
    st->st_dev = 0x6761;
    st->st_ino = (ino_t)((uint32_t)cst.part << 24 | cst.ino);
    st->st_mode = cst.mode;
    st->st_nlink = cst.nlink;
    st->st_size = (off_t)cst.size;
    st->st_blksize = 4096;
    st->st_blocks = (blkcnt_t)((cst.size + 511) / 512);
    st->st_atime = st->st_mtime = st->st_ctime = (time_t)cst.mtime;
    *ret = 0;
    return 1;
}

int vfs_mkdir(const char *path, mode_t mode, int *ret)
{
    char vpath[PATH_MAX], spath[PATH_MAX];
    if (!vfs_path(path, vpath)) return 0;
    save_path(vpath, spath);
    chdfs_stat cst;
    if (!chdfs_stat_path(vfs_fs, vpath, &cst) || real_exists(spath, NULL)) { errno = EEXIST; *ret = -1; return 1; }
    make_parents(spath);
    *ret = real_mkdir(spath, mode);
    return 1;
}

int vfs_unlink(const char *path, int *ret)
{
    char vpath[PATH_MAX], spath[PATH_MAX];
    struct stat st;
    if (!vfs_path(path, vpath)) return 0;
    save_path(vpath, spath);
    if (real_exists(spath, &st)) { *ret = S_ISDIR(st.st_mode) ? real_rmdir(spath) : real_unlink(spath); return 1; }
    chdfs_stat cst;
    /* The image is read-only; a file only it has stays, but report success. */
    if (!chdfs_stat_path(vfs_fs, vpath, &cst)) { *ret = 0; return 1; }
    errno = ENOENT;
    *ret = -1;
    return 1;
}

struct scan { struct dirent **list; int n, cap; int (*filter)(const struct dirent *); };

static int scan_add(struct scan *s, const char *name, unsigned char type)
{
    for (int i = 0; i < s->n; i++)
        if (!strcmp(s->list[i]->d_name, name)) return 0;
    struct dirent *d = calloc(1, sizeof *d);
    if (!d) return -1;
    d->d_ino = 1;
    d->d_reclen = sizeof *d;
    d->d_type = type;
    snprintf(d->d_name, sizeof d->d_name, "%s", name);
    if (s->filter && !s->filter(d)) { free(d); return 0; }
    if (s->n == s->cap)
    {
        int nc = s->cap ? s->cap * 2 : 32;
        struct dirent **nl = realloc(s->list, (size_t)nc * sizeof *nl);
        if (!nl) { free(d); return -1; }
        s->list = nl;
        s->cap = nc;
    }
    s->list[s->n++] = d;
    return 0;
}

static int scan_chd(void *ud, const char *name, const chdfs_stat *st)
{
    return scan_add(ud, name, S_ISDIR(st->mode) ? DT_DIR : S_ISLNK(st->mode) ? DT_LNK : DT_REG);
}

/* The games only sort with alphasort. Theirs is not called: under box32 it
 * is the 64-bit libc's, which cannot read these entries. */
static int vfs_alphasort(const struct dirent **a, const struct dirent **b)
{
    return strcoll((*a)->d_name, (*b)->d_name);
}

int vfs_scandir(const char *dir, struct dirent ***namelist,
                int (*filter)(const struct dirent *),
                int (*compar)(const struct dirent **, const struct dirent **), int *ret)
{
    char vpath[PATH_MAX], spath[PATH_MAX];
    if (!vfs_path(dir, vpath)) return 0;
    save_path(vpath, spath);
    struct scan s = { NULL, 0, 0, filter };
    int found = 0;
    chdfs_stat cst;
    if (!chdfs_stat_path(vfs_fs, vpath, &cst) && S_ISDIR(cst.mode))
    {
        found = 1;
        chdfs_readdir(vfs_fs, &cst, scan_chd, &s);
    }
    static DIR *(*real_opendir)(const char *);
    static struct dirent *(*real_readdir)(DIR *);
    static int (*real_closedir)(DIR *);
    if (!real_opendir)
    {
        real_opendir = (DIR *(*)(const char *))dlsym(RTLD_NEXT, "opendir");
        real_readdir = (struct dirent *(*)(DIR *))dlsym(RTLD_NEXT, "readdir");
        real_closedir = (int (*)(DIR *))dlsym(RTLD_NEXT, "closedir");
    }
    DIR *d = real_opendir ? real_opendir(spath) : NULL;
    if (d)
    {
        found = 1;
        for (struct dirent *e; (e = real_readdir(d));) scan_add(&s, e->d_name, e->d_type);
        real_closedir(d);
    }
    if (!found) { errno = ENOENT; *ret = -1; return 1; }
    if (compar) qsort(s.list, (size_t)s.n, sizeof *s.list, (int (*)(const void *, const void *))vfs_alphasort);
    *namelist = s.list;
    *ret = s.n;
    return 1;
}
