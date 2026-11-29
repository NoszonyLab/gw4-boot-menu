// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * DSU state on /metadata.
 *
 * The decision of first-stage init (CanBootIntoGsi, system/gsid/libgsi.cpp) and
 * the files of 'gsi_tool enable -s -d <slot>' (GsiService::EnableGsi,
 * system/gsid/gsi_service.cpp), all in /metadata/gsi/dsu:
 *
 *   install_status  "0" boots DSU once, "disabled" does not, "ok" always does
 *   one_shot_boot   exists: init writes "disabled" to install_status on the way
 *                   into DSU, so the boot after that is One UI again
 *   active          name of the slot
 *
 * gsid writes one_shot_boot, install_status, active. Here install_status comes
 * last: until its "0" is on the disk the next boot stays One UI. Files are
 * rewritten in place, so they keep their owner, mode and SELinux label.
 */
#define _GNU_SOURCE
#include "state.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

const char *const slot_name[SLOT_N] = {"dsu", "asteroid"};
const char *const slot_label[SLOT_N] = {"Pixel (Wear OS)", "AsteroidOS"};

#define STATUS "install_status"
#define ACTIVE "active"
#define ONE_SHOT "one_shot_boot"
#define LABEL "u:object_r:gsi_metadata_file:s0"
#define MAX_CONTENT 64

#ifdef TESTING
/* Called before every change of the file system; nonzero makes it fail. */
int (*dsu_fault)(void);
#define FAULT() (dsu_fault && dsu_fault())
#else
#define FAULT() 0
#endif

static int open_dsu_dir(int metadata_fd)
{
    const int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    int gsi = openat(metadata_fd, "gsi", flags);
    if (gsi < 0)
        return -1;
    int dsu = openat(gsi, "dsu", flags);
    close(gsi);
    return dsu;
}

static int is_regular(int dir, const char *name)
{
    struct stat st;
    return fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode);
}

/* Length of the content, -1 if it is not a readable regular file or too long. */
static int get(int dir, const char *name, char buf[MAX_CONTENT + 1])
{
    struct stat st;
    int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = -1;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size <= MAX_CONTENT)
        n = pread(fd, buf, MAX_CONTENT, 0);
    close(fd);
    if (n >= 0)
        buf[n] = 0;
    return (int)n;
}

static int put(int dir, const char *name, const char *content, int create)
{
    const size_t len = strlen(content);
    struct stat st;
    int created = 0, ok = 0;

    if (FAULT())
        return -1;
    int fd = openat(dir, name, O_WRONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT && create) {
        fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        created = fd >= 0;
    }
    if (fd < 0)
        return -1;
    if (created) {
        /* Nothing labels new files before the policy is loaded. If this fails,
         * 'restorecon_recursive /metadata' of init.rc does it. */
        if (fsetxattr(fd, "security.selinux", LABEL, sizeof(LABEL), 0) < 0)
            errno = 0;
        if (fchmod(fd, 0644) < 0)
            goto out;
    }
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode))
        goto out;
    if (pwrite(fd, content, len, 0) != (ssize_t)len || FAULT())
        goto out;
    if (ftruncate(fd, len) < 0 || fsync(fd) < 0)
        goto out;
    if (created && fsync(dir) < 0)
        goto out;
    ok = 1;
out:
    if (close(fd) < 0)
        ok = 0;
    char now[MAX_CONTENT + 1];
    return ok && get(dir, name, now) == (int)len && !memcmp(now, content, len) ? 0 : -1;
}

/* Does this install_status boot DSU (kMaxBootAttempts is 1)? */
static int boots_dsu(const char *status)
{
    char *end;
    if (!strcmp(status, "ok"))
        return 1;
    if (!*status)
        return 0;
    long v = strtol(status, &end, 0);
    return !*end && v <= 0;
}

static enum dsu_state scan_dir(int dir, unsigned *present)
{
    char status[MAX_CONTENT + 1], active[MAX_CONTENT + 1];
    *present = 0;
    if (get(dir, STATUS, status) < 0)
        return DSU_UNUSABLE;
    if (boots_dsu(status))
        return DSU_ARMED;
    if (!strcmp(status, "wipe") || get(dir, ACTIVE, active) < 0)
        return DSU_UNUSABLE;
    for (int i = 0; i < SLOT_N; i++) {
        struct stat st;
        int sd = openat(dir, slot_name[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (sd < 0)
            continue;
        if (is_regular(sd, "lp_metadata") && fstatat(sd, "lp_metadata", &st, 0) == 0 && st.st_size > 0)
            *present |= 1u << i;
        close(sd);
    }
    return DSU_IDLE;
}

enum dsu_state dsu_scan(int metadata_fd, unsigned *present)
{
    *present = 0;
    int dir = open_dsu_dir(metadata_fd);
    if (dir < 0)
        return DSU_UNUSABLE;
    enum dsu_state s = scan_dir(dir, present);
    close(dir);
    return s;
}

int dsu_arm(int metadata_fd, int slot)
{
    char old_active[MAX_CONTENT + 1];
    unsigned present;
    int had_one_shot, ret = -1;

    if (slot < 0 || slot >= SLOT_N)
        return -1;
    int dir = open_dsu_dir(metadata_fd);
    if (dir < 0)
        return -1;
    if (scan_dir(dir, &present) != DSU_IDLE || !(present & 1u << slot))
        goto out;
    if (get(dir, ACTIVE, old_active) < 0)
        goto out;
    had_one_shot = is_regular(dir, ONE_SHOT);

    if (put(dir, STATUS, "disabled", 0) == 0 &&
        put(dir, ACTIVE, slot_name[slot], 0) == 0 &&
        put(dir, ONE_SHOT, "1", 1) == 0 &&
        put(dir, STATUS, "0", 0) == 0) {
        ret = 0;
        goto out;
    }
    /* install_status first: the rest does not matter once it is "disabled" */
    put(dir, STATUS, "disabled", 0);
    put(dir, ACTIVE, old_active, 0);
    if (!had_one_shot && !FAULT())
        unlinkat(dir, ONE_SHOT, 0);
out:
    close(dir);
    return ret;
}

int cmdline_is_normal_boot(const char *cmdline)
{
    static const char mode[] = "androidboot.mode=", bootmode[] = "bootmode=",
                      wd[] = "androidboot.wirelessd=", rec[] = "androidboot.boot_recovery=";
    const char *p = cmdline;

    while (*p) {
        p += strspn(p, " \n\t");
        size_t n = strcspn(p, " \n\t");
#define VALUE(key) (n >= sizeof(key) - 1 && !strncmp(p, key, sizeof(key) - 1))
        if (VALUE(mode)) {
            const char *v = p + sizeof(mode) - 1;
            size_t vn = n - (sizeof(mode) - 1);
            if (vn && !(vn == 6 && !strncmp(v, "normal", 6)) && !(vn == 7 && !strncmp(v, "unknown", 7)))
                return 0;
        } else if (VALUE(bootmode)) {
            if (p[sizeof(bootmode) - 1] == '2') /* recovery, as in defex_lsm.c */
                return 0;
        } else if (VALUE(wd) || VALUE(rec)) {
            size_t kn = VALUE(wd) ? sizeof(wd) - 1 : sizeof(rec) - 1;
            if (n > kn && !(n == kn + 1 && p[kn] == '0'))
                return 0;
        }
#undef VALUE
        p += n;
    }
    return 1;
}
