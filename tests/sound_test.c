/*
 * sound_test.c - host unit test for the sound player
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * The decision (sound_decide) driven tick by tick on a clock of the
 * test's own, and the device layer against a regular file standing in for
 * the sound device (GF_SOUND_DEV) under a sysfs tree of the test's own.
 * The engine, the supervisor and the indication the thread reads are
 * stubs. The rules:
 *
 *   A. siren: at once for a fail-tier cause, every 5 s start to start,
 *      through the acknowledgment's wait, and gone with it
 *   B. alarm: at once for a live SENSOR, FLAME or BUMP, every 15 s; nothing
 *      for a cleared cause that waits for the acknowledgment
 *   C. buzz, once: a motion fault's rise, the lamp's rise to alarm
 *   D. double: act (not for the lid), press from wait; at once and every
 *      60 s, three plays in all; nothing for press from run
 *   E. falling, once: wait from run or from armed; nothing for wait from off
 *   F. priority: a higher rule active silences the lower ones' plays
 *   G. a play the device refuses busy is asked again for 5 s, then dropped
 *   H. volume 0: nothing but the siren, and the siren at full level
 *   I. the button: a press under the siren or the alarm stops it and
 *      silences the episode; an acknowledgment ends the episode; a rise to
 *      the fail tier sounds again; a press with no fault sound is nothing
 *   J. the sounds: the reference lengths, unsigned 8-bit around 128,
 *      starting and ending on 128
 *   K. the device: a play written whole, at its level, ending on 128; a
 *      missing device looked for again no sooner than 10 s on
 */
#define _GNU_SOURCE
#include "../src/sound.h"
#include "../src/cool.h"
#include "../src/indication.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, msg) do { \
    if (cond) { printf("  ok: %s\n", msg); } \
    else { printf("  FAIL: %s\n", msg); failures++; } \
} while (0)

/* What the thread would read; the decision tests pass their own. */
void cool_attention_state(cool_attention_t *a) { memset(a, 0, sizeof(*a)); }
int super_motion_fault(void) { return 0; }
void indication_now(int *lamp, int *why) { *lamp = IND_OFF; *why = IND_WHY_NONE; }

static sound_sched_t S;
static sound_in_t I;
static sound_out_t O;

static void reset(void)
{
    memset(&S, 0, sizeof(S));
    memset(&I, 0, sizeof(I));
    I.volume = 60;
}

/* One decision at t; a play asked for is taken as started (the device took
 * it), unless busy says the device refused it. */
static sound_id_t at_busy(double t, int busy)
{
    sound_decide(&S, &I, t, &O);
    I.pressed = 0;
    if (O.play != SND_NONE && !busy)
        sound_started(&S);
    return O.play;
}
static sound_id_t at(double t) { return at_busy(t, 0); }

/* The plays of id (SND_N: of any sound) between t0 and t1 at 0.1 s ticks. */
static int plays(double t0, double t1, sound_id_t id)
{
    int n = 0;
    int ticks = (int)((t1 - t0) * 10.0 + 0.5);
    for (int k = 0; k < ticks; k++) {
        sound_id_t p = at(t0 + k * 0.1);
        n += id == SND_N ? p != SND_NONE : p == id;
    }
    return n;
}
static int any(double t0, double t1) { return plays(t0, t1, SND_N); }

