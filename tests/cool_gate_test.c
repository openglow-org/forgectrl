/*
 * cool_gate_test.c - host unit test for the gate-settings table
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * The cooling gates are plain settings whose far end means off, and
 * every consumer (the validators, the engine, the settings reply, the
 * panel) reads one table. This test holds the table's shape (default
 * inside band inside legal range, off end where the contract says),
 * the parse rules the validators rely on, the state classification,
 * the settings route's cross-checks between two keys, and what the two
 * JSON encodings the panel and /status consume carry.
 */
#include "../src/gates.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond, msg) do { \
    if (cond) { printf("  ok: %s\n", msg); } \
    else { printf("  FAIL: %s\n", msg); failures++; } \
} while (0)

static double value_default(const gate_setting_t *g, void *ctx)
{
    (void)ctx;
    return g->def;
}

static double value_from_table(const gate_setting_t *g, void *ctx)
{
    const char *const *kv = ctx;   /* key, value, key, value, ..., NULL */
    for (size_t i = 0; kv[i]; i += 2)
        if (!strcmp(kv[i], g->key))
            return strtod(kv[i + 1], NULL);
    return g->def;
}

/* The object gates_json writes for one key, braces included. */
static int json_row(const char *buf, const char *key, char *out, size_t len)
{
    char want[96];
    snprintf(want, sizeof(want), "\"%s\":{", key);
    const char *a = strstr(buf, want);
    if (!a)
        return 0;
    a += strlen(want) - 1;
    const char *b = strchr(a, '}');
    if (!b || (size_t)(b - a + 1) >= len)
        return 0;
    memcpy(out, a, (size_t)(b - a + 1));
    out[b - a + 1] = '\0';
    return 1;
}

