/*
 * led.h - the button's light (see led.c)
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 */
#ifndef FORGECTRL_LED_H
#define FORGECTRL_LED_H

/* The button's lights. forgectrl is the one writer of the button LED: a
 * controller says what its job is doing (indication.h) and never touches
 * the LED. */
typedef enum {
    LED_OFF = 0,
    LED_BREATHE_TEAL,   /* setup: "press me to accept" */
    LED_SOLID_WHITE,    /* the machine is moving, the laser not armed */
    LED_BLINK_AMBER,    /* a job is held for the operator; the lid, an error, the reset hold */
    LED_SOLID_GREEN,    /* setup complete */
    LED_FLASH_RED,      /* firing is blocked and the panel says why */
    LED_FLASH_RED_FAST, /* the same, while a fail-tier cause stands */
    LED_SOLID_SKYBLUE,  /* the smoke clear after a job runs */
    LED_SOLID_AMBER,    /* a job waits on the machine; a press does nothing */
    LED_SOLID_RED,      /* the controller is in an alarm */
    LED_BREATHE_GREEN,  /* not armed: a press arms the laser and starts or continues the job */
    LED_BLINK_GREEN,    /* armed and paused: a press starts motion */
    LED_ARMED_GREEN,    /* armed, the job running */
    LED_BLINK_MAGENTA,  /* the X and Y motors are released */
} led_pattern_t;

/* The kernel keeps a pulse period in steps of LED_PULSE_STEP_MS. */
#define LED_PULSE_STEP_MS     20
#define LED_FLASH_RED_MS      1000
#define LED_FLASH_RED_FAST_MS 240
/* Armed and paused blinks at 2 Hz, in whole steps. */
#define LED_BLINK_GREEN_MS    240
/* Released motors blink at 2 Hz, in whole steps. */
#define LED_BLINK_MAGENTA_MS  240
/* Half of one breath of the press prompt, and the fade that shapes it. */
#define LED_BREATHE_GREEN_MS    800
#define LED_BREATHE_GREEN_SPEED 40
/* The fade of every solid light and of dark: the trigger's fastest. */
#define LED_FADE_FAST 160

/* The button's white, the factory firmware's: each channel's target. */
#define LED_WHITE_R 200
#define LED_WHITE_G 255
#define LED_WHITE_B 255

/* The smoke clear's sky blue: each channel's target. */
#define LED_SKYBLUE_R 0
#define LED_SKYBLUE_G 128
#define LED_SKYBLUE_B 255

/* The light's five inputs. Each call stores its input and writes the LED
 * when the light it gives differs from the one showing.
 *
 * led_set: forgectrl's own light (setup, the motion check, the reset
 * hold); led_release ends it.
 * led_fault: the cooling engine's red flash, 0 none, 1 slow, 2 fast.
 * led_smoke: the smoke clear runs.
 * led_controller: what the running controller says (indication.h's
 * lamp).
 * led_motors_released: the X and Y motors are released. */
void led_set(led_pattern_t p);
void led_release(void);
void led_fault(int flash);
void led_smoke(int on);
void led_controller(int lamp);
void led_motors_released(int on);

/* The light for the five inputs, highest first: the fault's red flash; the
 * controller's word when it is not off (press breathes green, resume
 * blinks green, armed is solid green, run is solid white, wait is solid
 * amber, act blinks amber, alarm is solid red); forgectrl's own light;
 * blinking magenta while the motors are released; sky blue through the
 * smoke clear; dark. */
led_pattern_t led_pick(int flash, int lamp, led_pattern_t own, int released, int smoke);
#endif