static void decisions(void)
{
    printf("A. siren\n");
    reset();
    I.standing = I.live_fail = I.sticky_fail = 1;
    CHECK(at(0.0) == SND_SIREN, "a fail-tier cause: the siren at once");
    CHECK(plays(0.1, 5.0, SND_SIREN) == 0, "nothing more inside 5 s");
    CHECK(at(5.0) == SND_SIREN, "again at 5 s, start to start");
    I.live_fail = 0;                    /* the cause gone, the acknowledgment waits */
    CHECK(plays(5.1, 20.2, SND_SIREN) == 3, "and on through the acknowledgment's wait (10, 15, 20 s)");
    I.standing = I.sticky_fail = 0;     /* acknowledged */
    CHECK(plays(20.1, 40.0, SND_SIREN) == 0, "acknowledged: the siren ends");

    printf("B. alarm\n");
    reset();
    I.standing = I.live_other = 1;
    CHECK(at(0.0) == SND_ALARM, "a live SENSOR, FLAME or BUMP: the alarm at once");
    CHECK(plays(0.1, 15.0, SND_ALARM) == 0 && at(15.0) == SND_ALARM, "again at 15 s, not before");
    I.live_other = 0;                   /* cleared, waiting for the acknowledgment */
    CHECK(any(15.1, 90.0) == 0, "a cleared cause that waits for the acknowledgment: nothing");

    printf("C. buzz\n");
    reset();
    at(0.0);
    I.motion_fault = 1;
    CHECK(at(0.1) == SND_BUZZ, "a motion fault's rise: the buzz");
    CHECK(plays(0.2, 30.0, SND_BUZZ) == 0, "once");
    I.motion_fault = 0;
    I.lamp = IND_ALARM;
    I.why = IND_WHY_ALARM;
    CHECK(at(30.0) == SND_BUZZ && plays(30.1, 40.0, SND_BUZZ) == 0, "the lamp's rise to alarm: the buzz, once");

    printf("D. double\n");
    reset();
    at(0.0);
    I.lamp = IND_ACT;
    I.why = IND_WHY_SENDER;
    CHECK(at(1.0) == SND_DOUBLE, "act for the sender: the double at once");
    CHECK(plays(1.1, 200.0, SND_DOUBLE) == 2, "then at 60 s and 120 s, three in all");
    I.why = IND_WHY_LID;
    CHECK(plays(200.0, 400.0, SND_DOUBLE) == 0, "act for the lid: nothing");
    I.lamp = IND_WAIT;
    I.why = IND_WHY_COOLING;
    at(400.0);
    I.lamp = IND_PRESS;
    I.why = IND_WHY_PAUSE;
    CHECK(at(401.0) == SND_DOUBLE, "press straight from wait: the double");
    I.lamp = IND_ACT;
    I.why = IND_WHY_MCODE;
    CHECK(at(402.0) == SND_DOUBLE, "act for a package's command: a series of its own");
    I.lamp = IND_RUN;
    I.why = IND_WHY_NONE;
    at(403.0);
    CHECK(plays(403.0, 470.0, SND_DOUBLE) == 0, "the lamp moved on: the series ends");
    I.lamp = IND_PRESS;
    I.why = IND_WHY_ARM;
    CHECK(at(470.0) == SND_NONE, "press from run: nothing");

    printf("E. falling\n");
    reset();
    at(0.0);
    I.lamp = IND_WAIT;
    I.why = IND_WHY_COOLING;
    CHECK(at(1.0) == SND_NONE, "wait from off: nothing");
    I.lamp = IND_RUN;
    I.why = IND_WHY_NONE;
    at(2.0);
    I.lamp = IND_WAIT;
    I.why = IND_WHY_COOLING;
    CHECK(at(3.0) == SND_FALLING && plays(3.1, 30.0, SND_FALLING) == 0, "wait from run: the falling, once");
    I.lamp = IND_ARMED;
    I.why = IND_WHY_NONE;
    at(40.0);
    I.lamp = IND_WAIT;
    I.why = IND_WHY_COOLING;
    CHECK(at(41.0) == SND_FALLING, "wait from armed: the falling too");

    printf("F. priority\n");
    reset();
    at(0.0);
    I.standing = I.live_fail = I.sticky_fail = 1;
    I.lamp = IND_ACT;
    I.why = IND_WHY_SERVICE;
    CHECK(at(1.0) == SND_SIREN, "the siren over a double due the same tick");
    CHECK(plays(1.1, 130.0, SND_DOUBLE) == 0, "and the double's series plays nothing under it");
    reset();
    at(0.0);
    I.standing = I.live_other = 1;
    at(1.0);
    I.motion_fault = 1;
    CHECK(at(2.0) == SND_NONE, "the alarm active: no buzz");
    reset();
    at(0.0);
    I.lamp = IND_ACT;
    I.why = IND_WHY_SENDER;
    at(1.0);
    I.motion_fault = 1;
    CHECK(at(2.0) == SND_BUZZ, "the buzz over a double series that runs");

    printf("G. busy\n");
    reset();
    at(0.0);
    I.motion_fault = 1;
    CHECK(at_busy(1.0, 1) == SND_BUZZ, "the buzz, refused busy");
    CHECK(at_busy(5.9, 1) == SND_BUZZ, "asked again 4.9 s on");
    CHECK(at_busy(6.1, 1) == SND_NONE, "dropped past 5 s");
    reset();
    I.standing = I.live_fail = I.sticky_fail = 1;
    at_busy(0.0, 1);
    for (double t = 0.1; t < 4.95; t += 0.1)
        at_busy(t, 1);
    CHECK(at(5.0) == SND_SIREN && at(5.1) == SND_NONE, "a siren refused for 5 s: its schedule goes on, the next at 5 s");

    printf("H. volume 0\n");
    reset();
    I.volume = 0;
    at(0.0);
    I.lamp = IND_ACT;
    I.why = IND_WHY_SENDER;
    I.motion_fault = 1;
    CHECK(any(1.0, 200.0) == 0, "no buzz, no double");
    I.standing = I.live_other = 1;
    CHECK(at(260.0) == SND_NONE, "no alarm");
    I.live_other = 0;
    I.live_fail = I.sticky_fail = 1;
    CHECK(at(261.0) == SND_SIREN, "the siren plays");
    CHECK(sound_level(SND_SIREN, 0) == 100 && sound_level(SND_SIREN, 30) == 100,
          "at full level, whatever the volume");
    CHECK(sound_level(SND_DOUBLE, 30) == 30 && sound_level(SND_DOUBLE, 0) == 0, "the others at the volume");

    printf("I. the button\n");
    reset();
    I.standing = I.live_fail = I.sticky_fail = 1;
    at(0.0);
    I.pressed = 1;
    sound_decide(&S, &I, 1.0, &O);
    I.pressed = 0;
    CHECK(O.stop && O.play == SND_NONE, "a press under the siren: the sound stops");
    CHECK(plays(1.1, 30.0, SND_SIREN) == 0, "and it stays silent through the 5 s repeats");
    I.live_fail = 0;
    CHECK(plays(30.0, 40.0, SND_SIREN) == 0, "and through the acknowledgment's wait");
    I.standing = I.sticky_fail = 0;     /* acknowledged */
    at(40.0);
    I.standing = I.live_fail = I.sticky_fail = 1;
    CHECK(at(41.0) == SND_SIREN, "a fail-tier fault after the acknowledgment sounds again");
    reset();
    I.standing = I.live_other = 1;
    CHECK(at(0.0) == SND_ALARM, "the alarm");
    I.pressed = 1;
    sound_decide(&S, &I, 1.0, &O);
    I.pressed = 0;
    CHECK(O.stop && plays(1.1, 40.0, SND_ALARM) == 0, "a press under the alarm silences it");
    I.live_other = 0;
    I.live_fail = I.sticky_fail = 1;
    CHECK(at(40.0) == SND_SIREN, "the fault rises to the fail tier: the siren sounds");
    I.pressed = 1;
    sound_decide(&S, &I, 41.0, &O);
    I.pressed = 0;
    CHECK(O.stop && plays(41.1, 60.0, SND_SIREN) == 0, "one more press silences it");
    reset();
    at(0.0);
    I.lamp = IND_ACT;
    I.why = IND_WHY_SENDER;
    at(1.0);
    I.pressed = 1;
    sound_decide(&S, &I, 2.0, &O);
    I.pressed = 0;
    CHECK(!O.stop && !S.silenced, "a press with no fault sound: nothing stops, nothing is silenced");
    I.standing = I.live_fail = I.sticky_fail = 1;
    CHECK(at(3.0) == SND_SIREN, "and the fault after it sounds");
}

