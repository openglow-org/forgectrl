/*
 * extpkg_test.c - host test: the package routes' relay to the extension host
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * A stand-in for the host's command line records the arguments it was run
 * with and answers as the host does. What is checked: a package id has the
 * form of one before it is an argument, the actions are a closed list and
 * become exactly the host's commands, nothing of a request is ever a shell
 * word, the host's refusal is passed on in its words, a host that cannot
 * be run or says something that is no JSON is 502, a change of owner's
 * removal of the owner's keys asks for each listed key by name and goes
 * past a refusal, saying the first, and their count is unknown (-1)
 * when the host cannot be run, the status document
 * carries the host's own status only while that host is alive, and its
 * two lists are read once per EXTPKG_STATUS_CACHE_S unless a command ran
 * through the host since, kept only when both answered, a read made while
 * a command runs answered afresh and not kept past its end, a page at the
 * host's size limit relayed whole however JSON escapes it and an answer
 * past the relay's bound refused, a page's
 * call to its service is held to its form before the host runs; a page's
 * calls and settings held to their bounds (one package's in flight, all
 * pages' in flight, one package's budget on the fake clock, the table of
 * packages full), refused at once with the host not run and charged
 * nothing, the slots given back by a call the host failed, while the
 * operator's action, the M-code
 * relay and a Setup check run past them; an install
 * of the archive that was shown or of none (the digest the install names,
 * held to forgectrl's own inspect and handed to the host for its read), its
 * grants its own, and the two-session install: another session's upload
 * during a consent, the press taken for the archive shown and nothing
 * installed, a second session's consent refusing both, and one naming
 * another session's consent ending it; and the
 * catalog: the index fetched from its one address with curl held to https
 * and a bound, and verified by the host; the version of a listed package
 * the host offers fetched from where the kept index says, held to its size
 * and SHA-256 before the host reads it, refused when it is another package
 * or another version, and staged for the upload's install; and a package
 * with no version this firmware runs refused before anything is fetched.
 * The install: the inspect document names the staged file's SHA-256 and a
 * file staged over it since is refused; two installs at once each carry
 * their own grants. Where close_range is refused, the host's child closes
 * every descriptor up to the raised limit: one held at 2000 does not
 * reach it.
 */
#include "../src/btnres.h"
#include "../src/extpkg.h"
#include "../src/sha256.h"
#include "../src/wizpkg.h"

#include <errno.h>
#include <fcntl.h>
#include <jansson.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* close_range as spawn's child calls it: refused (ENOSYS, as a kernel
 * before 5.9 or a seccomp filter answers) while refuse_close_range is
 * set, so the child takes its own close to the limit. */
static int refuse_close_range;
int close_range(unsigned int first, unsigned int last, int flags)
{
    if (refuse_close_range) {
        errno = ENOSYS;
        return -1;
    }
    return (int)syscall(SYS_close_range, first, last, flags);
}

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)
/* The digest the stand-in's inspect gives the staged archive. */
#define DIG "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"

static char dir[] = "/tmp/extpkg-test-XXXXXX";
static char stand_in[300], args_file[300], status_file[300];

static void write_file(const char *path, const char *text, mode_t mode)
{
    FILE *f = fopen(path, "w");
    if (f) {
        fputs(text, f);
        fclose(f);
        chmod(path, mode);
    }
}

/* The arguments the stand-in was last run with, one per line. */
static const char *ran(void)
{
    static char text[1024];
    FILE *f = fopen(args_file, "r");
    size_t n = f ? fread(text, 1, sizeof(text) - 1, f) : 0;
    if (f)
        fclose(f);
    text[n] = '\0';
    return text;
}

/* The first of two installs at once (the grants case below). */
static void *install_with_hold(void *arg)
{
    (void)arg;
    int st;
    char w[300];
    extpkg_install("hold", NULL, DIG, 0, NULL, 0, &st, w, sizeof(w));
    return NULL;
}

/* A command run through the host, slow (the status lists' case below). */
static void *enable_slow(void *arg)
{
    (void)arg;
    int st;
    char w[300];
    extpkg_action("org.example.notify", "enable", &st, w, sizeof(w));
    return NULL;
}

/* A page's call made on a thread of its own (the page bounds' case below):
 * the call stands in flight while the test asks others. */
typedef struct {
    const char *id;
    int status;
    char *doc;
} page_call_t;

static void *page_call(void *arg)
{
    page_call_t *c = arg;
    char w[300];
    c->doc = extpkg_call_json(c->id, "GET", "/state", NULL, &c->status, w, sizeof(w));
    return NULL;
}

/* The lines in a file, or 0 when there is none. */
static int lines_in(const char *path)
{
    int n = 0, ch;
    FILE *f = fopen(path, "r");
    while (f && (ch = fgetc(f)) != EOF)
        n += ch == '\n';
    if (f)
        fclose(f);
    return n;
}

/* Wait, up to 10 s, for a file to hold n lines: 1 when it does. */
static int wait_lines(const char *path, int n)
{
    struct timespec t = { 0, 10 * 1000 * 1000 };
    for (int i = 0; i < 1000; i++) {
        if (lines_in(path) >= n)
            return 1;
        nanosleep(&t, NULL);
    }
    return 0;
}

/* The reservations' clock, which the two-session cases move on, and the
 * time the reservation has stood in the published verdict. */
static double clock_s = 1000.0;
static double fake_clock(void) { return clock_s; }
static double fake_on_file(void) { return BTNRES_READY_S + 0.5; }

/* @c's consent in force and its press made: BTNRES_READY_S after its
 * registration (renewed by its dialog), the button read released, then
 * down twice, BTNRES_ASK_POLL_MS apart. */
static void consent_pressed(const btnres_consent_t *c)
{
    static const int reads[] = { 0, 1, 1 };
    char w[200], other[120];
    clock_s += BTNRES_READY_S + BTNRES_CONSENT_JUDGE_S;
    btnres_consent_open(c, w, sizeof(w), other, sizeof(other));
    for (size_t i = 0; i < sizeof(reads) / sizeof(reads[0]); i++) {
        clock_s += BTNRES_ASK_POLL_MS / 1000.0;
        btnres_consent_step(reads[i]);
    }
}

static void host_says(const char *script_body)
{
    char script[8192];
    snprintf(script, sizeof(script), "#!/bin/sh\nfor a in \"$@\"; do echo \"$a\"; done > %s\n%s\n", args_file, script_body);
    write_file(stand_in, script, 0755);
    unlink(args_file);
}

