/*
 * led.h - the button LED, while no controller owns it (see led.c)
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 */
#ifndef FORGECTRL_LED_H
#define FORGECTRL_LED_H

/* The named patterns forgectrl writes. A controller drives the LED itself
 * while it runs: breathing white while a job waits for the press that
 * unlocks it, solid white while the machine moves. So these are written
 * while the supervisor holds no controller, except the red flash, which
 * stands over any controller, and the smoke clear's sky blue, which is
 * written only to a dark button; led_release() turns the LED off and
 * hands it back. */
typedef enum {
    LED_OFF = 0,
    LED_BREATHE_TEAL,   /* "press me to accept" */
    LED_SOLID_WHITE,    /* the machine is moving, or a long step has it */
    LED_BLINK_AMBER,    /* attention: the lid, an error, the reset hold */
    LED_SOLID_GREEN,    /* setup complete */
    LED_FLASH_RED,      /* firing is blocked and the panel says why */
    LED_FLASH_RED_FAST, /* the same, while a fail-tier cause stands */
    LED_SOLID_SKYBLUE,  /* the smoke clear after a job runs */
} led_pattern_t;

/* The two red flashes' pulse_on (and pulse_off) in milliseconds: what
 * led_red_period() reads back of each. The kernel keeps a pulse period in
 * steps of LED_PULSE_STEP_MS and reads it back rounded down to one, so each
 * is a whole number of steps. */
#define LED_PULSE_STEP_MS     20
#define LED_FLASH_RED_MS      1000
#define LED_FLASH_RED_FAST_MS 240

/* The button's white, the factory firmware's: each channel's target. Every
 * writer of the button uses the same three levels. */
#define LED_WHITE_R 200
#define LED_WHITE_G 255
#define LED_WHITE_B 255

/* The smoke clear's sky blue: each channel's target. A controller that
 * wants the button dark leaves a solid light at these levels standing. */
#define LED_SKYBLUE_R 0
#define LED_SKYBLUE_G 128
#define LED_SKYBLUE_B 255

void led_set(led_pattern_t p);
void led_release(void);
/* Whether the button is breathing white, whoever set it: 1 yes, 0 no, -1
 * unreadable. A controller does that only while a job waits for the press,
 * and stops at the press, so this is the press the job waits for. */
int led_asks_press(void);
/* Whether the red flash stands, either one: 1 yes, 0 no, -1 unreadable. */
int led_red_up(void);
/* The standing red flash's pulse_on in milliseconds (LED_FLASH_RED_MS or
 * LED_FLASH_RED_FAST_MS as led_set writes them), 0 when no red flash
 * stands, -1 unreadable. */
int led_red_period(void);
/* Whether the solid sky blue stands, no channel pulsing and the targets
 * at its levels: 1 yes, 0 no, -1 unreadable. */
int led_skyblue_up(void);
/* Whether the button is dark, no channel pulsing and every target at 0:
 * 1 yes, 0 no, -1 unreadable. */
int led_dark(void);
/* A pattern its owner wrote once and still wants: written again when the
 * button reads dark, which is how the red flash leaves it when it ends.
 * Never over a light that stands, the red flash included. The owner calls
 * it on each of its passes while the pattern is wanted. */
void led_keep(led_pattern_t p);
#endif
