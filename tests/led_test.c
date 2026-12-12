/*
 * led_test.c - host unit test for the button's light
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * led.c against plain files under the test hook GF_LED_ROOT, in the LED
 * class's shape: button_led_{1,2,3}/{target,speed,pulse_on,pulse_off}.
 * The rules:
 *
 *   A. the first light is written whatever the LED held
 *   B. the light for the inputs (led_pick): the fault's red flash over
 *      everything; each word of the controller's; forgectrl's own light
 *      under a controller's word and over the smoke clear; sky blue
 *      through the smoke clear; dark
 *   C. each of the job's lights as written: solid white, breathing green
 *      at twice the pace of a 3.6 s breath or faster, solid green, green
 *      blinking at 2 Hz, sky blue; every solid light and dark fade at the
 *      trigger's fastest
 *   D. one light goes straight to the next: a channel lit in both is
 *      written once, never dark on the way
 *   E. a light that stands is not written again, so its pulse is not
 *      restarted
 *   F. forgectrl's own light comes back when the fault's flash ends
 */
#define _GNU_SOURCE
#include "../src/indication.h"
#include "../src/led.h"

#include <stdio.h>
#include <stdlib.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, msg) do { \
    if (cond) { printf("  ok: %s\n", msg); } \
    else { printf("  FAIL: %s\n", msg); failures++; } \
} while (0)

static char root[] = "/tmp/led-test-XXXXXX";
static const char *const attrs[] = { "target", "speed", "pulse_on", "pulse_off" };

/* One channel's attribute as it reads, or -1. */
static int get(int ch, const char *attr)
{
    char path[160];
    int val = -1;
    snprintf(path, sizeof(path), "%s/button_led_%d/%s", root, ch, attr);
    FILE *f = fopen(path, "r");
    if (f) {
        if (fscanf(f, "%d", &val) != 1)
            val = -1;
        fclose(f);
    }
    return val;
}

static void put(int ch, const char *attr, int val)
{
    char path[160];
    snprintf(path, sizeof(path), "%s/button_led_%d/%s", root, ch, attr);
    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "%d\n", val);
        fclose(f);
    }
}

/* The LED reads as these targets, every lit channel pulsing pulse_ms on
 * and off (0: none pulses), every channel fading at speed. */
static int reads(int r, int g, int b, int pulse_ms, int speed)
{
    const int rgb[3] = { r, g, b };
    for (int ch = 1; ch <= 3; ch++) {
        int pulse = rgb[ch - 1] ? pulse_ms : 0;
        if (get(ch, "target") != rgb[ch - 1] || get(ch, "speed") != speed ||
            get(ch, "pulse_on") != pulse || get(ch, "pulse_off") != pulse)
            return 0;
    }
    return 1;
}

