#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#include <SDL2/SDL.h>

#include "config.h"
#include "screenshot.h"

static volatile int requested;
static long utc_offset;

/* Championship Tuning Race sets TZ to UTC, so note the local offset first. */
__attribute__((constructor)) static void screenshot_init(void)
{
    time_t now = time(NULL);
    struct tm tm;
    if (localtime_r(&now, &tm)) utc_offset = tm.tm_gmtoff;
}

void screenshot_request(void)
{
    requested = 1;
}

typedef struct
{
    int w, h;
    unsigned char *rgb; /* bottom-up, as glReadPixels returns it */
    char path[PATH_MAX];
} shot_t;

/* The file hooks would send absolute paths into the CHD, so talk to the
 * kernel directly. */
static int raw_mkdirs(const char *dir)
{
    char p[PATH_MAX];
    snprintf(p, sizeof p, "%s", dir);
    for (char *s = p + 1; *s; s++)
    {
        if (*s != '/') continue;
        *s = '\0';
        syscall(SYS_mkdir, p, 0755);
        *s = '/';
    }
    return syscall(SYS_mkdir, p, 0755) == 0 || errno == EEXIST;
}

static void put32(unsigned char *p, uint32_t v)
{
    p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}

static int write_chunk(int fd, const char *type, const unsigned char *data, uint32_t len)
{
    unsigned char hdr[8], crc[4];
    put32(hdr, len);
    memcpy(hdr + 4, type, 4);
    uLong c = crc32(crc32(0, hdr + 4, 4), data, len);
    put32(crc, (uint32_t)c);
    return write(fd, hdr, 8) == 8 && (!len || write(fd, data, len) == (ssize_t)len) && write(fd, crc, 4) == 4;
}

static void *shot_save(void *arg)
{
    shot_t *s = arg;
    size_t stride = (size_t)s->w * 3 + 1;
    unsigned char *raw = malloc(stride * s->h);
    uLongf zlen = compressBound(stride * s->h);
    unsigned char *z = malloc(zlen);
    int ok = 0;

    if (raw && z)
    {
        for (int y = 0; y < s->h; y++)
        {
            raw[y * stride] = 0; /* no filter */
            memcpy(raw + y * stride + 1, s->rgb + (size_t)(s->h - 1 - y) * s->w * 3, (size_t)s->w * 3);
        }

        int fd = -1;
        if (compress2(z, &zlen, raw, stride * s->h, 6) == Z_OK &&
            (fd = syscall(SYS_open, s->path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)) >= 0)
        {
            static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
            unsigned char ihdr[13] = {0};
            put32(ihdr, s->w);
            put32(ihdr + 4, s->h);
            ihdr[8] = 8; /* bits per channel */
            ihdr[9] = 2; /* RGB */
            ok = write(fd, sig, 8) == 8 &&
                 write_chunk(fd, "IHDR", ihdr, 13) &&
                 write_chunk(fd, "IDAT", z, zlen) &&
                 write_chunk(fd, "IEND", NULL, 0);
            close(fd);
        }
    }

    fprintf(stderr, ok ? "[screenshot] saved %s\n" : "[screenshot] cannot write %s\n", s->path);
    free(z);
    free(raw);
    free(s->rgb);
    free(s);
    return NULL;
}

/* Where screenshots go: gaelco.ini's screenshot_dir, else ~/Pictures. */
static void shot_path(char *out, size_t size)
{
    char dir[PATH_MAX];
    const char *cfg_dir = config_get()->screenshot_dir, *home = getenv("HOME");
    if (*cfg_dir) snprintf(dir, sizeof dir, "%s", cfg_dir);
    else snprintf(dir, sizeof dir, "%s/Pictures/gaelco-loader", home && *home ? home : "/tmp");
    raw_mkdirs(dir);

    /* Named after the game image, or the game executable */
    const char *chd = getenv("GAELCO_CHD"), *name = program_invocation_short_name;
    int len = (int)strlen(name);
    if (chd && *chd)
    {
        const char *slash = strrchr(chd, '/');
        name = slash ? slash + 1 : chd;
        len = (int)strlen(name);
        if (len > 4 && !strcasecmp(name + len - 4, ".chd")) len -= 4;
    }

    struct timeval tv;
    struct tm tm;
    gettimeofday(&tv, NULL);
    time_t local = tv.tv_sec + utc_offset;
    gmtime_r(&local, &tm);
    snprintf(out, size, "%s/%.*s-%04d%02d%02d-%02d%02d%02d-%03d.png", dir, len, name,
        tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(tv.tv_usec / 1000));
}

void screenshot_capture(int x, int y, int w, int h)
{
    if (!requested) return;
    requested = 0;
    if (w <= 0 || h <= 0) return;

    static void (*get)(unsigned, int *);
    static void (*bind)(unsigned, unsigned);
    static void (*bind_buffer)(unsigned, unsigned);
    static void (*read_buffer)(unsigned);
    static void (*store)(unsigned, int);
    static void (*read)(int, int, int, int, unsigned, unsigned, void *);
    if (!read)
    {
        get = (__typeof__(get))SDL_GL_GetProcAddress("glGetIntegerv");
        bind = (__typeof__(bind))SDL_GL_GetProcAddress("glBindFramebuffer");
        bind_buffer = (__typeof__(bind_buffer))SDL_GL_GetProcAddress("glBindBuffer");
        read_buffer = (__typeof__(read_buffer))SDL_GL_GetProcAddress("glReadBuffer");
        store = (__typeof__(store))SDL_GL_GetProcAddress("glPixelStorei");
        read = (__typeof__(read))SDL_GL_GetProcAddress("glReadPixels");
    }

    shot_t *s = calloc(1, sizeof *s);
    if (!s || !get || !read_buffer || !store || !read || !bind || !bind_buffer || !(s->rgb = malloc((size_t)w * h * 3)))
    {
        if (s) free(s->rgb);
        free(s);
        return;
    }
    s->w = w;
    s->h = h;
    shot_path(s->path, sizeof s->path);

    /* Read the window's back buffer, which now holds the finished picture. */
    static const unsigned pack[] = {0x0D05 /* PACK_ALIGNMENT */, 0x0D02 /* ROW_LENGTH */,
        0x0D04 /* SKIP_PIXELS */, 0x0D03 /* SKIP_ROWS */, 0x88ED /* PIXEL_PACK_BUFFER_BINDING */};
    int saved[5], fb = 0, rb = 0;
    for (int i = 0; i < 5; i++) get(pack[i], &saved[i]);
    get(0x8CAA /* READ_FRAMEBUFFER_BINDING */, &fb);
    bind(0x8CA8 /* READ_FRAMEBUFFER */, 0);
    get(0x0C02 /* READ_BUFFER */, &rb);
    read_buffer(0x0405 /* BACK */);
    if (saved[4]) bind_buffer(0x88EB /* PIXEL_PACK_BUFFER */, 0);
    store(0x0D05, 1);
    store(0x0D02, 0);
    store(0x0D04, 0);
    store(0x0D03, 0);
    read(x, y, w, h, 0x1907 /* RGB */, 0x1401 /* UNSIGNED_BYTE */, s->rgb);
    for (int i = 0; i < 4; i++) store(pack[i], saved[i]);
    if (saved[4]) bind_buffer(0x88EB, (unsigned)saved[4]);
    read_buffer((unsigned)rb);
    bind(0x8CA8, (unsigned)fb);

    /* Compress and write off the render thread */
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &attr, shot_save, s)) shot_save(s);
    pthread_attr_destroy(&attr);
}
