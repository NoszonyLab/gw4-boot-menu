// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Boot menu of the Galaxy Watch 4, started by the kernel as /init.
 *
 * The previous /init (magiskinit) waits in /.bootmenu/init. It is put back
 * before anything else happens, and every way out of here, including a crash,
 * ends in executing it with the same arguments and environment. Nothing stays
 * mounted and /.bootmenu is gone by then. After a menu one process is left, which
 * keeps the framebuffer open (see hold_display).
 *
 * PID 1 reads the state of DSU, a child shows the menu, and PID 1 arms the
 * chosen slot after the child has ended in time with a valid answer. Everything
 * on the cache partition happens in children too, in a mount namespace that goes
 * away with them.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "menu.h"
#include "setting.h"
#include "state.h"
#include "supervise.h"

#define DIR_ "/.bootmenu"
#define PREV DIR_ "/init"
#define PROC DIR_ "/p"
#define SYS DIR_ "/s"
#define META DIR_ "/m"
#define CACHE DIR_ "/c"
#define BLK DIR_ "/blk"
#define CBLK DIR_ "/cblk"
#define KMSG DIR_ "/kmsg"
#define FB DIR_ "/fb"
#define EV DIR_ "/ev"

#define IDLE_MS 5000       /* menu without a key */
#define CAP_MS 20000       /* menu in total */
#define CHILD_MS 23000     /* the child, including the display */
#define DEVICE_MS 3000     /* wait for the eMMC */
#define DISPLAY_MS 1000    /* wait for the framebuffer and the keys */

#ifndef RTC
#define RTC "/class/rtc/rtc0/since_epoch"
#endif

#define CACHE_MS 5000      /* a child that reads or writes the setting */

/* Exit code of the menu: this plus the system (0: One UI, n: slot n - 1), plus 4
 * times the new default and one (0: no new one), plus 16 after a timeout. */
#define EXIT_CHOICE 0x40
/* Exit code of load(): this plus the default, plus 4 times the index in notes[]. */
#define EXIT_SETTING 0x40

/* Why a timeout starts One UI although that is not the default. The round screen
 * has room for 14 characters. */
enum { NOTE_NONE, NOTE_FAILED, NOTE_DAMAGED, NOTE_UNSAVED, NOTE_NO_CACHE, NOTE_GONE, NOTES };
static const char *const notes[NOTES] = {
    NULL, "start failed", "setting lost", "cannot save", "cannot read", "not installed",
};

_Static_assert(SLOT_N <= 2, "two bits in the exit codes");

static char **g_argv, **g_envp;
static int kmsg = -1;
static unsigned present;   /* slots on this watch, a bit each */
static char cmdline[8192];
static struct setting setting; /* what is set, or what save() writes */
static int note;

static void say(const char *fmt, ...)
{
    char buf[160];
    if (kmsg < 0)
        return;
    int n = snprintf(buf, sizeof(buf), "<6>bootmenu: ");
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(buf + n, sizeof(buf) - n - 1, fmt, ap);
    va_end(ap);
    if (k < 0)
        return;
    n += k;
    if (n > (int)sizeof(buf) - 2)
        n = sizeof(buf) - 2;
    buf[n++] = '\n';
    ssize_t w = write(kmsg, buf, n);
    (void)w;
}

static void sleep_ms(int ms)
{
    struct timespec t = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}

static int read_file(const char *path, char *buf, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    size_t n = 0;
    ssize_t r;
    while (n < size - 1 && (r = read(fd, buf + n, size - 1 - n)) > 0)
        n += r;
    close(fd);
    buf[n] = 0;
    return (int)n;
}

/* Opens the character device that sysfs describes, through a short-lived node. */
static int open_dev(const char *sysfs_dev, const char *node, int flags)
{
    char buf[32];
    unsigned ma, mi;
    if (read_file(sysfs_dev, buf, sizeof(buf)) <= 0 || sscanf(buf, "%u:%u", &ma, &mi) != 2)
        return -1;
    unlink(node);
    if (mknod(node, S_IFCHR | 0600, makedev(ma, mi)) < 0)
        return -1;
    int fd = open(node, flags | O_CLOEXEC);
    unlink(node);
    return fd;
}

/* ---------- the menu (child) ---------- */

static struct fb_var_screeninfo var;
static int fb_fd = -1;

static void pan(void *ctx)
{
    (void)ctx;
    var.yoffset = 0;
    var.activate = FB_ACTIVATE_NOW;
    if (ioctl(fb_fd, FBIOPAN_DISPLAY, &var) < 0)
        say("pan: %s", strerror(errno));
}

