// SPDX-License-Identifier: GPL-2.0-or-later
#define _GNU_SOURCE
#include "supervise.h"

#include <errno.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define STEP_MS 10
#define REAP_MS 1000

static long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

/* 1: ended, *status is set. 0: still running at the deadline. -1: error. */
static int reap(pid_t pid, int *status, long deadline)
{
    for (;;) {
        pid_t p = waitpid(pid, status, WNOHANG);
        if (p == pid)
            return 1;
        if (p < 0 && errno != EINTR)
            return -1;
        if (now_ms() >= deadline)
            return 0;
        struct timespec t = {.tv_nsec = STEP_MS * 1000000L};
        nanosleep(&t, NULL);
    }
}

int supervise(int (*fn)(void), int deadline_ms)
{
    static const int crash[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP, SIGSYS};
    const long deadline = now_ms() + deadline_ms;
    int status;

    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        for (unsigned i = 0; i < sizeof(crash) / sizeof(*crash); i++)
            signal(crash[i], SIG_DFL);
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        signal(SIGALRM, SIG_DFL);
        alarm(deadline_ms / 1000 + 2);
        _exit(fn());
    }
    int r = reap(pid, &status, deadline);
    if (r == 0) {
        kill(pid, SIGKILL);
        reap(pid, &status, now_ms() + REAP_MS);
        return -1;
    }
    return r == 1 && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
