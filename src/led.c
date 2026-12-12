/*
 * led.c - the button's light
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * The three channels under /sys/class/leds/button_led_{1,2,3} are the
 * red, green, and blue emitters behind the button, each with the
 * ledtrig_smooth attributes: target (0 to 255, faded to), speed (the
 * fade rate), and pulse_on/pulse_off in milliseconds, which together
 * make the LED swing between off and the target on its own.
 *
 * This file is the only writer of those attributes on the machine, and
 * nothing reads them back. The light is one function (led_pick) of five
 * inputs, and it is written when that function's answer changes, so a
 * pattern's pulse is never restarted under it and one light fades
 * straight into the next with no dark between them.
 */
#define _GNU_SOURCE
#include "led.h"
#include "indication.h"
#include "testhook.h"

#include <pthread.h>
#include <stdio.h>

/* The LED class directory, or the test hook GF_LED_ROOT in a host-test
 * run (testhook.h). */
static const char *led_root(void)
{
    const char *r = ff_test_hook("GF_LED_ROOT");
    return r ? r : "/sys/class/leds";
}

static void wr(int ch, const char *attr, int val)
{
    char path[160];
    snprintf(path, sizeof(path), "%s/button_led_%d/%s", led_root(), ch, attr);
    FILE *f = fopen(path, "we");
    if (!f)
        return;
    fprintf(f, "%d\n", val);
    fclose(f);
}

/* Each light: channel 1 red, 2 green, 3 blue; the pulse's half period in
 * milliseconds (0: solid); the fade's speed. */
static const struct look {
    int rgb[3], pulse_ms, speed;
} looks[] = {
    [LED_OFF]            = { { 0, 0, 0 }, 0, LED_FADE_FAST },
    [LED_BREATHE_TEAL]   = { { 0, 180, 200 }, 1400, 16 },
    [LED_SOLID_WHITE]    = { { LED_WHITE_R, LED_WHITE_G, LED_WHITE_B }, 0, LED_FADE_FAST },
    [LED_BLINK_AMBER]    = { { 255, 110, 0 }, 350, LED_FADE_FAST },
    [LED_SOLID_GREEN]    = { { 0, 255, 40 }, 0, LED_FADE_FAST },
    [LED_FLASH_RED]      = { { 255, 0, 0 }, LED_FLASH_RED_MS, LED_FADE_FAST },
    [LED_FLASH_RED_FAST] = { { 255, 0, 0 }, LED_FLASH_RED_FAST_MS, LED_FADE_FAST },
    [LED_SOLID_SKYBLUE]  = { { LED_SKYBLUE_R, LED_SKYBLUE_G, LED_SKYBLUE_B }, 0, LED_FADE_FAST },
    [LED_SOLID_AMBER]    = { { 255, 110, 0 }, 0, LED_FADE_FAST },
    [LED_SOLID_RED]      = { { 255, 0, 0 }, 0, LED_FADE_FAST },
    [LED_BREATHE_GREEN]  = { { 0, 255, 0 }, LED_BREATHE_GREEN_MS, LED_BREATHE_GREEN_SPEED },
    [LED_BLINK_GREEN]    = { { 0, 255, 0 }, LED_BLINK_GREEN_MS, LED_FADE_FAST },
    [LED_ARMED_GREEN]    = { { 0, 255, 0 }, 0, LED_FADE_FAST },
    [LED_BLINK_MAGENTA]  = { { 255, 0, 255 }, LED_BLINK_MAGENTA_MS, LED_FADE_FAST },
};

static void write_pattern(led_pattern_t p)
{
    const struct look *k = &looks[p];
    for (int ch = 1; ch <= 3; ch++) {
        /* The trigger keeps a pulse going under a new target, so any
         * pulse stops first. */
        wr(ch, "pulse_on", 0);
        wr(ch, "pulse_off", 0);
        wr(ch, "speed", k->speed);
        wr(ch, "target", k->rgb[ch - 1]);
        if (k->pulse_ms && k->rgb[ch - 1]) {
            wr(ch, "pulse_on", k->pulse_ms);
            wr(ch, "pulse_off", k->pulse_ms);
        }
    }
}

led_pattern_t led_pick(int flash, int lamp, led_pattern_t own, int released, int smoke)
{
    if (flash)
        return flash > 1 ? LED_FLASH_RED_FAST : LED_FLASH_RED;
    switch (lamp) {
    case IND_PRESS:  return LED_BREATHE_GREEN;
    case IND_RESUME: return LED_BLINK_GREEN;
    case IND_ARMED:  return LED_ARMED_GREEN;
    case IND_RUN:    return LED_SOLID_WHITE;
    case IND_WAIT:   return LED_SOLID_AMBER;
    case IND_ACT:    return LED_BLINK_AMBER;
    case IND_ALARM:  return LED_SOLID_RED;
    default:         break;
    }
    if (own != LED_OFF)
        return own;
    if (released)
        return LED_BLINK_MAGENTA;
    return smoke ? LED_SOLID_SKYBLUE : LED_OFF;
}

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static int in_flash, in_lamp = IND_OFF, in_released, in_smoke;
static led_pattern_t in_own = LED_OFF;
static int shown = -1;                  /* the light last written; -1: none yet */

/* Called with mu held. */
static void show(void)
{
    led_pattern_t p = led_pick(in_flash, in_lamp, in_own, in_released, in_smoke);
    if ((int)p == shown)
        return;
    shown = (int)p;
    write_pattern(p);
}

void led_set(led_pattern_t p)
{
    pthread_mutex_lock(&mu);
    in_own = p;
    show();
    pthread_mutex_unlock(&mu);
}

void led_release(void)
{
    led_set(LED_OFF);
}

void led_fault(int flash)
{
    pthread_mutex_lock(&mu);
    in_flash = flash;
    show();
    pthread_mutex_unlock(&mu);
}

void led_smoke(int on)
{
    pthread_mutex_lock(&mu);
    in_smoke = on;
    show();
    pthread_mutex_unlock(&mu);
}

void led_controller(int lamp)
{
    pthread_mutex_lock(&mu);
    in_lamp = lamp;
    show();
    pthread_mutex_unlock(&mu);
}

void led_motors_released(int on)
{
    pthread_mutex_lock(&mu);
    in_released = on;
    show();
    pthread_mutex_unlock(&mu);
}
