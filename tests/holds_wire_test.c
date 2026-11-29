/*
 * holds_wire_test.c - host test: the extension host's real hold files, read by the engine's real reader
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * forgeext's holdkeep.c writes into a directory; forgectrl's holds.c reads
 * it. What the two daemons must agree on is proven here together, built
 * from the host's own source: the holds directory literal, the table
 * sizes, the write period against the reader's freshness window, the
 * files the host writes read as the holds it meant (their names, their
 * fields, the host's own words), and a silent host's files going stale.
 * The required-holds markers are the second agreement: the directory
 * literal, install.h's against holds.h's, and a marker written by the
 * host's own writer, named after the package and naming its modes, which
 * holds alone when no hold file speaks for the package (unless its modes
 * leave out the controller that runs) and is answered by the host's file
 * of the same name. The claims on the Grbl sender are the third: they
 * share the hold files' form, the host writes them where run.h says
 * (RUN_SENDERS_DIR_DEFAULT), which is the daemon's run directory's
 * sender-out, and a claim the host's own holdkeep_claim writes there is
 * taken up by senderout.c's own reader (its id, raised and ts_mono) when
 * the daemon starts. The test reads the files
 * on CLOCK_MONOTONIC, and the target wraps clock_gettime: every other
 * clock reads 2000000000 s, as in cool_engine_test's fake clock. A host that
 * stamps ts_mono on another clock writes files that read stale, and the
 * test fails. cool_engine_test holds the engine to CLOCK_MONOTONIC.
 */
#define _GNU_SOURCE
#include "../src/grblport.h"
#include "../src/holds.h"
#include "../src/paths.h"
#include "../src/senderout.h"
#include "holdkeep.h"
#include "install.h"
#include "run.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* clock_gettime as this file, holds.c and holdkeep.c call it (the target
 * links with --wrap=clock_gettime): CLOCK_MONOTONIC passes through, and
 * every other clock reads 2000000000 s, so a stamp from another clock is
 * far from the reader's time. */
int __real_clock_gettime(clockid_t clk, struct timespec *ts);

int __wrap_clock_gettime(clockid_t clk, struct timespec *ts)
{
    if (clk != CLOCK_MONOTONIC) {
        ts->tv_sec = 2000000000;
        ts->tv_nsec = 0;
        return 0;
    }
    return __real_clock_gettime(clk, ts);
}

/* What senderout.c asks of the supervisor and the controller's port: no
 * controller runs here, and taking a claim up asks neither. */
int super_grbl_running(void) { return 0; }
long super_grbl_pid(void) { return 0; }
int grblport_request(grblport_set_t set, grblport_op_t op, const char *arg, char *reply, size_t len)
{
    (void)set, (void)op, (void)arg, (void)reply, (void)len;
    return GRBLPORT_UNREACHABLE;
}

static double mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static void nap(double s)
{
    struct timespec t = { (time_t)s, (long)((s - (double)(time_t)s) * 1e9) };
    nanosleep(&t, NULL);
}

