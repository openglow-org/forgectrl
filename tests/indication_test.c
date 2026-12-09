/*
 * indication_test.c - host unit test for the controller's indication
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * indication.c with the real state-file reader (jobstream.c) over a run
 * directory of the test's own (GF_RUN_DIR); the supervisor and the cooling
 * engine's report are stubs. The rules:
 *
 *   A. the vocabulary: each word of the lamp and of why, and no other
 *   B. the GRBL controller's state file: the member read; a file without
 *      it, or with a word outside the vocabulary, is off; a stale file is
 *      off; no controller running is off
 *   C. the cloud client: its report's words, while it runs
 */
#define _GNU_SOURCE
#include "../src/indication.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, msg) do { \
    if (cond) { printf("  ok: %s\n", msg); } \
    else { printf("  FAIL: %s\n", msg); failures++; } \
} while (0)

/* The supervisor and the engine's report, as a case sets them. */
static int grbl_running, cloud_running;
static const char *rep_lamp = "off", *rep_why = "";
int super_grbl_running(void) { return grbl_running; }
int super_cloud_running(void) { return cloud_running; }
void cool_report_indication(char *lamp, size_t ln, char *why, size_t wn)
{
    snprintf(lamp, ln, "%s", rep_lamp);
    snprintf(why, wn, "%s", rep_why);
}

static char dir[] = "/tmp/indication-test-XXXXXX";

static double mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

/* grbl.state in the controller's shape, stamped age seconds ago, with the
 * member text given (NULL: none). */
static void put_state(double age, const char *member)
{
    char path[128];
    snprintf(path, sizeof(path), "%s/grbl.state", dir);
    FILE *f = fopen(path, "w");
    if (!f)
        return;
    fprintf(f, "{\"ts_mono\":%.3f,\"state\":\"Hold:0\",\"connected\":true%s%s}\n", mono() - age,
            member ? "," : "", member ? member : "");
    fclose(f);
}

static int is(const char *lamp, const char *why)
{
    char l[IND_LAMP_MAX], w[IND_WHY_MAX];
    indication_get(l, sizeof(l), w, sizeof(w));
    return !strcmp(l, lamp) && !strcmp(w, why);
}

int main(void)
{
    setenv("FORGECTRL_HOST_TEST", "1", 1);
    if (!mkdtemp(dir)) {
        printf("FAIL mkdtemp\n");
        return 1;
    }
    setenv("GF_RUN_DIR", dir, 1);

    printf("A. the vocabulary\n");
    static const char *const lamps[] = { "off", "press", "run", "wait", "act", "alarm" };
    static const char *const whys[] = { "", "arm", "pause", "cooling", "feed", "service", "sender",
                                        "mcode", "lid", "alarm" };
    int all = 1;
    for (size_t i = 0; i < sizeof(lamps) / sizeof(*lamps); i++)
        all &= indication_lamp_parse(lamps[i]) == (int)i && !strcmp(indication_lamp_name((int)i), lamps[i]);
    for (size_t i = 0; i < sizeof(whys) / sizeof(*whys); i++)
        all &= indication_why_parse(whys[i]) == (int)i && !strcmp(indication_why_name((int)i), whys[i]);
    CHECK(all, "every lamp and every why parse to themselves");
    CHECK(indication_lamp_parse("blink") < 0 && indication_lamp_parse("") < 0 &&
          indication_why_parse("door") < 0 && indication_why_parse("Lid") < 0,
          "a word outside the vocabulary is refused (the empty lamp too)");

    printf("B. the GRBL controller's state file\n");
    grbl_running = 1;
    put_state(0.5, "\"indication\":{\"lamp\":\"press\",\"why\":\"pause\"}");
    CHECK(is("press", "pause"), "the member is read: press, pause");
    put_state(0.5, "\"indication\":{\"lamp\":\"wait\"}");
    CHECK(is("wait", ""), "a member with no why: no why");
    put_state(0.5, NULL);
    CHECK(is("off", ""), "a file without the member: off");
    put_state(0.5, "\"indication\":{\"lamp\":\"blink\",\"why\":\"pause\"}");
    CHECK(is("off", ""), "a lamp outside the vocabulary: off");
    put_state(20.0, "\"indication\":{\"lamp\":\"act\",\"why\":\"sender\"}");
    CHECK(is("off", ""), "a stale file: off");
    put_state(0.5, "\"indication\":{\"lamp\":\"act\",\"why\":\"sender\"}");
    CHECK(is("act", "sender"), "the same file current: act, sender");
    char js[96];
    indication_json(js, sizeof(js));
    CHECK(!strcmp(js, "\"indication\":{\"lamp\":\"act\",\"why\":\"sender\"}"), "the member /status carries");
    grbl_running = 0;
    CHECK(is("off", ""), "no controller running: off, whatever the file says");

    printf("C. the cloud client\n");
    cloud_running = 1;
    rep_lamp = "act";
    rep_why = "service";
    CHECK(is("act", "service"), "its report's words while it runs");
    cloud_running = 0;
    CHECK(is("off", ""), "and off once it does not");

    char path[128];
    snprintf(path, sizeof(path), "%s/grbl.state", dir);
    unlink(path);
    rmdir(dir);
    printf(failures ? "indication_test: %d FAILED\n" : "indication_test: all ok\n", failures);
    return failures ? 1 : 0;
}
