/*
 * indication.c - what the running controller's light says
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * The running controller says what its job is doing in two words: the lamp
 * and why. The GRBL controller publishes them in its state file
 * (<run>/grbl.state, the member "indication"); the cloud client sends them
 * with its job-state report (POST /cool/state, lamp= and why=). The
 * button's light (led.c), the sound player and the panel read them here,
 * for whichever controller the supervisor runs.
 *
 * The light's thread also hands the button the release of the X and Y
 * motors: the controller's marker in the run directory, which stands
 * with a controller or none.
 */
#define _GNU_SOURCE
#include "indication.h"
#include "cool.h"
#include "jobstream.h"
#include "led.h"
#include "paths.h"
#include "super.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char *const lamp_names[IND_LAMP_N] = { "off", "press", "run", "wait", "act", "alarm",
                                                     "resume", "armed" };
static const char *const why_names[IND_WHY_N] = { "", "arm", "pause", "cooling", "feed", "service",
                                                   "sender", "mcode", "lid", "alarm" };

int indication_lamp_parse(const char *s)
{
    for (int i = 0; s && i < IND_LAMP_N; i++)
        if (!strcmp(s, lamp_names[i]))
            return i;
    return -1;
}

int indication_why_parse(const char *s)
{
    for (int i = 0; s && i < IND_WHY_N; i++)
        if (!strcmp(s, why_names[i]))
            return i;
    return -1;
}

const char *indication_lamp_name(int lamp)
{
    return lamp >= 0 && lamp < IND_LAMP_N ? lamp_names[lamp] : "off";
}

const char *indication_why_name(int why)
{
    return why >= 0 && why < IND_WHY_N ? why_names[why] : "";
}

/* The string value of "key":"..." between from and to, into out: 0, or -1
 * when it is not there or does not fit. */
static int member_str(const char *from, const char *to, const char *key, char *out, size_t len)
{
    char pat[24];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(from, pat);
    if (!p || p >= to)
        return -1;
    p += strlen(pat);
    const char *q = strchr(p, '"');
    if (!q || q > to || (size_t)(q - p) >= len)
        return -1;
    memcpy(out, p, (size_t)(q - p));
    out[q - p] = '\0';
    return 0;
}

void indication_from_grbl_state(const char *doc, int *lamp, int *why)
{
    *lamp = IND_OFF;
    *why = IND_WHY_NONE;
    const char *m = doc ? strstr(doc, "\"indication\":{") : NULL;
    if (!m)
        return;
    const char *end = strchr(m, '}');
    if (!end)
        return;
    char l[IND_LAMP_MAX], w[IND_WHY_MAX] = "";
    if (member_str(m, end, "lamp", l, sizeof(l)) != 0)
        return;
    if (member_str(m, end, "why", w, sizeof(w)) != 0)
        w[0] = '\0';
    int li = indication_lamp_parse(l), wi = indication_why_parse(w);
    if (li < 0 || wi < 0)
        return;
    *lamp = li;
    *why = wi;
}

void indication_now(int *lamp, int *why)
{
    *lamp = IND_OFF;
    *why = IND_WHY_NONE;
    if (super_grbl_running()) {
        char body[JOBSTREAM_STATE_MAX];
        if (jobstream_grbl_state(body, sizeof(body)) == 0)
            indication_from_grbl_state(body, lamp, why);
    } else if (super_cloud_running()) {
        char l[IND_LAMP_MAX], w[IND_WHY_MAX];
        cool_report_indication(l, sizeof(l), w, sizeof(w));
        int li = indication_lamp_parse(l), wi = indication_why_parse(w);
        if (li >= 0 && wi >= 0) {
            *lamp = li;
            *why = wi;
        }
    }
}

void indication_get(char *lamp, size_t ln, char *why, size_t wn)
{
    int l, w;
    indication_now(&l, &w);
    snprintf(lamp, ln, "%s", indication_lamp_name(l));
    snprintf(why, wn, "%s", indication_why_name(w));
}

int indication_json(char *buf, size_t len)
{
    char l[IND_LAMP_MAX], w[IND_WHY_MAX];
    indication_get(l, sizeof(l), w, sizeof(w));
    return snprintf(buf, len, "\"indication\":{\"lamp\":\"%s\",\"why\":\"%s\"}", l, w);
}

int indication_asks_press(void)
{
    int lamp, why;
    indication_now(&lamp, &why);
    return lamp == IND_PRESS;
}

static void *light_thread(void *arg)
{
    (void)arg;
    const struct timespec tick = { 0, INDICATION_LIGHT_MS * 1000000L };
    int shown = IND_OFF, off_ms = 0;
    for (;;) {
        int lamp, why;
        indication_now(&lamp, &why);
        if (lamp == IND_OFF && shown != IND_OFF &&
            (off_ms += INDICATION_LIGHT_MS) < INDICATION_OFF_HOLD_MS)
            lamp = shown;
        else
            off_ms = 0;
        led_controller(shown = lamp);
        char marker[256];
        snprintf(marker, sizeof(marker), "%s/motors.released", ff_run_dir());
        led_motors_released(access(marker, F_OK) == 0);
        nanosleep(&tick, NULL);
    }
    return NULL;
}

void indication_start(void)
{
    pthread_t t;
    if (pthread_create(&t, NULL, light_thread, NULL) == 0)
        pthread_detach(t);
}
