#!/bin/sh
# host_ext.sh - the package routes, the upload sink, and a package's
# check, on a host
# Copyright 2026 514 LLC d/b/a OpenGlow
# Written by Scott Wiederhold
# SPDX-License-Identifier: MIT
#
# Starts the built forgectrl with its machine paths in a temporary
# directory, as host_routes.sh does (the switch word, the sysfs tree, the
# pulse device a plain file), with FORGECTRL_FORGEEXT a stand-in for the
# extension host, FORGECTRL_EXT_STATUS the host's status file, and
# FORGECTRL_EXT_STAGE the staging file under the same directory. The
# stand-in is tests/host_ext_forgeext.c, compiled here: started as run
# before the daemon, it is a host that is alive (its status file names its
# own pid, /proc/<pid>/exe is FORGECTRL_FORGEEXT, its command line "run"); run as any other
# command, it records its arguments and answers for one package,
# org.example.hostext, with a wizard check. The record seeded accepts the
# advisories and leaves the gate closed, so no controller starts. One
# case each:
#
#   an upload without the token: 403, and no staging file
#   an upload while cnc/state reads running: 409, not idle, no staging
#     file, and the stand-in never run
#   bytes the stand-in refuses: 400 in its words, and the staging file
#     gone
#   an upload refused at its first chunk beside a staged package: the
#     package left as it was
#   bytes it takes: 200, tier unverified, consent button, and the staging
#     file holds those bytes; the discard: 200, and the file gone
#   an upload paused part way holds the staging file: with the daemon's
#     wall clock an hour ahead (a preloaded clock stand-in) and no new
#     chunk, a second upload beside it is still 409; the paused upload
#     then ends 200 with its own bytes staged, and the discard takes them
#   an install with nothing staged: 409, and the words name it
#   a key with the token: 409, the button named, and no key written
#   GET /ext/status and POST /ext/package without the token: 403, and the
#     host not run
#   GET /ext/status: the package as the host lists it, and the host
#     running with the stand-in's pid
#   enable through POST /ext/package run as the host's command; an action
#     outside the list and an id that is none: 400, the host not run; a
#     package that is not installed: 409 in the host's words
#   the package's check: listed on GET /wiz, run to its prompt with the
#     machine lease free, answered yes, ended with its summary, listed
#     done; the setup record's wizards and the gate as they were; a second
#     run aborted; a check of a package that is not installed: 404
#   one session drives a check, another follows: with a temporary
#     account and two logins, the run session A starts is owned and A's,
#     owned and not B's, and the token's with no session; B's abort is
#     409 and the run goes on; B's takeover makes it B's and not A's, and
#     B's abort ends it aborted; both log out
#   a change of owner with no package installed and two keys the last
#     owner added (the reset the button's hold leaves, users.reset): GET
#     /wiz offers the keys (none of the packages); an account refused
#     (400) with wipe_keys=1 removes nothing; the account made with the
#     key choice unticked keeps both and runs no key-remove; on the next
#     reset, made with wipe_keys=1, the host is asked for its keys and to
#     remove each by name, and for nothing else (no wipe), and both are
#     gone; outside a reset, a logged-in account change with wipe_keys=1
#     removes nothing; and on a reset with a package, a wipe that fails
#     (the stand-in has none) takes the keys alone, and says both
#
# No package is installed and no key is added: each takes the machine's
# button, which a host does not have. Nothing posts confirm=1, a reboot,
# or /system/ssh. The daemon runs on the image's ulfius
# (tests/ulfius_image.sh). Needs a C compiler (cc). Runs unprivileged;
# build.yml runs it:
#
#   sh tests/host_ext.sh <build-dir> <ulfius-lib-dir>

# as root the daemon would write the paths it has no override for (its
# markers under /run)
[ "$(id -u)" != 0 ] || { echo "host_ext.sh runs unprivileged"; exit 2; }
BUILD=$(cd "${1:?build dir}" && pwd) || exit 2
ULIB=$(cd "${2:?ulfius lib dir}" && pwd) || exit 2
HERE=$(cd "$(dirname "$0")" && pwd) || exit 2
HTTP_PORT=18100
TLS_PORT=18463
URL=http://127.0.0.1:$HTTP_PORT
T=$(mktemp -d)
SYS=$T/sys
STAGE=$T/tmp/ext-upload.ffx
RAN=$T/forgeext.ran
HOST_STATUS=$T/run/ext-host.status
REC=$T/data/setup.json
PKG=org.example.hostext
PID=
HPID=
cleanup() {
    if [ -n "$PID" ]; then kill -9 $PID 2>/dev/null; wait $PID 2>/dev/null; fi
    if [ -n "$HPID" ]; then kill $HPID 2>/dev/null; wait $HPID 2>/dev/null; fi
    rm -rf "$T"
}
trap 'rc=$?; cleanup; exit $rc' EXIT

