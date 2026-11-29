// SPDX-License-Identifier: GPL-2.0-or-later
/* A child that hangs, crashes or answers must not stop the parent. */
#define _GNU_SOURCE
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../src/supervise.h"

static int answer(void) { return 0x41; }
static int slow(void) { usleep(300000); return 0x42; }
static int crash(void) { raise(SIGSEGV); return 0x41; }
static int killed(void) { raise(SIGKILL); return 0x41; }
static int stopped(void) { raise(SIGSTOP); return 0x41; }
static int hang(void)
{
    sigset_t s;
    sigfillset(&s);
    sigprocmask(SIG_BLOCK, &s, NULL);
    while (getpid())
        pause();
    return 0x41;
}
static int spin(void) { for (volatile int i = 0; i < 1; i = 0) ; return 0x41; }

static long ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

static void check(int (*fn)(void), int want, long min, long max)
{
    long t = ms();
    assert(supervise(fn, 700) == want);
    t = ms() - t;
    assert(t >= min && t <= max);
    assert(waitpid(-1, NULL, WNOHANG) == -1); /* no zombie left */
}

int main(void)
{
    check(answer, 0x41, 0, 200);
    check(slow, 0x42, 300, 500);
    check(crash, -1, 0, 400);
    check(killed, -1, 0, 200);
    check(stopped, -1, 700, 1000);
    check(hang, -1, 700, 1000);
    check(spin, -1, 700, 1000);
    puts("supervise: ok");
    return 0;
}
