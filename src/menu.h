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
#define MENU_HOLD_MS 1000              /* upper key: this long sets the default */

struct menu {
    uint32_t *fb;      /* visible page, R G B A in memory order */
    uint32_t *back;    /* w * h pixels of scratch memory */
    int w, h, stride;  /* stride in pixels */
    void (*present)(void *ctx);
    void *ctx;

    struct pollfd in[MENU_FDS];
    int nin;

    const char *label[MENU_MAX];
    int n;
    int def;           /* the entry with the mark, -1: none */
    int fallback;      /* the entry after a timeout */
    const char *note;  /* in place of the countdown until a key is pressed, or NULL */
    int idle_ms, cap_ms;

    int new_def;       /* result: the entry that was made the default, -1: none */
    int timed_out;     /* result */
};

/* Index of the chosen entry, or the fallback after a timeout. */
int menu_run(struct menu *m);

#endif