fails=0
ok() { echo "  ok: $1"; }
bad() { echo "  FAIL: $1"; fails=$((fails + 1)); }
expect() { if [ "$2" = "$1" ]; then ok "$3"; else bad "$3 (got '$2', want '$1')"; fi; }
fatal() { echo "FAIL: $1"; echo "--- the daemon's output"; tail -60 "$T/out" 2>/dev/null; exit 1; }
# running, and not a zombie waiting to be reaped
alive() { s=$(cut -d' ' -f3 /proc/$1/stat 2>/dev/null); [ -n "$s" ] && [ "$s" != Z ]; }
# until <tries of 0.2 s> <command...>
until_ok() { n=$1; shift; while ! "$@"; do n=$((n - 1)); [ $n -gt 0 ] || return 1; sleep 0.2; done; }
# jget <json file> <python expression over d>: the value (JSON unless a string)
jget() {
    python3 -c 'import json, sys
d = json.load(open(sys.argv[1]))
v = eval(sys.argv[2])
print(v if isinstance(v, str) else json.dumps(v, sort_keys=True))' "$1" "$2"
}
# post <path> <token or -> [curl args]: the status; the body is in $T/body
post() {
    p=$1; tok=$2; shift 2
    if [ "$tok" = - ]; then
        curl -s -o "$T/body" -w '%{http_code}' -X POST "$@" "$URL$p"
    else
        curl -s -o "$T/body" -w '%{http_code}' -X POST -H "X-ForgeFIRM-Token: $tok" "$@" "$URL$p"
    fi
}
# get <path> <token or -> [curl args]: the status; the body is in $T/body
get() {
    p=$1; tok=$2; shift 2
    if [ "$tok" = - ]; then
        curl -s -o "$T/body" -w '%{http_code}' "$@" "$URL$p"
    else
        curl -s -o "$T/body" -w '%{http_code}' -H "X-ForgeFIRM-Token: $tok" "$@" "$URL$p"
    fi
}
# upload <token or -> <file>: the archive as the panel's form sends it
upload() { post /ext/upload "$1" -F "file=@$2;filename=package.ffx"; }
runs() { [ -f "$RAN" ] && wc -l < "$RAN" || echo 0; }
# the runner's state, in $T/dark.json
dark() { curl -s -o "$T/dark.json" "$URL/wiz/dark"; }
at_prompt() { dark && [ "$(jget "$T/dark.json" '(d.get("prompt") or {}).get("id") or ""')" = ready ]; }
ended() { dark && [ "$(jget "$T/dark.json" 'd.get("running")')" = false ]; }
# the check's entry in GET /wiz, as JSON
listed() { curl -s -o "$T/wiz.json" "$URL/wiz" && jget "$T/wiz.json" \
    'next((e for e in d.get("extensions") or [] if e.get("id") == "pkg:'$PKG'"), None)'; }
# the setup record's wizards, sorted, one line
record_wizards() { jget "$REC" '" ".join(sorted((d.get("wizards") or {}).keys()))'; }

start_daemon() {
    env LD_LIBRARY_PATH="$ULIB" FORGECTRL_HOST_TEST=1 \
        LD_PRELOAD="$T/wallshim.so" WALLSHIFT_FILE="$T/wallshift" \
        FORGECTRL_DATA_DIR="$T/data" FORGECTRL_CONF="$T/data/forgefirm.conf" \
        FFLOG_CONF="$T/data/forgefirm.conf" FFLOG_SOCK="$T/no-log" FFLOG_STDERR=1 \
        GF_RUN_DIR="$T/run" GF_SYSFS_ROOT="$SYS/" GF_SWITCH_DEV="$T/no-switches" \
        GF_SWITCH_WORD_FILE="$T/switches" GF_PULSE_DEV="$T/pulse" \
        FORGECTRL_GRBL_BIN="$T/no-controller" FORGECTRL_CLOUD_BIN="$T/no-controller" \
        FORGECTRL_FORGEEXT="$T/bin/forgeext" FORGECTRL_EXT_STATUS="$HOST_STATUS" \
        FORGECTRL_EXT_STAGE="$STAGE" \
        FORGECTRL_PORT=$HTTP_PORT FORGECTRL_TLS_PORT=$TLS_PORT \
        "$BUILD/forgectrl" >> "$T/out" 2>&1 &
    PID=$!
    curl -s -o /dev/null --retry 30 --retry-connrefused --retry-delay 1 "$URL/status" \
        || fatal "the daemon did not answer"
}
stop_daemon() {
    kill $PID
    until_ok 75 eval '! alive $PID' || fatal "the daemon did not stop in 15 s"
    wait $PID
    PID=
}

