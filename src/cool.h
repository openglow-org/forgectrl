/*
 * cool.h - cooling engine (see cool.c)
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 */
#ifndef FORGECTRL_COOL_H
#define FORGECTRL_COOL_H

#include <stddef.h>

/* Diagnostic ownership: a diagnostic tool takes the thermal hardware
 * for a bounded takeover and writes only through the guarded helpers.
 * Take succeeds (0) only from an idle engine with no OVERTEMP cooling
 * airflow standing: -2 while that airflow stands, -1 for any other busy
 * engine (a session, its cooldown, another takeover). Release reasserts
 * the engine's posture in one place. cool_diag_can_take answers what a
 * take would, and takes nothing: a tool that stops the controller first
 * asks it before the stop, and takes after it. */
int  cool_diag_can_take(void);
int  cool_diag_take(void);
void cool_diag_release(void);
void cool_diag_pump(int on);
void cool_diag_heater_pct(double pct);
void cool_diag_fans_run(void);
void cool_diag_fans_idle(void);
void cool_diag_aa(long duty);
void cool_diag_purge(int on);       /* the head's purge fan */
/* The quiet hold for a listening to the head accelerometer. cool_quiet_hold
 * (the lens stop finder): every fan off, and while held the engine's own
 * fan writes go to zero as well. cool_quiet_hold_try with with_pump (the
 * bench's tools through POST /cool/quiet?pump=1): the coolant pump and
 * the TEC off too, so the machine is silent; dry by construction (idle
 * only, the laser latched), the one pump-off state. A call sets the hold
 * and the engine's next tick writes its posture; the release puts the
 * phase's posture back, and a hold taken again without the pump gives the
 * pump back. The engine releases the hold itself when a run session opens
 * (a job never runs with the machine held quiet), when the coolant crosses
 * its ceiling (the cooling airflow and the TEC run at once), and after
 * COOL_QUIET_HOLD_MAX_S, so a listener that died cannot leave it. While it
 * stands the verdict blocks fire (QUIET), and holds an open window. */
#define COOL_QUIET_HOLD_MAX_S 600
/* cool_quiet_hold(on) is cool_quiet_hold_try(on, 0). */
int cool_quiet_hold(int on);
/* Every hold a caller takes, its terms checked and its flags set in one
 * critical section: 0 when set; -1 while a run session is open, a warm-up
 * and a run included (the engine publishes a session's opening before it
 * opens it, so no hold ever stands in one); -3 while OVERTEMP's cooling
 * airflow stands (the engine releases any hold when the ceiling's gate
 * rises); -2 outside the idle phase (a smoke clear, a thermal cooldown)
 * and under a diagnostic, from its take on, fans only or with the pump.
 * A release (on 0) is always taken. */
int cool_quiet_hold_try(int on, int with_pump);
int cool_quiet_held(void);
int cool_quiet_pump_held(void);

/* Factory run fan duties (pulse-header ground truth; also the
 * controllers' compiled-in emergency-fallback values per the
 * contract). */
#define COOL_AIR_ASSIST_RUN  1023
#define COOL_EXHAUST_RUN     65535
#define COOL_INTAKE_RUN      43278

/* cool_temp_offset_c, the coolant sensors' per-machine correction: within
 * this many degrees either way, for the settings route and the engine
 * alike. */
#define COOL_TEMP_OFFSET_MAX_C 5.0

/* The legal ranges of the cooling keys outside gates.c's table, for the
 * settings route and the engine's look at a GFCOOL_* override alike:
 * cool_aa_offset_counts in ADC counts, cool_cooldown_s and
 * cool_cooldown_max_s in seconds (both from 0); cool_tec_present 0 or 1
 * and cool_intake_fans 1 or 2 are whole numbers. */
#define COOL_AA_OFFSET_MAX_COUNTS 60.0
#define COOL_COOLDOWN_SETTING_MAX_S 1800.0

/* The legal range of a cooling tunable's setting (key, a cool_* name):
 * 1 with *lo, *hi and *whole (1: whole numbers only) filled, 0 for a key
 * with none. */
int cool_setting_range(const char *key, double *lo, double *hi, int *whole);

