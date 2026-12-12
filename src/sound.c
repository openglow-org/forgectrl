/*
 * sound.c - the speaker: what the machine says out loud
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * The kernel module's sound device (/dev/glowforge_sound) takes unsigned
 * 8-bit mono samples, 128 silence, at the rate sysfs gives
 * (sound/rate), and plays them only while the motion engine does not run.
 * This player runs on a thread of its own, ticking at SOUND_TICK_MS: it
 * reads the cooling engine's attention, the supervisor's motion fault and
 * the running controller's indication through their getters, decides
 * (sound_decide, a pure function of those, its state and the time), and
 * writes the device without ever blocking. The rules, highest first; a
 * rule that is active silences the plays of the ones below it:
 *
 *   1. siren: a fail-tier cause is live, or the latch stands for a
 *      fail-tier verdict unacknowledged. Every SOUND_SIREN_EVERY_S, at full
 *      level whatever the volume.
 *   2. alarm: a cause of SENSOR, FLAME or BUMP is live. Every
 *      SOUND_ALARM_EVERY_S while it is.
 *   3. buzz, once: a motion fault, or the controller's lamp, becomes so.
 *   4. double: the lamp becomes act (for anything but the lid), or press
 *      straight from wait. At once and every SOUND_DOUBLE_EVERY_S,
 *      SOUND_DOUBLE_PLAYS in all, while the lamp and why stay.
 *   5. falling, once: the lamp becomes wait straight from run or armed.
 *
 * A press of the machine's button while rule 1 or 2 sounds stops the sound
 * and silences both for the rest of that fault episode (until the latch is
 * acknowledged or unlatches); a fault that rises to the fail tier inside a
 * silenced episode that was not fail tier sounds the siren again, and so
 * does a fail-tier cause that rises inside any silenced episode (the
 * engine counts them): a silence is for the fault the operator heard. The
 * press is read from the switch word, as the event stream reads it, and
 * nothing else of it changes.
 *
 * The device: opened O_NONBLOCK, written as far as it takes each tick, and
 * closed once the play is written (the queue plays out). Busy at the start
 * of a play (the engine runs, or another opener holds it): asked again each
 * tick for SOUND_BUSY_RETRY_S. Busy in the middle (a run start silenced
 * it): the rest is dropped. Missing (an image whose module has no sound
 * driver, or no motion driver loaded): quiet, and looked for again every
 * SOUND_LOOK_EVERY_S, with nothing else read meanwhile.
 */
#define _GNU_SOURCE
#include "sound.h"
#include "cool.h"
#include "fflog.h"
#include "indication.h"
#include "paths.h"
#include "settings.h"
#include "super.h"
#include "testhook.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SW_BUTTON (1ul << 2)

unsigned long (*sound_switches)(void) = NULL;

/* ------------------------------------------------------------ decision */