# The machine, as host_routes.sh builds it, and the extension host's
# stand-in, compiled.
mkdir -p "$T/data" "$T/run" "$T/bin" "$T/keys" "$SYS/cnc" "$SYS/thermal" "$SYS/head"
echo idle > "$SYS/cnc/state"
for a in cnc/stop cnc/laser_latch cnc/laser_latch_cooling cnc/enable cnc/disable cnc/halt cnc/streaming \
         head/air_assist_pwm head/safe thermal/exhaust_pwm thermal/intake_pwm thermal/tec_on thermal/water_pump_on; do
    : > "$SYS/$a"
done
echo 8 > "$T/switches"
: > "$T/pulse"
echo "cool_intake_fans = 1" > "$T/data/forgefirm.conf"
command -v cc > /dev/null || fatal "no C compiler (cc): the host's stand-in is compiled here"
cc -O2 -DRAN_FILE="\"$RAN\"" -DKEY_DIR="\"$T/keys\"" -DINSTALL_SLOW="\"$T/install.slow\"" -DNO_PKGS="\"$T/nopkgs\"" \
    -o "$T/bin/forgeext" "$HERE/host_ext_forgeext.c" \
    || fatal "the host's stand-in did not compile"
# The clock stand-in: the daemon's reading of the wall clock (time() and
# CLOCK_REALTIME) runs ahead by the seconds the file WALLSHIFT_FILE names
# holds, while it exists. The kernel's clocks are not touched.
cat > "$T/wallshim.c" <<'EOF'
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static long shift(void)
{
    const char *f = getenv("WALLSHIFT_FILE");
    int fd = f ? open(f, O_RDONLY | O_CLOEXEC) : -1;
    if (fd < 0)
        return 0;
    char b[32];
    ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0)
        return 0;
    b[n] = 0;
    return strtol(b, NULL, 10);
}

int clock_gettime(clockid_t clk, struct timespec *ts)
{
    static int (*real)(clockid_t, struct timespec *);
    if (!real)
        real = (int (*)(clockid_t, struct timespec *))dlsym(RTLD_NEXT, "clock_gettime");
    int rc = real(clk, ts);
    if (rc == 0 && clk == CLOCK_REALTIME)
        ts->tv_sec += shift();
    return rc;
}

time_t time(time_t *t)
{
    static time_t (*real)(time_t *);
    if (!real)
        real = (time_t (*)(time_t *))dlsym(RTLD_NEXT, "time");
    time_t now = real(NULL) + shift();
    if (t)
        *t = now;
    return now;
}
EOF
cc -shared -fPIC -O2 -o "$T/wallshim.so" "$T/wallshim.c" -ldl || fatal "the clock stand-in did not build"
printf 'these bytes are refuse to the host\n' > "$T/refused.ffx"
i=0
while [ $i -lt 200 ]; do echo "line $i of an archive the stand-in takes"; i=$((i + 1)); done > "$T/taken.ffx"

# The host that is alive, before the daemon.
FORGECTRL_EXT_STATUS="$HOST_STATUS" "$T/bin/forgeext" run &
HPID=$!
until_ok 50 test -s "$HOST_STATUS" || fatal "the stand-in host wrote no status file"

# A first start reads the documents' hashes and the required steps; the
# record seeded accepts the advisories and records every step but the
# last, so the gate stays closed.
start_daemon
curl -s -o "$T/wiz0.json" "$URL/wiz" || fatal "GET /wiz failed"
stop_daemon
python3 - "$T/wiz0.json" "$REC" <<'EOF' || fatal "the setup record was not written"
import json, sys, time
st = json.load(open(sys.argv[1]))
ts = time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())
version = {w['id']: w['version'] for w in st['wizards']}
rec = {
    'schema': 1, 'created': ts,
    'advisories': {d['id']: {'hash': d['hash'], 'accepted': ts, 'method': d['consent']}
                   for d in st['documents']},
    'acceptance': {'pressed_at': ts},
    'wizards': {i: {'version': version[i], 'completed': ts, 'result': {}, 'applied': {}}
                for i in st['missing'][:-1]},
    'flags': {},
}
json.dump(rec, open(sys.argv[2], 'w'), indent=2)
EOF
start_daemon
until_ok 50 test -s "$T/data/panel.token" || fatal "no panel token was written"
TOKEN=$(cat "$T/data/panel.token")

