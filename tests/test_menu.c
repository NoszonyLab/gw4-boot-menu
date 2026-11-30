// SPDX-License-Identifier: GPL-2.0-or-later
/* The menu loop with a framebuffer in memory and pipes instead of evdev. */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../src/menu.h"

#define W 450
#define H 450
#define GUARD 0x5aa55aa5u
#define HOLD 1200000

static uint32_t fb[(H * 2 + 1) * W], back[W * H];
static int pipes[2][2], frames, stall;
static const char *shot; /* raw RGBA of frame 'shot_at' */
static int shot_at;

static void present(void *ctx)
{
    (void)ctx;
    if (stall && frames == 1)
        usleep(HOLD);
    if (++frames == shot_at && shot) {
        FILE *f = fopen(shot, "w");
        assert(f && fwrite(fb, 4, W * H, f) == W * H);
        fclose(f);
    }
}

static long ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

static void key(int p, int type, int code, int value)
{
    struct input_event e = {.type = type, .code = code, .value = value};
    assert(write(pipes[p][1], &e, sizeof(e)) == sizeof(e));
}

static struct menu make(int idle, int cap)
{
    struct menu m = {.fb = fb, .back = back, .w = W, .h = H, .stride = W, .present = present,
                     .label = {"One UI", "Pixel (Wear OS)", "AsteroidOS"}, .n = 3,
                     .def = 0, .fallback = 0, .idle_ms = idle, .cap_ms = cap};
    for (int i = 0; i < 2; i++) {
        assert(!pipe2(pipes[i], O_NONBLOCK));
        m.in[i].fd = pipes[i][0];
        m.in[i].events = POLLIN;
    }
    m.nin = 2;
    frames = 0;
    for (unsigned i = H * W; i < sizeof(fb) / 4; i++)
        fb[i] = GUARD;
    return m;
}

static void done(void)
{
    for (int i = 0; i < 2; i++) {
        close(pipes[i][0]);
        close(pipes[i][1]);
    }
    for (unsigned i = H * W; i < sizeof(fb) / 4; i++)
        assert(fb[i] == GUARD);
}

#define NEXT(p) key(p, EV_KEY, KEY_APPSELECT, 1)
#define DOWN(p) key(p, EV_KEY, KEY_POWER, 1)
#define UP(p) key(p, EV_KEY, KEY_POWER, 0)
#define OK(p) (DOWN(p), UP(p))

/* writes keys while the menu runs: 'n' next, 'd' down, 'u' up, 'h' wait for a hold, 's' 200 ms */
static pid_t type(const char *keys)
{
    pid_t p = fork();
    if (p)
        return p;
    for (; *keys; keys++) {
        if (*keys == 'n')
            NEXT(0);
        else if (*keys == 'd')
            DOWN(0);
        else if (*keys == 'u')
            UP(0);
        else
            usleep(*keys == 'h' ? HOLD : 200000);
    }
    _exit(0);
}

static void expect(struct menu *m, const char *keys, int sel, int def, int new_def, int timed_out)
{
    pid_t p = type(keys);
    int r = menu_run(m);
    if (r != sel || m->def != def || m->new_def != new_def || m->timed_out != timed_out) {
        printf("'%s': %d %d %d %d\n", keys, r, m->def, m->new_def, m->timed_out);
        abort();
    }
    kill(p, 9);
    done();
}

