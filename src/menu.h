/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The menu: draws into a 32 bpp framebuffer and reads evdev descriptors. */
#ifndef MENU_H
#define MENU_H

#include <linux/input.h>
#include <poll.h>
#include <stdint.h>

#define MENU_KEY_OK KEY_POWER          /* upper key */
#ifndef MENU_KEY_NEXT
#define MENU_KEY_NEXT KEY_APPSELECT    /* lower key */
#endif

#define MENU_MAX 4
#define MENU_FDS 8

struct menu {
    uint32_t *fb;      /* visible page, R G B A in memory order */
    uint32_t *back;    /* w * h pixels of scratch memory */
    int w, h, stride;  /* stride in pixels */
    void (*present)(void *ctx);
    void *ctx;

    struct pollfd in[MENU_FDS];
    int nin;

    const char *label[MENU_MAX]; /* label[0] is the default */
    int n;
    int idle_ms, cap_ms, end_ms;
};

/* Index of the chosen entry; 0 after a timeout. */
int menu_run(struct menu *m);

#endif
