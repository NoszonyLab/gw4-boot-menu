// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The setting is one line of fixed length, rewritten in place: a rewrite needs no
 * free space, and within one sector a power loss leaves the old or the new line.
 * Anything else fails the checksum.
 */
#define _GNU_SOURCE
#include "setting.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "state.h"

#define FILE_NAME "bootmenu"
#define LEN 66
_Static_assert(LEN <= 512, "one sector");

#define GOOD_AFTER 180        /* the hardware watchdog bites after 80 s */
#define GOOD_AFTER_CRASH 1800 /* a crash that late is not a failed start */

static const char *name(int def)
{
    return def ? slot_name[def - 1] : "oneui";
}

static uint32_t crc32(const char *p, size_t n)
{
    uint32_t c = ~0u;
    while (n--) {
        c ^= (unsigned char)*p++;
        for (int i = 0; i < 8; i++)
            c = c >> 1 ^ (c & 1 ? 0xedb88320u : 0);
    }
    return ~c;
}

static int format(char line[LEN + 1], const struct setting *s)
{
    if (s->def < 0 || s->def > SLOT_N || s->since < 0)
        return -1;
    int n = snprintf(line, LEN + 1, "gw4-boot-menu 1 %-10s %-8s %020lld ", name(s->def),
                     s->trying ? "trying" : "set", s->since);
    return n + 9 != LEN || snprintf(line + n, LEN + 1 - n, "%08x\n", crc32(line, n)) != 9 ? -1 : 0;
}

int setting_read(int dir, struct setting *s)
{
    static _Alignas(4096) char got[4096];
    char want[LEN + 1], def[16], state[16];
    struct stat st;

    *s = (struct setting){0};
    if (fstatat(dir, FILE_NAME, &st, AT_SYMLINK_NOFOLLOW) < 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISREG(st.st_mode))
        return -1;
    if (st.st_size == 0)
        return 0; /* created, but never written */
    int fd = openat(dir, FILE_NAME, O_RDONLY | O_DIRECT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    /* past the page cache: setting_write() checks with it what it wrote */
    ssize_t n = st.st_size == LEN ? pread(fd, got, sizeof(got), 0) : -1;
    close(fd);
    if (n != LEN)
        return -1;
    got[LEN] = 0;

    struct setting r = {0};
    if (sscanf(got, "gw4-boot-menu 1 %15s %15s %20lld ", def, state, &r.since) != 3)
        return -1;
    r.trying = !strcmp(state, "trying");
    while (r.def <= SLOT_N && strcmp(def, name(r.def)))
        r.def++;
    /* whatever it is, it has to be exactly what would be written for it */
    if (format(want, &r) < 0 || memcmp(got, want, LEN))
        return -1;
    *s = r;
    return 1;
}

int setting_write(int dir, const struct setting *s)
{
    char line[LEN + 1];
    struct setting now;
    struct stat st;

    if (format(line, s) < 0)
        return -1;
    int fd = openat(dir, FILE_NAME, O_WRONLY | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    int ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && pwrite(fd, line, LEN, 0) == LEN &&
             ftruncate(fd, LEN) == 0 && fsync(fd) == 0 && fsync(dir) == 0;
    if (close(fd) < 0)
        ok = 0;
    return ok && setting_read(dir, &now) == 1 && now.def == s->def && now.trying == s->trying &&
           now.since == s->since ? 0 : -1;
}

int reset_reason(const char *cmdline)
{
    static const char key[] = "sec_debug_reset_reason.reset_reason=";
    int reason = -1, seen = 0;

    for (const char *p = cmdline; *p;) {
        p += strspn(p, " \n\t");
        size_t n = strcspn(p, " \n\t"), k = sizeof(key) - 1;
        if (n >= k && !strncmp(p, key, k)) {
            size_t digits = strspn(p + k, "0123456789");
            reason = !seen++ && digits && digits <= 3 && k + digits == n ? atoi(p + k) : -1;
        }
        p += n;
    }
    return reason;
}

int start_was_good(int reason, long long since, long long now)
{
    /* RR_S, RR_M, RR_R, RR_B, RR_N of the kernel and 13, a reset with the keys:
     * a restart, or the power went. The rest are crashes or not known. */
    static const int calm[] = {1, 5, 7, 8, 9, 13};
    int need = GOOD_AFTER_CRASH;

    for (unsigned i = 0; i < sizeof(calm) / sizeof(*calm); i++)
        if (reason == calm[i])
            need = GOOD_AFTER;
    return since >= 0 && now >= since && now - since >= need;
}