int main(void)
{
    size_t n;
    const gate_setting_t *t = gate_settings(&n);

    printf("table shape\n");
    for (size_t i = 0; i < n; i++) {
        char msg[128];
        snprintf(msg, sizeof(msg), "%s: lo <= band_lo <= def <= band_hi <= hi", t[i].key);
        CHECK(t[i].lo <= t[i].band_lo && t[i].band_lo <= t[i].def &&
              t[i].def <= t[i].band_hi && t[i].band_hi <= t[i].hi, msg);
        snprintf(msg, sizeof(msg), "%s: default is not the off end", t[i].key);
        CHECK(gate_state(&t[i], t[i].def) == Gate_Ok, msg);
    }
    const gate_setting_t *tmax = gate_setting_find("cool_temp_max");
    const gate_setting_t *tres = gate_setting_find("cool_temp_resume");
    CHECK(tmax && tres, "every key resolves");
    CHECK(!gate_setting_find("cool_cooldown_s"), "a non-gate key does not resolve");
    CHECK(!gate_setting_find("cool_flow_check_s") && !gate_setting_find("cool_flow_rise") &&
          !gate_setting_find("cool_recheck_s"), "the retired flow check's keys are gone from the table");
    CHECK(!gate_setting_find(NULL), "NULL does not resolve");
    CHECK(tmax->gate && !strcmp(tmax->gate, "coolant_max") && tmax->off_end > 0,
          "the coolant ceiling is the coolant_max gate, off at its top");
    CHECK(!tres->gate && tres->off_end == 0, "the resume gate is not a gate of its own");
    CHECK(tres->hi < tmax->hi, "the resume range tops out under the ceiling range");
    const gate_setting_t *exh = gate_setting_find("cool_tach_exhaust_min_rpm");
    const gate_setting_t *inl = gate_setting_find("cool_tach_intake_min_rpm");
    const gate_setting_t *air = gate_setting_find("cool_tach_air_assist_min_rpm");
    const gate_setting_t *prg = gate_setting_find("cool_purge_min_current");
    const gate_setting_t *grc = gate_setting_find("cool_fan_grace_s");
    CHECK(exh && inl && air && prg && grc, "every airflow key resolves");
    CHECK(exh->gate && !strcmp(exh->gate, "exhaust") && exh->off_end < 0 && exh->lo == 0.0,
          "the exhaust floor is the exhaust gate, off at zero");
    CHECK(inl->gate && !strcmp(inl->gate, "intake") && inl->off_end < 0,
          "the intake floor is the intake gate, off at zero");
    CHECK(air->gate && !strcmp(air->gate, "air_assist") && air->off_end < 0,
          "the air-assist floor is the air_assist gate, off at zero");
    CHECK(prg->gate && !strcmp(prg->gate, "purge") && prg->off_end < 0 && prg->hi == 1023.0,
          "the purge current floor is the purge gate, off at zero, capped at the ADC rail");
    CHECK(!grc->gate && grc->off_end == 0, "the grace window is not a gate of its own");
    const gate_setting_t *crt = gate_setting_find("cool_temp_critical_c");
    CHECK(crt && crt->gate && !strcmp(crt->gate, "coolant_critical") && crt->off_end > 0,
          "the critical line is the coolant_critical gate, off at its top");
    const gate_setting_t *flo = gate_setting_find("cool_temp_min");
    const gate_setting_t *sta = gate_setting_find("cool_temp_start");
    CHECK(flo && flo->gate && !strcmp(flo->gate, "coolant_min") && flo->off_end < 0 && flo->lo == 0.0,
          "the floor is the coolant_min gate, off at zero");
    CHECK(sta && sta->gate && !strcmp(sta->gate, "warm_up") && sta->off_end < 0 && sta->lo == 0.0,
          "the start gate is the warm_up gate, off at zero");
    CHECK(flo->def < sta->def && sta->def < tmax->def, "floor under start under ceiling by default");

    const gate_setting_t *ton = gate_setting_find("cool_tec_on_c");
    const gate_setting_t *tof = gate_setting_find("cool_tec_off_c");
    CHECK(ton && !ton->gate && ton->off_end == 0, "the TEC on threshold is not a gate of its own");
    CHECK(tof && !tof->gate && tof->off_end == 0, "the TEC off threshold is not a gate of its own");
    CHECK(tof->def < ton->def && flo->def < tof->def, "TEC off under on, both over the floor, by default");

    const gate_setting_t *q1a = gate_setting_find("cool_fire_q1_alert");
    const gate_setting_t *q1c = gate_setting_find("cool_fire_q1_critical");
    const gate_setting_t *q2a = gate_setting_find("cool_fire_q2_alert");
    const gate_setting_t *q2c = gate_setting_find("cool_fire_q2_critical");
    CHECK(q1a && q1c && q2a && q2c, "every fire-watch key resolves");
    CHECK(q1a->gate && !strcmp(q1a->gate, "flame_q1_alert") && q1a->off_end < 0 && q1a->lo == 0.0,
          "the q1 alert is the flame_q1_alert gate, off at zero");
    CHECK(q1c->gate && !strcmp(q1c->gate, "flame_q1_critical") && q1c->off_end < 0,
          "the q1 critical is the flame_q1_critical gate, off at zero");
    CHECK(q1a->def < q1c->def && q2a->def < q2c->def, "alert under critical in both quartiles by default");

    printf("floor hysteresis\n");
    CHECK(!gate_floor_trip(0, 5.0, 5.0, 1.0), "at the floor, not under it: no trip");
    CHECK(gate_floor_trip(0, 4.9, 5.0, 1.0), "under the floor trips");
    CHECK(gate_floor_trip(1, 5.5, 5.0, 1.0), "tripped, it holds until the hysteresis clears");
    CHECK(!gate_floor_trip(1, 6.0, 5.0, 1.0), "and clears a degree above the floor");
    CHECK(crt && crt->lo > tmax->lo && crt->hi > tmax->hi && crt->def > tmax->def,
          "the critical line sits above the ceiling at its floor, its top and its default");
    CHECK(crt && gate_state(crt, 70.0) == Gate_Off && gate_state(crt, 38.0) == Gate_Ok &&
          gate_state(crt, 50.0) == Gate_Warn, "a critical line of 70 is off, 38 ok, 50 warned");
    CHECK(gate_state(exh, 0.0) == Gate_Off && gate_state(exh, 1.0) == Gate_Warn &&
          gate_state(exh, 6400.0) == Gate_Ok, "an exhaust floor of zero is off, of one is warned");

    printf("parse\n");
    double v = 0;
    CHECK(gate_parse(tmax, "33", &v) && v == 33.0, "a plain number inside the range");
    CHECK(gate_parse(tmax, "60", &v) && v == 60.0, "the top of the range is legal");
    CHECK(gate_parse(tmax, "5", &v) && v == 5.0, "the bottom of the range is legal");
    CHECK(!gate_parse(tmax, "60.1", &v), "just past the top is not");
    CHECK(!gate_parse(tmax, "4.9", &v), "just under the bottom is not");
    CHECK(!gate_parse(tmax, "", &v), "empty is not a value");
    CHECK(!gate_parse(tmax, "abc", &v), "garbage is not a value");
    CHECK(!gate_parse(tmax, "33x", &v), "trailing text is not a value");
    CHECK(!gate_parse(tmax, "nan", &v), "nan is not a value");
    CHECK(!gate_parse(tmax, "inf", &v), "inf is not a value");
    CHECK(!gate_parse(NULL, "1", &v), "a NULL row parses nothing");
    const gate_setting_t *xal = gate_setting_find("cool_accel_x_alert");
    CHECK(xal && !gate_parse(xal, "300", &v), "a crash threshold past the register range (300 on 0..255) is refused");

    printf("cross-checks\n");
    CHECK(gate_critical_refused(33.0, 33.0) && gate_critical_refused(33.0, 30.0),
          "a critical line at or under a gating ceiling is refused");
    CHECK(!gate_critical_refused(33.0, 38.0), "a critical line above the ceiling stands");
    CHECK(!gate_critical_refused(60.0, 38.0), "a ceiling at its off end leaves the line standing alone");
    CHECK(gate_tec_refused(18.0, 19.0) && gate_tec_refused(18.0, 18.0),
          "a TEC off threshold at or over its on threshold is refused");
    CHECK(!gate_tec_refused(20.0, 18.0), "off under on stands");
    {
        /* The seven pairs on one set: each broken alone is named by its
         * first key. The floor under the ceiling is broken with the start
         * gate off (0), so the floor-under-start pair is not met first. */
        const gate_pairs_t ok = { 33, 30, 38, 10, 15, 20, 18, 275, 688, 374, 1022 };
        gate_pairs_t p[7];
        for (int i = 0; i < 7; i++)
            p[i] = ok;
        p[0].temp_resume = 33;
        p[1].temp_critical = 33;
        p[2].temp_min = 15;
        p[3].temp_min = 33, p[3].temp_start = 0;
        p[4].tec_off = 20;
        p[5].fire_q1_alert = 688;
        p[6].fire_q2_alert = 1022;
        static const char *const first[7] = { "cool_temp_resume", "cool_temp_critical_c", "cool_temp_min must be below cool_temp_start",
                                              "cool_temp_min must be below cool_temp_max", "cool_tec_off_c",
                                              "cool_fire_q1_alert", "cool_fire_q2_alert" };
        int named = 0;
        for (int i = 0; i < 7; i++) {
            const char *why = gate_pairs_refused(&p[i]);
            named += why && !strncmp(why, first[i], strlen(first[i]));
        }
        CHECK(!gate_pairs_refused(&ok) && named == 7,
              "the seven checks between keys: a set that holds them passes, and each pair broken alone is refused by name");
    }

    printf("state\n");
    CHECK(gate_state(tmax, 33.0) == Gate_Ok, "ceiling at default: ok");
    CHECK(gate_state(tmax, 25.0) == Gate_Ok, "ceiling at band low edge: ok");
    CHECK(gate_state(tmax, 38.0) == Gate_Ok, "ceiling at band high edge: ok");
    CHECK(gate_state(tmax, 24.9) == Gate_Warn, "ceiling under the band: warn");
    CHECK(gate_state(tmax, 38.1) == Gate_Warn, "ceiling over the band: warn");
    CHECK(gate_state(tmax, 59.9) == Gate_Warn, "ceiling just under the top: warn, not off");
    CHECK(gate_state(tmax, 60.0) == Gate_Off, "ceiling at the top: off");
    CHECK(gate_state(tmax, 75.0) == Gate_Off, "ceiling past the top (env override): off");
    CHECK(gate_state(tres, 5.0) == Gate_Warn, "resume at its bottom: warn, never off");
    CHECK(gate_state(tres, 59.0) == Gate_Warn, "resume at its top: warn, never off");
    CHECK(!strcmp(gate_state_name(Gate_Ok), "ok") &&
          !strcmp(gate_state_name(Gate_Warn), "warn") &&
          !strcmp(gate_state_name(Gate_Off), "off"), "state names");

    printf("effective\n");
    int from = -1;
    CHECK(gate_effective(33.0, 30.0, 0, &from) == 30.0 && from == 1, "a stricter header ceiling applies");
    CHECK(gate_effective(33.0, 33.0, 0, &from) == 33.0 && from == 0, "an equal header ceiling is the local one");
    CHECK(gate_effective(33.0, 40.0, 0, &from) == 33.0 && from == 0, "a looser header ceiling is ignored");
    CHECK(gate_effective(33.0, -1.0, 0, &from) == 33.0 && from == 0, "an absent header ceiling (-1) is ignored");
    CHECK(gate_effective(33.0, 0.0, 0, &from) == 33.0 && from == 0, "a zero header ceiling is absent");
    CHECK(gate_effective(33.0, NAN, 0, &from) == 33.0 && from == 0, "a NaN header ceiling is absent");
    CHECK(gate_effective(33.0, INFINITY, 0, &from) == 33.0 && from == 0, "an infinite header ceiling is absent");
    CHECK(gate_effective(900.0, 1200.0, 1, &from) == 1200.0 && from == 1, "a stricter header floor applies");
    CHECK(gate_effective(900.0, 600.0, 1, &from) == 900.0 && from == 0, "a looser header floor is ignored");
    CHECK(gate_effective(0.0, 116.0, 1, &from) == 116.0 && from == 1, "a floor with no local value takes the header's");
    CHECK(gate_effective(0.0, -1.0, 1, &from) == 0.0 && from == 0, "a floor with nothing anywhere stays zero");
    CHECK(gate_effective(33.0, 30.0, 0, NULL) == 30.0, "a NULL from_header is accepted");

    printf("json\n");
    char buf[3072];
    int r = gates_json(buf, sizeof(buf), value_default, NULL);
    CHECK(r > 0 && buf[0] == '{' && buf[r - 1] == '}', "gates_json is an object");
    char row[512];
    CHECK(json_row(buf, "cool_temp_max", row, sizeof(row)) && strstr(row, "\"gate\":\"coolant_max\"") &&
          strstr(row, "\"band\":[") && strstr(row, "\"off\":\"high\"") && strstr(row, "\"value\":33") &&
          strstr(row, "\"state\":\"ok\""), "the ceiling row carries its gate, band, off end, value and state");
    CHECK(json_row(buf, "cool_temp_resume", row, sizeof(row)) && strstr(row, "\"gate\":null"),
          "a non-gate row carries gate:null");
    CHECK(json_row(buf, "cool_temp_start", row, sizeof(row)) && strstr(row, "\"gate\":\"warm_up\"") &&
          strstr(row, "\"off\":\"low\""), "the warm-up row says its off end is low");
    CHECK(json_row(buf, "cool_tach_exhaust_min_rpm", row, sizeof(row)) && strstr(row, "\"gate\":\"exhaust\""),
          "the exhaust row is there");
    CHECK(gates_json(buf, 16, value_default, NULL) == -1, "a short buffer reports -1");

    const char *all_default[] = { NULL };
    r = gates_off_json(buf, sizeof(buf), value_from_table, (void *)all_default);
    CHECK(r == 0 && !strcmp(buf, "[]"), "defaults: no gate off");
    const char *ceiling_off[] = { "cool_temp_max", "60", NULL };
    r = gates_off_json(buf, sizeof(buf), value_from_table, (void *)ceiling_off);
    CHECK(r == 1 && !strcmp(buf, "[\"coolant_max\"]"), "ceiling at 60: coolant_max off");
    const char *both_off[] = { "cool_temp_max", "60", "cool_temp_start", "0", NULL };
    r = gates_off_json(buf, sizeof(buf), value_from_table, (void *)both_off);
    CHECK(r == 2 && !strcmp(buf, "[\"coolant_max\",\"warm_up\"]"), "both off, in table order");
    const char *critical_off[] = { "cool_temp_critical_c", "70", NULL };
    r = gates_off_json(buf, sizeof(buf), value_from_table, (void *)critical_off);
    CHECK(r == 1 && !strcmp(buf, "[\"coolant_critical\"]"), "critical line at 70: coolant_critical off");
    const char *fans_off[] = { "cool_tach_exhaust_min_rpm", "0", "cool_purge_min_current", "0",
                               "cool_fan_grace_s", "0", NULL };
    r = gates_off_json(buf, sizeof(buf), value_from_table, (void *)fans_off);
    CHECK(r == 2 && !strcmp(buf, "[\"exhaust\",\"purge\"]"),
          "fan floors at zero are off; a zero grace is not a gate");
    const char *warn_only[] = { "cool_temp_max", "45", "cool_fan_grace_s", "60", NULL };
    r = gates_off_json(buf, sizeof(buf), value_from_table, (void *)warn_only);
    CHECK(r == 0 && !strcmp(buf, "[]"), "warned values are not off");
    CHECK(gates_off_json(buf, 2, value_from_table, (void *)both_off) == -1,
          "a short buffer reports -1");

    printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
