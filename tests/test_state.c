// SPDX-License-Identifier: GPL-2.0-or-later
/* dsu_scan/dsu_arm against a directory tree, with a model of CanBootIntoGsi. */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../src/state.h"

extern int (*dsu_fault)(void);

static char root[256];

static const char *path(const char *rel)
{
    static char p[2][512];
    static int i;
    i = !i;
    snprintf(p[i], sizeof(p[i]), "%s/gsi/dsu/%s", root, rel);
    return p[i];
}

static void put(const char *rel, const char *s, mode_t mode)
{
    FILE *f = fopen(path(rel), "w");
    assert(f && fputs(s, f) >= 0);
    assert(!fclose(f) && !chmod(path(rel), mode));
}

static const char *get(const char *rel)
{
    static char b[2][256];
    static int i;
    i = !i;
    FILE *f = fopen(path(rel), "r");
    if (!f)
        return NULL;
    b[i][fread(b[i], 1, 255, f)] = 0;
    fclose(f);
    return b[i];
}

static int rm(const char *p, const struct stat *s, int t, struct FTW *f)
{
    (void)s; (void)t; (void)f;
    return remove(p);
}

/* the state of the watch after a DSU boot */
static void reset(void)
{
    char p[512];
    nftw(root, rm, 8, FTW_DEPTH | FTW_PHYS);
    assert(!mkdir(root, 0755));
    snprintf(p, sizeof(p), "%s/gsi", root);
    assert(!mkdir(p, 0771));
    snprintf(p, sizeof(p), "%s/vold", root);
    assert(!mkdir(p, 0700));
    strcat(p, "/key");
    FILE *f = fopen(p, "w");
    fputs("secret", f);
    fclose(f);
    assert(!mkdir(path(""), 0771));
    assert(!mkdir(path("dsu"), 0755));
    assert(!mkdir(path("asteroid"), 0755));
    put("dsu/lp_metadata", "lp", 0600);
    put("dsu/install_dir", "/data/gsi/dsu/", 0600);
    put("dsu/complete", "OK", 0644);
    put("asteroid/lp_metadata", "lp", 0600);
    put("install_status", "disabled", 0644);
    put("active", "dsu", 0664);
    put("one_shot_boot", "1", 0644);
    put("lp_names", "system_gsi", 0664);
}

static int fd(void)
{
    int f = open(root, O_RDONLY | O_DIRECTORY);
    assert(f >= 0);
    return f;
}

static enum dsu_state scan(unsigned *m)
{
    int f = fd();
    enum dsu_state s = dsu_scan(f, m);
    close(f);
    return s;
}

static int arm(int slot)
{
    int f = fd(), r = dsu_arm(f, slot);
    close(f);
    return r;
}

/* CanBootIntoGsi() of libgsi.cpp (android-14.0.0_r50), with its side effect */
static int model_boot(void)
{
    const char *key = get("install_status");
    if (!key)
        return 0;
    char *end;
    long n = strtol(key, &end, 10);
    if (*key && !*end) {
        if (n + 1 > 1)
            return 0;
        char next[24];
        if (!access(path("one_shot_boot"), F_OK))
            strcpy(next, "disabled");
        else
            snprintf(next, sizeof(next), "%ld", n + 1);
        int f = open(path("install_status"), O_WRONLY | O_NOFOLLOW);
        assert(f >= 0 && write(f, next, strlen(next)) == (ssize_t)strlen(next));
        close(f);
        return 1;
    }
    return !strcmp(key, "ok");
}

static int eq(const char *rel, const char *want)
{
    const char *s = get(rel);
    return s && !strcmp(s, want);
}

static int countdown, failed;
static int fail_at(void) { return countdown-- == 0 ? (failed = 1) : 0; }
static int die_at(void) { if (countdown-- == 0) _exit(0); return 0; }

static mode_t mode(const char *rel)
{
    struct stat st;
    assert(!lstat(path(rel), &st));
    return st.st_mode;
}

static void test_scan(void)
{
    unsigned m;
    reset();
    assert(scan(&m) == DSU_IDLE && m == 3);
    remove(path("asteroid/lp_metadata"));
    assert(scan(&m) == DSU_IDLE && m == 1);
    put("asteroid/lp_metadata", "", 0600);
    assert(scan(&m) == DSU_IDLE && m == 1);
    remove(path("asteroid/lp_metadata"));
    assert(!symlink("../dsu/lp_metadata", path("asteroid/lp_metadata")));
    assert(scan(&m) == DSU_IDLE && m == 1);
    remove(path("dsu/lp_metadata"));
    assert(!mkdir(path("dsu/lp_metadata"), 0700));
    assert(scan(&m) == DSU_IDLE && m == 0);

    static const struct { const char *s; enum dsu_state want; } st[] = {
        {"0", DSU_ARMED}, {"ok", DSU_ARMED}, {"-1", DSU_ARMED}, {"1", DSU_IDLE}, {"2", DSU_IDLE},
        {"disabled", DSU_IDLE}, {"", DSU_IDLE}, {"0isabled", DSU_IDLE}, {"ok\n", DSU_IDLE},
        {"wipe", DSU_UNUSABLE},
    };
    for (unsigned i = 0; i < sizeof(st) / sizeof(*st); i++) {
        reset();
        put("install_status", st[i].s, 0644);
        assert(scan(&m) == st[i].want);
        /* never reported as idle when init would boot DSU */
        if (model_boot())
            assert(st[i].want == DSU_ARMED);
    }
    reset();
    remove(path("install_status"));
    assert(scan(&m) == DSU_UNUSABLE && arm(0) < 0 && !get("install_status"));
    reset();
    remove(path("active"));
    assert(scan(&m) == DSU_UNUSABLE && arm(0) < 0 && !get("active"));
    reset();
    remove(path("install_status"));
    assert(!mkfifo(path("install_status"), 0644));
    assert(scan(&m) == DSU_UNUSABLE);
    reset();
    nftw(path(""), rm, 8, FTW_DEPTH | FTW_PHYS);
    assert(scan(&m) == DSU_UNUSABLE && arm(0) < 0);
}

