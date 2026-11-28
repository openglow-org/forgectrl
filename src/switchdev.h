/*
 * switchdev.h - the machine's switch device, opened only when it is the switches
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * The switches arrive as EV_SW bits on the gpio-keys input device the
 * device tree names "switches" (the driver's glowforge_switches.c checks
 * the same name). An input device at the path that reports another name
 * is not the machine's switches and is not read: each reader then reads
 * the switches as unreadable, its fail-closed direction. The check is one
 * request on the descriptor the reader opens anyway, so no reader opens
 * or closes the device more often for it.
 */
#ifndef FORGECTRL_SWITCHDEV_H
#define FORGECTRL_SWITCHDEV_H

#include <fcntl.h>
#include <linux/input.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define SWITCH_DEV      "/dev/input/event0"
#define SWITCH_DEV_NAME "switches"

/* The device at path, opened read-only and non-blocking: the descriptor,
 * or -1 when it cannot be opened or does not report the switches' name. */
static inline int switch_dev_open(const char *path)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    char name[32] = "";
    if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0 || strcmp(name, SWITCH_DEV_NAME) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

#endif