int main(void)
{
    int status;
    char why[300];
    /* On a machine a child of the package routes gets an environment of
     * its own, never the daemon's. */
    unsetenv("FORGECTRL_HOST_TEST");
    setenv("FORGECTRL_FORGEEXT", "/tmp/not-the-host", 1);
    {
        char *const *env = extpkg_child_env();
        int path = 0, leaked = 0;
        for (int i = 0; env[i]; i++) {
            path += !strncmp(env[i], "PATH=", 5);
            leaked += !strncmp(env[i], "FORGECTRL_", 10);
        }
        CHECK(path == 1 && !leaked, "on a machine the child's environment is its own: PATH, no FORGECTRL_ variable");
    }
    setenv("FORGECTRL_HOST_TEST", "1", 1);
    if (!mkdtemp(dir)) {
        printf("FAIL mkdtemp\n");
        return 1;
    }
    snprintf(stand_in, sizeof(stand_in), "%s/forgeext", dir);
    snprintf(args_file, sizeof(args_file), "%s/args", dir);
    snprintf(status_file, sizeof(status_file), "%s/status.json", dir);
    setenv("FORGECTRL_FORGEEXT", stand_in, 1);
    setenv("FORGECTRL_EXT_STATUS", status_file, 1);
    extpkg_clock = fake_clock;

    /* The form of a package id. */
    static const char *const good[] = { "org.example.notify", "io.a-b.c9", "a.b" };
    static const char *const bad[] = { "", "org..example", "org.example/x", "org.example;reboot", "-rf.x",
                                       "a.aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa" };
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++)
        CHECK(extpkg_id_ok(good[i]), "%s is refused as an id", good[i]);
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(!extpkg_id_ok(bad[i]), "\"%s\" is taken as an id", bad[i]);
    CHECK(!extpkg_id_ok(NULL), "no id at all is taken as one");

    /* Each action is exactly the host's command. */
    static const struct { const char *action, *ran; } acts[] = {
        { "enable", "enable\norg.example.notify\n" }, { "disable", "disable\norg.example.notify\n" },
        { "remove", "remove\norg.example.notify\n" }, { "remove-keep-data", "remove\norg.example.notify\n--keep-data\n" },
        { "hold-required", "hold\norg.example.notify\nrequired\n" }, { "hold-advisory", "hold\norg.example.notify\nadvisory\n" },
    };
    for (size_t i = 0; i < sizeof(acts) / sizeof(acts[0]); i++) {
        host_says("echo '{\"ok\": true}'");
        int rc = extpkg_action("org.example.notify", acts[i].action, &status, why, sizeof(why));
        CHECK(rc == 0 && status == 200 && !strcmp(ran(), acts[i].ran), "%s: rc %d, status %d, ran [%s]", acts[i].action, rc, status, ran());
    }

    /* A change of owner's keys alone: every key the host lists is removed
     * by its name, a refusal does not stop the keys after it, and the
     * first refusal is what is said. */
    {
        char log[320], body[1200];
        snprintf(log, sizeof(log), "%s/removed", dir);
        unlink(log);
        snprintf(body, sizeof(body),
                 "case \"$1\" in\n"
                 "keys) echo '{\"ok\": true, \"keys\": [{\"name\": \"a\", \"key\": \"\"}, {\"name\": \"b\", \"key\": \"\"}, "
                 "{\"name\": \"c\", \"key\": \"\"}]}' ;;\n"
                 "key-remove) echo \"$2\" >> %s; [ \"$2\" = b ] && { echo '{\"ok\": false, \"error\": \"b will not go\"}'; exit 1; }; "
                 "echo '{\"ok\": true}' ;;\n"
                 "*) echo '{\"ok\": false}'; exit 1 ;;\n"
                 "esac", log);
        host_says(body);
        int n = -1;
        int rc = extpkg_keys_remove(&n, why, sizeof(why));
        char got[64] = "";
        FILE *f = fopen(log, "r");
        size_t len = f ? fread(got, 1, sizeof(got) - 1, f) : 0;
        if (f)
            fclose(f);
        got[len] = '\0';
        CHECK(rc == -1 && n == 2 && !strcmp(why, "b will not go") && !strcmp(got, "a\nb\nc\n"),
              "the owner's keys: rc %d, %d removed, why [%s], asked to remove [%s]", rc, n, why, got);
        /* A host that cannot be run gives an unknown count, never none: the
         * reset then still offers the keys. */
        host_says("exit 127");
        CHECK(extpkg_key_count() == -1, "a host that cannot be run counts %d owner keys, not -1", extpkg_key_count());
    }

    /* Where close_range is refused, the child closes every descriptor up to
     * the limit the daemon raised (4096): one held at 2000, past the 1024
     * a default limit gives, does not reach the host. The close is
     * stopsig_close_inherited, which sshd's init child (main.c) runs too. */
    {
        struct rlimit rl, was;
        getrlimit(RLIMIT_NOFILE, &was);
        rl = was;
        rl.rlim_cur = rl.rlim_max < 4096 ? rl.rlim_max : 4096;
        int raised = setrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur > 2000;
        int nul = open("/dev/null", O_RDONLY);
        int held = raised && nul >= 0 ? dup2(nul, 2000) : -1;    /* dup2 leaves it inheritable */
        if (nul >= 0)
            close(nul);
        char fds[320], body[700], text[4096] = "";
        snprintf(fds, sizeof(fds), "%s/fds", dir);
        snprintf(body, sizeof(body), "ls /proc/$$/fd > %s\necho '{\"ok\": true}'", fds);
        host_says(body);
        refuse_close_range = 1;
        int rc = extpkg_action("org.example.notify", "enable", &status, why, sizeof(why));
        refuse_close_range = 0;
        FILE *f = fopen(fds, "r");
        size_t n = f ? fread(text, 1, sizeof(text) - 1, f) : 0;
        if (f)
            fclose(f);
        text[n] = '\0';
        int leaked = !strncmp(text, "2000\n", 5) || strstr(text, "\n2000\n") != NULL;
        CHECK(held == 2000 && rc == 0 && n > 0 && !leaked,
              "close_range refused: descriptor 2000 reached the host (held %d, rc %d, the host's descriptors [%s])",
              held, rc, text);
        if (held >= 0)
            close(held);
        setrlimit(RLIMIT_NOFILE, &was);
    }

    /* Off a host test, FORGECTRL_FORGEEXT moves nothing: the stand-in it
     * names is not run (the machine's binary is, which a host lacks). */
    host_says("echo '{\"ok\": true}'");
    unsetenv("FORGECTRL_HOST_TEST");
    {
        int rc = extpkg_action("org.example.notify", "enable", &status, why, sizeof(why));
        setenv("FORGECTRL_HOST_TEST", "1", 1);
        CHECK(rc != 0 && !ran()[0], "off a host test the stand-in ran: rc %d, ran [%s]", rc, ran());
    }

    /* What has no such form never runs the host. */
    host_says("echo '{\"ok\": true}'");
    static const char *const no_action[] = { "install", "enable;reboot", "remove --keep-data" };
    for (size_t i = 0; i < sizeof(no_action) / sizeof(no_action[0]); i++) {
        int rc = extpkg_action("org.example.notify", no_action[i], &status, why, sizeof(why));
        CHECK(rc != 0 && status == 400 && why[0] && !ran()[0], "action \"%s\": rc %d, status %d, ran [%s]", no_action[i], rc, status, ran());
    }
    CHECK(extpkg_action("org.example.notify", NULL, &status, why, sizeof(why)) != 0 && status == 400 && !ran()[0], "no action at all");
    CHECK(extpkg_action("org.example;reboot", "enable", &status, why, sizeof(why)) != 0 && status == 400 && !ran()[0],
          "an id that is none ran the host: [%s]", ran());

    /* The host's refusal, in its words; and a host that cannot be asked. */
    host_says("echo '{\"ok\": false, \"error\": \"org.example.notify has no hold: the operator did not grant it one\"}'; exit 1");
    CHECK(extpkg_action("org.example.notify", "hold-required", &status, why, sizeof(why)) != 0 && status == 409 &&
          strstr(why, "did not grant"), "the host's refusal: %d %s", status, why);
    host_says("echo 'Segmentation fault'; exit 139");
    CHECK(extpkg_action("org.example.notify", "enable", &status, why, sizeof(why)) != 0 && status == 502, "an answer that is no JSON: %d", status);
    unlink(stand_in);
    CHECK(extpkg_action("org.example.notify", "enable", &status, why, sizeof(why)) != 0 && status == 502, "no host to run: %d", status);

    /* The status document. */
    host_says("if [ \"$1\" = keys ]; then echo '{\"ok\": true, \"keys\": []}'; exit 0; fi\n"
              "echo '{\"ok\": true, \"packages\": [{\"id\": \"org.example.notify\", \"enabled\": true, \"hold\": \"advisory\"}]}'");
    write_file(status_file, "{\"pid\": 1, \"enabled\": true, \"services\": [{\"id\": \"org.example.notify\", \"state\": \"running\"}]}", 0644);
    char *doc = extpkg_status_json(1);
    json_t *j = doc ? json_loads(doc, 0, NULL) : NULL;
    CHECK(j && json_is_true(json_object_get(j, "enabled")) && json_is_false(json_object_get(j, "safe_mode")) &&
          json_array_size(json_object_get(j, "packages")) == 1 && !strcmp(ran(), "keys\n"),
          "the status document (list first, then the keys): %s", doc ? doc : "none");
    CHECK(j && json_is_false(json_object_get(json_object_get(j, "host"), "running")) &&
          !json_object_get(json_object_get(j, "host"), "services"),
          "a status file whose pid is not a running host is a dead host's: its word is not passed on: %s", doc ? doc : "none");
    json_decref(j);
    free(doc);
    /* The two lists kept EXTPKG_STATUS_CACHE_S: a second read runs the host
     * for neither; a command run through the host since drops them. */
    unlink(args_file);
    doc = extpkg_status_json(1);
    j = doc ? json_loads(doc, 0, NULL) : NULL;
    CHECK(j && json_array_size(json_object_get(j, "packages")) == 1 && !ran()[0],
          "a second read within EXTPKG_STATUS_CACHE_S: ran [%s], %s", ran(), doc ? doc : "none");
    json_decref(j);
    free(doc);
    host_says("echo '{\"ok\": true}'");
    extpkg_action("org.example.notify", "disable", &status, why, sizeof(why));
    host_says("if [ \"$1\" = keys ]; then echo '{\"ok\": true, \"keys\": []}'; exit 0; fi\n"
              "echo '{\"ok\": true, \"packages\": []}'");
    doc = extpkg_status_json(1);
    j = doc ? json_loads(doc, 0, NULL) : NULL;
    CHECK(j && json_array_size(json_object_get(j, "packages")) == 0 && !strcmp(ran(), "keys\n"),
          "a read after a command run through the host lists afresh: ran [%s], %s", ran(), doc ? doc : "none");
    json_decref(j);
    free(doc);
    /* Kept only when both lists answered: a read whose keys failed is not
     * kept, so the next read asks the host again. */
    clock_s += EXTPKG_STATUS_CACHE_S;
    host_says("if [ \"$1\" = keys ]; then echo '{\"ok\": false, \"error\": \"no keys\"}'; exit 1; fi\n"
              "echo '{\"ok\": true, \"packages\": []}'");
    free(extpkg_status_json(1));
    unlink(args_file);
    free(extpkg_status_json(1));
    CHECK(!strcmp(ran(), "keys\n"), "a read whose keys failed was kept: the next read ran [%s]", ran());
    host_says("if [ \"$1\" = list ]; then echo '{\"ok\": false, \"error\": \"no list\"}'; exit 1; fi\n"
              "echo '{\"ok\": true, \"keys\": []}'");
    free(extpkg_status_json(1));
    unlink(args_file);
    free(extpkg_status_json(1));
    CHECK(!strcmp(ran(), "keys\n"), "a read whose list failed was kept: the next read ran [%s]", ran());
    /* A read made while a command runs through the host, and ended before
     * it, is not kept past the command's end. */
    {
        host_says("if [ \"$1\" = enable ]; then sleep 0.6; echo '{\"ok\": true}'; exit 0; fi\n"
                  "if [ \"$1\" = keys ]; then echo '{\"ok\": true, \"keys\": []}'; exit 0; fi\n"
                  "echo '{\"ok\": true, \"packages\": []}'");
        pthread_t slow;
        pthread_create(&slow, NULL, enable_slow, NULL);
        usleep(200000);
        free(extpkg_status_json(1));
        pthread_join(slow, NULL);
        unlink(args_file);
        free(extpkg_status_json(1));
        CHECK(!strcmp(ran(), "keys\n"), "a read made while a command ran was kept past its end: the next read ran [%s]", ran());
        /* And a read made while a command runs is not answered from the
         * lists kept before it began. */
        pthread_create(&slow, NULL, enable_slow, NULL);
        usleep(200000);
        unlink(args_file);
        free(extpkg_status_json(1));
        CHECK(!strcmp(ran(), "keys\n"), "a read made while a command ran was answered from lists kept before it: ran [%s]", ran());
        pthread_join(slow, NULL);
        free(extpkg_status_json(1));
    }
    /* Past EXTPKG_STATUS_CACHE_S the host is asked again. */
    clock_s += EXTPKG_STATUS_CACHE_S;
    unlink(stand_in);
    doc = extpkg_status_json(0);
    j = doc ? json_loads(doc, 0, NULL) : NULL;
    CHECK(j && json_is_false(json_object_get(j, "enabled")) && json_array_size(json_object_get(j, "packages")) == 0 &&
          json_string_value(json_object_get(j, "error")), "no host to list the packages: said so: %s", doc ? doc : "none");
    json_decref(j);
    free(doc);

    /* Installing: the tier is the host's to say, and the consent is forgectrl's to take. */
    char stage[300];
    snprintf(stage, sizeof(stage), "%s/upload.ffx", dir);
    setenv("FORGECTRL_EXT_STAGE", stage, 1);
    host_says("echo '{\"ok\": true}'");
    CHECK(extpkg_install(NULL, NULL, DIG, 1, NULL, 0, &status, why, sizeof(why)) != 0 && status == 409 && !ran()[0],
          "nothing staged: %d %s, ran [%s]", status, why, ran());
    CHECK(extpkg_inspect_json(&status, why, sizeof(why)) == NULL && status == 409, "inspect with nothing staged: %d", status);

    static const struct { const char *tier, *consent; } tiers[] = {
        { "official", "login" }, { "community", "typed" }, { "unverified", "button" }, { "something-new", "button" },
    };
    for (size_t i = 0; i < sizeof(tiers) / sizeof(tiers[0]); i++) {
        char says[300];
        write_file(stage, "an archive", 0600);
        snprintf(says, sizeof(says), "echo '{\"ok\": true, \"tier\": \"%s\", \"needs_grant\": [\"hold\"]}'", tiers[i].tier);
        host_says(says);
        doc = extpkg_inspect_json(&status, why, sizeof(why));
        j = doc ? json_loads(doc, 0, NULL) : NULL;
        char want[340];
        snprintf(want, sizeof(want), "inspect\n%s\n", stage);
        CHECK(j && status == 200 && !strcmp(json_string_value(json_object_get(j, "consent")), tiers[i].consent) &&
              !strcmp(ran(), want), "tier %s asks for %s: %s, ran [%s]", tiers[i].tier, tiers[i].consent, doc ? doc : why, ran());
        json_decref(j);
        free(doc);
    }

    /* An archive the host will not take is not kept. */
    write_file(stage, "an archive", 0600);
    host_says("echo '{\"ok\": false, \"error\": \"this archive is firmware, not an extension package\"}'; exit 1");
    CHECK(extpkg_inspect_json(&status, why, sizeof(why)) == NULL && status == 400 &&
          access(stage, F_OK) != 0, "a refused archive: %d %s, staged file %s", status, why, access(stage, F_OK) ? "gone" : "kept");

    /* The stand-in answers inspect with a tier and records what install was run with. */
    char script[1400];