int main(void)
{
    char dir[] = "/tmp/holds-wire-XXXXXX", req[] = "/tmp/holds-wire-req-XXXXXX", err[200];
    hold_entry_t e[2];
    holds_t h;
    static holdkeep_t k;

    /* The holds directory literal: one home on each side. */
    CHECK(!strcmp(HOLDKEEP_DIR_DEFAULT, HOLDS_DIR_DEFAULT), "the holds directory differs: host %s, engine %s",
          HOLDKEEP_DIR_DEFAULT, HOLDS_DIR_DEFAULT);
    /* The required-holds marker directory literal: the host writes it (install.c), the engine reads it. */
    CHECK(!strcmp(EXT_REQUIRED_HOLDS_DIR, HOLDS_REQUIRED_DIR), "the required-holds directory differs: host %s, engine %s",
          EXT_REQUIRED_HOLDS_DIR, HOLDS_REQUIRED_DIR);
    /* The table sizes: the host never writes more files than the engine reads. */
    CHECK(HOLDKEEP_MAX <= HOLDS_MAX, "the host keeps %d holds, the engine reads %d", HOLDKEEP_MAX, HOLDS_MAX);
    /* The write period against the reader's window: a missed write still reads fresh. */
    CHECK(2.0 * HOLDKEEP_PERIOD_MS / 1000.0 < HOLDS_FRESH_S, "two write periods (%d ms) do not fit the window (%.1f s)",
          HOLDKEEP_PERIOD_MS, HOLDS_FRESH_S);

    if (!mkdtemp(dir) || !mkdtemp(req)) {
        printf("FAIL mkdtemp\n");
        return 1;
    }

    /* The host writes: a required hold clear, an advisory one raised. */
    CHECK(holdkeep_start(&k, dir, HOLDKEEP_MAIN_S, err, sizeof(err)) == 0, "the keeper did not start: %s", err);
    hold_decide("org.example.badge", 1, 1, 1, 0, NULL, &e[0]);
    hold_decide("org.example.filter", 0, 1, 0, 1, "filter life under 5 percent", &e[1]);
    holdkeep_set(&k, e, 2);
    holds_read(dir, req, mono(), &h);
    CHECK(h.files == 2 && h.unreadable == 0, "the engine did not read the host's two files as holds: files %d, unreadable %d (%s)",
          h.files, h.unreadable, h.reason);
    CHECK(h.standing && h.raised == 1 && h.stale_required == 0 && h.stale_advisory == 0 &&
          !strcmp(h.reason, "org.example.filter: filter life under 5 percent"),
          "the advisory hold the package raised does not stand in its words: standing %d raised %d stale %d/%d reason %s",
          h.standing, h.raised, h.stale_required, h.stale_advisory, h.reason);

    /* The package raises the required one in its own words: first by name. */
    hold_decide("org.example.badge", 1, 1, 1, 1, "no badge presented", &e[0]);
    holdkeep_set(&k, e, 2);
    holds_read(dir, req, mono(), &h);
    CHECK(h.standing && h.raised == 2 && !strcmp(h.reason, "org.example.badge: no badge presented"),
          "the raised required hold does not stand in the package's words: raised %d reason %s", h.raised, h.reason);

    /* The host's own words for a package that cannot speak. */
    hold_decide("org.example.badge", 1, 0, 0, 0, NULL, &e[0]);
    holdkeep_set(&k, e, 2);
    holds_read(dir, req, mono(), &h);
    CHECK(h.standing && !strcmp(h.reason, "org.example.badge: the extension is not running"),
          "the host's words for a package that is not running do not reach the verdict: %s", h.reason);

    /* Both clear: nothing stands. */
    hold_decide("org.example.badge", 1, 1, 1, 0, NULL, &e[0]);
    hold_decide("org.example.filter", 0, 1, 0, 0, NULL, &e[1]);
    holdkeep_set(&k, e, 2);
    holds_read(dir, req, mono(), &h);
    CHECK(!h.standing && h.files == 2, "two clear holds stand: %s", h.reason);

    /* The keeper's thread, not the main loop, keeps them fresh: no set for longer than the
       window, and the engine still reads them fresh. */
    nap(HOLDS_FRESH_S + 0.6);
    holds_read(dir, req, mono(), &h);
    CHECK(!h.standing && h.stale_required == 0 && h.stale_advisory == 0,
          "the thread's rewrites did not keep the files fresh across %.1f s: stale %d/%d (%s)",
          HOLDS_FRESH_S + 0.6, h.stale_required, h.stale_advisory, h.reason);

    /* A host whose main loop has gone silent: the thread stops writing, the files go stale on
       the engine's clock, the required hold stands in the engine's words, the advisory is
       dropped. The silence bound is shortened for the test; the window is the reader's own. */
    holdkeep_stop(&k);
    CHECK(holdkeep_start(&k, dir, 0.3, err, sizeof(err)) == 0, "the keeper did not restart: %s", err);
    hold_decide("org.example.badge", 1, 1, 1, 0, NULL, &e[0]);
    hold_decide("org.example.filter", 0, 1, 0, 1, "filter life under 5 percent", &e[1]);
    holdkeep_set(&k, e, 2);
    nap(HOLDS_FRESH_S + 0.6);
    holds_read(dir, req, mono(), &h);
    CHECK(h.standing && h.stale_required == 1 && h.stale_advisory == 1 && h.raised == 0 &&
          !strcmp(h.reason, "org.example.badge: the extension host is not answering"),
          "a silent host: standing %d, stale required %d, stale advisory %d, raised %d, reason %s",
          h.standing, h.stale_required, h.stale_advisory, h.raised, h.reason);

    /* A clean stop: the advisory file goes, and the required one is left to stand stale. */
    holdkeep_set(&k, e, 2);
    holdkeep_stop(&k);
    holds_read(dir, req, mono(), &h);
    CHECK(h.files == 1 && h.raised == 0, "after a clean stop: %d files, raised %d (%s)", h.files, h.raised, h.reason);
    nap(HOLDS_FRESH_S + 0.6);
    holds_read(dir, req, mono(), &h);
    CHECK(h.standing && h.stale_required == 1 && !strcmp(h.reason, "org.example.badge: the extension host is not answering"),
          "the required file a stopped host left does not stand stale: %d %s", h.standing, h.reason);

    /* The marker alone: the hold files are gone (a reboot takes the tmpfs) and the host has not
       written any, and the operator marked the package's hold required. The marker is written by
       the host's own writer (install.c's ext_required_holds_sync calls it), naming the package's
       one mode, GRBL; the hold stands in the engine's words with no file read while GRBL runs or
       nothing is agreed, and not while the cloud controller runs. Then the same with a marker that
       names no mode (a manifest that did not read): it holds in every mode. */
    char path[400];
    snprintf(path, sizeof(path), "%s/org.example.badge.json", dir);
    CHECK(unlink(path) == 0, "the required file is not where the host wrote it: %s", path);
    CHECK(holdkeep_marker_write(req, "org.example.badge", 1, 0) == 0, "the host's marker could not be written");
    holds_read_for(dir, req, mono(), "grbl", &h);
    CHECK(h.standing && h.files == 0 && h.stale_required == 1 &&
          !strcmp(h.reason, "org.example.badge: the extension host is not answering"),
          "a marker with no hold file does not hold: standing %d, files %d, stale required %d, reason %s",
          h.standing, h.files, h.stale_required, h.reason);
    holds_read_for(dir, req, mono(), NULL, &h);
    CHECK(h.standing && h.stale_required == 1, "the GRBL marker does not hold with no controller agreed");
    holds_read_for(dir, req, mono(), "cloud", &h);
    CHECK(!h.standing && h.stale_required == 0, "the GRBL marker holds while the cloud controller runs: %s", h.reason);
    CHECK(holdkeep_marker_write(req, "org.example.badge", 0, 0) == 0, "the host's marker could not be written again");
    holds_read_for(dir, req, mono(), "cloud", &h);
    CHECK(h.standing && h.stale_required == 1, "a marker with no modes does not hold in cloud mode");
    holds_read(dir, req, mono(), &h);
    CHECK(h.standing && h.stale_required == 1, "a marker with no modes does not hold");

    /* The host comes up and speaks for the package: its file answers the marker by the same name,
       and nothing stands. */
    CHECK(holdkeep_start(&k, dir, HOLDKEEP_MAIN_S, err, sizeof(err)) == 0, "the keeper did not start again: %s", err);
    hold_decide("org.example.badge", 1, 1, 1, 0, NULL, &e[0]);
    holdkeep_set(&k, e, 1);
    holds_read(dir, req, mono(), &h);
    CHECK(!h.standing && h.files == 1 && h.stale_required == 0,
          "the host's file does not answer the marker of the same name: standing %d, files %d, stale required %d (%s)",
          h.standing, h.files, h.stale_required, h.reason);
    holdkeep_stop(&k);

    /* The claims on the Grbl sender. The host's directory for them is the daemon's run directory
       (its machine path, read with no test hook in force) and sender-out in it. */
    char run[] = "/tmp/holds-wire-run-XXXXXX", senders[300], held[SENDEROUT_ID_MAX + 1] = "";
    char was_hook[16] = "";
    snprintf(was_hook, sizeof(was_hook), "%s", getenv("FORGECTRL_HOST_TEST") ? getenv("FORGECTRL_HOST_TEST") : "");
    unsetenv("FORGECTRL_HOST_TEST");
    char machine_run[200];
    snprintf(machine_run, sizeof(machine_run), "%s/", ff_run_dir());
    size_t mlen = strlen(machine_run);
    CHECK(!strncmp(RUN_SENDERS_DIR_DEFAULT, machine_run, mlen) && !strcmp(RUN_SENDERS_DIR_DEFAULT + mlen, "sender-out"),
          "the host writes its sender claims in %s, the daemon reads them in %ssender-out", RUN_SENDERS_DIR_DEFAULT,
          machine_run);
    /* The host's own writer, a claim taken in the run directory the test moves the daemon's to, and the
       daemon's own reader taking it up at its start. */
    if (!mkdtemp(run)) {
        printf("FAIL mkdtemp\n");
        return 1;
    }
    setenv("FORGECTRL_HOST_TEST", "1", 1);
    setenv("GF_RUN_DIR", run, 1);
    snprintf(senders, sizeof(senders), "%s/%s", run, RUN_SENDERS_DIR_DEFAULT + mlen);
    CHECK(holdkeep_start(&k, senders, HOLDKEEP_MAIN_S, err, sizeof(err)) == 0, "the claims' keeper did not start: %s", err);
    holdkeep_set(&k, NULL, 0);
    CHECK(holdkeep_claim(&k, "org.example.sender", "keeps the Grbl sender out") == 0, "the host's claim was not written");
    senderout_init();
    CHECK(senderout_holder(held, sizeof(held)) && !strcmp(held, "org.example.sender"),
          "the daemon did not take up the claim the host wrote: holder [%s]", held);
    holdkeep_stop(&k);
    unsetenv("GF_RUN_DIR");
    if (was_hook[0])
        setenv("FORGECTRL_HOST_TEST", was_hook, 1);
    else
        unsetenv("FORGECTRL_HOST_TEST");

    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf %s %s %s", dir, req, run);
    if (system(cmd) != 0)
        fails++;
    printf("%s: holds_wire_test, %d failure%s\n", fails ? "FAIL" : "PASS", fails, fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}