int main(void)
{
    setenv("FORGECTRL_HOST_TEST", "1", 1);     /* the test hooks' gate (testhook.h) */
    if (!mkdtemp(root)) {
        printf("FAIL mkdtemp\n");
        return 1;
    }
    setenv("GF_LED_ROOT", root, 1);
    for (int ch = 1; ch <= 3; ch++) {
        char dir[160];
        snprintf(dir, sizeof(dir), "%s/button_led_%d", root, ch);
        mkdir(dir, 0755);
    }

    printf("A. the first light\n");
    for (int ch = 1; ch <= 3; ch++) {   /* a light the daemon before this one left */
        put(ch, "target", 255);
        put(ch, "speed", 12);
        put(ch, "pulse_on", 1800);
        put(ch, "pulse_off", 1800);
    }
    led_smoke(0);
    CHECK(reads(0, 0, 0, 0, LED_FADE_FAST), "nothing wants the button: written dark over what the LED held");

    printf("B. the light for the inputs\n");
    static const struct { int lamp; led_pattern_t light; const char *msg; } words[] = {
        { IND_PRESS, LED_BREATHE_GREEN, "press: breathing green" },
        { IND_RESUME, LED_BLINK_GREEN, "resume: blinking green" },
        { IND_ARMED, LED_ARMED_GREEN, "armed: solid green" },
        { IND_RUN, LED_SOLID_WHITE, "run: solid white" },
        { IND_WAIT, LED_SOLID_AMBER, "wait: solid amber" },
        { IND_ACT, LED_BLINK_AMBER, "act: blinking amber" },
        { IND_ALARM, LED_SOLID_RED, "alarm: solid red" },
    };
    for (size_t i = 0; i < sizeof(words) / sizeof(*words); i++) {
        CHECK(led_pick(0, words[i].lamp, LED_BREATHE_TEAL, 1, 1) == words[i].light, words[i].msg);
        if (led_pick(1, words[i].lamp, LED_BREATHE_TEAL, 1, 1) != LED_FLASH_RED ||
            led_pick(2, words[i].lamp, LED_BREATHE_TEAL, 1, 1) != LED_FLASH_RED_FAST)
            CHECK(0, "the fault's flash stands over the controller's word");
    }
    CHECK(led_pick(1, IND_OFF, LED_OFF, 1, 1) == LED_FLASH_RED && led_pick(2, IND_OFF, LED_OFF, 0, 0) == LED_FLASH_RED_FAST,
          "the fault's flash, slow and fast, over the smoke clear and a dark button");
    CHECK(led_pick(0, IND_OFF, LED_BREATHE_TEAL, 1, 1) == LED_BREATHE_TEAL,
          "forgectrl's own light under a controller that says off, over released motors and the smoke clear");
    CHECK(led_pick(0, IND_OFF, LED_OFF, 1, 1) == LED_BLINK_MAGENTA, "released motors over the smoke clear: blinking magenta");
    CHECK(led_pick(0, IND_OFF, LED_OFF, 0, 1) == LED_SOLID_SKYBLUE, "the smoke clear alone: sky blue");
    CHECK(led_pick(0, IND_OFF, LED_OFF, 0, 0) == LED_OFF, "nothing: dark");

    printf("C. the job's lights as written\n");
    led_controller(IND_RUN);
    CHECK(reads(LED_WHITE_R, LED_WHITE_G, LED_WHITE_B, 0, LED_FADE_FAST), "run: solid white at the fast fade");
    led_controller(IND_PRESS);
    CHECK(reads(0, 255, 0, LED_BREATHE_GREEN_MS, LED_BREATHE_GREEN_SPEED), "press: green alone, breathing");
    CHECK(2 * LED_BREATHE_GREEN_MS <= 3600 / 2, "one breath is half of 3.6 s or less");
    led_controller(IND_ARMED);
    CHECK(reads(0, 255, 0, 0, LED_FADE_FAST), "armed: green alone, solid, at the fast fade");
    led_controller(IND_RESUME);
    CHECK(reads(0, 255, 0, LED_BLINK_GREEN_MS, LED_FADE_FAST), "resume: green alone, blinking, at the fast fade");
    CHECK(LED_BLINK_GREEN_MS % LED_PULSE_STEP_MS == 0 && 2 * LED_BLINK_GREEN_MS >= 480 && 2 * LED_BLINK_GREEN_MS <= 520,
          "one blink is a whole number of the kernel's steps, on and off, and 2 Hz within one step");
    led_controller(IND_OFF);
    led_motors_released(1);
    CHECK(get(1, "target") == 255 && get(2, "target") == 0 && get(3, "target") == 255 &&
          get(1, "pulse_on") == LED_BLINK_MAGENTA_MS && get(3, "pulse_off") == LED_BLINK_MAGENTA_MS &&
          get(2, "pulse_on") == 0,
          "released motors: red and blue alone, blinking");
    CHECK(LED_BLINK_MAGENTA_MS % LED_PULSE_STEP_MS == 0 && 2 * LED_BLINK_MAGENTA_MS >= 480 && 2 * LED_BLINK_MAGENTA_MS <= 520,
          "one blink is a whole number of the kernel's steps, on and off, and 2 Hz within one step");
    led_motors_released(0);
    led_smoke(1);
    CHECK(reads(LED_SKYBLUE_R, LED_SKYBLUE_G, LED_SKYBLUE_B, 0, LED_FADE_FAST), "the smoke clear: sky blue at the fast fade");
    CHECK(LED_FADE_FAST == 160, "the fast fade is the trigger's fastest speed");

    printf("D. one light straight to the next\n");
    {
        /* Green is lit in both lights: its target is written once in the
         * change, the new level, so it was never written dark between. */
        char path[160];
        snprintf(path, sizeof(path), "%s/button_led_2/target", root);
        int ino = inotify_init1(IN_NONBLOCK);
        led_controller(IND_ARMED);          /* solid green over the sky blue */
        CHECK(reads(0, 255, 0, 0, LED_FADE_FAST), "armed over the smoke clear: solid green");
        int wd = inotify_add_watch(ino, path, IN_CLOSE_WRITE);
        led_controller(IND_OFF);            /* the job ends in the smoke clear */
        CHECK(reads(LED_SKYBLUE_R, LED_SKYBLUE_G, LED_SKYBLUE_B, 0, LED_FADE_FAST),
              "the job's end in the smoke clear: sky blue");
        char ev[1024];
        ssize_t n = read(ino, ev, sizeof(ev));
        CHECK(wd >= 0 && n == (ssize_t)sizeof(struct inotify_event),
              "and green's target was written once in that change: no dark between the two");
        close(ino);
        led_controller(IND_RUN);
        CHECK(reads(LED_WHITE_R, LED_WHITE_G, LED_WHITE_B, 0, LED_FADE_FAST), "a move in the smoke clear: white");
        led_controller(IND_OFF);
        CHECK(reads(LED_SKYBLUE_R, LED_SKYBLUE_G, LED_SKYBLUE_B, 0, LED_FADE_FAST), "and sky blue again after it");
        led_smoke(0);
        CHECK(reads(0, 0, 0, 0, LED_FADE_FAST), "the smoke clear over: dark");
    }

    printf("E. a light that stands is not written again\n");
    led_fault(1);
    CHECK(reads(255, 0, 0, LED_FLASH_RED_MS, LED_FADE_FAST), "the slow red flash");
    put(1, "pulse_on", 7);              /* a mark a rewrite would take away */
    led_fault(1);
    led_controller(IND_RUN);
    led_smoke(1);
    led_set(LED_BLINK_AMBER);
    CHECK(get(1, "pulse_on") == 7, "the same fault said again, and every input under it changing: no write");
    led_fault(2);
    CHECK(reads(255, 0, 0, LED_FLASH_RED_FAST_MS, LED_FADE_FAST), "the fast red flash is written when it is asked for");
    led_controller(IND_OFF);
    led_smoke(0);

    printf("F. forgectrl's own light under the fault's flash\n");
    led_fault(0);
    CHECK(reads(255, 110, 0, 350, LED_FADE_FAST), "the flash ended: the amber it stood over is back");
    led_release();
    CHECK(reads(0, 0, 0, 0, LED_FADE_FAST), "and released: dark");

    for (int ch = 1; ch <= 3; ch++) {
        char path[160];
        for (size_t i = 0; i < sizeof(attrs) / sizeof(*attrs); i++) {
            snprintf(path, sizeof(path), "%s/button_led_%d/%s", root, ch, attrs[i]);
            unlink(path);
        }
        snprintf(path, sizeof(path), "%s/button_led_%d", root, ch);
        rmdir(path);
    }
    rmdir(root);
    printf(failures ? "led_test: %d FAILED\n" : "led_test: all ok\n", failures);
    return failures ? 1 : 0;
}
