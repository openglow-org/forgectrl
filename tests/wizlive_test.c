/*
 * wizlive_test.c - host unit test: the live session's exit
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * live_end (wizlive.c) by inclusion, against stubs that record what it
 * does, in order. The rules: the pulse engine settles first; a session
 * that handed out its G92 origin clears it while its controller is up,
 * and sends G92.1 only once $X is answered (an ok or an error line; an
 * ALARM line inside the wait is passed over); the lens is stepped over sysfs only with no controller and the engine
 * idle, and a session that cannot put the lens back on its hall edge
 * leaves no marker, so the next controller holds Z unreferenced; every
 * exit hands the posture and the controller back. And the burn's press
 * prompt (gen_sample): it follows the button until the tube first lights.
 */
#define _GNU_SOURCE
#include <time.h>
/* The clock $X's wait reads, faked: each scripted read costs read_cost
 * seconds of it. */
static double fake_now = 100.0, read_cost;
static int fake_clock_gettime(clockid_t id, struct timespec *ts)
{
    (void)id;
    ts->tv_sec = (time_t)fake_now;
    ts->tv_nsec = (long)((fake_now - (double)ts->tv_sec) * 1e9);
    return 0;
}
#define clock_gettime fake_clock_gettime
#include "../src/wizlive.c"
#undef clock_gettime

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond, name) do { \
    if (cond) printf("ok   %s\n", name); \
    else { printf("FAIL: %s\n", name); failures++; } } while (0)

/* What live_end did, in order, and what the stubs answer. */
static char calls[512];
static int stop_rc, settle_rc, rehome_rc;

static void note(const char *what)
{
    size_t n = strlen(calls);
    snprintf(calls + n, sizeof(calls) - n, "%s%s", n ? " " : "", what);
}

/* --- the stubs live_end reaches ------------------------------------- */

int wiz_kernel_settle(double timeout_s) { (void)timeout_s; note("settle"); return settle_rc; }
int wiz_controller_stop(void) { note("stop"); return stop_rc; }
void wiz_controller_start(void) { note("start"); }
int wiz_refuse_held(int fault_too) { (void)fault_too; return 0; }
int wiz_lens_rehome(void) { note("rehome"); return rehome_rc; }
void lenshome_clear(void) { note("clear"); }
void super_set_local(int on) { note(on ? "local1" : "local0"); }
int wiz_wr_attr(const char *attr, const char *val)
{
    char what[96];
    snprintf(what, sizeof(what), "wr:%s=%s", attr, val);
    note(what);
    return 0;
}
/* The G92 clear: a Grbl socket that answers each read from a script (its
 * result and the line it leaves), and every read past the script's end
 * with 0 and no line: a socket that answers everything. What it was sent
 * and each read go into `talk`, in order (">line" sent, "<until/timeout_s"
 * read). */
int wiz_grbl_connect(void) { note("g92"); return open("/dev/null", O_RDONLY | O_CLOEXEC); }
static char talk[256];
static struct { int rc; const char *line; } script[8];
static int script_n, script_at;

static void talk_note(char kind, const char *what)
{
    size_t n = strlen(talk);
    snprintf(talk + n, sizeof(talk) - n, "%s%c%s", n ? " " : "", kind, what);
}

