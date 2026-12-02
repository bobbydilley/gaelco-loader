#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <limits.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include "chdfs.h"

extern char **environ;

/*
 * Running from a CHD: the cabinet's X session start (xinitrc, then any
 * script it runs) names the game binary and the directory it runs in.
 */
static char *chd_read_text(chdfs *fs, const char *path)
{
    chdfs_stat st;
    if (chdfs_stat_path(fs, path, &st) || !S_ISREG(st.mode) || st.size > 65536) return NULL;
    char *buf = calloc(1, st.size + 1);
    if (buf && chdfs_pread(fs, &st, buf, st.size, 0) != (ssize_t)st.size) { free(buf); buf = NULL; }
    return buf;
}

static int chd_find_game(chdfs *fs, const char *script, char *exe, char *cwd, int depth)
{
    char *text = chd_read_text(fs, script);
    if (!text || depth > 3) { free(text); return 0; }
    int found = 0;
    for (char *save = NULL, *line = strtok_r(text, "\n", &save); line && !found; line = strtok_r(NULL, "\n", &save))
    {
        while (*line == ' ' || *line == '\t') line++;
        if (*line == '#') continue;
        char word[16], path[PATH_MAX];
        if (sscanf(line, "cd %4095s", path) == 1 && path[0] == '/') { snprintf(cwd, PATH_MAX, "%s", path); continue; }
        if (sscanf(line, "%15s %4095s", word, path) == 2 && !strcmp(word, "exec")) {}
        else if (sscanf(line, "%4095s", path) != 1 || path[0] != '/') continue;
        chdfs_stat st;
        if (chdfs_stat_path(fs, path, &st) || !S_ISREG(st.mode)) continue;
        char magic[4] = {0};
        chdfs_pread(fs, &st, magic, sizeof magic, 0);
        if (!memcmp(magic, "\x7f" "ELF", 4)) { snprintf(exe, PATH_MAX, "%s", path); found = 1; }
        else found = chd_find_game(fs, path, exe, cwd, depth + 1);
    }
    free(text);
    return found;
}

static void make_dirs(const char *path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
    mkdir(tmp, 0755);
}

/* Set the environment for the preload's CHD layer and return an fd of the
 * game binary to exec, or -1. */
static int chd_prepare(const char *chd_path, char *exe)
{
    char abs[PATH_MAX], cwd[PATH_MAX] = "", save[PATH_MAX];
    if (!realpath(chd_path, abs)) { perror(chd_path); return -1; }
    chdfs *fs = chdfs_open(abs);
    if (!fs) { fprintf(stderr, "%s: not a readable Gaelco CHD\n", abs); return -1; }
    if (!chd_find_game(fs, "/root/.xinitrc", exe, cwd, 0) && !chd_find_game(fs, "/etc/X11/xinit/xinitrc", exe, cwd, 0))
    {
        fprintf(stderr, "%s: no game found in its X session start\n", abs);
        chdfs_close(fs);
        return -1;
    }
    if (!cwd[0]) { snprintf(cwd, sizeof cwd, "%s", exe); *strrchr(cwd, '/') = 0; }

    const char *dir = getenv("GAELCO_SAVE_DIR");
    if (dir && *dir) snprintf(save, sizeof save, "%s", dir);
    else
    {
        const char *base = strrchr(abs, '/') + 1, *data = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
        size_t len = strlen(base);
        if (len > 4 && !strcasecmp(base + len - 4, ".chd")) len -= 4;
        if (data && *data) snprintf(save, sizeof save, "%s/gaelco-loader/%.*s", data, (int)len, base);
        else snprintf(save, sizeof save, "%s/.local/share/gaelco-loader/%.*s", home ? home : "/tmp", (int)len, base);
    }
    char real_cwd[PATH_MAX * 2];
    snprintf(real_cwd, sizeof real_cwd, "%s%s", save, cwd);
    make_dirs(real_cwd);
    if (chdir(real_cwd)) perror(real_cwd);
    setenv("GAELCO_CHD", abs, 1);
    setenv("GAELCO_SAVE_DIR", save, 1);
    setenv("GAELCO_CWD", cwd, 1);

    chdfs_stat st;
    int fd = chdfs_stat_path(fs, exe, &st) ? -1 : memfd_create(strrchr(exe, '/') + 1, 0);
    static char buf[1 << 16];
    for (uint64_t off = 0; fd >= 0 && off < st.size;)
    {
        ssize_t n = chdfs_pread(fs, &st, buf, sizeof buf, off);
        if (n <= 0 || write(fd, buf, (size_t)n) != n) { close(fd); fd = -1; break; }
        off += (uint64_t)n;
    }
    chdfs_close(fs);
    if (fd < 0) fprintf(stderr, "%s: cannot read %s\n", abs, exe);
    return fd;
}

int main(int argc, char **argv)
{
    if (argc < 2)
    {
        fprintf(stderr, "Usage: %s <program|game.chd> [args...]\n", argv[0]);
        return 1;
    }

    char exe_path[PATH_MAX];
    char preload_path[PATH_MAX];

    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);

    if (len < 0)
    {
        perror("readlink /proc/self/exe");
        return 1;
    }

    exe_path[len] = '\0';

    char *slash = strrchr(exe_path, '/');

    if (!slash)
    {
        fprintf(stderr, "Unable to determine executable directory\n");
        return 1;
    }

    *slash = '\0';

    snprintf(preload_path, sizeof(preload_path), "%s/gaelco-preload.so", exe_path);

    const char *old_ld_library_path = getenv("LD_LIBRARY_PATH");

    char ld_library_path[4096];

    if (old_ld_library_path && old_ld_library_path[0] != '\0')
    {
        snprintf(ld_library_path, sizeof(ld_library_path), "%s:.", old_ld_library_path);
    }
    else
    {
        snprintf(ld_library_path, sizeof(ld_library_path), ".");
    }

    if (setenv("LD_LIBRARY_PATH", ld_library_path, 1) != 0)
    {
        perror("setenv LD_LIBRARY_PATH");
        return 1;
    }

    if (setenv("LD_PRELOAD", preload_path, 1) != 0)
    {
        perror("setenv LD_PRELOAD");
        return 1;
    }

    size_t alen = strlen(argv[1]);

    if (alen > 4 && !strcasecmp(argv[1] + alen - 4, ".chd"))
    {
        static char exe[PATH_MAX];
        int fd = chd_prepare(argv[1], exe);

        if (fd < 0)
            return 1;

        /* by path, and left open: box64 runs an i386 game in a new process
         * that opens it again */
        char fd_path[64];
        snprintf(fd_path, sizeof fd_path, "/proc/self/fd/%d", fd);
        argv[1] = fd_path;
        execve(fd_path, &argv[1], environ);
        perror("execve");
        return 1;
    }

    execvp(argv[1], &argv[1]);

    perror("execvp");
    return 1;
}