/* Start the engine: resolve tunables (GFCOOL_* env > cool_* settings >
 * compiled defaults), take the idle posture (pump on, TEC off, purge
 * on, heater off, fans idle), and launch the 1 Hz policy thread that
 * writes /run/forgefirm/cooling.state. */
void cool_init(void);

/* Stop the thread with the heater and the TEC off and the pump on (the
 * TEC and the pump written before the thread's join as well as after, so
 * an engine that hangs leaves them so, and a quiet pump hold ends with
 * the daemon); on an idle machine, idle the fans and remove the verdict
 * file (readers treat a missing file as fire-blocked). */
void cool_shutdown(void);

/* Per-job limits a report may carry (cloud mode passes the pulse
 * header's envelope; GRBL mode passes none). Each is a value the
 * engine applies only where it is stricter than its own configured
 * limit; a field at or below zero is absent. */
typedef struct {
    double coolant_max_c;       /* run ceiling, upstream sensor */
    double coolant_min_c;       /* run floor (no gate yet; logged) */
    double exhaust_min_rpm;     /* fan floors (no gate yet; logged) */
    double intake_min_rpm;
    double air_assist_min_rpm;
} cool_limits_t;

/* Job-state report from the active controller (POST /cool/state).
 * mode is "idle", "run" or "cooldown"; armed = laser armed (forces the
 * run profile whatever mode says). The duty
 * arguments override the run fan profile for this job; pass -1 to use
 * the configured/factory values. lim carries the job's limits, or
 * NULL for none. Returns 0, or -1 on a bad mode. */
int cool_state_report(const char *mode, int armed,
                      long air_assist, long exhaust, long intake,
                      const cool_limits_t *lim);

/* The reporter's generation: cool_controller_stopped moves it on. The
 * report route reads it before it checks the report's secret and stores
 * with cool_state_report_for, so a report that passed its check for a
 * controller that has since stopped or been reaped stores nothing (-2):
 * the stop's forgetting stands. Otherwise as cool_state_report. */
unsigned cool_report_generation(void);
/* lamp and why: what the controller's light says (indication.h), held
 * with the report; NULL or empty reads as "off" and no why. The caller
 * has checked them against the vocabulary. */
int cool_state_report_for(unsigned generation, const char *mode, int armed,
                          long air_assist, long exhaust, long intake,
                          const cool_limits_t *lim, const char *lamp, const char *why);

/* The light the running controller last reported with its job state
 * (POST /cool/state's lamp and why): "off" and no why with no report, once
 * the controller stopped (cool_controller_stopped), or when the report is
 * older than the engine's report timeout. */
void cool_report_indication(char *lamp, size_t ln, char *why, size_t wn);

/* Engine state as JSON (verdict, temps, phase, last report age, the
 * effective limits and the per-fan gate states) for the UI and bench
 * tooling. A buffer of COOL_STATUS_JSON_MAX bytes always holds the
 * whole document (coolfmt.h sizes the fragments, and a fragment that
 * does not fit is published empty, never cut); returns -1 when the
 * buffer given was too small, so a caller never serves a cut-off
 * document as JSON. */
#define COOL_STATUS_JSON_MAX 3072
int cool_status_json(char *buf, size_t len);

/* The operator's acknowledgment of a failure the panel shows. Returns 0, or
 * -1 while its cause still stands: the red flash stays until that is gone. */
int cool_attention_ack(void);

/* The operator's attention as the engine holds it, for a reader beside the
 * engine (the sound player): standing (latched until it clears or is
 * acknowledged), live (its cause stands), live_fail (live, and the
 * verdict is the fail tier: FIRE, CRASH, EMISSION, AIRFLOW, CRITICAL),
 * sticky_fail (the latch stands for a fail-tier verdict, or a fail-tier
 * cause was live under it, and it waits for the
 * acknowledgment). Read under the engine's lock, as cool_armed is. */
typedef struct {
    int standing, live, live_fail, sticky_fail;
    /* Counts each fail-tier cause that rises, and each that takes over from
     * another while live: a reader tells one such fault from the next. */
    unsigned fail_rises;
} cool_attention_t;
void cool_attention_state(cool_attention_t *a);