#define HOST_TIER(tier) do { \
    snprintf(script, sizeof(script), "if [ \"$1\" = inspect ]; then echo '{\"ok\": true, \"tier\": \"" tier "\", " \
             "\"digest\": \"" DIG "\", \"package\": {\"id\": \"org.example.x\", \"version\": \"1.0.0\"}}'; exit 0; fi\n" \
             "for a in \"$@\"; do echo \"$a\"; done > %s.install\necho '{\"ok\": true}'", args_file); \
    host_says(script); \
    write_file(stage, "an archive", 0600); \
    snprintf(script, sizeof(script), "%s.install", args_file); \
    unlink(script); } while (0)
#define INSTALL_RAN() ({ static char t[1024]; char pth[340]; snprintf(pth, sizeof(pth), "%s.install", args_file); \
    FILE *f = fopen(pth, "r"); size_t n = f ? fread(t, 1, sizeof(t) - 1, f) : 0; if (f) fclose(f); t[n] = 0; t; })
    char expect[800], want_any[700];

    HOST_TIER("official");
    char what[120];
    CHECK(extpkg_install("hold,job_time.run", NULL, DIG, 0, what, sizeof(what), &status, why, sizeof(why)) == 0 &&
          status == 200 && !strcmp(what, "org.example.x 1.0.0"), "official: %d %s, installed [%s]", status, why, what);
    snprintf(expect, sizeof(expect), "install\n%s\n--grant\nhold\n--grant\njob_time.run\n--digest\n" DIG "\n", stage);
    CHECK(!strcmp(INSTALL_RAN(), expect) && access(stage, F_OK) != 0, "official: the login is enough, the grants go on, no consent "
          "flag, the host held to the digest, the staged file gone: [%s]", INSTALL_RAN());

    /* The install is of the archive that was shown: a digest of no such
     * form, and an archive staged since whose digest is another, run no
     * install. */
    HOST_TIER("official");
    CHECK(extpkg_install(NULL, NULL, "0123", 0, NULL, 0, &status, why, sizeof(why)) != 0 && status == 400 && !ran()[0] &&
          !INSTALL_RAN()[0], "a digest that is none: %d %s, ran [%s]", status, why, ran());
    CHECK(extpkg_install(NULL, NULL, NULL, 0, NULL, 0, &status, why, sizeof(why)) != 0 && status == 400 && !ran()[0],
          "no digest: %d %s, ran [%s]", status, why, ran());
    CHECK(extpkg_install(NULL, NULL, "f123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", 0, NULL, 0, &status,
                         why, sizeof(why)) != 0 && status == 409 && !INSTALL_RAN()[0] &&
          access(stage, F_OK) == 0, "an archive that is not the one shown: %d %s, install ran [%s]", status, why, INSTALL_RAN());

    HOST_TIER("community");
    CHECK(extpkg_install(NULL, NULL, DIG, 1, NULL, 0, &status, why, sizeof(why)) != 0 && status == 400 && strstr(why, EXTPKG_PHRASE) &&
          !INSTALL_RAN()[0] && access(stage, F_OK) == 0, "community without the phrase: %d, ran [%s]", status, INSTALL_RAN());
    CHECK(extpkg_install(NULL, "i understand", DIG, 1, NULL, 0, &status, why, sizeof(why)) != 0 && status == 400 && !INSTALL_RAN()[0],
          "community with the phrase in another case: %d", status);
    CHECK(extpkg_install("", EXTPKG_PHRASE, DIG, 0, NULL, 0, &status, why, sizeof(why)) == 0, "community with the phrase: %d %s", status, why);
    snprintf(expect, sizeof(expect), "install\n%s\n--consent-community\n--digest\n" DIG "\n", stage);
    CHECK(!strcmp(INSTALL_RAN(), expect), "community: the host is told of the consent forgectrl took: [%s]", INSTALL_RAN());

    HOST_TIER("unverified");
    CHECK(extpkg_install(NULL, EXTPKG_PHRASE, DIG, 0, NULL, 0, &status, why, sizeof(why)) != 0 && status == 409 &&
          !INSTALL_RAN()[0] && access(stage, F_OK) == 0, "unverified without the button (the phrase is no substitute): %d, ran [%s]",
          status, INSTALL_RAN());
    CHECK(extpkg_install("hold", NULL, DIG, 1, NULL, 0, &status, why, sizeof(why)) == 0, "unverified with the button pressed: %d %s",
          status, why);
    snprintf(expect, sizeof(expect), "install\n%s\n--grant\nhold\n--consent-unverified\n--digest\n" DIG "\n", stage);
    CHECK(!strcmp(INSTALL_RAN(), expect), "unverified: [%s]", INSTALL_RAN());

    /* What installs is what the dialog showed: the inspect document names
     * the staged file's SHA-256, and the install holds the file to it. */
    {
        unsigned char d[SHA256_LEN];
        char hex[2 * SHA256_LEN + 1];
        sha256("an archive", strlen("an archive"), d);
        sha256_hex(d, SHA256_LEN, hex);
        HOST_TIER("official");
        doc = extpkg_inspect_json(&status, why, sizeof(why));
        j = doc ? json_loads(doc, 0, NULL) : NULL;
        CHECK(j && json_string_value(json_object_get(j, "sha256")) &&
              !strcmp(json_string_value(json_object_get(j, "sha256")), hex),
              "the inspect document names the staged file's SHA-256: %s", doc ? doc : why);
        json_decref(j);
        free(doc);
        CHECK(extpkg_stage_matches(hex, &status, why, sizeof(why)) == 0, "the staged file is the one shown: %s", why);
        write_file(stage, "another archive", 0600);
        CHECK(extpkg_stage_matches(hex, &status, why, sizeof(why)) != 0 && status == 409,
              "a file staged over the one shown is refused: %d", status);
    }

    /* Two installs at once each carry their own grants: the first one's
     * inspect is slow, and the second's grants are taken meanwhile. */
    {
        char marker[340];
        snprintf(marker, sizeof(marker), "%s/slow", dir);
        write_file(marker, "", 0600);
        snprintf(script, sizeof(script),
                 "if [ \"$1\" = inspect ]; then if [ -e %s ]; then rm -f %s; sleep 0.6; fi; "
                 "echo '{\"ok\": true, \"tier\": \"official\", \"digest\": \"" DIG "\"}'; exit 0; fi\n"
                 "for a in \"$@\"; do echo \"$a\"; done >> %s.install\necho '{\"ok\": true}'",
                 marker, marker, args_file);
        host_says(script);
        write_file(stage, "an archive", 0600);
        snprintf(script, sizeof(script), "%s.install", args_file);
        unlink(script);
        pthread_t first;
        pthread_create(&first, NULL, install_with_hold, NULL);
        usleep(200000);
        int rc2 = extpkg_install("job_time.run", NULL, DIG, 0, NULL, 0, &status, why, sizeof(why));
        pthread_join(first, NULL);
        const char *both = INSTALL_RAN();
        CHECK(rc2 == 0 && strstr(both, "--grant\nhold\n") && strstr(both, "--grant\njob_time.run\n"),
              "each of two installs at once carried its own grants: [%s]", both);
    }

    /* Grants that have not the form of capability names run nothing. */
    HOST_TIER("official");
    static const char *const bad_grants[] = { "hold;reboot", "--consent-unverified", "a,b,c,d,e,f,g,h,i",
                                              "net.outbound:evil.example:443" };
    for (size_t i = 0; i < sizeof(bad_grants) / sizeof(bad_grants[0]); i++)
        CHECK(extpkg_install(bad_grants[i], NULL, DIG, 1, NULL, 0, &status, why, sizeof(why)) != 0 && status == 400 && !INSTALL_RAN()[0],
              "grants \"%s\": %d, ran [%s]", bad_grants[i], status, INSTALL_RAN());

    /* The host's refusal of the install, in its words; the staged file stays for another try. */
    snprintf(script, sizeof(script), "if [ \"$1\" = inspect ]; then echo '{\"ok\": true, \"tier\": \"official\", \"digest\": \""
             DIG "\"}'; exit 0; fi\necho '{\"ok\": false, \"error\": \"only the operator grants: hold\"}'; exit 1");
    host_says(script);
    write_file(stage, "an archive", 0600);
    CHECK(extpkg_install(NULL, NULL, DIG, 0, NULL, 0, &status, why, sizeof(why)) != 0 && status == 409 &&
          access(stage, F_OK) == 0, "the host's refusal: %d %s", status, why);
    extpkg_stage_discard();
    CHECK(access(stage, F_OK) != 0, "discard left the staged file");

    /* Two sessions of one account, one staging file between them. Session
     * 1 uploads X, a package nobody the machine trusts signed, and its
     * dialog registers the consent for X's digest (btnres.h); session 2
     * uploads Y over it; session 1's press is taken for X, and the install
     * refuses Y: nothing is installed. Without the second upload X installs
     * on the same steps. A second session's dialog while one consent stands
     * refuses both, and a session naming another's consent ends it. The
     * stand-in names an archive by its content's SHA-256, as the host names
     * a payload by its digest. */
    {
        static const char X[] = "archive X", Y[] = "archive Y";
        char dx[2 * SHA256_LEN + 1], dy[2 * SHA256_LEN + 1], w[200], other[120];
        unsigned char d[SHA256_LEN];
        sha256(X, strlen(X), d);
        sha256_hex(d, SHA256_LEN, dx);
        sha256(Y, strlen(Y), d);
        sha256_hex(d, SHA256_LEN, dy);
        btnres_clock = fake_clock;
        btnres_on_file_s = fake_on_file;
        snprintf(script, sizeof(script),
                 "if [ \"$1\" = inspect ]; then printf '{\"ok\": true, \"tier\": \"unverified\", \"digest\": \"%%s\", "
                 "\"package\": {\"id\": \"org.example.x\", \"version\": \"1.0.0\"}}\\n' \"$(sha256sum \"$2\" | cut -c1-64)\"; "
                 "exit 0; fi\nfor a in \"$@\"; do echo \"$a\"; done > %s.install\necho '{\"ok\": true}'", args_file);
        btnres_consent_t s1 = { "s1-a", "install", dx, "s:one", "192.0.2.1" };
        btnres_consent_t s2 = { "s2-a", "install", dy, "s:two", "192.0.2.2" };

        for (int swap = 1; swap >= 0; swap--) {
            host_says(script);
            snprintf(want_any, sizeof(want_any), "%s.install", args_file);
            unlink(want_any);
            write_file(stage, X, 0600);
            s1.nonce = swap ? "s1-a" : "s1-b";
            doc = extpkg_inspect_json(&status, why, sizeof(why));
            j = doc ? json_loads(doc, 0, NULL) : NULL;
            CHECK(j && !strcmp(json_string_value(json_object_get(j, "consent")), "button") &&
                  json_string_value(json_object_get(j, "digest")) && !strcmp(json_string_value(json_object_get(j, "digest")), dx),
                  "session 1 is shown X, its consent the button and its digest: %s", doc ? doc : why);
            json_decref(j);
            free(doc);
            CHECK(btnres_consent_open(&s1, w, sizeof(w), other, sizeof(other)) == BTNRES_CONSENT_WAITING,
                  "session 1's dialog registers its consent: %s", w);
            consent_pressed(&s1);
            if (swap)
                write_file(stage, Y, 0600);             /* session 2's upload, during the consent */
            CHECK(btnres_consent_take(&s1, w, sizeof(w)) == BTNRES_TAKEN, "session 1's press, taken for X: %s", w);
            int rc = extpkg_install(NULL, NULL, dx, 1, NULL, 0, &status, why, sizeof(why));
            if (swap)
                CHECK(rc != 0 && status == 409 && !INSTALL_RAN()[0] && access(stage, F_OK) == 0,
                      "session 2's archive under session 1's press: refused, nothing installed: %d %s, install ran [%s]",
                      status, why, INSTALL_RAN());
            else {
                snprintf(expect, sizeof(expect), "install\n%s\n--consent-unverified\n--digest\n%s\n", stage, dx);
                CHECK(rc == 0 && !strcmp(INSTALL_RAN(), expect), "no second upload: X installs on the same steps, the host "
                      "held to its digest: %d %s [%s]", status, why, INSTALL_RAN());
            }
            CHECK(btnres_consent_take(&s1, w, sizeof(w)) == BTNRES_NOT_STANDING, "and the press was taken once: %s", w);
            clock_s += WIZPKG_LINGER_S + 1.0;
        }

        /* Session 2's own consent while session 1's stands: both refused,
         * with session 1's named for the log. */
        s1.nonce = "s1-c";
        CHECK(btnres_consent_open(&s1, w, sizeof(w), other, sizeof(other)) == BTNRES_CONSENT_WAITING,
              "session 1's dialog: %s", w);
        CHECK(btnres_consent_open(&s2, w, sizeof(w), other, sizeof(other)) == -1 && strstr(other, "192.0.2.1"),
              "session 2's dialog beside it: refused, session 1's named (%s)", other);
        CHECK(btnres_consent_open(&s1, w, sizeof(w), other, sizeof(other)) == -1 &&
              btnres_consent_open(&s2, w, sizeof(w), other, sizeof(other)) == -1,
              "and both stay refused: neither renews (%s)", w);
        clock_s += BTNRES_PANEL_TTL_S + 1.0;

        /* Session 2 naming session 1's consent (its nonce, its own kind and
         * subject): refused, and the consent ends with it. */
        s1.nonce = "s1-d";
        CHECK(btnres_consent_open(&s1, w, sizeof(w), other, sizeof(other)) == BTNRES_CONSENT_WAITING, "session 1 again: %s", w);
        consent_pressed(&s1);
        btnres_consent_t s2_named = s2;
        s2_named.nonce = s1.nonce;
        CHECK(btnres_consent_take(&s2_named, w, sizeof(w)) == BTNRES_MISMATCH, "session 2 names session 1's consent: refused");
        CHECK(btnres_consent_take(&s1, w, sizeof(w)) == BTNRES_NOT_STANDING, "and that consent ended: %s", w);
        clock_s += BTNRES_PANEL_TTL_S + 1.0;
        extpkg_stage_discard();
    }

    /* The owner's keys: the button, the name's form, and the key through a
     * file and never an argument. */
    host_says("echo '{\"ok\": true, \"keys\": [{\"name\": \"maker\", \"key\": \"ab\"}]}'");
    CHECK(extpkg_key_add("maker", "AAAA", 4, 0, NULL, 0, &status, why, sizeof(why)) != 0 && status == 409 &&
          !ran()[0], "a key without its press: %d %s, ran [%s]", status, why, ran());
    static const char *const bad_names[] = { "../../etc/passwd", "-rf", "maker;reboot",
                                             "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaX" };
    for (size_t i = 0; i < sizeof(bad_names) / sizeof(bad_names[0]); i++)
        CHECK(extpkg_key_add(bad_names[i], "AAAA", 4, 1, NULL, 0, &status, why, sizeof(why)) != 0 && status == 400 && !ran()[0],
              "the name \"%s\": %d, ran [%s]", bad_names[i], status, ran());
    CHECK(extpkg_key_add("maker", "", 0, 1, NULL, 0, &status, why, sizeof(why)) != 0 && status == 400 && !ran()[0], "an empty key");
    {
        static char big[EXTPKG_KEY_MAX + 8];
        memset(big, 'A', sizeof(big) - 1);
        CHECK(extpkg_key_add("maker", big, sizeof(big) - 1, 1, NULL, 0, &status, why, sizeof(why)) != 0 && status == 400 && !ran()[0],
              "a key over the bound");
    }
    char kid[80];
    CHECK(extpkg_key_add("maker", "AAAA", 4, 1, kid, sizeof(kid), &status, why, sizeof(why)) == 0 && status == 200 &&
          !strcmp(kid, "ab"), "the key, its id as the host lists it: %d %s [%s]", status, why, kid);
    {
        /* key-add <name> <file>: the key is in the file, never in an argument. */
        char args[1024];
        snprintf(args, sizeof(args), "%s", ran());
        CHECK(strncmp(args, "key-add\nmaker\n/tmp/forgectrl-key.", 33) == 0 && !strstr(args, "AAAA"),
              "the host was run with [%s]", args);
    }
    host_says("echo '{\"ok\": false, \"error\": \"that is no Ed25519 public key\"}'; exit 1");
    CHECK(extpkg_key_add("maker", "not a key", 9, 1, NULL, 0, &status, why, sizeof(why)) != 0 && status == 409,
          "what the host will not take: %d %s", status, why);
    host_says("echo '{\"ok\": true, \"keys\": []}'");
    CHECK(extpkg_key_remove("maker", &status, why, sizeof(why)) == 0 && !strcmp(ran(), "key-remove\nmaker\n"),
          "key-remove: %d, ran [%s]", status, ran());
    CHECK(extpkg_key_remove("../../etc/passwd", &status, why, sizeof(why)) != 0 && status == 400, "removing a path");
    /* and no key file is left behind */
    {
        int left = system("ls /tmp/forgectrl-key.* >/dev/null 2>&1");
        CHECK(left != 0, "a staged key file was left in /tmp");
    }
    /* the status document carries them */
    host_says("if [ \"$1\" = keys ]; then echo '{\"ok\": true, \"keys\": [{\"name\": \"maker\", \"key\": \"ab\"}]}'; exit 0; fi\n"
              "echo '{\"ok\": true, \"packages\": []}'");
    doc = extpkg_status_json(1);
    j = doc ? json_loads(doc, 0, NULL) : NULL;
    CHECK(j && json_array_size(json_object_get(j, "keys")) == 1, "the status document carries the keys: %s", doc ? doc : "none");
    json_decref(j);
    free(doc);

    /* A package's page and its settings. The host exits 1 when it refuses,
     * and the refusal still reaches the panel in its words, with the
     * route's own status; only a host that gives no answer is 502. */
    host_says("echo '{\"ok\": true, \"id\": \"org.example.notify\", \"bytes\": 2, \"html\": \"hi\"}'");
    doc = extpkg_ui_json("org.example.notify", &status, why, sizeof(why));
    CHECK(doc && status == 200 && !strcmp(ran(), "ui\norg.example.notify\n"), "the page: %d %s, ran [%s]", status,
          doc ? doc : why, ran());
    free(doc);
    host_says("echo '{\"ok\": false, \"error\": \"this package is disabled: its interface is not served\"}'; exit 1");
    doc = extpkg_ui_json("org.example.notify", &status, why, sizeof(why));
    CHECK(!doc && status == 404, "a disabled package's page: %d %s", status, why);
    free(doc);
    host_says("echo 'Segmentation fault'; exit 139");
    doc = extpkg_ui_json("org.example.notify", &status, why, sizeof(why));
    CHECK(!doc && status == 502, "a page from a host that gives no JSON: %d %s", status, why);
    free(doc);
    /* A page at the host's limit, every byte a control character, which
     * JSON sends as six: the relay carries the whole page. An answer past
     * the relay's bound is no answer (502), however well formed. */
    {
        char big_path[340];
        snprintf(big_path, sizeof(big_path), "%s/page.json", dir);
        static const char head[] = "{\"ok\": true, \"id\": \"org.example.notify\", \"html\": \"";
        for (int over = 0; over < 2; over++) {
            size_t n = over ? EXTPKG_OUT_MAX : EXTPKG_PAGE_MAX;
            FILE *f = fopen(big_path, "w");
            fputs(head, f);
            for (size_t k = 0; k < n; k++)
                fputs(over ? "a" : "\\u0001", f);
            fputs("\"}\n", f);
            fclose(f);
            char cmd[400];
            snprintf(cmd, sizeof(cmd), "cat %s", big_path);
            host_says(cmd);
            doc = extpkg_ui_json("org.example.notify", &status, why, sizeof(why));
            json_t *pj = doc ? json_loads(doc, 0, NULL) : NULL;
            size_t got = json_string_length(json_object_get(pj, "html"));
            if (!over)
                CHECK(doc && status == 200 && got == EXTPKG_PAGE_MAX,
                      "a page at the host's limit, escaped to six bytes a byte, is relayed whole: %d, %zu bytes (%s)",
                      status, got, doc ? "an answer" : why);
            else
                CHECK(!doc && status == 502, "an answer past the relay's bound is 502: %d, %zu bytes", status, got);
            json_decref(pj);
            free(doc);
        }
        unlink(big_path);
    }
    host_says("echo '{\"ok\": true}'");
    doc = extpkg_ui_json("org.example;reboot", &status, why, sizeof(why));
    CHECK(!doc && status == 400 && !ran()[0], "the page of an id that is none: %d, ran [%s]", status, ran());
    free(doc);

    host_says("echo '{\"ok\": true, \"id\": \"org.example.notify\", \"settings\": {\"threshold\": 40}}'");
    doc = extpkg_settings_json("org.example.notify", NULL, &status, why, sizeof(why));
    CHECK(doc && status == 200 && !strcmp(ran(), "settings\norg.example.notify\n"), "the settings: %d %s, ran [%s]", status,
          doc ? doc : why, ran());
    free(doc);
    host_says("echo '{\"ok\": false, \"error\": \"threshold is at most 100\"}'; exit 1");
    doc = extpkg_settings_json("org.example.notify", "{\"threshold\": 101}", &status, why, sizeof(why));
    CHECK(!doc && status == 400 && !strcmp(ran(), "settings\norg.example.notify\n{\"threshold\": 101}\n"),
          "a patch the host refuses: %d %s, ran [%s]", status, why, ran());
    free(doc);
    host_says("exit 1");
    doc = extpkg_settings_json("org.example.notify", NULL, &status, why, sizeof(why));
    CHECK(!doc && status == 502, "settings from a host that says nothing: %d %s", status, why);
    free(doc);

    /* A page's call to its own service: exactly the host's command, the
     * form held before the host runs, the host's refusal in its words. */
    host_says("echo '{\"ok\": true, \"id\": \"org.example.notify\", \"status\": 200, \"body\": {\"a\": 1}}'");
    doc = extpkg_call_json("org.example.notify", "POST", "/rules", "{\"a\": 1}", &status, why, sizeof(why));
    CHECK(doc && status == 200 && !strcmp(ran(), "call\norg.example.notify\nPOST\n/rules\n{\"a\": 1}\n"),
          "a call: %d %s, ran [%s]", status, doc ? doc : why, ran());
    free(doc);
    doc = extpkg_call_json("org.example.notify", "GET", "/rules", NULL, &status, why, sizeof(why));
    CHECK(doc && status == 200 && !strcmp(ran(), "call\norg.example.notify\nGET\n/rules\n"), "a GET: %d, ran [%s]", status, ran());
    free(doc);
    static const struct { const char *id, *method, *path, *body; } bad_calls[] = {
        { "org.example;reboot", "GET", "/rules", NULL }, { "org.example.notify", "PUT", "/rules", NULL },
        { "org.example.notify", "GET", "--call-dir", NULL }, { "org.example.notify", "POST", "/rules", "[1]" },
    };
    for (size_t i = 0; i < sizeof(bad_calls) / sizeof(bad_calls[0]); i++) {
        host_says("echo '{\"ok\": true}'");
        doc = extpkg_call_json(bad_calls[i].id, bad_calls[i].method, bad_calls[i].path, bad_calls[i].body, &status, why,
                               sizeof(why));
        CHECK(!doc && status == 400 && why[0] && !ran()[0], "call %zu out of form: %d %s, ran [%s]", i, status, why, ran());
        free(doc);
    }
    static char big[EXTPKG_CALL_BODY_MAX + 8];
    memset(big, 'x', sizeof(big) - 1);
    big[0] = '{';
    doc = extpkg_call_json("org.example.notify", "POST", "/rules", big, &status, why, sizeof(why));
    CHECK(!doc && status == 400 && !ran()[0], "a body past the limit: %d, ran [%s]", status, ran());
    free(doc);
    host_says("echo '{\"ok\": false, \"error\": \"its service is frozen while a job is armed\"}'; exit 1");
    doc = extpkg_call_json("org.example.notify", "GET", "/rules", NULL, &status, why, sizeof(why));
    CHECK(!doc && status == 409, "the host's refusal: %d %s", status, why);
    free(doc);
    host_says("echo 'Segmentation fault'; exit 139");
    doc = extpkg_call_json("org.example.notify", "GET", "/rules", NULL, &status, why, sizeof(why));
    CHECK(!doc && status == 502, "a call through a host that gives no JSON: %d %s", status, why);
    free(doc);

    /* A page's bounds (extpkg.h). The stand-in counts each page call it
     * runs and holds it until the release file stands, so calls stay in
     * flight while others are asked; every other command it answers at
     * once and names in the relays file. Past a bound a call is refused
     * at once and the host is not run. */
    {
        char count[320], release[320], relays[320], body[1400];
        snprintf(count, sizeof(count), "%s/page.count", dir);
        snprintf(release, sizeof(release), "%s/page.release", dir);
        snprintf(relays, sizeof(relays), "%s/page.relays", dir);
        unlink(count);
        unlink(release);
        unlink(relays);
        snprintf(body, sizeof(body),
                 "case \"$1\" in call|settings) echo run >> %s\n"
                 "  i=0; while [ ! -f %s ] && [ $i -lt 2000 ]; do sleep 0.01; i=$((i+1)); done\n"
                 "  echo '{\"ok\": true, \"id\": \"x\", \"status\": 200, \"body\": {}}';;\n"
                 "*) echo \"$1\" >> %s; echo '{\"ok\": true}';; esac",
                 count, release, relays);
        host_says(body);
        page_call_t a[3] = { { "org.example.pagea", 0, NULL }, { "org.example.pagea", 0, NULL },
                             { "org.example.pagea", 0, NULL } },
                    b = { "org.example.pageb", 0, NULL };
        pthread_t ta[3], tb;
        for (int i = 0; i < 3; i++)
            pthread_create(&ta[i], NULL, page_call, &a[i]);
        int up = wait_lines(count, 3);
        doc = extpkg_call_json("org.example.pagea", "GET", "/state", NULL, &status, why, sizeof(why));
        CHECK(up && !doc && status == 503 && lines_in(count) == 3,
              "one package's page past %d calls in flight: %d, the host ran %d", EXTPKG_PAGE_INFLIGHT_PKG, status,
              lines_in(count));
        free(doc);
        pthread_create(&tb, NULL, page_call, &b);
        up = wait_lines(count, 4);
        CHECK(up, "another package's page runs beside one at its own bound: the host ran %d", lines_in(count));
        doc = extpkg_call_json("org.example.pagec", "GET", "/state", NULL, &status, why, sizeof(why));
        CHECK(!doc && status == 503 && lines_in(count) == 4, "a call past %d in flight in all: %d, the host ran %d",
              EXTPKG_PAGE_INFLIGHT, status, lines_in(count));
        free(doc);
        doc = extpkg_settings_json("org.example.pagec", NULL, &status, why, sizeof(why));
        CHECK(!doc && status == 503 && lines_in(count) == 4, "a page's settings past %d in flight: %d, the host ran %d",
              EXTPKG_PAGE_INFLIGHT, status, lines_in(count));
        free(doc);
        /* What is not a page's runs whatever the pages do. */
        int acted = extpkg_action("org.example.pagec", "enable", &status, why, sizeof(why));
        char *mc = extpkg_mcode_json(165, "{}", why, sizeof(why));
        char *wz = extpkg_wizard_json("org.example.pagec", "state", NULL, why, sizeof(why));
        CHECK(acted == 0 && mc && wz && lines_in(relays) == 3,
              "the operator's action, the M-code relay and a Setup check run with the pages at their bound: "
              "action %d, mcode %s, wizard %s, relayed %d", acted, mc ? "ran" : "refused", wz ? "ran" : "refused",
              lines_in(relays));
        free(mc);
        free(wz);
        write_file(release, "", 0644);
        int ok = 0;
        for (int i = 0; i < 3; i++) {
            pthread_join(ta[i], NULL);
            ok += a[i].doc && a[i].status == 200;
            free(a[i].doc);
        }
        pthread_join(tb, NULL);
        ok += b.doc && b.status == 200;
        free(b.doc);
        CHECK(ok == 4, "the four calls in flight answered: %d of 4", ok);
        doc = extpkg_call_json("org.example.pagea", "GET", "/state", NULL, &status, why, sizeof(why));
        CHECK(doc && status == 200, "a call once the others ended: their slots given back: %d %s", status,
              doc ? "" : why);
        free(doc);
        /* The refused call cost the package nothing: four answered, so six of its ten are left. */
        int left = 0;
        for (int i = 0; i < 20; i++) {
            doc = extpkg_call_json("org.example.pagea", "GET", "/state", NULL, &status, why, sizeof(why));
            int answered = doc && status == 200;
            free(doc);
            if (!answered)
                break;
            left++;
        }
        CHECK(left == (int)EXTPKG_PAGE_BURST - 4 && status == 429,
              "a call refused for the calls in flight is not charged: %d left of the budget, then %d", left, status);
        unlink(count);
        unlink(release);
        unlink(relays);
    }
    {
        /* One package's budget, on the fake clock: EXTPKG_PAGE_BURST calls,
         * then 429 with the host not run; another package's is its own; time
         * gives the budget back at EXTPKG_PAGE_RATE a second. */
        double was = clock_s;
        int ok = 0;
        host_says("echo '{\"ok\": true, \"id\": \"x\", \"status\": 200, \"body\": {}}'");
        doc = extpkg_settings_json("org.example.budget2", NULL, &status, why, sizeof(why));
        int other = doc && status == 200;
        free(doc);
        for (int i = 0; i < (int)EXTPKG_PAGE_BURST; i++) {
            doc = extpkg_call_json("org.example.budget", "GET", "/state", NULL, &status, why, sizeof(why));
            ok += doc && status == 200;
            free(doc);
        }
        unlink(args_file);
        doc = extpkg_call_json("org.example.budget", "GET", "/state", NULL, &status, why, sizeof(why));
        CHECK(ok == (int)EXTPKG_PAGE_BURST && !doc && status == 429 && !ran()[0],
              "a page past its budget of %.0f calls: %d answered, then %d, ran [%s]", EXTPKG_PAGE_BURST, ok, status,
              ran());
        free(doc);
        doc = extpkg_settings_json("org.example.budget2", NULL, &status, why, sizeof(why));
        CHECK(other && doc && status == 200, "another package's page has a budget of its own: %d, then %d %s", other,
              status, doc ? "" : why);
        free(doc);
        clock_s += 1.5 / EXTPKG_PAGE_RATE;      /* one call and a half back */
        doc = extpkg_call_json("org.example.budget", "GET", "/state", NULL, &status, why, sizeof(why));
        int back = doc && status == 200;
        free(doc);
        doc = extpkg_call_json("org.example.budget", "GET", "/state", NULL, &status, why, sizeof(why));
        CHECK(back && !doc && status == 429, "1.5/%.0f s gives one call back, and only one: %d, then %d",
              EXTPKG_PAGE_RATE, back, status);
        free(doc);
        /* A long quiet gives back the whole budget and no more. */
        clock_s += 100.0;
        ok = 0;
        for (int i = 0; i < (int)EXTPKG_PAGE_BURST; i++) {
            doc = extpkg_call_json("org.example.budget", "GET", "/state", NULL, &status, why, sizeof(why));
            ok += doc && status == 200;
            free(doc);
        }
        doc = extpkg_call_json("org.example.budget", "GET", "/state", NULL, &status, why, sizeof(why));
        CHECK(ok == (int)EXTPKG_PAGE_BURST && !doc && status == 429, "after 100 s quiet: %d answered, then %d", ok, status);
        free(doc);
        clock_s = was;
    }
    {
        /* A call the host fails (it could not be run: exit 127) gives its slots back: more
         * failures than there are slots, and a page's call still runs. */
        int failed = 0;
        host_says("exit 127");
        for (int i = 0; i < EXTPKG_PAGE_INFLIGHT + 2; i++) {
            doc = extpkg_call_json("org.example.failing", "GET", "/state", NULL, &status, why, sizeof(why));
            failed += !doc && status == 502;
            free(doc);
        }
        host_says("echo '{\"ok\": true, \"id\": \"x\", \"status\": 200, \"body\": {}}'");
        doc = extpkg_call_json("org.example.afterfail", "GET", "/state", NULL, &status, why, sizeof(why));
        CHECK(failed == EXTPKG_PAGE_INFLIGHT + 2 && doc && status == 200,
              "calls the host failed give their slots back: %d of %d failed as 502, then %d %s", failed,
              EXTPKG_PAGE_INFLIGHT + 2, status, doc ? "" : why);
        free(doc);
    }
    {
        /* The table of packages (EXTPKG_PAGE_IDS). A long quiet leaves every entry free for
         * another package. One package's call is held in flight with its budget whole again;
         * the others have spent from theirs. A new package then finds no entry it may take
         * (the busy one is not taken, nor any other package's): 503, the host not run. Once
         * the held call ends and the clock moves on, it is admitted. */
        char count[320], release[320], body[1400], id[40];
        double was = clock_s;
        snprintf(count, sizeof(count), "%s/table.count", dir);
        snprintf(release, sizeof(release), "%s/table.release", dir);
        unlink(count);
        unlink(release);
        snprintf(body, sizeof(body),
                 "if [ \"$2\" = org.example.fill0 ]; then echo run >> %s\n"
                 "  i=0; while [ ! -f %s ] && [ $i -lt 2000 ]; do sleep 0.01; i=$((i+1)); done; fi\n"
                 "echo '{\"ok\": true, \"id\": \"x\", \"status\": 200, \"body\": {}}'",
                 count, release);
        host_says(body);
        clock_s += 100.0;
        page_call_t held = { "org.example.fill0", 0, NULL };
        pthread_t th;
        pthread_create(&th, NULL, page_call, &held);
        int up = wait_lines(count, 1), filled = 0;
        for (int round = 0; round < 2; round++) {
            if (round)
                clock_s += 2.0;             /* every budget whole again, the held one's too */
            for (int i = 1; i < EXTPKG_PAGE_IDS; i++) {
                snprintf(id, sizeof(id), "org.example.fill%d", i);
                doc = extpkg_call_json(id, "GET", "/state", NULL, &status, why, sizeof(why));
                filled += doc && status == 200;
                free(doc);
            }
        }
        unlink(args_file);
        doc = extpkg_call_json("org.example.newcomer", "GET", "/state", NULL, &status, why, sizeof(why));
        CHECK(up && filled == 2 * (EXTPKG_PAGE_IDS - 1) && !doc && status == 503 && !ran()[0],
              "a new package with the table full: %d of %d filled, then %d, ran [%s]", filled,
              2 * (EXTPKG_PAGE_IDS - 1), status, ran());
        free(doc);
        write_file(release, "", 0644);
        pthread_join(th, NULL);
        free(held.doc);
        clock_s += 2.0;
        doc = extpkg_call_json("org.example.newcomer", "GET", "/state", NULL, &status, why, sizeof(why));
        CHECK(doc && status == 200, "a new package once an entry is free: %d %s", status, doc ? "" : why);
        free(doc);
        unlink(count);
        unlink(release);
        clock_s = was;
    }

    /* A destination the operator names: exactly the host's command, the
     * form held before it runs, the host's refusal in its words. */
    host_says("echo '{\"ok\": true, \"id\": \"org.example.notify\", \"destinations\": [\"plug.lan:80\"]}'");
    CHECK(extpkg_dest("org.example.notify", "add", "plug.lan:80", &status, why, sizeof(why)) == 0 && status == 200
          && !strcmp(ran(), "dest\norg.example.notify\nadd\nplug.lan:80\n"), "a destination added: %d %s, ran [%s]", status,
          why, ran());
    CHECK(extpkg_dest("org.example.notify", "remove", "[2001:db8::7]:1883", &status, why, sizeof(why)) == 0
          && !strcmp(ran(), "dest\norg.example.notify\nremove\n[2001:db8::7]:1883\n"), "a destination removed, ran [%s]", ran());
    static const struct { const char *id, *action, *dest; } bad_dests[] = {
        { "org.example;x", "add", "plug.lan:80" }, { "org.example.notify", "move", "plug.lan:80" },
        { "org.example.notify", "add", NULL }, { "org.example.notify", "add", "plug.lan:80 --root" },
    };
    for (size_t i = 0; i < sizeof(bad_dests) / sizeof(bad_dests[0]); i++) {
        host_says("echo '{\"ok\": true}'");
        CHECK(extpkg_dest(bad_dests[i].id, bad_dests[i].action, bad_dests[i].dest, &status, why, sizeof(why)) != 0
              && status == 400 && why[0] && !ran()[0], "destination %zu out of form: %d %s, ran [%s]", i, status, why, ran());
    }
    host_says("echo '{\"ok\": false, \"error\": \"127.0.0.1 is this machine: no package reaches the machine\"}'; exit 1");
    CHECK(extpkg_dest("org.example.notify", "add", "127.0.0.1:80", &status, why, sizeof(why)) != 0 && status == 409,
          "the host's refusal: %d %s", status, why);
    host_says("echo 'Segmentation fault'; exit 139");
    CHECK(extpkg_dest("org.example.notify", "add", "plug.lan:80", &status, why, sizeof(why)) != 0 && status == 502,
          "a host that gives no JSON: %d", status);

    /* The catalog. A stand-in for curl records its arguments, and writes
     * the -o file from curl.body, or fails in curl's words from curl.fail. */
    char curl[300], curl_args[300], curl_body[300], curl_fail[300], idx_stage[340], text[2048], cscript[4096];
    snprintf(curl, sizeof(curl), "%s/curl", dir);
    snprintf(curl_args, sizeof(curl_args), "%s/curl.args", dir);
    snprintf(curl_body, sizeof(curl_body), "%s/curl.body", dir);
    snprintf(curl_fail, sizeof(curl_fail), "%s/curl.fail", dir);
    snprintf(idx_stage, sizeof(idx_stage), "%s/ext-index.ffi", dir);
    snprintf(cscript, sizeof(cscript),
             "#!/bin/sh\nfor a in \"$@\"; do echo \"$a\"; done > %s\nout=; prev=\n"
             "for a in \"$@\"; do [ \"$prev\" = -o ] && out=\"$a\"; prev=\"$a\"; done\n"
             "if [ -f %s ]; then cat %s >&2; exit 22; fi\ncp %s \"$out\"\n", curl_args, curl_fail, curl_fail, curl_body);
    write_file(curl, cscript, 0755);
    setenv("FORGECTRL_CURL", curl, 1);
    setenv("FORGECTRL_EXT_INDEX_URL", "https://example.org/index.ffi", 1);