echo "== the upload sink"
expect 403 "$(upload - "$T/taken.ffx")" "an upload without the token is 403"
[ ! -e "$STAGE" ] && ok "and nothing is staged" || bad "an upload without the token staged a file"

echo running > "$SYS/cnc/state"
n=$(runs)
expect 409 "$(upload "$TOKEN" "$T/taken.ffx")" "an upload while the machine runs is 409"
grep -q 'not idle' "$T/body" && ok "and says not idle" || bad "the body is $(cat "$T/body")"
[ ! -e "$STAGE" ] && ok "nothing is staged" || bad "an upload while the machine runs staged a file"
expect "$n" "$(runs)" "the stand-in host was not run"
echo idle > "$SYS/cnc/state"

expect 400 "$(upload "$TOKEN" "$T/refused.ffx")" "bytes the host refuses are 400"
grep -qF 'the stand-in host will not take these bytes' "$T/body" && ok "in the host's words" \
    || bad "the body is $(cat "$T/body")"
[ ! -e "$STAGE" ] && ok "and the staging file is gone" || bad "the refused bytes are still staged"

expect 200 "$(upload "$TOKEN" "$T/taken.ffx")" "bytes the host takes are 200"
expect 'unverified|button' "$(jget "$T/body" '"%s|%s" % (d.get("tier"), d.get("consent"))')" \
    "tier unverified, consent button"
cmp -s "$T/taken.ffx" "$STAGE" && ok "the staging file holds those bytes" \
    || bad "the staging file does not hold the bytes sent"
# An upload refused at its first chunk opened nothing: the package staged
# before it is not its to discard.
echo running > "$SYS/cnc/state"
expect 409 "$(upload "$TOKEN" "$T/refused.ffx")" "an upload while the machine runs, a package staged: 409"
cmp -s "$T/taken.ffx" "$STAGE" && ok "and the package staged before it is left as it was" \
    || bad "the refused upload removed the staged package"
echo idle > "$SYS/cnc/state"
expect 200 "$(post /ext/upload/discard "$TOKEN")" "the discard is 200"
[ ! -e "$STAGE" ] && ok "the discard leaves no staging file" || bad "the discarded upload is still staged"

# The minute of silence that holds a paused upload's staging file is on
# CLOCK_MONOTONIC: a step of the daemon's wall clock does not end it for
# a second upload. The paused upload sends its first quarter, then the
# rest once $T/go exists.
python3 -c 'import sys; sys.stdout.write("".join("line %d of a paused archive the stand-in takes\n" % i for i in range(5000)))' \
    > "$T/paused.ffx"
python3 - "$HTTP_PORT" "$TOKEN" "$T/paused.ffx" "$T/go" > "$T/paused.answer" 2>&1 <<'EOF' &
import os, socket, sys, time
port, token, path, go = int(sys.argv[1]), sys.argv[2], sys.argv[3], sys.argv[4]
data = open(path, 'rb').read()
bnd = b'----host-ext-paused'
pre = (b'--' + bnd + b'\r\nContent-Disposition: form-data; name="file"; filename="package.ffx"\r\n'
       b'Content-Type: application/octet-stream\r\n\r\n')
body = pre + data + b'\r\n--' + bnd + b'--\r\n'
head = (b'POST /ext/upload HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nX-ForgeFIRM-Token: %s\r\n'
        b'Content-Type: multipart/form-data; boundary=%s\r\nContent-Length: %d\r\nConnection: close\r\n\r\n'
        % (port, token.encode(), bnd, len(body)))
s = socket.create_connection(('127.0.0.1', port))
s.settimeout(60)
split = len(pre) + len(data) // 4
s.sendall(head + body[:split])
t0 = time.time()
while not os.path.exists(go) and time.time() - t0 < 120:
    time.sleep(0.1)
s.sendall(body[split:])
resp = b''
try:
    while True:
        c = s.recv(65536)
        if not c:
            break
        resp += c