void sound_decide(sound_sched_t *s, const sound_in_t *in, double now, sound_out_t *out)
{
    out->play = SND_NONE;
    out->stop = 0;
    if (!s->primed) {
        memset(s, 0, sizeof(*s));
        s->primed = 1;
        s->lamp = IND_OFF;
        s->why = IND_WHY_NONE;
        s->pending = SND_NONE;
    }
    int siren_cond = in->live_fail || in->sticky_fail;
    int alarm_cond = in->live_other && !siren_cond;

    /* The episode: it ends when the latch goes, acknowledged or by itself.
     * A silenced one that was not fail tier and rises to it is news, and so
     * is a fail-tier cause that rises inside a silenced one. */
    if (!in->standing && !siren_cond && !alarm_cond)
        s->silenced = 0;
    if (s->silenced && !s->silenced_fail && siren_cond)
        s->silenced = 0;
    if (s->silenced && siren_cond && in->fail_rises != s->silenced_rises)
        s->silenced = 0;
    int siren_act = siren_cond && !s->silenced;
    int alarm_act = alarm_cond && !s->silenced;
    if (in->pressed && (siren_act || alarm_act)) {
        s->silenced = 1;
        s->silenced_fail = siren_cond;
        s->silenced_rises = in->fail_rises;
        out->stop = 1;
        if (s->pending == SND_SIREN || s->pending == SND_ALARM)
            s->pending = SND_NONE;
        siren_act = alarm_act = 0;
    }

    sound_id_t due = SND_NONE;
    /* 1 and 2: at once, then on their period, start to start. */
    if (siren_act && !s->siren_on) {
        s->siren_on = 1;
        s->siren_next = now;
    }
    s->siren_on = siren_act;
    if (siren_act && now >= s->siren_next) {
        due = SND_SIREN;
        while (s->siren_next <= now)
            s->siren_next += SOUND_SIREN_EVERY_S;
    }
    if (alarm_act && !s->alarm_on) {
        s->alarm_on = 1;
        s->alarm_next = now;
    }
    s->alarm_on = alarm_act;
    int alarm_due = 0;
    if (alarm_act && now >= s->alarm_next) {
        alarm_due = 1;
        while (s->alarm_next <= now)
            s->alarm_next += SOUND_ALARM_EVERY_S;
    }

    /* 3 to 5: the controller's edges, read whatever stands above them. */
    int buzz_due = (in->motion_fault && !s->motion) || (in->lamp == IND_ALARM && s->lamp != IND_ALARM);
    int falling_due = in->lamp == IND_WAIT && (s->lamp == IND_RUN || s->lamp == IND_ARMED);
    int changed = in->lamp != s->lamp || in->why != s->why;
    if (changed) {
        s->dbl_left = 0;
        if ((in->lamp == IND_ACT && in->why != IND_WHY_LID) || (in->lamp == IND_PRESS && s->lamp == IND_WAIT)) {
            s->dbl_left = SOUND_DOUBLE_PLAYS;
            s->dbl_next = now;
        }
    }
    int dbl_running = s->dbl_left > 0;
    int dbl_due = 0;
    if (dbl_running && now >= s->dbl_next) {
        dbl_due = 1;
        s->dbl_left--;
        s->dbl_next += SOUND_DOUBLE_EVERY_S;
    }
    s->lamp = in->lamp;
    s->why = in->why;
    s->motion = !!in->motion_fault;

    /* The rule on top this tick: a silenced fault still stands over the
     * rules below it. */
    sound_id_t top = siren_cond ? SND_SIREN : alarm_cond ? SND_ALARM : buzz_due ? SND_BUZZ
                   : dbl_running ? SND_DOUBLE : falling_due ? SND_FALLING : SND_NONE;
    if (due == SND_NONE)
        due = alarm_due ? SND_ALARM : buzz_due ? SND_BUZZ : dbl_due ? SND_DOUBLE
            : falling_due ? SND_FALLING : SND_NONE;
    if (due != top)
        due = SND_NONE;
    if (due != SND_NONE && due != SND_SIREN && in->volume <= 0)
        due = SND_NONE;

    /* What waits for the device: gone past its retry, under a higher rule,
     * or once its own rule has ended. */
    if (s->pending != SND_NONE) {
        if (now > s->pending_until || s->pending < top ||
            (s->pending == SND_SIREN && !siren_act) || (s->pending == SND_ALARM && !alarm_act) ||
            (s->pending == SND_DOUBLE && changed))
            s->pending = SND_NONE;
    }
    if (due != SND_NONE && (s->pending == SND_NONE || due >= s->pending)) {
        s->pending = due;
        s->pending_until = now + SOUND_BUSY_RETRY_S;
    }
    out->play = s->pending;
}

void sound_started(sound_sched_t *s)
{
    s->pending = SND_NONE;
}

int sound_level(sound_id_t id, int volume)
{
    if (id == SND_SIREN)
        return 100;
    return volume < 0 ? 0 : volume > 100 ? 100 : volume;
}

const char *sound_name(sound_id_t id)
{
    static const char *const names[SND_N] = { "falling", "double", "buzz", "alarm", "siren" };
    return id >= 0 && id < SND_N ? names[id] : "none";
}

/* ------------------------------------------------------------ the sounds */