#define CURL_RAN() ({ static char t[1024]; FILE *f = fopen(curl_args, "r"); size_t n = f ? fread(t, 1, sizeof(t) - 1, f) : 0; \
    if (f) fclose(f); t[n] = 0; t; })

    host_says("echo '{\"ok\": true, \"index\": null}'");
    doc = extpkg_catalog_json(&status, why, sizeof(why));
    j = doc ? json_loads(doc, 0, NULL) : NULL;
    CHECK(j && status == 200 && json_is_null(json_object_get(j, "index")) && !json_object_get(j, "ok") &&
          !strcmp(json_string_value(json_object_get(j, "url")), "https://example.org/index.ffi") && !strcmp(ran(), "index\n"),
          "no index kept: %s, ran [%s]", doc ? doc : why, ran());
    json_decref(j);
    free(doc);

    /* The fetch: curl, https alone and bounded, into the file beside the
     * staged package, which the host verifies and which is not kept. */
    write_file(curl_body, "an index", 0644);
    snprintf(cscript, sizeof(cscript), "[ \"$1\" = index-verify ] && [ \"$(cat \"$2\")\" = 'an index' ] && "
             "echo '{\"ok\": true, \"version\": \"2026.9.23\", \"packages\": 2}' && exit 0\n"
             "echo '{\"ok\": false, \"error\": \"not what was fetched\"}'; exit 1");
    host_says(cscript);
    int n = -1;
    char version[40];
    int rc = extpkg_catalog_refresh(&n, version, sizeof(version), &status, why, sizeof(why));
    snprintf(want_any, sizeof(want_any), "-fsS\n-L\n--proto\n=https\n--proto-redir\n=https\n--max-redirs\n5\n--max-time\n30\n"
             "--max-filesize\n2097152\n-o\n%s\nhttps://example.org/index.ffi\n", idx_stage);
    CHECK(rc == 0 && status == 200 && n == 2 && !strcmp(version, "2026.9.23"), "the catalog fetched and kept: %d %s", status, why);
    CHECK(!strcmp(CURL_RAN(), want_any), "curl ran with [%s]", CURL_RAN());
    snprintf(want_any, sizeof(want_any), "index-verify\n%s\n", idx_stage);
    CHECK(!strcmp(ran(), want_any) && access(idx_stage, F_OK) != 0, "the host verified the fetched file, and it is gone: [%s]",
          ran());

    write_file(curl_fail, "curl: (22) The requested URL returned error: 404", 0644);
    host_says("echo '{\"ok\": true}'");
    rc = extpkg_catalog_refresh(&n, version, sizeof(version), &status, why, sizeof(why));
    CHECK(rc != 0 && status == 502 && strstr(why, "404") && !ran()[0] &&
          access(idx_stage, F_OK) != 0, "a fetch that fails: %d %s, ran [%s]", status, why, ran());
    unlink(curl_fail);
    host_says("echo '{\"ok\": false, \"error\": \"the index is not signed with the OpenGlow extension key\"}'; exit 1");
    rc = extpkg_catalog_refresh(&n, version, sizeof(version), &status, why, sizeof(why));
    CHECK(rc != 0 && status == 409 && access(idx_stage, F_OK) != 0,
          "an index the host refuses: %d %s", status, why);

    /* A listed package: where it is and what it is are the kept index's. */
    static const char body[] = "the package's bytes";
    unsigned char dg[SHA256_LEN];
    char hex[2 * SHA256_LEN + 1];
    sha256(body, strlen(body), dg);
    sha256_hex(dg, SHA256_LEN, hex);
    write_file(curl_body, body, 0644);