except socket.timeout:
    pass
sys.stdout.write(resp.decode('latin-1'))
EOF
UPID=$!
until_ok 50 test -s "$STAGE" && ok "a paused upload's first part is staged" || bad "nothing of the paused upload was staged"
expect 409 "$(upload "$TOKEN" "$T/taken.ffx")" "a second upload beside it is 409"
echo 3600 > "$T/wallshift"
expect 409 "$(upload "$TOKEN" "$T/taken.ffx")" "with the wall clock an hour ahead and no new chunk, a second upload is still 409"
rm -f "$T/wallshift"
touch "$T/go"
wait $UPID
expect 200 "$(awk 'NR == 1 { print $2 }' "$T/paused.answer")" "the paused upload then ends 200"
cmp -s "$T/paused.ffx" "$STAGE" && ok "with its own bytes staged" || bad "the staged file is not the paused upload's"
expect 200 "$(post /ext/upload/discard "$TOKEN")" "the discard is 200"

echo "== the install and a key"
expect 409 "$(post /ext/install "$TOKEN" -d digest=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef)" \
    "an install with nothing staged is 409"
grep -q 'staged' "$T/body" && ok "and says nothing is staged" || bad "the body is $(cat "$T/body")"
# The install takes the archive the dialog showed, and one install at a
# time: while it runs, an upload, a catalog fetch and a second install are
# refused. The stand-in inspects these bytes as official (no consent
# beyond the login) and its install lasts while install.slow stands.
printf 'an official package\n' > "$T/official.ffx"
# the payload digest the stand-in's inspect names (host_ext_forgeext.c DIGEST)
HDIG=abababababababababababababababababababababababababababababababab
expect 200 "$(upload "$TOKEN" "$T/official.ffx")" "an official package is staged"
n=$(runs)
expect 409 "$(post /ext/install "$TOKEN" -d sha256=0000000000000000000000000000000000000000000000000000000000000000)" \
    "an install naming another archive's SHA-256 is 409"
expect "$n" "$(runs)" "and the host was not asked to install"
: > "$T/install.slow"
curl -s -o "$T/install.body" -w '%{http_code}' -X POST -H "X-ForgeFIRM-Token: $TOKEN" -d "digest=$HDIG" \
    --data-urlencode "sha256=$(sha256sum "$T/official.ffx" | cut -d' ' -f1)" "$URL/ext/install" > "$T/install.code" &
IPID=$!
until_ok 50 grep -q '^install' "$RAN" || bad "the install did not reach the host"
expect 400 "$(upload "$TOKEN" "$T/taken.ffx")" "an upload while an install runs is refused"
grep -q 'being installed' "$T/body" && ok "and says a package is being installed" || bad "the body is $(cat "$T/body")"
expect 409 "$(post /ext/catalog/get "$TOKEN" -d id=$PKG)" "a catalog fetch while an install runs is 409"
expect 409 "$(post /ext/install "$TOKEN" -d "digest=$HDIG")" "a second install while one runs is 409"
grep -q 'being installed' "$T/body" && ok "in the words of the install that runs" || bad "the body is $(cat "$T/body")"
rm -f "$T/install.slow"
wait $IPID
expect 200 "$(cat "$T/install.code")" "the install that ran, named by the staged archive's SHA-256, is 200"
post /ext/upload/discard "$TOKEN" > /dev/null
expect 409 "$(post /ext/key "$TOKEN" -d name=maker --data-urlencode 'key=a public key the host never sees')" \
    "a key with the token is 409"
grep -q 'button' "$T/body" && ok "and names the button" || bad "the body is $(cat "$T/body")"
grep -q '^key-add' "$RAN" 2>/dev/null && bad "the stand-in host was run as key-add" || ok "the host was not asked to add it"
[ -z "$(ls -A "$T/keys")" ] && ok "and no key was written" || bad "a key was written: $(ls "$T/keys")"

echo "== the package routes"
n=$(runs)
expect 403 "$(get /ext/status -)" "GET /ext/status without the token is 403"
expect 403 "$(post /ext/package - -d id=$PKG -d action=disable)" "POST /ext/package without the token is 403"
expect "$n" "$(runs)" "the host was not run"
expect 200 "$(get /ext/status "$TOKEN")" "GET /ext/status with the token is 200"
expect "$PKG|community|true|advisory|[\"hold\"]|[\"wizard\"]|forgetest check|[\"wizard\"]" \
    "$(jget "$T/body" '(lambda p: "|".join(str(x) if isinstance(x, str) else json.dumps(x) for x in (p.get("id"), p.get("tier"), p.get("enabled"), p.get("hold"), p.get("grants"), p.get("effective"), (p.get("package") or {}).get("name"), (p.get("package") or {}).get("capabilities"))))((d.get("packages") or [{}])[0])')" \
    "the package as the host lists it"