int wiz_grbl_send(int fd, const char *line) { (void)fd; talk_note('>', line); return 0; }
int wiz_grbl_expect(int fd, const char *until, char *out, size_t olen, int timeout_s)
{
    (void)fd;
    char what[48];
    snprintf(what, sizeof(what), "%s/%d", until, timeout_s);
    talk_note('<', what);
    fake_now += read_cost;
    int rc = 0;
    const char *line = "";
    if (script_at < script_n) {
        rc = script[script_at].rc;
        line = script[script_at].line;
        script_at++;
    }
    if (olen)
        snprintf(out, olen, "%s", line);
    return rc;
}
int wiz_grbl_expect_unaborted(int fd, const char *until, char *out, size_t olen, int timeout_s)
{
    return wiz_grbl_expect(fd, until, out, olen, timeout_s);
}
void wiz_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("    log: ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}
void wiz_phase(const char *fmt, ...) { (void)fmt; }

/* --- the rest of what wizlive.c links against, never reached here --- */

void wiz_progress(int pct) { (void)pct; }
const volatile int *wiz_abort_flag(void) { static volatile int f; return &f; }
const char *wiz_lease_owner(void) { return "wizard:test"; }
void wiz_msleep(int ms) { (void)ms; }
int wiz_wait_for(int (*cond)(void *), void *ctx, int timeout_s)
{
    (void)cond; (void)ctx; (void)timeout_s;
    return -1;
}
int wiz_ask(const char *kind, const char *pid, const char *text, const char *const *opts,
            int nopt, char *answer, size_t alen)
{
    (void)kind; (void)pid; (void)text; (void)opts; (void)nopt; (void)answer; (void)alen;
    return -1;
}
int wiz_ask_t(const char *kind, const char *pid, const char *text, const char *const *opts,
              int nopt, int timeout_s, char *answer, size_t alen)
{
    (void)kind; (void)pid; (void)text; (void)opts; (void)nopt; (void)timeout_s; (void)answer;
    (void)alen;
    return -1;
}
int wiz_ask_continue(const char *pid, const char *text) { (void)pid; (void)text; return -1; }
int wiz_ask_confirm(const char *pid, const char *text) { (void)pid; (void)text; return -1; }
void wiz_wait_open(const char *pid, const char *text, int timeout_s)
{
    (void)text; (void)timeout_s;
    char what[48];
    snprintf(what, sizeof(what), "open:%s", pid);
    note(what);
}
void wiz_wait_close(void) { note("close"); }
void wiz_finish_err(const char *fmt, ...) { (void)fmt; }
void wiz_finish_ok(int version, json_t *result, json_t *applied)
{
    (void)version; (void)result; (void)applied;
}
int wiz_write_settings(const char *const *keys, const char *const *vals, size_t n,
                       json_t *applied, char *err, size_t elen)
{
    (void)keys; (void)vals; (void)n; (void)applied;
    if (elen)
        err[0] = '\0';
    return -1;
}
int wiz_imperial(void) { return 0; }
const char *wiz_len(double mm, char *buf, size_t n) { snprintf(buf, n, "%.1f mm", mm); return buf; }
double wiz_len_mm(const char *text) { (void)text; return -1; }
int wiz_kernel_wait_idle(double timeout_s) { (void)timeout_s; return -1; }
int wiz_grbl_up(void *ctx) { (void)ctx; return 0; }
int wiz_z_reference(json_t *r, int passes) { (void)r; (void)passes; return -1; }
int setup_flagged(const char *id) { (void)id; return 0; }
int setup_wizard_version(const char *id) { (void)id; return 0; }
json_t *setup_wizard_result(const char *id) { (void)id; return json_object(); }
int cool_status_json(char *buf, size_t len) { (void)buf; (void)len; return -1; }
double cool_report_age(void) { return -1.0; }
int curverec_override_begin(const char *floor, const char *curve, const char *gamma)
{
    (void)floor; (void)curve; (void)gamma;
    return -1;
}
void curverec_override_end(void) { }
int jobrun_sync(const jobrun_cfg_t *cfg, jobstream_run_t *run, char *err, size_t elen)
{
    (void)cfg; (void)run;
    if (elen)
        err[0] = '\0';
    return -1;
}
static int led_breathes;                /* indication_asks_press's answer */
int indication_asks_press(void) { return led_breathes; }
int grbl_settings_text(char *buf, size_t len) { (void)buf; (void)len; return -1; }
int machine_lid_closed(void) { return 0; }
int settings_get(const char *key, char *val, size_t len) { (void)key; (void)val; (void)len; return -1; }

/* --- the cases -------------------------------------------------------- */

/* One sample of a live burn: its time, the tube's current, and whether the
 * controller says press. */
static void sample_at(gen_t *g, double t, long hv, int breathes)
{
    jobstream_sample_t s;
    memset(&s, 0, sizeof(s));
    s.t = t;
    s.hv = hv;
    led_breathes = breathes;
    gen_sample(g, &s);
}

/* One exit: the session as `L` left it, the stubs' answers, and what
 * live_end must do, in order. */
static void exit_does(const char *name, live_t L, int stop, int settle, int rehome,
                      const char *want)
{
    calls[0] = '\0';
    stop_rc = stop;
    settle_rc = settle;
    rehome_rc = rehome;
    live_end(&L);
    char what[640];
    snprintf(what, sizeof(what), "%s: %s", name, calls);
    CHECK(strcmp(calls, want) == 0, what);
    if (strcmp(calls, want))
        printf("     want: %s\n", want);
}

/* One G92 clear against a scripted socket: each answer is "+line" (the
 * read saw what it waited for) or "-line" (it did not: an error or ALARM
 * line, or "-" alone, nothing in its wait), NULL-ended. What it sent and
 * read, in order, every answer taken, and its result. */
static void clear_does(const char *name, const char *const *answers, int want_rc, const char *want)
{
    talk[0] = '\0';
    script_n = script_at = 0;
    for (; *answers && script_n < (int)(sizeof(script) / sizeof(script[0])); answers++, script_n++) {
        script[script_n].rc = (*answers)[0] == '+' ? 0 : -1;
        script[script_n].line = *answers + 1;
    }
    int rc = clear_g92();
    char what[400];
    snprintf(what, sizeof(what), "%s: %s, %d", name, talk, rc);
    CHECK(!strcmp(talk, want) && rc == want_rc && script_at == script_n, what);
    if (strcmp(talk, want) || rc != want_rc || script_at != script_n)
        printf("     want: %s, %d (answers taken %d of %d)\n", want, want_rc, script_at, script_n);
    script_n = script_at = 0;
}

int main(void)
{
    /* The G92 clear reads $X's answer before G92.1 goes out. $X with no
     * answer in its wait: an answer still in flight, which G92.1's read
     * would take as its own, so no G92.1, and the origin not cleared. */
    clear_does("$X unanswered", (const char *const[]){ "+Grbl 1.1h", "-", NULL }, -1, "<Grbl/5 >$X <ok/5");
    /* An error line answers $X: G92.1 goes out, and its own answer is the
     * result. */
    clear_does("$X refused", (const char *const[]){ "+Grbl 1.1h", "-error:9", "+ok", NULL }, 0,
               "<Grbl/5 >$X <ok/5 >G92.1 <ok/5");
    /* ok answers $X: G92.1 goes out, its refusal the result. */
    clear_does("$X taken", (const char *const[]){ "+Grbl 1.1h", "+ok", "-error:9", NULL }, -1,
               "<Grbl/5 >$X <ok/5 >G92.1 <ok/5");
    /* An ALARM line pushed inside $X's wait is not its answer: the wait
     * goes on to $X's ok, then G92.1 goes out and reads its own. */
    clear_does("an ALARM inside $X's wait", (const char *const[]){ "+Grbl 1.1h", "-ALARM:1", "+ok", "+ok", NULL },
               0, "<Grbl/5 >$X <ok/5 <ok/5 >G92.1 <ok/5");
    /* The ALARM lines are passed over within the one 5 s: each read here
     * takes 3 s, so the wait after the first ALARM has 2 s left, and the
     * second ALARM ends it unanswered, with no G92.1. */
    read_cost = 3.0;
    clear_does("ALARM lines past $X's 5 s", (const char *const[]){ "+Grbl 1.1h", "-ALARM:1", "-ALARM:2", NULL }, -1,
               "<Grbl/5 >$X <ok/5 <ok/2");
    read_cost = 0.0;

    /* A burn stopped after its origin went out: the engine settles, the
     * origin is cleared while the controller is up, the controller is
     * stopped, the lens goes back on its edge, the posture and the
     * controller are handed back. */
    exit_does("a burn stopped after its origin", (live_t){ .local = 1, .g92 = 1 }, 0, 0, 0,
              "settle g92 stop rehome local0 start");
    /* The controller does not leave in the supervisor's grace: the lens
     * is not stepped under it, the marker goes, the machine is handed
     * back all the same. */
    exit_does("the controller did not stop", (live_t){ .local = 1 }, -1, 0, 0,
              "settle stop clear local0 start");
    /* The pulse engine does not settle: the same. */
    exit_does("the engine did not settle", (live_t){ .local = 1 }, 0, -1, 0,
              "settle stop clear local0 start");
    /* A burn played to its tail left the lens on its edge: the marker
     * stands, nothing steps the lens. */
    exit_does("a burn played to its tail", (live_t){ .local = 1, .g92 = 1, .clean = 1 }, 0, 0, 0,
              "settle stop local0 start");
    /* A session that stopped the controller and never started it (the
     * reference failed): the lens goes back on its edge, the controller
     * is started again, the posture never changed. */
    exit_does("stopped before its controller", (live_t){ .stopped = 1 }, 0, 0, 0,
              "settle rehome start");
    /* A hunt that fails leaves the marker to lenshome (it writes none). */
    exit_does("the rehome fails", (live_t){ .local = 1 }, 0, 0, -1,
              "settle stop rehome local0 start");
    /* A session that never stopped the controller touches nothing. */
    exit_does("the stop failed at the start", (live_t){ .local = 0 }, 0, 0, 0, "settle");

    /* The press prompt follows the button before the first discharge: open
     * while it breathes white, closed at the press (it stops) or when the
     * tube lights, and never opened once the tube has lit. */
    gen_t g;
    memset(&g, 0, sizeof(g));
    calls[0] = '\0';
    sample_at(&g, 1.0, 0, 0);                       /* the program goes out, the button dark */
    sample_at(&g, 2.0, 0, 1);                       /* the arm: it breathes */
    sample_at(&g, 3.0, 0, 1);
    sample_at(&g, 4.0, 0, 0);                       /* the press: it stops */
    sample_at(&g, 5.0, 0, 1);                       /* asked again */
    sample_at(&g, 6.0, JOBSTREAM_HV_ON + 1, 1);     /* the tube lights */
    sample_at(&g, 7.0, 0, 1);
    CHECK(!strcmp(calls, "open:press close open:press close"),
          "the press prompt: open while the button breathes, closed at the press and at the light, none after");
    if (strcmp(calls, "open:press close open:press close"))
        printf("     got: %s\n", calls);

    printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
