/*
 * button.c - the physical button as an edge
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * The advisories step ends with a press of the machine's button: the
 * one act that proves a person is at the machine, which no network
 * client can fake. This module waits for the release-to-press edge on
 * EV_SW bit 2 by polling the switch state (no grab, so the controller
 * is undisturbed). A button already held when the wait starts does not
 * count: the wait needs a release first, so a wedged button cannot
 * accept anything. The wait's judge (button.h) says when a press may
 * count and when the wait ends for somebody else.
 */
#define _GNU_SOURCE
#include "button.h"
#include "switchdev.h"
#include "testhook.h"

#include <fcntl.h>
#include <linux/input.h>
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define SW_BIT_BUTTON 2
#define POLL_MS 40

enum { B_IDLE, B_WAITING, B_PRESSED, B_TIMEOUT, B_CANCELLED };

int (*button_wait_judge)(int at_press) = NULL;
void (*button_wait_ended)(void) = NULL;

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static int state = B_IDLE;
static volatile int cancel;
static pthread_t th;
static int th_live;

/* The switch device, or the test hook GF_SWITCH_DEV in a host-test run
 * (testhook.h). */
static const char *switch_dev(void)
{
    const char *d = ff_test_hook("GF_SWITCH_DEV");
    return d ? d : SWITCH_DEV;
}

/* -1 unreadable (a device that does not report the switches' name too,
 * switchdev.h), else 0/1. */
static int read_button(void)
{
    uint8_t sw[2] = { 0 };
    int fd = switch_dev_open(switch_dev());
    if (fd < 0)
        return -1;
    int ok = ioctl(fd, EVIOCGSW(sizeof(sw)), sw) >= 0;
    close(fd);
    if (!ok)
        return -1;
    return (sw[SW_BIT_BUTTON / 8] >> (SW_BIT_BUTTON % 8)) & 1;
}

int button_held(void)
{
    return read_button() == 1;
}

/* How long a press must still be held after it is first read: POLL_MS,
 * or a host test's longer one (GF_PRESS_DEBOUNCE_MS), which lets a test
 * place the press's judgment after a moment it chooses. */
static int debounce_ms(void)
{
    const char *v = ff_test_hook("GF_PRESS_DEBOUNCE_MS");
    return v && atoi(v) > 0 ? atoi(v) : POLL_MS;
}

static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* Milliseconds since t0, on the monotonic clock: a whole-second difference
 * of the two tv_sec fields would pass up to a second short. */
static long long elapsed_ms(const struct timespec *t0)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)(t.tv_sec - t0->tv_sec) * 1000 + (t.tv_nsec - t0->tv_nsec) / 1000000;
}

static void *wait_thread(void *arg)
{
    int timeout_s = (int)(long)arg;
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int released = read_button() == 0;
    int result = B_TIMEOUT;
    for (;;) {
        if (cancel) {
            result = B_CANCELLED;
            break;
        }
        if (elapsed_ms(&t0) >= (long long)timeout_s * 1000)
            break;
        int j = button_wait_judge ? button_wait_judge(0) : 1;
        if (j < 0) {
            result = B_CANCELLED;
            break;
        }
        int b = read_button();
        if (j == 0)
            released = 0;       /* not in force yet: a press counts from a release read in force */
        else if (b == 0)
            released = 1;
        else if (b == 1 && released) {
            /* Debounce: still held a poll later (a host test's longer
             * wait, GF_PRESS_DEBOUNCE_MS). */
            sleep_ms(debounce_ms());
            if (read_button() == 1) {
                result = button_wait_judge && button_wait_judge(1) <= 0 ? B_CANCELLED : B_PRESSED;
                break;
            }
        }
        sleep_ms(POLL_MS);
    }
    /* Before the state leaves "waiting", so no new wait starts under it. */
    if (button_wait_ended)
        button_wait_ended();
    pthread_mutex_lock(&mu);
    state = result;
    pthread_mutex_unlock(&mu);
    return NULL;
}

int button_wait_start(int timeout_s)
{
    pthread_mutex_lock(&mu);
    if (state == B_WAITING) {
        pthread_mutex_unlock(&mu);
        return -1;
    }
    if (th_live) {
        pthread_join(th, NULL);
        th_live = 0;
    }
    cancel = 0;
    state = B_WAITING;
    if (pthread_create(&th, NULL, wait_thread, (void *)(long)timeout_s) != 0) {
        state = B_IDLE;
        pthread_mutex_unlock(&mu);
        return -1;
    }
    th_live = 1;
    pthread_mutex_unlock(&mu);
    return 0;
}

/* The waiting thread is joined by one caller alone: the cancel takes the
 * handle under the lock, so a start that comes meanwhile finds nothing to
 * join and refuses while the old wait still stands. */
void button_wait_cancel(void)
{
    pthread_mutex_lock(&mu);
    int live = state == B_WAITING && th_live;
    pthread_t t = th;
    if (live) {
        cancel = 1;
        th_live = 0;
    }
    pthread_mutex_unlock(&mu);
    if (live)
        pthread_join(t, NULL);
}

const char *button_state(void)
{
    pthread_mutex_lock(&mu);
    int s = state;
    pthread_mutex_unlock(&mu);
    switch (s) {
    case B_WAITING:   return "waiting";
    case B_PRESSED:   return "pressed";
    case B_TIMEOUT:   return "timeout";
    case B_CANCELLED: return "cancelled";
    default:          return "idle";
    }
}

int button_take_pressed(void)
{
    pthread_mutex_lock(&mu);
    int p = state == B_PRESSED;
    if (p)
        state = B_IDLE;
    pthread_mutex_unlock(&mu);
    return p;
}

int button_held_for(int hold_s)
{
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        if (read_button() != 1)
            return 0;
        if (elapsed_ms(&t0) >= (long long)hold_s * 1000)
            return 1;
        sleep_ms(100);
    }
}