/* Bit of a sysfs input bitmap: 64-bit words in hex, most significant first. */
static int caps_bit(const char *event, const char *which, int bit)
{
    char path[128], buf[1024], *word[32];
    int n = 0;
    snprintf(path, sizeof(path), SYS "/class/input/%s/device/capabilities/%s", event, which);
    if (read_file(path, buf, sizeof(buf)) <= 0)
        return 0;
    for (char *p = strtok(buf, " \n"); p && n < 32; p = strtok(NULL, " \n"))
        word[n++] = p;
    int w = bit / 64;
    return w < n && (strtoull(word[n - 1 - w], NULL, 16) >> (bit % 64) & 1);
}

/* Only plain key devices: opening the touchscreen starts its controller. */
static int is_key_device(const char *event)
{
    return caps_bit(event, "ev", EV_KEY) && !caps_bit(event, "ev", EV_ABS) &&
           !caps_bit(event, "ev", EV_REL) &&
           (caps_bit(event, "key", MENU_KEY_OK) || caps_bit(event, "key", MENU_KEY_NEXT));
}

static int open_keys(struct menu *m)
{
    DIR *d = opendir(SYS "/class/input");
    struct dirent *e;
    int have_ok = 0;

    m->nin = 0;
    while (d && (e = readdir(d)) && m->nin < MENU_FDS) {
        char path[300];
        if (strncmp(e->d_name, "event", 5) || !is_key_device(e->d_name))
            continue;
        snprintf(path, sizeof(path), SYS "/class/input/%s/dev", e->d_name);
        int fd = open_dev(path, EV, O_RDONLY | O_NONBLOCK);
        if (fd < 0)
            continue;
        have_ok |= caps_bit(e->d_name, "key", MENU_KEY_OK);
        m->in[m->nin].fd = fd;
        m->in[m->nin++].events = POLLIN;
    }
    if (d)
        closedir(d);
    return have_ok ? 0 : -1;
}

static int open_display(struct menu *m)
{
    struct fb_fix_screeninfo fix;
    char bpp[16];

    if (read_file(SYS "/class/graphics/fb0/bits_per_pixel", bpp, sizeof(bpp)) <= 0 || atoi(bpp) != 32) {
        say("fb0 is not 32 bpp");
        return -1;
    }
    fb_fd = open_dev(SYS "/class/graphics/fb0/dev", FB, O_RDWR);
    if (fb_fd < 0)
        return -1;
    if (ioctl(fb_fd, FBIOGET_VSCREENINFO, &var) < 0 || ioctl(fb_fd, FBIOGET_FSCREENINFO, &fix) < 0)
        return -1;
    say("fb0 %s %ux%u, %u bpp, line %u, %u bytes", fix.id, var.xres, var.yres, var.bits_per_pixel,
        fix.line_length, fix.smem_len);
    m->w = var.xres;
    m->h = var.yres;
    m->stride = fix.line_length / 4;
    if (var.bits_per_pixel != 32 || m->w < 300 || m->w > 2000 || m->h < 300 || m->h > 2000 ||
        m->stride < m->w || (uint64_t)fix.line_length * m->h > fix.smem_len)
        return -1;
    m->fb = mmap(NULL, fix.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd, 0);
    m->back = mmap(NULL, (size_t)m->w * m->h * 4, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m->fb == MAP_FAILED || m->back == MAP_FAILED)
        return -1;
    /* decon: the state after the boot splash is INIT, pan needs ON */
    if (ioctl(fb_fd, FBIOBLANK, FB_BLANK_UNBLANK) < 0)
        return -1;
    m->present = pan;
    return 0;
}

/* Shows up in ps: the strings of argv and envp follow each other on the stack. */
static void set_name(const char *name)
{
    char *end = g_argv[0];
    for (int i = 0; g_argv[i]; i++)
        if (g_argv[i] == end)
            end += strlen(end) + 1;
    for (int i = 0; g_envp[i]; i++)
        if (g_envp[i] == end)
            end += strlen(end) + 1;
    size_t room = end - g_argv[0];
    if (room > strlen(name)) {
        memset(g_argv[0], 0, room);
        strcpy(g_argv[0], name);
    }
    prctl(PR_SET_NAME, name);
}

/* decon_release() turns the panel off when an open file of the framebuffer goes
 * away, even if others are left. This process inherits ours and keeps it until
 * the shutdown, so the last frame stays on the panel until the composer draws. */