typedef struct {
    float *v;
    size_t n, cap;
    int rate;
    int failed;
} pcmf_t;

static void put(pcmf_t *b, float x)
{
    if (b->failed)
        return;
    if (b->n == b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 4096;
        float *v = realloc(b->v, cap * sizeof(*v));
        if (!v) {
            b->failed = 1;
            return;
        }
        b->v = v;
        b->cap = cap;
    }
    b->v[b->n++] = x;
}

/* One tone, hz to hz_end over ms (a sweep when they differ), with a 4 ms
 * linear fade at each end so it starts and stops without a click. */
static void tone(pcmf_t *b, double hz, double ms, int square, double level, double hz_end)
{
    int n = (int)(b->rate * ms / 1000.0);
    int fade = (int)(b->rate * 0.004);
    if (n < 1)
        n = 1;
    if (fade < 1)
        fade = 1;
    double phase = 0.0;
    for (int i = 0; i < n; i++) {
        double f = hz + (hz_end - hz) * i / n;
        phase += 2.0 * M_PI * f / b->rate;
        double v = square ? (sin(phase) >= 0 ? 1.0 : -1.0) : sin(phase);
        double env = fmin(1.0, fmin((double)i / fade, (double)(n - 1 - i) / fade));
        put(b, (float)(v * env * level));
    }
}

static void rest(pcmf_t *b, double ms)
{
    int n = (int)(b->rate * ms / 1000.0);
    for (int i = 0; i < n; i++)
        put(b, 0.0f);
}

int sound_synth(sound_id_t id, int rate, float **out, size_t *n)
{
    pcmf_t b = { .rate = rate };
    switch (id) {
    case SND_FALLING:
        tone(&b, 880, 140, 0, 1.0, 880);
        tone(&b, 660, 220, 0, 1.0, 660);
        break;
    case SND_DOUBLE:
        tone(&b, 880, 110, 0, 1.0, 880);
        rest(&b, 90);
        tone(&b, 880, 110, 0, 1.0, 880);
        break;
    case SND_BUZZ:
        tone(&b, 220, 200, 1, 0.7, 220);
        rest(&b, 120);
        tone(&b, 220, 200, 1, 0.7, 220);
        break;
    case SND_ALARM:
        for (int i = 0; i < 4; i++) {
            tone(&b, 950, 140, 0, 1.0, 950);
            tone(&b, 650, 140, 0, 1.0, 650);
        }
        break;
    case SND_SIREN:
        for (int i = 0; i < 2; i++) {
            tone(&b, 500, 450, 0, 1.0, 1200);
            tone(&b, 1200, 450, 0, 1.0, 500);
        }
        break;
    default:
        return -1;
    }
    if (b.failed) {
        free(b.v);
        return -1;
    }
    *out = b.v;
    *n = b.n;
    return 0;
}

size_t sound_pcm(const float *v, size_t n, int level, uint8_t *out)
{
    double swing = 127.0 * level / 100.0;
    for (size_t i = 0; i < n; i++) {
        double x = v[i] < -1.0f ? -1.0 : v[i] > 1.0f ? 1.0 : v[i];
        long s = lround(128.0 + x * swing);
        out[i] = (uint8_t)(s < 0 ? 0 : s > 255 ? 255 : s);
    }
    out[n] = 128;
    return n + 1;
}

/* ------------------------------------------------------------ the device */

/* The sound device, or the test hook GF_SOUND_DEV in a host-test run
 * (testhook.h). */
static const char *sound_dev(void)
{
    const char *d = ff_test_hook("GF_SOUND_DEV");
    return d ? d : "/dev/glowforge_sound";
}

int sound_player_init(sound_player_t *p, int rate)
{
    memset(p, 0, sizeof(*p));
    p->fd = -1;
    p->playing = SND_NONE;
    p->rate = rate;
    for (int i = 0; i < SND_N; i++)
        if (sound_synth((sound_id_t)i, rate, &p->snd[i], &p->snd_n[i]) != 0) {
            sound_player_free(p);
            return -1;
        }
    return 0;
}