static void test_arm(void)
{
    unsigned m;
    for (int slot = 0; slot < SLOT_N; slot++) {
        for (int fresh = 0; fresh < 2; fresh++) {
            reset();
            if (fresh)
                remove(path("one_shot_boot"));
            umask(077); /* must not matter */
            assert(arm(slot) == 0);
            umask(022);
            assert(eq("install_status", "0") && eq("active", slot_name[slot]) && eq("one_shot_boot", "1"));
            assert(mode("install_status") == (S_IFREG | 0644) && mode("active") == (S_IFREG | 0664) &&
                   mode("one_shot_boot") == (S_IFREG | 0644));
            assert(eq("lp_names", "system_gsi") && eq("dsu/complete", "OK") && eq("../../vold/key", "secret"));
            /* armed: no menu, and no second arming */
            assert(scan(&m) == DSU_ARMED && arm(slot) < 0);
            /* exactly one boot */
            assert(model_boot() && eq("install_status", "disabled") && !model_boot());
            assert(scan(&m) == DSU_IDLE && m == 3);
        }
    }
    reset();
    put("active", "asteroid", 0664);
    assert(arm(0) == 0 && eq("active", "dsu")); /* shorter than before */
    /* states that must be left alone */
    reset();
    put("install_status", "wipe", 0644);
    assert(arm(0) < 0 && eq("install_status", "wipe") && eq("active", "dsu"));
    reset();
    remove(path("asteroid/lp_metadata"));
    assert(arm(1) < 0 && eq("install_status", "disabled") && eq("active", "dsu"));
    assert(arm(-1) < 0 && arm(SLOT_N) < 0);
    /* symbolic links are not followed */
    reset();
    remove(path("one_shot_boot"));
    assert(!symlink("../../vold/key", path("one_shot_boot")));
    assert(arm(1) < 0 && eq("../../vold/key", "secret") && eq("install_status", "disabled") && eq("active", "dsu"));
    reset();
    remove(path("active"));
    assert(!symlink("../../vold/key", path("active")));
    assert(arm(1) < 0 && eq("../../vold/key", "secret") && eq("install_status", "disabled"));
    /* torn status from an interrupted write heals */
    reset();
    put("install_status", "0isabled", 0644);
    assert(arm(1) == 0 && eq("install_status", "0"));
}

/* A write error at every step: One UI, and the old state. */
static void test_errors(void)
{
    int n;
    for (n = 0;; n++) {
        for (int fresh = 0; fresh < 2; fresh++) {
            reset();
            if (fresh)
                remove(path("one_shot_boot"));
            countdown = n;
            failed = 0;
            dsu_fault = fail_at;
            int r = arm(1);
            dsu_fault = NULL;
            if (!failed) {
                assert(r == 0 && n == 8);
                printf("arming: %d write steps, each failed once\n", n);
                return;
            }
            assert(r < 0 && eq("install_status", "disabled") && eq("active", "dsu"));
            assert(fresh ? !get("one_shot_boot") : eq("one_shot_boot", "1"));
            assert(!model_boot());
        }
    }
}

/* Power loss before every step: One UI, unless the arming was complete. */
static void test_power_loss(void)
{
    for (int n = 0; n < 8; n++) {
        reset();
        remove(path("one_shot_boot"));
        pid_t p = fork();
        if (!p) {
            countdown = n;
            dsu_fault = die_at;
            arm(1);
            _exit(1);
        }
        int st;
        waitpid(p, &st, 0);
        assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
        assert(!model_boot());
        unsigned m;
        assert(scan(&m) == DSU_IDLE && m == 3 && arm(1) == 0);
    }
}

static void test_cmdline(void)
{
    static const struct { const char *s; int want; } c[] = {
        {"", 1},
        {"console=ram androidboot.mode=normal x", 1},
        {"androidboot.mode=unknown bootmode=0 androidboot.wirelessd=0 androidboot.boot_recovery=0\n", 1},
        {"androidboot.mode= androidboot.wirelessd=", 1},
        {"a androidboot.mode=charger b", 0},
        {"androidboot.mode=recovery", 0},
        {"androidboot.mode=normally", 0},
        {"x bootmode=2", 0},
        {"x androidboot.bootmode=2", 1},
        {"androidboot.wirelessd=1", 0},
        {"androidboot.wirelessd=10", 0},
        {"androidboot.boot_recovery=1\n", 0},
    };
    for (unsigned i = 0; i < sizeof(c) / sizeof(*c); i++)
        assert(cmdline_is_normal_boot(c[i].s) == c[i].want);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    snprintf(root, sizeof(root), "%s/metadata", argv[1]);
    umask(022);
    test_scan();
    test_arm();
    test_errors();
    test_power_loss();
    test_cmdline();
    puts("state: ok");
    return 0;
}