expect "true|$HPID" "$(jget "$T/body" '"%s|%s" % (json.dumps(d["host"].get("running")), d["host"].get("pid"))')" \
    "the host running, with the stand-in's pid"
expect 200 "$(post /ext/package "$TOKEN" -d id=$PKG -d action=enable)" "enable of $PKG is 200"
grep -qx "enable $PKG" "$RAN" && ok "run as the host's enable $PKG" || bad "the host ran: $(tail -3 "$RAN")"
n=$(runs)
expect 400 "$(post /ext/package "$TOKEN" -d id=$PKG -d action=install)" "an action outside the list is 400"
expect 400 "$(post /ext/package "$TOKEN" --data-urlencode 'id=org.example;reboot' -d action=disable)" \
    "an id that is no package id is 400"
expect "$n" "$(runs)" "the host was not run"
expect 409 "$(post /ext/package "$TOKEN" -d id=org.example.nothere -d action=disable)" \
    "disable of a package that is not installed is 409"
grep -qF 'that package is not installed' "$T/body" && ok "in the host's words" || bad "the body is $(cat "$T/body")"

echo "== a package's check"
WID=pkg:$PKG
listed > /dev/null || fatal "GET /wiz failed"
GATE=$(jget "$T/wiz.json" 'd.get("gate")')
WIZARDS=$(record_wizards)
expect '{"done": false, "id": "'$WID'", "title": "forgetest check"}' "$(listed)" "GET /wiz lists the check, not done"
expect 200 "$(post /wiz/$WID/start "$TOKEN")" "POST /wiz/$WID/start is 200"
if until_ok 100 at_prompt; then
    ok "the run reaches the check's prompt"
else
    bad "no prompt: $(cat "$T/dark.json")"
fi
expect 'True|ready|50|confirm' "$(jget "$T/dark.json" '"%s|%s|%s|%s" % (any(l.endswith("the check begins") for l in d.get("log") or []), d.get("phase"), d.get("progress"), (d.get("prompt") or {}).get("kind"))')" \
    "GET /wiz/dark: the check's log line, phase, progress, and a confirm prompt"
get /status - > /dev/null
expect null "$(jget "$T/body" 'json.dumps(d["lease"]["holder"])')" "the machine lease has no holder at the prompt"
SEQ=$(jget "$T/dark.json" 'd["prompt"]["seq"]')
expect 200 "$(post /wiz/$WID/answer "$TOKEN" -d seq=$SEQ -d value=Yes)" "the answer Yes is 200"
until_ok 100 ended || bad "the run did not end: $(cat "$T/dark.json")"
expect '|ready' "$(jget "$T/dark.json" '"%s|%s" % (d.get("error") or "", (d.get("result") or {}).get("summary"))')" \
    "the run ends with no error and the check's summary"
grep "^wizard $PKG answer " "$RAN" | grep -qF '"answer":"yes"' && ok "the host was answered yes" \
    || bad "the host's answers: $(grep answer "$RAN")"
# the Setup page's list is built again at most every 10 s
listed_done() { [ "$(listed)" = '{"done": true, "id": "'$WID'", "title": "forgetest check"}' ]; }
until_ok 75 listed_done
expect '{"done": true, "id": "'$WID'", "title": "forgetest check"}' "$(listed)" "GET /wiz then lists the check done"
expect "$WIZARDS" "$(record_wizards)" "the setup record's wizards are as they were ($(echo $WIZARDS | wc -w) of them)"
case " $(record_wizards)" in *" pkg:"*) bad "the setup record holds a package's check" ;; *) ok "and none is a package's" ;; esac
expect "$GATE" "$(jget "$T/wiz.json" 'd.get("gate")')" "the gate is as it was ($GATE)"