static void sounds(void)
{
    printf("J. the sounds\n");
    const int rate = 16113;
    /* The reference's lengths: int(rate * ms / 1000) per tone and rest. */
#define L(ms) ((size_t)(int)(rate * (ms) / 1000.0))
    const size_t want[SND_N] = {
        L(140) + L(220), L(110) + L(90) + L(110), L(200) + L(120) + L(200),
        4 * (L(140) + L(140)), 2 * (L(450) + L(450)),
    };
#undef L
    int ok = 1;
    for (int i = 0; i < SND_N; i++) {
        float *v;
        size_t n;
        if (sound_synth((sound_id_t)i, rate, &v, &n) != 0) {
            ok = 0;
            continue;
        }
        uint8_t *b = malloc(n + 1);
        size_t m = sound_pcm(v, n, 100, b);
        int peak = 0;
        for (size_t k = 0; k < m; k++)
            peak = abs(b[k] - 128) > peak ? abs(b[k] - 128) : peak;
        /* The buzz's square at 0.7: 127 * 0.7 rounds to 89; a sine comes
         * within a sample's step of 127. */
        int peak_ok = i == SND_BUZZ ? peak == 89 : peak >= 120 && peak <= 127;
        if (n != want[i] || m != n + 1 || b[0] != 128 || b[m - 1] != 128 || b[m - 2] != 128 || !peak_ok) {
            printf("    %s: %zu samples (want %zu), first %d, last two %d %d, peak %d\n", sound_name((sound_id_t)i),
                   n, want[i], b[0], b[m - 2], b[m - 1], peak);
            ok = 0;
        }
        free(b);
        free(v);
    }
    CHECK(ok, "each sound its reference length, faded in and out from 128, at its level, last 128");
    float half[3] = { 0.0f, 1.0f, -1.0f };
    uint8_t b[4];
    sound_pcm(half, 3, 60, b);
    CHECK(b[0] == 128 && b[1] == 204 && b[2] == 52 && b[3] == 128, "level 60: 128 +- 76, and 128 after");
}