int main(int argc, char **argv)
{
    struct menu m;
    long t;
    char name[256];
    assert(argc == 2);

    m = make(300, 2000); /* timeout */
    t = ms();
    assert(menu_run(&m) == 0 && m.timed_out && m.new_def == -1);
    t = ms() - t;
    assert(t >= 300 && t < 600);
    done();

    m = make(300, 2000); /* another default */
    m.def = m.fallback = 2;
    expect(&m, "", 2, 2, -1, 1);
    m = make(300, 2000);
    m.def = 2;
    m.note = "start failed";
    expect(&m, "", 0, 2, -1, 1);
    m = make(2000, 4000); /* it is highlighted at first */
    m.def = m.fallback = 2;
    expect(&m, "sdu", 2, 2, -1, 0);
    m = make(2000, 4000);
    m.def = m.fallback = 2;
    expect(&m, "sndu", 0, 2, -1, 0);
    m = make(300, 4000); /* moved but not confirmed */
    m.def = m.fallback = 2;
    expect(&m, "n", 2, 2, -1, 1);

    m = make(1500, 8000); /* held: the new default, and the menu goes on */
    expect(&m, "snndhus", 2, 2, 2, 1);
    m = make(1500, 8000);
    expect(&m, "snndh", 2, 2, 2, 1); /* never released */
    m = make(1500, 8000);
    expect(&m, "sndhunndhusndu", 1, 0, 0, 0); /* twice, then another one started */
    m = make(1500, 8000);
    m.def = 2;
    m.note = "start failed";
    expect(&m, "snndhu", 2, 2, 2, 1);
    m = make(1500, 8000);
    m.def = -1; /* a default that is not installed stays if nothing is held */
    expect(&m, "sndu", 1, -1, -1, 0);
    m = make(1500, 8000);
    expect(&m, "dnsu", 0, 0, -1, 0); /* next does not move while it is held */
    m = make(600, 400); /* the cap holds while it is held */
    expect(&m, "dh", 0, 0, -1, 1);
    m = make(1500, 8000); /* a redraw that takes longer than a hold */
    stall = 1;
    expect(&m, "dsu", 0, 0, -1, 0);
    stall = 0;
    m = make(300, 2000);
    m.fallback = 3;
    assert(menu_run(&m) == 0 && !frames);
    done();

    for (int n = 0; n < 5; n++) { /* keys of two devices */
        m = make(2000, 4000);
        for (int i = 0; i < n; i++)
            NEXT(0);
        OK(1);
        OK(0); /* if it is read first */
        int r = menu_run(&m);
        assert((r == n % 3 || r == 0) && !m.timed_out && m.new_def == -1);
        done();
        m = make(2000, 4000);
        for (int i = 0; i < n; i++)
            NEXT(0);
        OK(0);
        assert(menu_run(&m) == n % 3);
        done();
    }

    m = make(300, 2000); /* moved but not confirmed: the default */
    NEXT(0);
    assert(menu_run(&m) == 0);
    done();

    m = make(300, 2000); /* releases, repeats, other keys and events are ignored */
    key(0, EV_KEY, KEY_POWER, 0);
    key(0, EV_KEY, KEY_POWER, 2);
    key(0, EV_KEY, KEY_HOMEPAGE, 1);
    key(0, EV_SYN, SYN_DROPPED, 1);
    key(0, EV_ABS, KEY_POWER, 1);
    t = ms();
    assert(menu_run(&m) == 0 && ms() - t >= 300);
    done();

    m = make(300, 900); /* the cap holds against endless key presses */
    pid_t p = fork();
    if (!p) {
        for (;;) {
            NEXT(0);
            usleep(50000);
        }
    }
    t = ms();
    assert(menu_run(&m) == 0);
    t = ms() - t;
    assert(t >= 900 && t < 1300);
    kill(p, 9);
    done();

    m = make(300, 2000); /* a device that went away does not spin or hang */
    close(pipes[0][1]);
    pipes[0][1] = -1;
    t = clock();
    assert(menu_run(&m) == 0 && m.in[0].fd == -1 && m.in[1].fd >= 0);
    done();

    m = make(300, 2000); /* no input at all */
    m.nin = 0;
    assert(menu_run(&m) == 0);
    done();

    m = make(300, 2000);
    m.n = 0;
    assert(menu_run(&m) == 0 && !frames);
    done();

    snprintf(name, sizeof(name), "%s/menu.raw", argv[1]);
    m = make(5000, 20000);
    shot = name;
    shot_at = 1;
    OK(0);
    menu_run(&m);
    done();
    snprintf(name, sizeof(name), "%s/menu-selected.raw", argv[1]);
    m = make(5000, 20000);
    shot_at = 2;
    NEXT(0);
    p = fork();
    if (!p) {
        usleep(600000);
        OK(0);
        _exit(0);
    }
    assert(menu_run(&m) == 1);
    done();
    snprintf(name, sizeof(name), "%s/menu-default.raw", argv[1]);
    m = make(5000, 20000);
    m.def = m.fallback = 2;
    shot = name;
    shot_at = 1;
    OK(0);
    menu_run(&m);
    done();
    snprintf(name, sizeof(name), "%s/menu-failed.raw", argv[1]);
    m = make(300, 20000);
    m.def = 2;
    m.note = "not installed";
    shot = name;
    shot_at = 1;
    menu_run(&m);
    done();
    puts("menu: ok");
    return 0;
}
