/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUPERVISE_H
#define SUPERVISE_H

/* Runs fn in a forked child and returns its exit code, or -1 if it crashed,
 * could not be started or did not finish within deadline_ms. A child that
 * does not finish is killed; if even that does not work, it is left behind. */
int supervise(int (*fn)(void), int deadline_ms);

#endif
