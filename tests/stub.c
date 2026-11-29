// SPDX-License-Identifier: GPL-2.0-or-later
/* Stands for the previous /init: reports on the console what it was given, in
 * lines starting with "stub:", and powers off. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

static FILE *con;
#define P(...) (fprintf(con, "stub: " __VA_ARGS__), fputs("\r\n", con))

static int cmp_names(const struct dirent **a, const struct dirent **b)
{
    return strcmp((*a)->d_name, (*b)->d_name);
}

static void list(const char *dir)
{
    struct dirent **e;
    struct stat st;
    char path[300];
    int n = scandir(dir, &e, NULL, cmp_names);
    for (int i = 0; i < n; i++) {
        if (!strcmp(e[i]->d_name, ".") || !strcmp(e[i]->d_name, ".."))
            continue;
        snprintf(path, sizeof(path), "%s/%s", dir, e[i]->d_name);
        lstat(path, &st);
        P("ls %s %o %d:%d", path, st.st_mode, (int)st.st_uid, (int)st.st_gid);
    }
}

static void lines(const char *path, const char *tag, const char *only)
{
    char b[512];
    FILE *f = fopen(path, "r");
    while (f && fgets(b, sizeof(b), f)) {
        b[strcspn(b, "\n")] = 0;
        if (!only || !strncmp(b, only, strlen(only)))
            P("%s %s", tag, b);
    }
    if (f)
        fclose(f);
}

static void same(const char *a, const char *b)
{
    FILE *f = fopen(a, "r"), *g = fopen(b, "r");
    long n = 0;
    int x, y;
    if (!f || !g) {
        P("compare %s %s: missing", a, b);
        return;
    }
    do {
        x = fgetc(f);
        y = fgetc(g);
        n++;
    } while (x == y && x != EOF);
    P("compare %s %s: %s", a, b, x == y ? "identical" : "DIFFERENT");
    fclose(f);
    fclose(g);
}

static void meta(void)
{
    static const char *const names[] = {"install_status", "active", "one_shot_boot", "lp_names"};
    char path[100], b[256];
    struct stat st;
    mkdir("/stubmeta", 0700);
    mknod("/stubblk", S_IFBLK | 0600, makedev(254, 1));
    if (mount("/stubblk", "/stubmeta", "ext4", MS_RDONLY, "noload") < 0) {
        P("meta: %s", strerror(errno));
        return;
    }
    for (int i = 0; i < 4; i++) {
        snprintf(path, sizeof(path), "/stubmeta/gsi/dsu/%s", names[i]);
        if (lstat(path, &st) < 0) {
            P("meta %s -", names[i]);
            continue;
        }
        FILE *f = fopen(path, "r");
        b[fread(b, 1, 200, f)] = 0;
        fclose(f);
        P("meta %s '%s' %o %d:%d", names[i], b, st.st_mode, (int)st.st_uid, (int)st.st_gid);
    }
    umount("/stubmeta");
}

int main(int argc, char **argv, char **envp)
{
    char b[300];
    mknod("/stubcon", S_IFCHR | 0600, makedev(204, 64));
    con = fopen("/stubcon", "we");
    setvbuf(con, NULL, _IOLBF, 0);
    P("pid %d argc %d", getpid(), argc);
    for (int i = 0; i < argc; i++)
        P("argv %s", argv[i]);
    for (; *envp; envp++)
        P("env %s", *envp);
    P("umask %o cwd %s", umask(022), getcwd(b, sizeof(b)));
    P("children %s", waitpid(-1, NULL, WNOHANG) < 0 && errno == ECHILD ? "none" : "SOME");
    list("/");
    list("/dev");
    list("/proc");
    list("/sys");
    same("/init", "/expected-init");
    P("mount proc %d", mount("proc", "/proc", "proc", 0, NULL));
    P("mount sys %d", mount("sysfs", "/sys", "sysfs", 0, NULL));
    P("mount dev %d", mount("tmpfs", "/dev", "tmpfs", 0, "mode=0755"));
    lines("/proc/self/mounts", "mounts", NULL);
    lines("/proc/self/status", "status", "SigB");
    lines("/proc/self/status", "status", "SigI");
    lines("/proc/self/status", "status", "SigC");
    lines("/proc/self/status", "status", "SigP");
    lines("/proc/self/status", "status", "Shd");
    ssize_t n = readlink("/proc/self/exe", b, sizeof(b) - 1);
    b[n < 0 ? 0 : n] = 0;
    P("exe %s", b);
    for (int i = 0; i < 64; i++) {
        snprintf(b, sizeof(b), "/proc/self/fd/%d", i);
        char t[200];
        n = readlink(b, t, sizeof(t) - 1);
        if (n > 0) {
            t[n] = 0;
            P("fd %d %s", i, t);
        }
    }
    meta();
    P("end");
    fflush(con);
    sync();
    reboot(RB_POWER_OFF);
    for (;;)
        pause();
}