static void play_end(sound_player_t *p)
{
    if (p->fd >= 0)
        close(p->fd);
    p->fd = -1;
    free(p->buf);
    p->buf = NULL;
    p->len = p->off = 0;
    p->playing = SND_NONE;
}

void sound_player_free(sound_player_t *p)
{
    play_end(p);
    for (int i = 0; i < SND_N; i++) {
        free(p->snd[i]);
        p->snd[i] = NULL;
    }
}

/* Any write to sound/stop stops the sound and drops what is queued. */
static void stop_now(void)
{
    char path[192];
    snprintf(path, sizeof(path), "%ssound/stop", ff_sysfs_root());
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    if (write(fd, "1", 1) < 0) {
        /* nothing more to do: the close below ends the play all the same */
    }
    close(fd);
}

/* Write what the device takes; the play ends when all of it is written,
 * busy mid-play (a run start silenced it), or the device is gone. */
static void play_write(sound_player_t *p, double now)
{
    while (p->fd >= 0 && p->off < p->len) {
        ssize_t n = write(p->fd, p->buf + p->off, p->len - p->off);
        if (n > 0) {
            p->off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && errno == EAGAIN)
            return;
        if (n < 0 && (errno == ENODEV || errno == ENOENT || errno == ENXIO))
            p->next_look = now + SOUND_LOOK_EVERY_S;
        play_end(p);
        return;
    }
    if (p->fd >= 0)
        play_end(p);
}

