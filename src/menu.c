// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The upper key confirms when it is released, or makes the highlighted entry the
 * default when it is held. The lower key moves. Without a key for idle_ms, or cap_ms
 * after the start, the fallback is taken whatever is highlighted.
 */
#include "menu.h"

#include <linux/input.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "font.h"

#define RGB(r, g, b) (0xff000000u | (uint32_t)(b) << 16 | (g) << 8 | (r))
#define BLACK RGB(0, 0, 0)
#define WHITE RGB(255, 255, 255)
#define GREY RGB(150, 150, 150)
#define DARK RGB(38, 38, 38)
#define ACCENT RGB(40, 120, 220)

static long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

static void px(struct menu *m, int x, int y, uint32_t c)
{
    if (x >= 0 && y >= 0 && x < m->w && y < m->h)
        m->back[y * m->w + x] = c;
}

static void disc(struct menu *m, int cx, int cy, int r, uint32_t c)
{
    for (int y = -r; y <= r; y++)
        for (int x = -r; x <= r; x++)
            if (x * x + y * y <= r * r + r)
                px(m, cx + x, cy + y, c);
}

static void pill(struct menu *m, int x, int y, int w, int h, uint32_t c)
{
    int r = h / 2;
    disc(m, x + r, y + r, r, c);
    disc(m, x + w - 1 - r, y + r, r, c);
    for (int j = 0; j <= 2 * r; j++)
        for (int i = r; i < w - r; i++)
            px(m, x + i, y + j, c);
}

static void text(struct menu *m, int x, int y, const char *s, uint32_t c)
{
    for (; *s; s++, x += FONT_W) {
        unsigned char ch = (unsigned char)*s;
        if (ch < 32 || ch > 126)
            ch = '?';
        const unsigned char *g = font_glyphs[ch - 32];
        for (int r = 0; r < FONT_H; r++)
            for (int col = 0; col < FONT_W; col++)
                if (g[r * FONT_ROW + col / 8] & (0x80 >> (col % 8)))
                    px(m, x + col, y + r, c);
    }
}

static void centered(struct menu *m, int y, const char *s, uint32_t c)
{
    text(m, (m->w - (int)strlen(s) * FONT_W) / 2, y, s, c);
}

static void right(struct menu *m, int x, int y, const char *s, uint32_t c)
{
    text(m, x - (int)strlen(s) * FONT_W, y, s, c);
}

/* 60 dots along the edge, the first 'lit' of them bright */
static void ring(struct menu *m, int lit)
{
    const int r = (m->w < m->h ? m->w : m->h) / 2 - 10;
    long x = 0, y = -((long)r << 16);
    for (int i = 0; i < 60; i++) {
        disc(m, m->w / 2 + (int)(x >> 16), m->h / 2 + (int)(y >> 16), 4, i < lit ? ACCENT : DARK);
        /* rotation by 6 degrees in 16.16: cos 65177, sin 6850 */
        long nx = (x * 65177 - y * 6850) >> 16;
        y = (x * 6850 + y * 65177) >> 16;
        x = nx;
    }
}

static void show(struct menu *m)
{
    for (int y = 0; y < m->h; y++)
        memcpy(m->fb + (long)y * m->stride, m->back + (long)y * m->w, (size_t)m->w * 4);
    m->present(m->ctx);
}

static void clear(struct menu *m)
{
    for (int i = 0; i < m->w * m->h; i++)
        m->back[i] = BLACK;
}

