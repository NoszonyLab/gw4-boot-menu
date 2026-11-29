/* SPDX-License-Identifier: GPL-2.0-or-later */
/* DSU state on /metadata and the kernel command line. */
#ifndef STATE_H
#define STATE_H

/* Slots the menu knows, in menu order. */
#define SLOT_N 2
extern const char *const slot_name[SLOT_N];  /* DSU slot (directory) name */
extern const char *const slot_label[SLOT_N]; /* text in the menu */

enum dsu_state {
    DSU_UNUSABLE, /* no DSU, an unreadable state or a pending wipe: no menu */
    DSU_ARMED,    /* first-stage init is going to boot a DSU system already */
    DSU_IDLE,     /* the next boot is One UI */
};

/* metadata_fd: the root of the mounted metadata file system. *present gets a
 * bit per slot that has an lp_metadata file. Reads only. */
enum dsu_state dsu_scan(int metadata_fd, unsigned *present);

/* Arms one boot of the slot, like 'gsi_tool enable -s -d <slot>'. 0 or -1; on
 * failure the state is put back to "next boot is One UI". */
int dsu_arm(int metadata_fd, int slot);

/* 1 if the command line is the one of a normal boot of Android. */
int cmdline_is_normal_boot(const char *cmdline);

#endif