void sound_player_step(sound_player_t *p, const sound_in_t *in, double now)
{
    sound_out_t o;
    sound_decide(&p->sched, in, now, &o);
    if (o.stop && p->fd >= 0) {
        stop_now();
        play_end(p);
    } else if (o.stop) {
        stop_now();
    }
    if (p->fd >= 0) {
        play_write(p, now);
        return;
    }
    if (o.play == SND_NONE || now < p->next_look)
        return;
    int fd = open(sound_dev(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (errno != EBUSY && errno != EINTR)
            p->next_look = now + SOUND_LOOK_EVERY_S;
        return;
    }
    size_t n = p->snd_n[o.play];
    uint8_t *buf = malloc(n + 1);
    if (!buf) {
        close(fd);
        return;
    }
    p->len = sound_pcm(p->snd[o.play], n, sound_level(o.play, in->volume), buf);
    p->buf = buf;
    p->off = 0;
    p->fd = fd;
    p->playing = o.play;
    /* The first write: busy here is the start refused (the engine runs),
     * asked again at the next tick while its retry lasts. */
    ssize_t w = write(fd, buf, p->len);
    if (w < 0 && (errno == EBUSY || errno == EINTR)) {
        play_end(p);
        return;
    }
    sound_started(&p->sched);
    if (w < 0 && errno != EAGAIN) {
        if (errno == ENODEV || errno == ENOENT || errno == ENXIO)
            p->next_look = now + SOUND_LOOK_EVERY_S;
        play_end(p);
        return;
    }
    if (w > 0)
        p->off = (size_t)w;
    play_write(p, now);
}

/* ------------------------------------------------------------ the thread */

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake;
static int running, stopping;
static pthread_t th;

static double mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

/* Sleep ms unless the stop comes: 1 when it has. */
static int nap(int ms)
{
    struct timespec until;
    clock_gettime(CLOCK_MONOTONIC, &until);
    until.tv_nsec += (long)ms * 1000000L;
    until.tv_sec += until.tv_nsec / 1000000000L;
    until.tv_nsec %= 1000000000L;
    pthread_mutex_lock(&mu);
    while (!stopping && pthread_cond_timedwait(&wake, &mu, &until) == 0)
        ;
    int s = stopping;
    pthread_mutex_unlock(&mu);
    return s;
}

static int read_rate(void)
{
    char path[192], text[24];
    snprintf(path, sizeof(path), "%ssound/rate", ff_sysfs_root());
    FILE *f = fopen(path, "re");
    if (!f)
        return 0;
    int ok = fgets(text, sizeof(text), f) != NULL;
    fclose(f);
    int r = ok ? atoi(text) : 0;
    return r >= 1000 && r <= 200000 ? r : 0;
}

/* sound_volume, 0 to 100; the default when unset or not a number in range. */
static int read_volume(void)
{
    char v[16];
    if (settings_get("sound_volume", v, sizeof(v)) != 0 || !v[0])
        return SOUND_VOLUME_DEFAULT;
    char *end;
    long n = strtol(v, &end, 10);
    return end != v && *end == '\0' && n >= 0 && n <= 100 ? (int)n : SOUND_VOLUME_DEFAULT;
}

void sound_button_forget(sound_button_t *b)
{
    b->known = 0;
}

int sound_button_press(sound_button_t *b, unsigned long switches)
{
    int down = switches & SW_BUTTON ? 1 : 0;
    int press = b->known && down && !b->down;
    b->down = down;
    b->known = 1;
    return press;
}

static void *sound_thread(void *arg)
{
    (void)arg;
    sound_player_t p;
    int ready = 0, pressed = 0, volume = SOUND_VOLUME_DEFAULT;
    sound_button_t btn = { 0 };
    double look = 0.0, volume_at = -1.0;
    for (;;) {
        double now = mono_s();
        if (!ready) {
            /* No device: nothing is read but the device, every
             * SOUND_LOOK_EVERY_S. */
            if (now >= look) {
                look = now + SOUND_LOOK_EVERY_S;
                int rate = read_rate();
                if (rate && access(sound_dev(), W_OK) == 0 && sound_player_init(&p, rate) == 0) {
                    ready = 1;
                    fflog(LOG_INFO, "sound: the speaker plays at %d samples a second", rate);
                }
            }
            if (!ready) {
                if (nap(SOUND_TICK_MS))
                    break;
                continue;
            }
        }
        /* The volume is read when it may be needed for a play, a second at
         * most behind the setting. */
        if (volume_at < 0 || now - volume_at >= 1.0) {
            volume = read_volume();
            volume_at = now;
        }
        cool_attention_t a;
        cool_attention_state(&a);
        sound_in_t in = {
            .standing = a.standing, .live_fail = a.live_fail, .sticky_fail = a.sticky_fail,
            .fail_rises = a.fail_rises,
            .live_other = a.live && !a.live_fail, .motion_fault = super_motion_fault(),
            .volume = volume, .pressed = pressed,
        };
        indication_now(&in.lamp, &in.why);
        pressed = 0;
        sound_player_step(&p, &in, now);
        /* While a fault sounds, the button is read every SOUND_BUTTON_MS,
         * a press (down after up) taken at once. */
        int fault = (a.live || a.sticky_fail) && !p.sched.silenced;
        if (!fault) {
            sound_button_forget(&btn);
            if (nap(SOUND_TICK_MS))
                break;
            continue;
        }
        int stop = 0;
        for (int t = 0; t < SOUND_TICK_MS && !pressed; t += SOUND_BUTTON_MS) {
            pressed = sound_button_press(&btn, sound_switches ? sound_switches() : 0);
            if (!pressed && (stop = nap(SOUND_BUTTON_MS)))
                break;
        }
        if (stop)
            break;
    }
    if (ready)
        sound_player_free(&p);
    return NULL;
}

void sound_start(void)
{
    pthread_mutex_lock(&mu);
    if (running) {
        pthread_mutex_unlock(&mu);
        return;
    }
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&wake, &ca);
    pthread_condattr_destroy(&ca);
    stopping = 0;
    running = pthread_create(&th, NULL, sound_thread, NULL) == 0;
    pthread_mutex_unlock(&mu);
    if (!running)
        fflog(LOG_WARNING, "sound: the player thread did not start: the machine stays quiet");
}

void sound_stop(void)
{
    pthread_mutex_lock(&mu);
    int was = running;
    stopping = 1;
    running = 0;
    if (was)
        pthread_cond_broadcast(&wake);
    pthread_mutex_unlock(&mu);
    if (was)
        pthread_join(th, NULL);
}