static void draw(struct menu *m, int sel, long left)
{
    const int rh = 56, gap = 12, rw = m->w * 2 / 3;
    const int total = m->n * rh + (m->n - 1) * gap;
    int y = (m->h - total) / 2;
    char line[40];

    clear(m);
    ring(m, left <= 0 ? 0 : (int)((left * 60 + m->idle_ms - 1) / m->idle_ms));
    centered(m, m->h / 2 - 190, "Boot", GREY);
    right(m, m->w * 5 / 6, y - FONT_H - 10, "OK >", GREY);
    right(m, m->w * 5 / 6, y + total + 10, "NEXT >", GREY);
    for (int i = 0; i < m->n; i++, y += rh + gap) {
        pill(m, (m->w - rw) / 2, y, rw, rh, i == sel ? ACCENT : DARK);
        centered(m, y + (rh - FONT_H) / 2, m->label[i], WHITE);
        if (i == m->def)
            disc(m, (m->w - rw) / 2 + 16, y + rh / 2, 5, WHITE);
    }
    const char *name = m->label[m->fallback], *more = strstr(name, " (");
    if (m->note)
        snprintf(line, sizeof(line), "%s", m->note);
    else /* there is no room for what is in brackets */
        snprintf(line, sizeof(line), "%.*s %ld s", (int)(more ? (size_t)(more - name) : strlen(name)), name,
                 left <= 0 ? 0 : (left + 999) / 1000);
    centered(m, m->h / 2 + 152, line, GREY);
    show(m);
}

static void farewell(struct menu *m, int sel)
{
    char line[40];
    clear(m);
    centered(m, m->h / 2 - FONT_H - 4, "Starting", GREY);
    snprintf(line, sizeof(line), "%s", m->label[sel]);
    centered(m, m->h / 2 + 4, line, WHITE);
    show(m);
}

int menu_run(struct menu *m)
{
    const long start = now_ms(), cap = start + m->cap_ms;
    long until = start + m->idle_ms, drawn = -1, held = 0;
    int sel = m->fallback, dirty = 1, done = 0, down = 0;

    m->new_def = -1;
    m->timed_out = 1;
    if (m->n < 1 || m->n > MENU_MAX || m->nin > MENU_FDS || sel < 0 || sel >= m->n)
        return 0;
    if (until > cap)
        until = cap;
    while (!done) {
        long left = until - now_ms();
        long step = left * 60 / m->idle_ms;
        if (left <= 0) {
            sel = m->fallback;
            break;
        }
        if (dirty || step / 3 != drawn) { /* redraw four times a second */
            draw(m, sel, left);
            drawn = step / 3;
            dirty = 0;
            left = until - now_ms();
        }
        int r = poll(m->in, m->nin, left < 0 ? 0 : left > 100 ? 100 : (int)left);
        for (int i = 0; r > 0 && i < m->nin; i++) {
            struct input_event ev;
            if (!m->in[i].revents)
                continue;
            ssize_t got = read(m->in[i].fd, &ev, sizeof(ev));
            if (got == 0 || (got < 0 && (m->in[i].revents & (POLLERR | POLLHUP | POLLNVAL)))) {
                m->in[i].fd = -1; /* poll() ignores it from now on */
                continue;
            }
            for (; got == sizeof(ev) && !done; got = read(m->in[i].fd, &ev, sizeof(ev))) {
                if (ev.type != EV_KEY || ev.value < 0 || ev.value > 1 ||
                    (ev.code != MENU_KEY_OK && ev.code != MENU_KEY_NEXT))
                    continue;
                if (ev.code == MENU_KEY_OK && !ev.value) {
                    done = down;
                    m->timed_out = !down;
                    continue;
                }
                if (!ev.value || (ev.code == MENU_KEY_NEXT && down))
                    continue;
                until = now_ms() + m->idle_ms;
                if (until > cap)
                    until = cap;
                m->note = NULL;
                dirty = 1;
                if (ev.code == MENU_KEY_NEXT) {
                    sel = (sel + 1) % m->n;
                } else {
                    down = 1;
                    held = now_ms() + MENU_HOLD_MS;
                }
            }
        }
        if (r < 0)
            usleep(50000);
        if (down && !done && now_ms() >= held) { /* after a release that was waiting */
            m->def = m->fallback = m->new_def = sel;
            down = 0;
            until = now_ms() + m->idle_ms;
            if (until > cap)
                until = cap;
            dirty = 1;
        }
    }
    farewell(m, sel);
    return sel;
}