static char root[] = "/tmp/sound-test-XXXXXX";

static size_t file_bytes(const char *path, uint8_t *buf, size_t cap)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    size_t n = fread(buf, 1, cap, f);
    fclose(f);
    return n;
}

static void device(void)
{
    printf("K. the device\n");
    char dev[160], sys[160], stop[200];
    snprintf(dev, sizeof(dev), "%s/sound", root);
    snprintf(sys, sizeof(sys), "%s/sys/", root);
    snprintf(stop, sizeof(stop), "%s/sys/sound", root);
    mkdir(sys, 0755);
    mkdir(stop, 0755);
    setenv("GF_SOUND_DEV", dev, 1);
    setenv("GF_SYSFS_ROOT", sys, 1);
    sound_player_t p;
    CHECK(sound_player_init(&p, 16113) == 0, "the player synthesizes its sounds");

    /* A double at volume 60, written whole. */
    close(open(dev, O_CREAT | O_WRONLY | O_TRUNC, 0644));
    memset(&I, 0, sizeof(I));
    I.volume = 60;
    sound_player_step(&p, &I, 0.0);
    I.lamp = IND_ACT;
    I.why = IND_WHY_SENDER;
    sound_player_step(&p, &I, 0.1);
    static uint8_t got[65536], want[65536];
    size_t n = file_bytes(dev, got, sizeof(got));
    size_t w = sound_pcm(p.snd[SND_DOUBLE], p.snd_n[SND_DOUBLE], 60, want);
    CHECK(n == w && !memcmp(got, want, n) && got[n - 1] == 128,
          "the double written whole at level 60, its last sample 128");
    CHECK(p.fd < 0, "and the device closed once it is written");

    /* A siren at volume 0: full level. */
    close(open(dev, O_CREAT | O_WRONLY | O_TRUNC, 0644));
    I.volume = 0;
    I.standing = I.live_fail = I.sticky_fail = 1;
    sound_player_step(&p, &I, 1.0);
    n = file_bytes(dev, got, sizeof(got));
    w = sound_pcm(p.snd[SND_SIREN], p.snd_n[SND_SIREN], 100, want);
    CHECK(n == w && !memcmp(got, want, n), "the siren at volume 0 written at full level");

    /* A missing device: quiet, and not looked for again for 10 s. */
    unlink(dev);
    sound_player_step(&p, &I, 6.0);     /* the siren's next play: no device */
    close(open(dev, O_CREAT | O_WRONLY | O_TRUNC, 0644));
    sound_player_step(&p, &I, 11.0);    /* the next play, 5 s on: not looked for yet */
    CHECK(file_bytes(dev, got, sizeof(got)) == 0, "a device that was missing is not looked for inside 10 s");
    sound_player_step(&p, &I, 16.0);
    CHECK(file_bytes(dev, got, sizeof(got)) == w, "and is written once 10 s have passed");

    sound_player_free(&p);
    unlink(dev);
    rmdir(stop);
    rmdir(sys);
}

int main(void)
{
    setenv("FORGECTRL_HOST_TEST", "1", 1);
    if (!mkdtemp(root)) {
        printf("FAIL mkdtemp\n");
        return 1;
    }
    decisions();
    sounds();
    device();
    rmdir(root);
    printf(failures ? "sound_test: %d FAILED\n" : "sound_test: all ok\n", failures);
    return failures ? 1 : 0;
}
