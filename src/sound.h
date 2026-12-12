/*
 * sound.h - the speaker: what the machine says out loud (see sound.c)
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 */
#ifndef FORGECTRL_SOUND_H
#define FORGECTRL_SOUND_H

#include <stddef.h>
#include <stdint.h>

/* The sounds, lowest priority first: a rule that is active silences the
 * plays of every rule below it. */
typedef enum {
    SND_NONE = -1,
    SND_FALLING = 0,    /* a job comes to wait on the machine */
    SND_DOUBLE,         /* a job is held for the operator, or asks for the press after a wait */
    SND_BUZZ,           /* a motion fault, a controller alarm */
    SND_ALARM,          /* a live cause of SENSOR, FLAME or BUMP */
    SND_SIREN,          /* a fail-tier cause, until it is acknowledged */
    SND_N
} sound_id_t;

#define SOUND_SIREN_EVERY_S   5.0     /* start to start */
#define SOUND_ALARM_EVERY_S   15.0
#define SOUND_DOUBLE_EVERY_S  60.0
#define SOUND_DOUBLE_PLAYS    3
#define SOUND_BUSY_RETRY_S    5.0     /* a play the device refuses busy is asked again this long */
#define SOUND_LOOK_EVERY_S    10.0    /* a device that is not there is looked for again */
#define SOUND_TICK_MS         100
#define SOUND_BUTTON_MS       40      /* the button's reads while a fault sounds */
#define SOUND_VOLUME_DEFAULT  60

/* What the decision reads, all from getters. */
typedef struct {
    int standing;       /* the attention latch stands (cool_attention_t) */
    int live_fail;      /* its cause is live and fail tier */
    unsigned fail_rises;    /* the engine's count of fail-tier causes that rose */
    int sticky_fail;    /* it stands for a fail-tier verdict, unacknowledged */
    int live_other;     /* its cause is live and not fail tier */
    int motion_fault;   /* super_motion_fault() */
    int lamp, why;      /* the controller's indication (indication.h) */
    int volume;         /* sound_volume, 0 to 100 */
    int pressed;        /* a press of the button since the last decision */
} sound_in_t;

/* The decision's own state; zero it to start. */
typedef struct {
    int primed;
    int lamp, why, motion;
    int siren_on, alarm_on;
    double siren_next, alarm_next;
    int dbl_left;
    double dbl_next;
    int silenced, silenced_fail;    /* a press silenced the fault sound of this episode */
    unsigned silenced_rises;        /* the engine's fail_rises at that press */
    sound_id_t pending;             /* the play asked for, until it starts */
    double pending_until;
} sound_sched_t;

typedef struct {
    sound_id_t play;    /* the play to start now, SND_NONE for none */
    int stop;           /* stop the sound that plays, at once */
} sound_out_t;

/* One decision at monotonic time now: a pure function of the inputs, the
 * state and the time. */
void sound_decide(sound_sched_t *s, const sound_in_t *in, double now, sound_out_t *out);
/* The play sound_decide asked for has started: it is not asked again. */
void sound_started(sound_sched_t *s);
/* The level a sound plays at, 0 to 100: the volume, the siren's always 100. */
int sound_level(sound_id_t id, int volume);
const char *sound_name(sound_id_t id);

/* A sound as floats in -1..1 for the device's rate (malloc'd, *n samples);
 * 0, or -1 out of memory. */
int sound_synth(sound_id_t id, int rate, float **out, size_t *n);
/* Unsigned 8-bit around 128 at level 0 to 100, one sample more than given:
 * the last is 128. Returns the samples written (n + 1). */
size_t sound_pcm(const float *v, size_t n, int level, uint8_t *out);

/* The button's reads into presses: a press is the button read down after
 * it was read up. The first read after sound_button_forget only learns the
 * level, so a button already down then is no press. */
typedef struct {
    int known, down;
} sound_button_t;
void sound_button_forget(sound_button_t *b);
/* One read of the switch word: 1 when it is a press. */
int sound_button_press(sound_button_t *b, unsigned long switches);

/* The player: the decision and the device. */
typedef struct {
    int rate;
    float *snd[SND_N];
    size_t snd_n[SND_N];
    sound_sched_t sched;
    int fd;             /* the device, while a play is written; -1 */
    uint8_t *buf;
    size_t len, off;
    sound_id_t playing;
    double next_look;   /* a device that was not there: not before this */
} sound_player_t;

/* The sounds synthesized for rate: 0, or -1. */
int sound_player_init(sound_player_t *p, int rate);
void sound_player_free(sound_player_t *p);
/* One tick: the decision, then the device written as far as it takes. */
void sound_player_step(sound_player_t *p, const sound_in_t *in, double now);

/* The daemon's player thread: started once the engine and the supervisor
 * are, stopped before them. Nothing in the engine waits on it. */
void sound_start(void);
void sound_stop(void);
/* The switch word (status.h's machine_switch_bits), set before
 * sound_start: the button's press is read from it. NULL: no press. */
extern unsigned long (*sound_switches)(void);

#endif