expect 200 "$(post /wiz/$WID/start "$TOKEN")" "a second run is 200"
until_ok 100 at_prompt && ok "and reaches the prompt" || bad "no prompt: $(cat "$T/dark.json")"
expect 200 "$(post /wiz/$WID/abort "$TOKEN")" "POST /wiz/$WID/abort is 200"
until_ok 100 ended || bad "the run did not end: $(cat "$T/dark.json")"
expect aborted "$(jget "$T/dark.json" 'd.get("error")')" "the run ends aborted"
grep -qx "wizard $PKG abort" "$RAN" && ok "the host was told of the abort" || bad "the host ran: $(tail -3 "$RAN")"
expect 404 "$(post /wiz/pkg:org.forgetest.nothere/start "$TOKEN")" "a check of a package that is not installed is 404"

echo "== one session drives the check, another follows"
[ ! -e "$T/data/users" ] || fatal "the scratch tree has an account before the temporary one"
MNAME=forgetest
MPW=$(python3 -c 'import secrets; print(secrets.token_hex(8))')
expect 200 "$(post /wiz/account "$TOKEN" -d name=$MNAME -d password=$MPW)" "POST /wiz/account for a temporary account is 200"
# login: a new session's cookie, ffsid=<id>
login() {
    [ "$(curl -s -D "$T/head" -o "$T/body" -w '%{http_code}' -X POST -d name=$MNAME -d password=$MPW "$URL/login")" = 200 ] \
        && tr -d '\r' < "$T/head" | sed -n 's/^[Ss]et-[Cc]ookie: \(ffsid=[0-9a-f]*\).*/\1/p' | head -1
}
# as <cookie or -> <method> <path>: with the token, and a session's cookie; the status
as() {
    if [ "$1" = - ]; then
        curl -s -o "$T/body" -w '%{http_code}' -X "$2" -H "X-ForgeFIRM-Token: $TOKEN" "$URL$3"
    else
        curl -s -o "$T/body" -w '%{http_code}' -X "$2" -H "X-ForgeFIRM-Token: $TOKEN" -H "Cookie: $1" "$URL$3"
    fi
}
# sees <cookie or ->: owned|mine, as GET /wiz/dark tells that requester
sees() { as "$1" GET /wiz/dark > /dev/null && jget "$T/body" '"%s|%s" % (d.get("owned"), d.get("mine"))'; }
A=$(login)
B=$(login)
[ -n "$A" ] && [ -n "$B" ] && [ "$A" != "$B" ] && ok "two sessions logged in" || bad "no two sessions: '$A' '$B'"
expect 200 "$(as "$A" POST /wiz/$WID/start)" "session A's start is 200"
until_ok 100 at_prompt && ok "the run reaches its prompt" || bad "no prompt: $(cat "$T/dark.json")"
expect 'True|True' "$(sees "$A")" "GET /wiz/dark for A: owned, and mine"
expect 'True|False' "$(sees "$B")" "for B: owned, and not mine"
expect 'True' "$(sees - | cut -d'|' -f2)" "for the token with no cookie: mine"
expect 409 "$(as "$B" POST /wiz/$WID/abort)" "B's abort is 409"
dark
expect true "$(jget "$T/dark.json" 'd.get("running")')" "and the run is still going"
expect 200 "$(as "$B" POST /wiz/$WID/takeover)" "B's takeover is 200"
expect 'True|False' "$(sees "$B" | cut -d'|' -f2)|$(sees "$A" | cut -d'|' -f2)" "then B's, and not A's"
expect 200 "$(as "$B" POST /wiz/$WID/abort)" "B's abort is then 200"
until_ok 100 ended || bad "the run did not end: $(cat "$T/dark.json")"
expect 'aborted|false' "$(jget "$T/dark.json" '"%s|%s" % (d.get("error"), json.dumps(d.get("running")))')" \
    "the run ends aborted, and is not running"
for c in "$A" "$B"; do
    expect 200 "$(curl -s -o /dev/null -w '%{http_code}' -X POST -H "Cookie: $c" "$URL/logout")" "a session logs out"
done

echo "== a change of owner: the last owner's keys"
# The reset as the button's hold leaves it, read at the daemon's start; no
# package installed, and two keys the last owner added. The host lists
# only the owner's keys and removes only by name: the image's keys are
# none of its to name (forgeext's install_test proves key-remove refuses
# a path).
stop_daemon
: > "$T/nopkgs"
printf 'the last owner key one\n' > "$T/keys/maker.pub"
printf 'the last owner key two\n' > "$T/keys/friend.pub"
: > "$T/data/users.reset"
start_daemon
curl -s -o "$T/wiz.json" "$URL/wiz" || fatal "GET /wiz failed"
expect 'true|0|2' "$(jget "$T/wiz.json" '"%s|%s|%s" % (json.dumps(d["users"]["reset_pending"]), d["users"].get("extension_packages"), d["users"].get("extension_keys"))')" \
    "GET /wiz on the reset: no package, and the last owner's two keys to offer"
