/*
 * gates.h - gate settings: legal range, recommended band, off end
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * A gate is a comparison the cooling engine makes against a setting: a
 * ceiling the coolant must stay under, a floor a fan must stay over.
 * Every such setting is a plain number on the Machine tab with a
 * wide legal range, and the far end of that range turns the gate off by
 * value: a floor of zero never trips, a ceiling at its maximum never
 * trips. There is no separate switch. Around the shipped default sits a
 * recommended band; a value outside it is legal and warned about, a
 * value at the off end is legal and reported as the gate being off.
 *
 * This module is pure (no I/O) so the validators, the engine, the
 * settings reply and the host tests all read one table.
 */
#ifndef FORGECTRL_GATES_H
#define FORGECTRL_GATES_H

#include <stddef.h>

typedef enum {
    Gate_Ok = 0,     /* inside the recommended band */
    Gate_Warn,       /* legal, outside the band */
    Gate_Off         /* at the off end: the gate never trips */
} gate_state_t;

typedef struct {
    const char *key;       /* settings key (cool_*) */
    const char *gate;      /* gate name as /status reports it, or NULL
                            * for a key that tunes a gate without being
                            * one (the resume gate, the grace) */
    double def;            /* compiled default */
    double lo, hi;         /* legal range, inclusive */
    double band_lo;        /* recommended band, inclusive */
    double band_hi;
    int off_end;           /* -1: lo is off; +1: hi is off; 0: none */
} gate_setting_t;

/* The table, and a lookup by settings key (NULL if not a gate setting). */
const gate_setting_t *gate_settings(size_t *n);
const gate_setting_t *gate_setting_find(const char *key);

/* The longest value text a gate setting takes: every reader takes the
 * same text whole (the engine's reads of the settings file hold more), so
 * a padded value cannot read as one number to the panel and another to
 * the engine. */
#define GATE_VALUE_MAX_LEN 16

/* Parse a setting's text as a number inside its legal range. Returns 1
 * and stores the value, or 0 for anything else (garbage, out of range,
 * trailing text, longer than GATE_VALUE_MAX_LEN). An empty string is not
 * a value. The settings route and the panel validate with it, and the
 * cooling engine reads every gate setting through it. */
int gate_parse(const gate_setting_t *g, const char *text, double *out);

/* Classify a value. Off wins over warn; a value outside the legal
 * range classifies by the same rules (the validators keep it out of the
 * settings file, but an env override can still put it in the engine). */
gate_state_t gate_state(const gate_setting_t *g, double v);
const char *gate_state_name(gate_state_t s);     /* "ok" "warn" "off" */

/* The effective limit for one gate: the stricter of the locally
 * configured value and what a job's header asked for. A ceiling can
 * only come down, a floor can only go up; a header value that is
 * absent (not finite, or not above zero) or looser leaves the local
 * value standing. Returns the effective value and, through *from_header,
 * whether the header's value is the one in force. */
double gate_effective(double local, double header, int is_floor, int *from_header);

/* The coolant floor's hysteresis: tripped under the floor, it stays
 * tripped until the reading is hyst_c above the floor. Returns the new
 * tripped state. */
int gate_floor_trip(int tripped, double up_c, double floor_c, double hyst_c);

/* The settings cross-checks between two keys, one call per pair. Each
 * returns 1 when the pair is refused. The critical line is the fail
 * tier above the ceiling's pause tier: at or below a ceiling it would
 * fail a job the ceiling meant to pause. A ceiling at its off end is no
 * ceiling, so the line is held above a ceiling that gates only. */
int gate_critical_refused(double temp_max_c, double critical_c);
/* The TEC's hysteresis pair: off under on. */
int gate_tec_refused(double on_c, double off_c);

/* The settings route's seven checks between keys, on one set of values:
 * resume under the ceiling, critical over it, the floor under the start
 * gate and under the ceiling, the TEC's off under its on, and each fire
 * alert under its critical. The first pair refused, in the route's
 * words, or NULL when every pair holds. The route refuses with it; the
 * cooling engine warns with it of overrides that break a pair. */
typedef struct {
    double temp_max, temp_resume, temp_critical, temp_min, temp_start;
    double tec_on, tec_off;
    double fire_q1_alert, fire_q1_critical, fire_q2_alert, fire_q2_critical;
} gate_pairs_t;
const char *gate_pairs_refused(const gate_pairs_t *v);

/* Value source for the JSON helpers: the engine passes its resolved
 * tunables, the settings reply passes the file's values. */
typedef double (*gate_value_fn)(const gate_setting_t *g, void *ctx);

/* {"cool_temp_max":{"gate":"coolant_max","def":33,"lo":5,"hi":60,
 *  "band":[25,38],"off":"high","value":33,"state":"ok"},...}
 * Returns the length written, or -1 if it did not fit. */
int gates_json(char *buf, size_t len, gate_value_fn value_of, void *ctx);

/* ["coolant_max","exhaust"]: the gates whose setting is at its off end.
 * Returns the count of gates off, or -1 if the buffer did not fit. */
int gates_off_json(char *buf, size_t len, gate_value_fn value_of, void *ctx);

#endif
