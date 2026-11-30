// SPDX-License-Identifier: GPL-2.0-or-later
/* The setting file against a directory, the reset reason and the verdict. */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../src/setting.h"
#include "../src/state.h"

static int dir;

static int same(struct setting a, struct setting b)
{
    return a.def == b.def && a.trying == b.trying && a.since == b.since;
}

static void raw(const char *s, size_t n)
{
    unlinkat(dir, "bootmenu", 0);
    int fd = openat(dir, "bootmenu", O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && write(fd, s, n) == (ssize_t)n && !close(fd));
}

static size_t content(char *b, size_t n)
{
    int fd = openat(dir, "bootmenu", O_RDONLY);
    ssize_t r = read(fd, b, n);
    assert(fd >= 0 && r >= 0 && !close(fd));
    return r;
}

static int reads(struct setting *s)
{
    *s = (struct setting){9, 9, 9};
    int r = setting_read(dir, s);
    assert(r == 1 || same(*s, (struct setting){0}));
    return r;
}

int main(int argc, char **argv)
{
    static const struct setting all[] = {{0, 0, 0}, {1, 0, 0}, {2, 0, 0}, {2, 1, 1796047359}, {1, 1, 0}};
    enum { N = sizeof(all) / sizeof(*all) };
    char path[256], line[N][256], b[256];
    size_t len = 0;
    struct setting s;

    assert(argc == 2);
    snprintf(path, sizeof(path), "%s/cache", argv[1]);
    assert(!mkdir(path, 0700));
    dir = open(path, O_RDONLY | O_DIRECTORY);

    assert(reads(&s) == 0); /* none */
    raw("", 0);
    assert(reads(&s) == 0);
    unlinkat(dir, "bootmenu", 0);

    for (int i = 0; i < N; i++) {
        assert(setting_write(dir, &all[i]) == 0);
        assert(reads(&s) == 1 && same(s, all[i]));
        size_t n = content(line[i], sizeof(line[i]));
        assert((!i || n == len) && line[i][n - 1] == '\n');
        len = n;
    }
    struct stat st;
    assert(!fstatat(dir, "bootmenu", &st, 0) && st.st_mode == (S_IFREG | 0600));
    assert(setting_write(dir, &(struct setting){-1, 0, 0}) < 0);
    assert(setting_write(dir, &(struct setting){SLOT_N + 1, 0, 0}) < 0);
    assert(setting_write(dir, &(struct setting){1, 1, -1}) < 0);

    /* damage: every cut, every bit, something behind it */
    for (int i = 0; i < N; i++) {
        for (size_t n = 1; n < len; n++) {
            raw(line[i], n);
            assert(reads(&s) == -1);
        }
        for (size_t n = 0; n < len * 8; n++) {
            memcpy(b, line[i], len);
            b[n / 8] ^= 1 << n % 8;
            raw(b, len);
            assert(reads(&s) == -1);
        }
        memcpy(b, line[i], len);
        b[len] = 0;
        raw(b, len + 1);
        assert(reads(&s) == -1);
    }
    memset(b, 0, sizeof(b));
    raw(b, len);
    assert(reads(&s) == -1);
    memset(b, 0xff, sizeof(b));
    raw(b, len);
    assert(reads(&s) == -1);

    /* power loss in the middle of a rewrite: the old line, the new one, or damaged */
    for (int i = 0; i < N; i++)
        for (int j = 0; j < N; j++)
            for (size_t n = 0; n <= len; n++) {
                memcpy(b, line[j], n);
                memcpy(b + n, line[i] + n, len - n);
                raw(b, len);
                int r = reads(&s);
                if (!memcmp(b, line[i], len))
                    assert(r == 1 && same(s, all[i]));
                else if (!memcmp(b, line[j], len))
                    assert(r == 1 && same(s, all[j]));
                else
                    assert(r == -1);
            }

    /* the checksum of another line */
    for (int i = 0; i < N; i++)
        for (int j = 0; j < N; j++) {
            memcpy(b, line[i], len - 9);
            memcpy(b + len - 9, line[j] + len - 9, 9);
            raw(b, len);
            assert(reads(&s) == (i == j ? 1 : -1));
        }

    raw("garbage that is longer than the line of the setting, so that the rest has to be cut off", 87);
    assert(reads(&s) == -1 && setting_write(dir, &all[3]) == 0 && reads(&s) == 1 && same(s, all[3]));

    /* no room: a failed write reports it */
    unlinkat(dir, "bootmenu", 0);
    signal(SIGXFSZ, SIG_IGN);
    struct rlimit old, small = {10, RLIM_INFINITY};
    getrlimit(RLIMIT_FSIZE, &old);
    small.rlim_max = old.rlim_max;
    setrlimit(RLIMIT_FSIZE, &small);
    assert(setting_write(dir, &all[2]) < 0);
    setrlimit(RLIMIT_FSIZE, &old);
    assert(reads(&s) == -1);

    /* not a regular file */
    unlinkat(dir, "bootmenu", 0);
    assert(!mkdirat(dir, "bootmenu", 0700));
    assert(reads(&s) == -1 && setting_write(dir, &all[2]) < 0);
    unlinkat(dir, "bootmenu", AT_REMOVEDIR);
    assert(!symlinkat("elsewhere", dir, "bootmenu"));
    assert(reads(&s) == -1 && setting_write(dir, &all[2]) < 0 && faccessat(dir, "elsewhere", F_OK, 0) < 0);
    unlinkat(dir, "bootmenu", 0);
    assert(!mkfifoat(dir, "bootmenu", 0600));
    assert(reads(&s) == -1 && setting_write(dir, &all[2]) < 0);

#define R "sec_debug_reset_reason.reset_reason="
    static const struct { const char *cmdline; int reason; } c[] = {
        {"", -1}, {"console=ram", -1},
        {R "7", 7}, {"a=1 " R "13 b=2\n", 13}, {"\t" R "4\n", 4},
        {"sec_reset.reset_reason=7", -1},
        {"sec_reset.reset_reason=4 " R "7 sec_reset.reset_reason=4", 7},
        {"sec_debug.reset_reason=7", -1}, {"reset_reason=7", -1},
        {"x" R "7", -1}, {"androidboot." R "7", -1}, {"a=" R "7", -1},
        {"sec_debug_reset_reason.reset_reason_extra=7", -1}, {"sec_debug_reset_reason.reset_reason", -1},
        {R, -1}, {R " 7", -1}, {R "7x", -1}, {R "x7", -1}, {R "-7", -1}, {R "+7", -1}, {R "0x7", -1},
        {R "7,7", -1}, {R "\"7\"", -1}, {R "7777777777777", -1}, {R "007", 7},
        {R "7 " R "4", -1}, {R "4 " R "7", -1}, {R "7 " R "7", -1}, {R "x " R "7", -1}, {R "7 " R "7 " R "7", -1},
    };
    for (unsigned i = 0; i < sizeof(c) / sizeof(*c); i++)
        if (reset_reason(c[i].cmdline) != c[i].reason) {
            printf("'%s': %d\n", c[i].cmdline, reset_reason(c[i].cmdline));
            return 1;
        }

    const long long t = 1796047359, h = 3600;
    for (int r = -1; r < 300; r++) {
        int calm = r == 1 || r == 5 || r == 7 || r == 8 || r == 9 || r == 13, need = calm ? 180 : 1800;
        assert(!start_was_good(r, t, t) && !start_was_good(r, t, t + need - 1));
        assert(start_was_good(r, t, t + need) && start_was_good(r, t, t + 1000 * h));
        assert(!start_was_good(r, t, t - 1) && !start_was_good(r, t, 0) && !start_was_good(r, t, -1));
        assert(start_was_good(r, 0, need) && !start_was_good(r, -1, t));
    }
    assert(!start_was_good(7, t, t + 60));                                    /* restart after 1 min */
    assert(!start_was_good(4, t, t + 300) && start_was_good(4, t, t + 5 * h)); /* panic */
    puts("setting: ok");
    return 0;
}