# removed_since <runs before>: the removals the host was asked for since
removed_since() { tail -n +$(($1 + 1)) "$RAN" | grep '^key-remove\|^wipe'; }
n=$(runs)
expect 400 "$(post /wiz/account "$TOKEN" -d name=$MNAME -d password=short -d wipe_keys=1)" \
    "an account refused (a short password) with wipe_keys=1 is 400"
expect 'friend.pub maker.pub' "$(ls "$T/keys" | sort | tr '\n' ' ' | sed 's/ $//')" "and the last owner's keys stay"
[ -z "$(removed_since $n)" ] && ok "the host was asked to remove nothing" || bad "the host was asked: $(removed_since $n)"
n=$(runs)
expect 200 "$(post /wiz/account "$TOKEN" -d name=$MNAME -d password=$MPW)" "the account made with the key choice unticked is 200"
expect 'friend.pub maker.pub' "$(ls "$T/keys" | sort | tr '\n' ' ' | sed 's/ $//')" "and the last owner's keys stay"
tail -n +$((n + 1)) "$RAN" | grep -q '^key-remove\|^wipe' && bad "the host was asked to remove: $(tail -n +$((n + 1)) "$RAN")" \
    || ok "the host was asked to remove nothing"
stop_daemon
: > "$T/data/users.reset"
start_daemon
n=$(runs)
expect 200 "$(post /wiz/account "$TOKEN" -d name=$MNAME -d password=$MPW -d wipe_keys=1)" \
    "on the next reset, the account made with wipe_keys=1 is 200"
expect 'true|2' "$(jget "$T/body" '"%s|%s" % (json.dumps((d.get("keys_removed") or {}).get("ok")), (d.get("keys_removed") or {}).get("keys"))')" \
    "it reports the two keys removed"
[ -z "$(ls -A "$T/keys")" ] && ok "and the last owner's keys are gone" || bad "keys stayed: $(ls "$T/keys")"
expect 'key-remove friend|key-remove maker' "$(tail -n +$((n + 1)) "$RAN" | grep -v '^keys$\|^list$' | sort | tr '\n' '|' | sed 's/|$//')" \
    "the host was asked for its keys and to remove each by name, and for nothing else"
# Outside a reset the keys are not the account step's: a logged-in owner
# who changes the account with wipe_keys=1 keeps them.
printf 'the owner key\n' > "$T/keys/mine.pub"
C=$(login)
n=$(runs)
expect 200 "$(curl -s -o "$T/body" -w '%{http_code}' -X POST -H "X-ForgeFIRM-Token: $TOKEN" -H "Cookie: $C" \
    -d name=$MNAME -d password=$MPW -d wipe_keys=1 "$URL/wiz/account")" \
    "with no reset, a logged-in account change with wipe_keys=1 is 200"
[ -e "$T/keys/mine.pub" ] && [ -z "$(removed_since $n)" ] && ok "and removes no key" \
    || bad "a key was removed outside a reset: $(removed_since $n)"
# A package wipe that fails (the stand-in answers no wipe) takes the
# last owner's keys alone, and the answer says both.
stop_daemon
rm -f "$T/nopkgs"
printf 'the last owner key one\n' > "$T/keys/maker.pub"
: > "$T/data/users.reset"
start_daemon
expect 200 "$(post /wiz/account "$TOKEN" -d name=$MNAME -d password=$MPW -d wipe_extensions=1)" \
    "on a reset with a package, the account made with wipe_extensions=1 is 200"
expect 'false|true|2' "$(jget "$T/body" '"%s|%s|%s" % (json.dumps((d.get("wiped") or {}).get("ok")), json.dumps((d.get("keys_removed") or {}).get("ok")), (d.get("keys_removed") or {}).get("keys"))')" \
    "the wipe fails, and the keys go alone: two removed"
[ -z "$(ls -A "$T/keys")" ] && ok "and the last owner's keys are gone" || bad "keys stayed: $(ls "$T/keys")"

stop_daemon
if [ $fails -eq 0 ]; then
    echo "PASS: host_ext"
else
    echo "FAIL: host_ext, $fails checks"
    echo "--- the daemon's output"
    tail -60 "$T/out"
    exit 1
fi