static void __attribute__((noreturn)) hold(struct menu *m, size_t fb_size)
{
    sigset_t none;

    prctl(PR_SET_PDEATHSIG, 0);
    setsid();
    for (int s = 1; s < NSIG; s++)
        signal(s, s == SIGTERM ? SIG_DFL : SIG_IGN);
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
    set_name("bootmenu-hold");
    munmap(m->fb, fb_size);
    munmap(m->back, (size_t)m->w * m->h * 4);
    if (chdir("/") < 0)
        errno = 0;
    for (int fd = 0; fd < 1024; fd++) /* closes the pipe of hold_display() too */
        if (fd != fb_fd)
            close(fd);
    for (;;)
        pause();
}

static void hold_display(struct menu *m)
{
    int ready[2] = {-1, -1};
    struct fb_fix_screeninfo fix;

    if (ioctl(fb_fd, FBIOGET_FSCREENINFO, &fix) == 0 && pipe2(ready, O_CLOEXEC) == 0) {
        pid_t pid = fork();
        if (pid == 0)
            hold(m, fix.smem_len);
        close(ready[1]);
        if (pid > 0) {
            /* until it has let go of everything else */
            struct pollfd p = {.fd = ready[0], .events = POLLIN};
            poll(&p, 1, 500);
            return;
        }
    }
    say("cannot hold the display: %s", strerror(errno));
}

static void survive_oom(void)
{
    int fd = open(PROC "/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    if (write(fd, "-1000", 5) != 5)
        say("oom_score_adj: %s", strerror(errno));
    close(fd);
}

static int menu_child(void)
{
    static struct menu m;
    int sys_of[MENU_MAX] = {0}, n = 1, ok = 0;

#ifdef FAULT_HANG
    signal(SIGALRM, SIG_IGN);
    for (;;)
        pause();
#endif
#ifdef FAULT_SEGV
    { int *volatile bad = (int *)8; *bad = 1; }
#endif
    m.label[0] = "One UI";
    m.def = setting.def ? -1 : 0;
    for (int i = 0; i < SLOT_N && n < MENU_MAX; i++) {
        if (present & 1u << i) {
            m.label[n] = slot_label[i];
            if (setting.def == i + 1)
                m.def = n;
            sys_of[n++] = i + 1;
        }
    }
    m.n = n;
    m.fallback = note ? 0 : m.def;
    m.note = notes[note];
    m.idle_ms = IDLE_MS;
    m.cap_ms = CAP_MS;

    for (int t = 0; t <= DISPLAY_MS && !ok; t += 50) {
        ok = access(SYS "/class/graphics/fb0/dev", R_OK) == 0 && open_keys(&m) == 0;
        if (!ok) {
            while (m.nin)
                close(m.in[--m.nin].fd);
            sleep_ms(50);
        }
    }
    if (!ok) {
        say("no framebuffer or no keys");
        return 1;
    }
    if (open_display(&m) < 0) {
        say("no display: %s", strerror(errno));
        return 1;
    }
    int sel = menu_run(&m);
    survive_oom(); /* inherited by the process that holds the display */
    hold_display(&m);
    close(fb_fd); /* here, not in exit: without hold() the panel goes off now */
    return EXIT_CHOICE + sys_of[sel] + 4 * (m.new_def < 0 ? 0 : sys_of[m.new_def] + 1) + 16 * !!m.timed_out;
}

/* ---------- partitions ---------- */

/* Node of the partition with this name, if there is exactly one. */
static int make_node(const char *name, const char *node)
{
    char path[300], buf[512], line[40];
    int found = 0;
    unsigned ma = 0, mi = 0;
    DIR *d = opendir(SYS "/class/block");
    struct dirent *e;

    snprintf(line, sizeof(line), "\nPARTNAME=%s\n", name);
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.')
            continue;
        snprintf(path, sizeof(path), SYS "/class/block/%s/uevent", e->d_name);
        if (read_file(path, buf, sizeof(buf)) <= 0 || !strstr(buf, line))
            continue;
        char *a = strstr(buf, "MAJOR="), *b = strstr(buf, "MINOR=");
        if (!a || !b || sscanf(a, "MAJOR=%u", &ma) != 1 || sscanf(b, "MINOR=%u", &mi) != 1)
            continue;
        found++;
    }
    if (d)
        closedir(d);
    if (found != 1)
        return -1;
    unlink(node);
    return mknod(node, S_IFBLK | 0600, makedev(ma, mi));
}

/* ext4 without recorded errors. A journal to replay is fine: the mount of
 * first-stage init would replay it too. */