/* The kept index as the host reads it out: each listed version judged, and
 * the one it offers - 1.1.0, where 1.2.0 needs newer firmware - and a
 * package with no version this firmware runs. */
#define HOST_INDEX(url, sha, size, pid, pver) do { \
    snprintf(text, sizeof(text), "{\"ok\": true, \"index\": {\"version\": \"1\", \"packages\": [{\"id\": \"org.example.other\"}, " \
             "{\"id\": \"org.example.listed\", \"offer\": \"1.1.0\", \"versions\": [{\"version\": \"1.2.0\", " \
             "\"url\": \"https://example.org/newer.ffx\", \"sha256\": \"%s\", \"size\": 5, \"usable\": false}, " \
             "{\"version\": \"1.1.0\", \"url\": \"%s\", \"sha256\": \"%s\", \"size\": %d, \"usable\": true}]}, " \
             "{\"id\": \"org.example.later\", \"offer\": null, \"why\": \"org.example.later 2.0.0 needs firmware 0.0.9 or newer\", " \
             "\"versions\": [{\"version\": \"2.0.0\", \"url\": \"https://example.org/later.ffx\", \"sha256\": \"%s\", " \
             "\"size\": 5, \"usable\": false}]}]}}", sha, url, sha, (int)(size), sha); \
    snprintf(cscript, sizeof(cscript), "if [ \"$1\" = index ]; then echo '%s'; exit 0; fi\n" \
             "echo '{\"ok\": true, \"tier\": \"community\", \"endorsed\": true, \"digest\": \"" DIG "\", " \
             "\"package\": {\"id\": \"%s\", \"version\": \"%s\"}}'", \
             text, pid, pver); \
    host_says(cscript); unlink(curl_args); extpkg_stage_discard(); } while (0)

    HOST_INDEX("https://example.org/listed.ffx", hex, strlen(body), "org.example.listed", "1.1.0");
    doc = extpkg_catalog_get("org.example.listed", &status, why, sizeof(why));
    j = doc ? json_loads(doc, 0, NULL) : NULL;
    CHECK(j && status == 200 && !strcmp(json_string_value(json_object_get(j, "consent")), "typed") &&
          json_is_true(json_object_get(j, "catalog")), "a listed package staged: %s", doc ? doc : why);
    json_decref(j);
    free(doc);
    snprintf(want_any, sizeof(want_any), "-fsS\n-L\n--proto\n=https\n--proto-redir\n=https\n--max-redirs\n5\n--max-time\n240\n"
             "--max-filesize\n%d\n-o\n%s\nhttps://example.org/listed.ffx\n", (int)strlen(body), stage);
    CHECK(!strcmp(CURL_RAN(), want_any), "curl for the package, bounded to its size: [%s]", CURL_RAN());
    snprintf(want_any, sizeof(want_any), "inspect\n%s\n", stage);
    CHECK(!strcmp(ran(), want_any) && access(stage, F_OK) == 0, "the host inspected the staged file, which stays: [%s]", ran());
    host_says("if [ \"$1\" = inspect ]; then echo '{\"ok\": true, \"tier\": \"community\", \"endorsed\": true, \"digest\": \""
              DIG "\"}'; exit 0; fi\n"
              "echo '{\"ok\": true}'");
    CHECK(extpkg_install(NULL, NULL, DIG, 1, NULL, 0, &status, why, sizeof(why)) != 0 && status == 400 && strstr(why, EXTPKG_PHRASE),
          "its install takes the phrase: %d %s", status, why);
    extpkg_stage_discard();

    static const struct { const char *what, *url; int sha_ok, size_delta; const char *pid, *pver; int status, curl; } gets[] = {
        { "bytes that are not the listed ones", "https://example.org/listed.ffx", 0, 0, "org.example.listed", "1.1.0", 409, 1 },
        { "bytes of another size", "https://example.org/listed.ffx", 1, 1, "org.example.listed", "1.1.0", 409, 1 },
        { "an archive of another package", "https://example.org/listed.ffx", 1, 0, "org.example.other", "1.1.0", 409, 1 },
        { "an archive of another version", "https://example.org/listed.ffx", 1, 0, "org.example.listed", "1.2.0", 409, 1 },
        { "an entry to fetch over http", "http://example.org/listed.ffx", 1, 0, "org.example.listed", "1.1.0", 502, 0 },
    };
    for (size_t k = 0; k < sizeof(gets) / sizeof(gets[0]); k++) {
        HOST_INDEX(gets[k].url, gets[k].sha_ok ? hex : "0000000000000000000000000000000000000000000000000000000000000000",
                   strlen(body) + gets[k].size_delta, gets[k].pid, gets[k].pver);
        doc = extpkg_catalog_get("org.example.listed", &status, why, sizeof(why));
        CHECK(!doc && status == gets[k].status && access(stage, F_OK) != 0 &&
              (access(curl_args, F_OK) == 0) == gets[k].curl, "%s: %d %s, curl %s", gets[k].what, status, why,
              access(curl_args, F_OK) == 0 ? "ran" : "did not run");
        free(doc);
    }
    HOST_INDEX("https://example.org/listed.ffx", hex, strlen(body), "org.example.listed", "1.1.0");
    write_file(curl_fail, "curl: (6) Could not resolve host: example.org", 0644);
    doc = extpkg_catalog_get("org.example.listed", &status, why, sizeof(why));
    CHECK(!doc && status == 502 && access(stage, F_OK) != 0, "a fetch that fails: %d %s", status, why);
    free(doc);
    unlink(curl_fail);
    unlink(curl_args);
    doc = extpkg_catalog_get("org.example.unlisted", &status, why, sizeof(why));
    CHECK(!doc && status == 404 && access(curl_args, F_OK) != 0, "an id it does not list: %d %s",
          status, why);
    free(doc);
    doc = extpkg_catalog_get("org.example.later", &status, why, sizeof(why));
    CHECK(!doc && status == 409 && access(curl_args, F_OK) != 0,
          "a package with no version this firmware runs, and nothing fetched: %d %s", status, why);
    free(doc);
    doc = extpkg_catalog_get("org.example;reboot", &status, why, sizeof(why));
    CHECK(!doc && status == 400, "an id that is none: %d", status);
    free(doc);
    host_says("echo '{\"ok\": true, \"index\": null}'");
    doc = extpkg_catalog_get("org.example.listed", &status, why, sizeof(why));
    CHECK(!doc && status == 409 && access(curl_args, F_OK) != 0, "no index kept: %d %s", status, why);
    free(doc);

    char cmd[340];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    if (system(cmd) != 0)
        fails++;
    printf(fails ? "extpkg_test: %d FAILED\n" : "extpkg_test: all passed\n", fails);
    return fails ? 1 : 0;
}