/* Dismiss the notices of faults that cleared on their own, up to and including
 * this sequence number (the panel's last one shown). */
void cool_notices_dismiss(unsigned upto);

/* The armed window as `GET /cool/status` publishes it: the running
 * controller's last report while that report is fresh, and false when
 * there is none or it has gone stale. Callers that must not add work
 * beside the step stream ask this. */
int cool_armed(void);

/* The mode of the running controller's last report: 0 idle, 1 run, 2
 * cooldown, held until the next report or the controller's stop
 * (cool_controller_stopped), whatever its age: a report gone stale still
 * names a job the controller may hold. A cloud print reports run from its
 * warm-up (after its arm, which reports armed with the mode idle) through
 * every pause, the grace past which it disarms included. */
int cool_report_mode(void);

/* The armed flag of the running controller's last report, held the same
 * way (until the next report or the controller's stop), whatever its age:
 * a controller gone silent in its wait for the press still holds that
 * job. cool_armed is the window's fresh reading, for what must not act on
 * a stale one. */
int cool_report_armed(void);

/* Seconds since the last job-state report, or -1 if none has ever
 * arrived (the supervisor uses this to see a controller come alive). */
double cool_report_age(void);

/* The supervisor stopped the controller on purpose, or reaped one that
 * died: its last report is forgotten, so the engine has no reporter
 * until the next controller speaks. A stop and a death are the
 * supervisor's, not a hang; without this the hang dead-man would count
 * the seconds since the last report and stop the supervisor's own
 * liveness probe, the one program that plays with no controller alive. */
void cool_controller_stopped(void);

/* The fail tiers (FIRE, CRASH) end the controller: after the engine's
 * own kernel writes (motion stopped, latch locked) this is called with
 * the reason, once per episode. main.c points it at the supervisor's
 * restart; a host test counts the calls. NULL means the kernel writes
 * stand alone. */
extern void (*cool_fail_tier_stop)(const char *why);

/* The machine's button reserved for a prompt (btnres.h): asked once a
 * tick, it returns 1, with whose prompt it is in @why, while a reservation
 * stands that the job of the armed window may not take. The engine then
 * blocks fire, withholds the window's acknowledgment and holds an open
 * window (verdict BUTTON, button_reserved in the document), so the press
 * that prompt asks for completes no arm and resumes no job. main.c points
 * it at btnres_withheld; NULL means no reservation. */
extern int (*cool_button_reserved)(char *why, size_t len);

/* Seconds the published verdict has carried button_reserved without a
 * break, or -1 when the last one did not: a prompt asks for the press only
 * once both controllers have had the time to read it. */
double cool_button_on_file_s(void);

/* The counts the air-assist fan's ground shift adds to a raw coolant
 * thermistor reading at the duty the engine last commanded (more counts
 * read colder): cool_aa_offset_counts scaled by the fan's current above
 * its start, bounded; zero when the setting is zero or the fan is idle.
 * Every consumer of the two readings takes it off before the conversion. */
long cool_coolant_offset_counts(void);

/* The gates whose setting sits at its off end, as a JSON array of gate
 * names ("[]" when every gate is on), from the engine's resolved
 * tunables at the last run start. /status carries it beside the
 * settings reply's per-key state. */
int cool_gates_off_json(char *buf, size_t len);

/* The engine as the sensors logger and the event stream sample it
 * (senslog.h, events.h): the phase, the verdict and its reason as
 * published, the armed window as GET /cool/status reads it, and the two
 * coolant temperatures published with the verdict (-273.15 for none). */
typedef struct {
    char phase[12], verdict[12], reason[112];
    int hold, fire_ok, armed;
    double down_c, up_c;
} cool_view_t;
void cool_view(cool_view_t *v);
/* A raw coolant count in degrees, converted as the engine converts its
 * own readings; NAN for a count that is no temperature (coolant.h). */
double cool_coolant_c(long raw);
/* The slowest engine tick, in ms, since the last call (NAN: none). */
double cool_tick_max_ms(void);
/* Every cool_* tunable as resolved at the last settings reload, as
 * space-separated key=value pairs. */
void cool_settings_in_force(char *buf, size_t len);

#endif