static int ext4_is_sane(const char *node)
{
    unsigned char sb[64];
    int fd = open(node, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    ssize_t n = pread(fd, sb, sizeof(sb), 1024);
    close(fd);
    /* s_magic at 56, s_state at 58: 1 clean, 2 errors */
    return n == sizeof(sb) && sb[56] == 0x53 && sb[57] == 0xef && (sb[58] & 3) == 1;
}

static int mount_fs(const char *node, const char *dir, int rw)
{
    unsigned long flags = MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_NOATIME | (rw ? 0 : MS_RDONLY);
    struct statvfs st;

    if (!ext4_is_sane(node))
        return -1;
    /* not the errors=panic of fstab */
    if (mount(node, dir, "ext4", flags, "errors=remount-ro") < 0)
        return -1;
    if (statvfs(dir, &st) < 0 || (rw && (st.f_flag & ST_RDONLY))) {
        umount2(dir, MNT_DETACH);
        return -1;
    }
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        umount2(dir, MNT_DETACH);
    return fd;
}

static void umount_fs(const char *dir, int fd)
{
    close(fd);
    for (int i = 0; i < 20; i++) {
        if (umount(dir) == 0)
            return;
        sleep_ms(50);
    }
    say("umount of %s: %s", dir, strerror(errno));
    umount2(dir, MNT_DETACH);
}

/* ---------- the setting (children) ---------- */

static long long rtc_now(void)
{
    char buf[32], *end;
    if (read_file(SYS RTC, buf, sizeof(buf)) <= 0)
        return -1;
    long long t = strtoll(buf, &end, 10);
    return end != buf && *end == '\n' ? t : -1;
}

static int mount_cache(int rw)
{
    if (make_node("cache", CBLK) < 0 || unshare(CLONE_NEWNS) < 0)
        return -1;
    int fd = mount_fs(CBLK, CACHE, rw);
#ifdef FAULT_CACHE
    signal(SIGALRM, SIG_IGN);
    while (rw >= FAULT_CACHE)
        pause();
#endif
    return fd;
}

/* Writes the setting. */
static int save(void)
{
    int fd, r;
#ifdef FAULT_SAVE
    return 1;
#endif
    if (setting.trying)
        setting.since = rtc_now();
    if ((fd = mount_cache(1)) < 0)
        return 1;
    r = setting_write(fd, &setting);
    umount_fs(CACHE, fd);
    return r ? 1 : EXIT_SETTING;
}

/* Reads the setting, and judges the start that it may tell about: once, so the
 * verdict is written down before the menu. */
static int load(void)
{
    int fd, r, why = NOTE_NONE;
    if ((fd = mount_cache(0)) < 0)
        return 1;
    r = setting_read(fd, &setting);
    umount_fs(CACHE, fd);
    if (r < 0)
        why = NOTE_DAMAGED;
    if (setting.trying) {
        int reason = reset_reason(cmdline);
        long long now = rtc_now();
        int good = start_was_good(reason, setting.since, now);
        say("%s was started at %lld, now %lld, reset reason %d: %s", slot_name[setting.def - 1], setting.since,
            now, reason, good ? "good" : "failed");
        setting.trying = 0;
        why = save() != EXIT_SETTING ? NOTE_UNSAVED : good ? NOTE_NONE : NOTE_FAILED;
    }
    return EXIT_SETTING + setting.def + 4 * why;
}

static void read_setting(void)
{
    int code = supervise(load, CACHE_MS);

    note = NOTE_NO_CACHE;
    if (code >= EXIT_SETTING) {
        setting.def = (code - EXIT_SETTING) % 4;
        note = (code - EXIT_SETTING) / 4;
    }
    if (setting.def > SLOT_N || note >= NOTES) {
        setting.def = 0;
        note = NOTE_NO_CACHE;
    }
    if (!note && setting.def && !(present & 1u << (setting.def - 1)))
        note = NOTE_GONE;
    say("default %d, %s", setting.def, note ? notes[note] : "ok");
}

/* The result of the menu, after what it means for the setting. */
static int settle(int sys, int new_def, int timed_out)
{
    const int trying = timed_out && sys;

    if (new_def < 0 && !trying)
        return sys;
    setting.def = new_def < 0 ? sys : new_def;
    setting.trying = trying;
    setting.since = 0;
    if (supervise(save, CACHE_MS) == EXIT_SETTING)
        return sys;
    say("the setting is not saved");
    return timed_out ? 0 : sys;
}

/* ---------- PID 1 ---------- */

static void menu(void)
{
    enum dsu_state st;
    int fd, t = 0;

    if (mount("proc", PROC, "proc", 0, NULL) < 0 ||
        read_file(PROC "/cmdline", cmdline, sizeof(cmdline)) <= 0)
        return;
    if (!cmdline_is_normal_boot(cmdline) || !access("/sbin/recovery", F_OK) ||
        !access("/system/bin/recovery", F_OK)) {
        say("not a normal boot");
        return;
    }
    /* no MS_RDONLY: the superblock would be shared if anything kept it alive */
    if (mount("sysfs", SYS, "sysfs", 0, NULL) < 0)
        return;
    while (make_node("metadata", BLK) < 0) {
        if ((t += 100) > DEVICE_MS) {
            say("no metadata partition");
            return;
        }
        sleep_ms(100);
    }
    if ((fd = mount_fs(BLK, META, 0)) < 0) {
        say("metadata does not mount: %s", strerror(errno));
        return;
    }
    st = dsu_scan(fd, &present);
    umount_fs(META, fd);
    if (st != DSU_IDLE || !present) {
        say("%s", st == DSU_ARMED ? "DSU is armed already" : "no DSU slots");
        return;
    }

    read_setting();
    int code = supervise(menu_child, CHILD_MS);
    say("menu ended with %d", code);
    if (code < EXIT_CHOICE)
        return;
    code -= EXIT_CHOICE;
    int slot = settle(code % 4, code / 4 % 4 - 1, code / 16 % 2) - 1;
#ifdef FAULT_POWER
    reboot(RB_POWER_OFF);
#endif
    if (slot < 0 || slot >= SLOT_N)
        return;
    if ((fd = mount_fs(BLK, META, 1)) < 0) {
        say("metadata does not mount read-write: %s", strerror(errno));
        return;
    }
    say("slot %s %s", slot_name[slot], dsu_arm(fd, slot) == 0 ? "armed" : "NOT armed");
    syncfs(fd);
    umount_fs(META, fd);
}

/* ---------- handover ---------- */

static int copy_init(void)
{
    char buf[16384];
    struct stat st;
    ssize_t n;
    int in = open(PREV, O_RDONLY | O_CLOEXEC), ok = 0;
    if (in < 0)
        return -1;
    unlink("/init");
    int out = open("/init", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0750);
    if (out >= 0 && fstat(in, &st) == 0) {
        while ((n = read(in, buf, sizeof(buf))) > 0 && write(out, buf, n) == n)
            ;
        ok = n == 0 && fchmod(out, st.st_mode & 07777) == 0;
    }
    close(in);
    if (out >= 0)
        close(out);
    return ok ? 0 : -1;
}

static void restore_init(void)
{
    if (rename(PREV, "/init") < 0 && copy_init() == 0)
        unlink(PREV);
}

static void handover(void)
{
    static const char *const nodes[] = {BLK, CBLK, KMSG, FB, EV}, *const mounts[] = {CACHE, META, SYS, PROC};
    for (unsigned i = 0; i < 4; i++) {
        umount2(mounts[i], MNT_DETACH);
        rmdir(mounts[i]);
    }
    for (unsigned i = 0; i < 5; i++)
        unlink(nodes[i]);
    rmdir(DIR_);
    execve("/init", g_argv, g_envp);
    execve(PREV, g_argv, g_envp);
}

static void on_crash(int sig)
{
    (void)sig;
    handover();
    _exit(1);
}

static void catch_crashes(void)
{
    static const int sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP, SIGSYS};
    static char stack[16384];
    stack_t ss = {.ss_sp = stack, .ss_size = sizeof(stack)};
    struct sigaction sa = {.sa_handler = on_crash, .sa_flags = SA_ONSTACK | SA_NODEFER | SA_RESETHAND};
    sigaltstack(&ss, NULL);
    for (unsigned i = 0; i < sizeof(sigs) / sizeof(*sigs); i++)
        sigaction(sigs[i], &sa, NULL);
}

int main(int argc, char **argv, char **envp)
{
    (void)argc;
    if (getpid() != 1)
        return 1;
    g_argv = argv;
    g_envp = envp;
    restore_init();
    catch_crashes();
    mkdir(PROC, 0700);
    mkdir(SYS, 0700);
    mkdir(META, 0700);
    mkdir(CACHE, 0700);
    if (mknod(KMSG, S_IFCHR | 0600, makedev(1, 11)) == 0)
        kmsg = open(KMSG, O_WRONLY | O_CLOEXEC);
#ifdef FAULT_PID1
    { int *volatile bad = (int *)8; *bad = 1; }
#endif
    menu();
    handover();
    return 1;
}
