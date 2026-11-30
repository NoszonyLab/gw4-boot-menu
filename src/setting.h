/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The default system, in a file on the cache partition. */
#ifndef SETTING_H
#define SETTING_H

struct setting {
    int def;         /* 0: One UI, n: slot n - 1 */
    int trying;      /* the menu started it without anybody choosing it */
    long long since; /* when, in seconds of the RTC */
};

/* dir: the root of the mounted cache file system. 1: read, 0: there is none,
 * -1: damaged. Without a setting *s is One UI. */
int setting_read(int dir, struct setting *s);

/* 0 or -1. */
int setting_write(int dir, const struct setting *s);

/* Why the bootloader says the watch started (sec_debug_reset_reason.reset_reason
 * on the kernel command line), -1 if it does not say. */
int reset_reason(const char *cmdline);

/* Did a system that was started at 'since' come up, judged at the next start?
 * now: seconds of the RTC, or -1. */
int start_was_good(int reason, long long since, long long now);

#endif
