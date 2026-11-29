/*
 * status.c - forgectrl: machine operational status
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * Gathers the machine's live operational state for the control panel:
 * motion state and position, fan tachometers, coolant temperatures,
 * pump/TEC, laser lockout, and the safety switches. Everything comes
 * from the kernel driver (sysfs + evdev) - the Grbl TCP socket is
 * never touched, because a connection there displaces the Grbl
 * sender's session.
 *
 * Position: the controller zeroes the kernel step counters when a
 * homing cycle completes and writes the home coordinates to
 * /run/grblhal.homed, so anchor + counters = machine position. Without
 * the anchor the position is counters-only - relative to wherever the
 * head was when counting started - and flagged unreferenced.
 */
#define _GNU_SOURCE
#include "status.h"
#include "coolant.h"
#include "super.h"
#include "cool.h"
#include "diag.h"
#include "lease.h"
#include "lens.h"
#include "settings.h"
#include "tray.h"
#include "paths.h"
#include "picsnap.h"
#include "switchdev.h"
#include "testhook.h"

#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* senderout_json(), set by main.c; the host tests leave it unset. */
int (*status_senderout_json)(char *buf, size_t len, int with_key);

/* Append into a fixed buffer, keeping the running offset within bounds
 * (snprintf returns the would-have-written length, so an unclamped
 * accumulator can underflow the next `size - off`). */
static void append(char *buf, size_t size, size_t *off, const char *fmt, ...)
{
    if (*off >= size)
        return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *off, size - *off, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    *off += (size_t)n;
    if (*off >= size)
        *off = size - 1;                /* truncated; keep off in range */
}

#define HOMED_ANCHOR   "/run/grblhal.homed"
/* The Glowforge web-service version summary that gfutilities'
 * firmware_check records: at gfcloud's service connect while
 * FACTORY_FIRMWARE.CHECK is on, and when the service sends an update_check
 * action (to gfcloud or to gfhome). It holds the latest factory firmware
 * the service advertises and the version this ForgeFIRM release was tested
 * against. Same path as FACTORY_FIRMWARE.STATUS_FILE in gfhome.conf. */
#define GF_LATEST_FILE "/data/forgefirm/gf-latest.json"

/* Kernel step counters -> millimeters (factory-derived constants: 0.15 mm
 * per full step X/Y at the live microstep mode; Z counts half-steps of
 * the lens screw, two per full step). */
#define XY_MM_PER_FULL_STEP 0.15
#define Z_MM_PER_FULL_STEP  (2.0 / LENS_STEPS_PER_MM)

/* A test hook for the switch device: GF_SWITCH_DEV lets a host
 * test point the reader at a path that is missing or is not an input
 * device, which is how the fail-closed contract of machine_lid_closed()
 * is proven without hardware; on a machine the device is the reader's
 * whatever the environment says. */
static const char *switch_dev(void)
{
    static const char *dev;
    if (!dev) {
        const char *d = ff_test_hook("GF_SWITCH_DEV");
        dev = d ? d : SWITCH_DEV;
    }
    return dev;
}

static int rd_attr(const char *attr, char *buf, size_t len)
{
    char path[128];
    snprintf(path, sizeof(path), "%s%s", ff_sysfs_root(), attr);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, buf, len - 1);
    close(fd);
    if (n < 0)
        return -1;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' '))
        n--;
    buf[n] = '\0';
    return 0;
}

static long rd_attr_long(const char *attr, long fallback)
{
    char buf[24];
    if (rd_attr(attr, buf, sizeof(buf)) || !buf[0])
        return fallback;
    return strtol(buf, NULL, 10);
}

/* A PIC attribute of one request's round (picsnap.h): the snapshot's when
 * it serves the round, else the attribute read, -1 when that fails. */
static long rd_pic(const picsnap_t *snap, const char *attr)
{
    long v;
    return picsnap_get(snap, attr, &v) ? v : rd_attr_long(attr, -1);
}

/* Factory coolant-thermistor conversion (10k B3380 NTC behind a 10k
 * divider and 1.3 gain, 10-bit ADC) - the curve recovered from the
 * factory firmware and verified against this machine's cloud coolant
 * setpoints and a thermometer. */
/* The air-assist ground shift on the coolant readings is the cooling
 * engine's to know (cool.c owns the fan); without the engine linked in, a
 * host test that reads status alone takes the raw counts. */
__attribute__((weak)) long cool_coolant_offset_counts(void)
{
    return 0;
}

double coolant_degc(long raw)
{
    return coolant_degc_counts((double)raw);
}

/* The same conversion for a fractional count (the sampler's means). */
double coolant_degc_counts(double raw)
{
    return coolant_c_of_counts(raw);
}

/* Tach period -> RPM. The air-assist tach reports a microsecond period
 * at 8 pulses/rev; the chassis fans report nanoseconds at 2 pulses/rev
 * (live-checked: idle air 3900 us -> ~1.9k RPM, intakes ~41 ms).
 * 0 = stalled/stopped. */
static long air_rpm(long period_us)
{
    return period_us > 0 ? (long)(60e6 / ((double)period_us * 8.0)) : 0;
}

static long fan_rpm(long period_ns)
{
    return period_ns > 0 ? (long)(60e9 / ((double)period_ns * 2.0)) : 0;
}

static int read_state_file(const char *name, char *buf, size_t len);

/* $100 and $101 from the controller's published settings, while it runs;
 * each left as it was when absent. */
static void xy_steps_per_mm(double *sx, double *sy)
{
    char buf[8192];
    if (!super_grbl_running() || read_state_file("grbl.settings", buf, sizeof(buf)) != 0)
        return;
    for (char *save = NULL, *l = strtok_r(buf, "\r\n", &save); l; l = strtok_r(NULL, "\r\n", &save)) {
        if (!strncmp(l, "$100=", 5))
            *sx = atof(l + 5);
        else if (!strncmp(l, "$101=", 5))
            *sy = atof(l + 5);
    }
}

/* Machine position: home anchor + kernel step counters. Without an
 * anchor the machine is unreferenced but still movable - position is
 * then counters-only, i.e. relative to wherever the head was when
 * counting started (the UI paints it red). Returns 0 with xyz and
 * homed filled, or -1 when the counters themselves are unreadable. */
static int read_position(double *x, double *y, double *z, int *homed,
                         unsigned *axes, char *source, size_t source_len)
{
    char pos_path[160];
    snprintf(pos_path, sizeof(pos_path), "%scnc/position", ff_sysfs_root());
    double hx = 0, hy = 0, hz = 0;
    FILE *f = fopen(HOMED_ANCHOR, "r");
    *homed = 0;
    *axes = 0;
    if (source_len)
        source[0] = '\0';
    if (f) {
        /* The fourth field names the axes the anchor actually
         * references; an anchor written without it references all
         * three, which is what a full home always wrote. The fifth names
         * what set the reference (a homing provider, or "startup" for the
         * lens reference), so a position a hand declared is shown as one.
         * It goes into the reply as it is, so it is held to a plain word;
         * an anchor without one reads as unnamed. */
        unsigned m = 0;
        char src[16] = "";
        int got = fscanf(f, "%lf %lf %lf %u %15s", &hx, &hy, &hz, &m, src);
        fclose(f);
        int plain = got == 5;
        for (const char *p = src; plain && *p; p++)
            plain = (*p >= 'a' && *p <= 'z') || *p == '-' || *p == '_';
        snprintf(source, source_len, "%s", plain ? src : "");
        if (got > 4)
            got = 4;
        if (got >= 3)
            *axes = got == 4 ? (m & 7u) : 7u;
        /* An axis the anchor does not reference counts from wherever
         * counting started, as the controller's own position does. */
        if (!(*axes & 1u))
            hx = 0;
        if (!(*axes & 2u))
            hy = 0;
        if (!(*axes & 4u))
            hz = 0;
        *homed = *axes == 7u;
    }

    uint8_t raw[32];
    int fd = open(pos_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, raw, sizeof(raw));
    close(fd);
    if (n < 12)
        return -1;

    int32_t sx, sy, sz;
    memcpy(&sx, raw, 4);
    memcpy(&sy, raw + 4, 4);
    memcpy(&sz, raw + 8, 4);

    /* X and Y in the controller's own steps per millimeter ($100, $101),
     * so the position agrees with its MPos whatever a sender set; the
     * factory constants at the live microstep mode when it has not
     * published them. */
    double spm_x = 0, spm_y = 0;
    xy_steps_per_mm(&spm_x, &spm_y);
    long xm = rd_attr_long("cnc/x_mode", 8);
    long ym = rd_attr_long("cnc/y_mode", 8);
    if (xm <= 0) xm = 8;
    if (ym <= 0) ym = 8;
    if (spm_x <= 0)
        spm_x = (double)xm / XY_MM_PER_FULL_STEP;
    if (spm_y <= 0)
        spm_y = (double)ym / XY_MM_PER_FULL_STEP;

    *x = hx + (double)sx / spm_x;
    *y = hy + (double)sy / spm_y;
    *z = hz + (double)sz / 2.0 * Z_MM_PER_FULL_STEP;
    return 0;
}

/* EV_SW bits per the device tree: 0/1 door1/door2, 2 button, 3 doors
 * (combined), 4 hv_enable (readback of the HV_ENABLE output), 5
 * interlock, 6 interlock_latch, 7 head.
 * The interlock sense is inverted: the remote-interlock connector (the
 * regulatory 2-pin lockout loop) reads ACTIVE only when the loop is
 * open. Basic/Plus machines ship it factory-jumpered, so the bit stays
 * inactive there = satisfied; Pro brings the connector out for an
 * external lockout chain.
 *
 * One fd serves every caller. EVIOCGSW copies the device's switch
 * state, not the client's, and every close of an evdev client waits out
 * an RCU grace period (evdev_detach_client() -> synchronize_rcu(), about
 * 30 ms on the board), which a per-call open paid on every read: the
 * camera worker's lid check once a frame, the events stream every tick.
 * The fd is kept only after a read succeeds. A failed read on it drops
 * it and reads once more through a fresh open, so every answer is the
 * one a per-call open gave: 0 bits on any failure. */
static pthread_mutex_t sw_mu = PTHREAD_MUTEX_INITIALIZER;
static int sw_fd = -1;

/* The switch word into *bits: 0, or -1 with *bits 0 when the device
 * could not be read. */
static int read_switch_word(unsigned long *bits)
{
    uint8_t buf[2] = {0};
    pthread_mutex_lock(&sw_mu);
    int ok = sw_fd >= 0 && ioctl(sw_fd, EVIOCGSW(sizeof(buf)), buf) >= 0;
    if (!ok) {
        if (sw_fd >= 0) {
            close(sw_fd);
            sw_fd = -1;
        }
        memset(buf, 0, sizeof(buf));
        int fd = switch_dev_open(switch_dev());     /* the switches' name, or none (switchdev.h) */
        if (fd >= 0) {
            ok = ioctl(fd, EVIOCGSW(sizeof(buf)), buf) >= 0;
            if (ok)
                sw_fd = fd;
            else
                close(fd);
        }
    }
    pthread_mutex_unlock(&sw_mu);
    *bits = ok ? (buf[0] | ((unsigned long)buf[1] << 8)) : 0;
    return ok ? 0 : -1;
}

static unsigned long read_switches(void)
{
    unsigned long bits;
    read_switch_word(&bits);
    return bits;
}

unsigned long machine_switch_bits(void)
{
    return read_switches();
}

int machine_switch_read(unsigned long *bits)
{
    return read_switch_word(bits);
}

machine_switches_t machine_switches_decode(unsigned long bits)
{
    machine_switches_t s = {
        .lid = (bits & (1ul << 3)) != 0,
        .button = (bits & (1ul << 2)) != 0,
        .interlock_ok = (bits & (1ul << 5)) == 0,
        .hv_enable = (bits & (1ul << 4)) != 0,
    };
    return s;
}

int machine_lid_closed(void)
{
    /* Bit 3 (`doors`) is the series combination of both lid switches -
     * the same signal the hardware safety chain uses, so it cannot read
     * closed while either switch says otherwise.
     *
     * Fails CLOSED for privacy: read_switches() returns 0 bits on any
     * failure (device missing, not an input device, fd exhaustion), and
     * 0 means "not closed" here, so an unreadable lid keeps the cameras
     * dark rather than letting them capture on a bad read. */
    return machine_switches_decode(read_switches()).lid;
}

/* Pull one "key":"value" string out of the small gf-latest.json the
 * web-service client writes. Fills out (empty on absence). */
static void gf_json_str(const char *json, const char *key, char *out, size_t len)
{
    char pat[48];
    out[0] = '\0';
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p)
        return;
    p = strchr(p + strlen(pat), ':');
    if (!p)
        return;
    for (p++; *p == ' ' || *p == '\t'; p++)
        ;
    if (*p != '"')
        return;
    size_t i = 0;
    for (p++; *p && *p != '"' && i < len - 1; p++)
        out[i++] = *p;
    out[i] = '\0';
}

/* Read the factory web-service version summary. Fills latest/tested; both
 * empty when the file is absent or unparseable. */
static void read_gf_latest(char *latest, size_t ll, char *tested, size_t tl)
{
    latest[0] = tested[0] = '\0';
    FILE *f = fopen(GF_LATEST_FILE, "r");
    if (!f)
        return;
    char json[256];
    size_t n = fread(json, 1, sizeof(json) - 1, f);
    fclose(f);
    json[n] = '\0';
    gf_json_str(json, "latest_gf_version", latest, ll);
    gf_json_str(json, "tested_against_gf", tested, tl);
}

int machine_is_idle(void)
{
    char st[24];
    /* Fail CLOSED: if the state cannot be read - including because the
     * fd table is exhausted by a connection flood (EMFILE) - treat the
     * machine as busy. A read failure must never permit a destructive
     * action (flash, mode switch, diag) or drop safing mid-cut. */
    if (rd_attr("cnc/state", st, sizeof(st)))
        return 0;
    /* "disabled" is the module's power-on state: the steppers are off
     * and no program is in progress, which is what every caller here
     * asks about. It is the state a machine sits in for the whole of
     * its first run, because the steppers are energized by the
     * supervisor's liveness probe and the probe runs at a controller
     * spawn, which the setup gate holds back. Reading it as
     * busy locked the setup out of its own machine: the sensors check
     * refused to start, settings writes answered 409, and the cooling
     * engine held cooldown airflow (the fans at full) from boot.
     * "fault" and "underrun" stay busy on purpose: each needs an
     * explicit acknowledgment before the machine is anyone's to take. */
    return strcmp(st, "idle") == 0 || strcmp(st, "disabled") == 0;
}

/* The chassis LM75 by hwmon name, never by index: hwmon numbering
 * follows probe order and hwmon0 is the CPU die on current kernels. The
 * node is resolved once; a board without the sensor resolves to none. */
static const char *lm75_input(void)
{
    static char path[320];
    static int resolved = 0;
    if (resolved)
        return path[0] ? path : NULL;
    resolved = 1;
    DIR *d = opendir("/sys/class/hwmon");
    if (!d)
        return NULL;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "hwmon", 5) != 0)
            continue;
        char np[320], name[32] = "";
        snprintf(np, sizeof(np), "/sys/class/hwmon/%s/name", e->d_name);
        FILE *f = fopen(np, "r");
        if (!f)
            continue;
        if (!fgets(name, sizeof(name), f))
            name[0] = '\0';
        fclose(f);
        if (strncmp(name, "lm75", 4) == 0) {
            snprintf(path, sizeof(path), "/sys/class/hwmon/%s/temp1_input", e->d_name);
            break;
        }
    }
    closedir(d);
    return path[0] ? path : NULL;
}

/* A /sys/class/thermal node by what it says it is, never by number:
 * the zone whose type is the i.MX6 on-die monitor, the cooling device
 * whose type is the CPU frequency scaler. Each resolved once. */
static const char *thermal_node(const char *kind, const char *type_prefix,
                                const char *leaf, char *path, size_t plen,
                                int *resolved)
{
    if (*resolved)
        return path[0] ? path : NULL;
    *resolved = 1;
    DIR *d = opendir("/sys/class/thermal");
    if (!d)
        return NULL;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, kind, strlen(kind)) != 0)
            continue;
        char np[320], type[48] = "";
        snprintf(np, sizeof(np), "/sys/class/thermal/%s/type", e->d_name);
        FILE *f = fopen(np, "r");
        if (!f)
            continue;
        if (!fgets(type, sizeof(type), f))
            type[0] = '\0';
        fclose(f);
        if (strncmp(type, type_prefix, strlen(type_prefix)) == 0) {
            snprintf(path, plen, "/sys/class/thermal/%s/%s", e->d_name, leaf);
            break;
        }
    }
    closedir(d);
    return path[0] ? path : NULL;
}

static long read_long_file(const char *p, long fallback)
{
    if (!p)
        return fallback;
    FILE *f = fopen(p, "r");
    if (!f)
        return fallback;
    long v = fallback;
    if (fscanf(f, "%ld", &v) != 1)
        v = fallback;
    fclose(f);
    return v;
}

double soc_degc(void)
{
    static char path[320];
    static int resolved = 0;
    const char *p = thermal_node("thermal_zone", "imx_thermal_zone", "temp",
                                 path, sizeof(path), &resolved);
    long milli = read_long_file(p, -1);
    return milli >= 0 ? milli / 1000.0 : -273.15;
}

long soc_throttle_state(void)
{
    static char path[320];
    static int resolved = 0;
    const char *p = thermal_node("cooling_device", "cpufreq-cpu", "cur_state",
                                 path, sizeof(path), &resolved);
    return read_long_file(p, -1);
}

double chassis_degc(void)
{
    const char *p = lm75_input();
    if (!p)
        return -273.15;
    FILE *f = fopen(p, "r");
    if (!f)
        return -273.15;
    long milli = 0;
    int ok = fscanf(f, "%ld", &milli) == 1;
    fclose(f);
    return ok ? milli / 1000.0 : -273.15;
}

long supply_temp_raw(void)
{
    return rd_attr_long("pic/pwr_temp", -1);
}

/* CPU utilization from the /proc/stat aggregate line: busy percent over
 * the interval since the previous status read that moved the counters
 * (the panel polls about once a second, so that is the window the
 * number describes). The first read only primes the counters and
 * reports no value. The document has concurrent readers (the panel and
 * the acceptance tool read it at once), so two reads can land inside
 * one scheduler tick, where the counters stand still: such a read
 * repeats the last percent instead of reporting none. The idle field
 * carries iowait, which the kernel may lower between reads, so an idle
 * step backward repeats the last percent too and an idle step past the
 * interval reads as no busy time. The daemon is thread-per-connection,
 * so the counters sit behind a mutex. The test hook GF_PROC_STAT moves
 * the file in a host-test run (testhook.h). Returns -1 when unreadable or
 * unprimed. */
static double cpu_used_pct(void)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static unsigned long long prev_total, prev_idle;
    static double last = -1;
    static int primed;

    const char *path = ff_test_hook("GF_PROC_STAT");
    FILE *f = fopen(path ? path : "/proc/stat", "r");
    if (!f)
        return -1;
    unsigned long long v[8] = {0};
    int n = fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
    fclose(f);
    if (n < 4)
        return -1;
    unsigned long long total = 0;
    for (int i = 0; i < 8; i++)
        total += v[i];
    unsigned long long idle = v[3] + v[4];      /* idle + iowait */

    pthread_mutex_lock(&lock);
    if (primed && total > prev_total && idle >= prev_idle) {
        unsigned long long dt = total - prev_total;
        unsigned long long di = idle - prev_idle;
        last = di >= dt ? 0.0 : 100.0 * (double)(dt - di) / (double)dt;
    }
    double pct = last;
    prev_total = total;
    prev_idle = idle;
    primed = 1;
    pthread_mutex_unlock(&lock);
    return pct;
}

/* Memory utilization: MemTotal against MemAvailable, the kernel's own
 * estimate of what userspace could still claim without swapping.
 * Returns the used percent, or -1 when unreadable. */
static double mem_used_pct(void)
{
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f)
        return -1;
    long total = -1, avail = -1;
    char line[64];
    while (fgets(line, sizeof(line), f) && (total < 0 || avail < 0)) {
        sscanf(line, "MemTotal: %ld", &total);
        sscanf(line, "MemAvailable: %ld", &avail);
    }
    fclose(f);
    if (total <= 0 || avail < 0 || avail > total)
        return -1;
    return 100.0 * (double)(total - avail) / (double)total;
}

/* The controller's published state file (glowforge_status.c in the
 * driver): one JSON object under the run dir, written atomically with a
 * ts_mono for age. Read whole and validated the way the controller
 * validates the cooling verdict file - a torn body (no closing brace)
 * reads as absent. The test hook GF_RUN_DIR moves the directory in a
 * host-test run. */
static const char *run_dir(void)
{
    const char *d = ff_test_hook("GF_RUN_DIR");
    return d ? d : "/run/forgefirm";
}

static int read_state_file(const char *name, char *buf, size_t len)
{
    char path[192];
    snprintf(path, sizeof(path), "%s/%s", run_dir(), name);
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    size_t n = fread(buf, 1, len - 1, f);
    /* A view that fills the buffer is cut mid-line: say so at the end
     * rather than hand out a silent fragment. */
    if (n == len - 1 && len > 24) {
        static const char mark[] = "\n[truncated]\n";
        memcpy(buf + len - sizeof(mark), mark, sizeof(mark));
        n = len - 1;
    }
    fclose(f);
    buf[n] = '\0';
    return n ? 0 : -1;
}

int grbl_settings_text(char *buf, size_t len)
{
    if (!super_grbl_running())
        return -1;
    return read_state_file("grbl.settings", buf, len);
}

/* Append the controller's grbl.state report with its age, only while
 * the supervisor holds a live GRBL controller: forgectrl supervises the
 * process, so liveness is knowledge, never inference from file age. */
static void append_grbl(char *buf, size_t len, size_t *off)
{
    char body[1024];
    if (!super_grbl_running() || read_state_file("grbl.state", body, sizeof(body)) != 0)
        return;
    char *end = strrchr(body, '}');
    if (body[0] != '{' || !end)
        return;                         /* torn or foreign: absent */
    end[1] = '\0';
    const char *ts = strstr(body, "\"ts_mono\":");
    double age = -1;
    if (ts) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        age = ((double)now.tv_sec + now.tv_nsec / 1e9) - strtod(ts + 10, NULL);
    }
    /* A writer stamping %.3f can round a hair past the reader's clock:
     * a sub-second negative age is simultaneity, not the future. */
    if (age >= -1.0 && age < 3600)
        append(buf, len, off, "\"grbl\":{\"age_s\":%.1f,\"report\":%s},",
               age < 0 ? 0.0 : age, body);
}

int machine_home_state(unsigned *homed_axes, char *source, size_t len)
{
    double x, y, z;
    int homed;
    return read_position(&x, &y, &z, &homed, homed_axes, source, len);
}

int machine_status_json(char *buf, size_t len, const char *extra)
{
    char state[24] = "";
    rd_attr("cnc/state", state, sizeof(state));

    double x, y, z;
    int homed = 0;
    unsigned homed_axes = 0;
    char home_source[16] = "";
    int have_pos = read_position(&x, &y, &z, &homed, &homed_axes,
                                 home_source, sizeof(home_source)) == 0;

    /* The PIC readings, one round a request: the request judges nothing,
     * so each is a round of its own (picsnap.h). */
    picsnap_t snap = { 0 };
    picsnap_take(&snap, ff_sysfs_root());
    long t1 = rd_pic(&snap, "pic/water_temp_1");
    long t2 = rd_pic(&snap, "pic/water_temp_2");
    /* A count that is no temperature (coolant.h, judged on the count as
     * read) is shown as none: null. The air-assist ground shift lifts the
     * raw counts (more counts read colder); it comes off a reading, the
     * same correction the engine applies. */
    int no1 = coolant_no_reading(t1), no2 = coolant_no_reading(t2);
    long aa_off = cool_coolant_offset_counts();
    if (t1 > aa_off)
        t1 -= aa_off;
    if (t2 > aa_off)
        t2 -= aa_off;
    char down_c[16] = "null", up_c[16] = "null";
    if (!no1)
        snprintf(down_c, sizeof(down_c), "%.1f", coolant_degc(t1));
    if (!no2)
        snprintf(up_c, sizeof(up_c), "%.1f", coolant_degc(t2));
    long ilk = rd_attr_long("cnc/interlock_circuit", -1);
    machine_switches_t sw = machine_switches_decode(read_switches());

    /* The lens: the head's reference and the reach around it, from the
     * same keys the controller opens its Z limit from (lens.h). With the
     * crumb tray out the controller's Z is the height above the floor, and
     * the reach moves up by the offset it shifts by (tray.h). */
    int below, above;
    int stops_found = lens_window(&below, &above);
    int tray_out = tray_is_out();
    double edge_z = lens_edge_z(), reach_lo, reach_hi, shift = tray_out ? tray_grid_mm() : 0.0;
    lens_reach(edge_z, LENS_STEPS_PER_MM, below, above, &reach_lo, &reach_hi);

    size_t off = 0;
    append(buf, len, &off,
        "{\"lens\":{\"edge_z\":%.2f,\"below\":%d,\"above\":%d,\"stops_found\":%s,"
        "\"reach_min\":%.2f,\"reach_max\":%.2f,\"tray\":\"%s\",\"tray_offset_mm\":%.2f},",
        edge_z, below, above, stops_found ? "true" : "false", reach_lo + shift, reach_hi + shift,
        tray_out ? "out" : "in", tray_offset_mm());
    append(buf, len, &off,
        "\"state\":\"%s\",\"homed\":%s,\"homed_axes\":%u,\"home_source\":\"%s\",\"diag\":%s,",
        state[0] ? state : "unknown", homed ? "true" : "false", homed_axes,
        home_source, diag_running() ? "true" : "false");
    /* The release outlives its controller as a marker in the run
     * directory, so it is read from there, controller or none. */
    char released[192];
    snprintf(released, sizeof(released), "%s/motors.released", run_dir());
    append(buf, len, &off, "\"motors_released\":%s,",
           access(released, F_OK) == 0 ? "true" : "false");
    /* Who has the machine, and what is seen outside the lease; and an
     * extension that keeps the Grbl sender out. */
    char lease[512];
    if (lease_json(lease, sizeof(lease)) > 0)
        append(buf, len, &off, "%s,", lease);
    char sout[320];
    if (status_senderout_json && status_senderout_json(sout, sizeof(sout), 1) > 0)
        append(buf, len, &off, "%s,", sout);
    if (have_pos)
        append(buf, len, &off,
            "\"pos\":{\"x\":%.2f,\"y\":%.2f,\"z\":%.2f},", x, y, z);
    /* laser_locked is the COMMANDED latch state (interlock_circuit
     * bit 3 is a driven output read back from the data register - what
     * the SoC last drove, not a sense of the pad). The physical
     * evidence is the sampled block below: emission_samples counts the
     * ~1 s window's samples with the gated LASER_ON output active,
     * pgood_samples counts power-good samples (255 = good all window). */
    if (ilk >= 0)
        append(buf, len, &off,
            "\"laser_locked\":%s,", (ilk & 8) ? "true" : "false");
    long em = rd_attr_long("cnc/laser_on_sampled", -1);
    long pg = rd_attr_long("cnc/laser_pgood_sampled", -1);
    if (em >= 0 && pg >= 0)
        append(buf, len, &off,
            "\"laser\":{\"emission_samples\":%ld,\"pgood_samples\":%ld},",
            em, pg);
    long faults = rd_attr_long("cnc/faults", -1);
    if (faults >= 0)
        append(buf, len, &off, "\"faults\":%ld,", faults);
    long hv = rd_pic(&snap, "pic/hv_current");
    if (hv >= 0)
        append(buf, len, &off, "\"hv_current_raw\":%ld,", hv);
    long ir1 = rd_pic(&snap, "pic/lid_ir_1");
    long ir2 = rd_pic(&snap, "pic/lid_ir_2");
    long ir3 = rd_pic(&snap, "pic/lid_ir_3");
    long ir4 = rd_pic(&snap, "pic/lid_ir_4");
    if (ir1 >= 0 && ir2 >= 0 && ir3 >= 0 && ir4 >= 0)
        append(buf, len, &off,
            "\"lid_ir\":[%ld,%ld,%ld,%ld],", ir1, ir2, ir3, ir4);
    append(buf, len, &off,
        "\"fans\":{\"air_assist\":%ld,\"exhaust\":%ld,"
        "\"intake_1\":%ld,\"intake_2\":%ld},",
        air_rpm(rd_attr_long("head/air_assist_tach", 0)),
        fan_rpm(rd_attr_long("thermal/tach_exhaust", 0)),
        fan_rpm(rd_attr_long("thermal/tach_intake_1", 0)),
        fan_rpm(rd_attr_long("thermal/tach_intake_2", 0)));
    append(buf, len, &off,
        "\"coolant\":{\"down_c\":%s,\"up_c\":%s,\"pump\":%s,\"tec\":%s},",
        down_c, up_c,
        rd_attr_long("thermal/water_pump_on", 0) ? "true" : "false",
        rd_attr_long("thermal/tec_on", 0) ? "true" : "false");
    /* Watched, not gated: the chassis in degrees, the supply as the raw
     * count its unverified conversion does not earn a unit for. */
    double chassis = chassis_degc();
    long supply = rd_pic(&snap, "pic/pwr_temp");
    append_grbl(buf, len, &off);
    append(buf, len, &off, "\"temps\":{\"chassis_c\":");
    if (chassis > -100)
        append(buf, len, &off, "%.1f", chassis);
    else
        append(buf, len, &off, "null");
    append(buf, len, &off, ",\"supply_raw\":");
    if (supply >= 0)
        append(buf, len, &off, "%ld", supply);
    else
        append(buf, len, &off, "null");
    /* The SoC die and whether the kernel is throttling the CPU for it. */
    double soc = soc_degc();
    long thr = soc_throttle_state();
    append(buf, len, &off, ",\"soc_c\":");
    if (soc > -100)
        append(buf, len, &off, "%.1f", soc);
    else
        append(buf, len, &off, "null");
    append(buf, len, &off, ",\"soc_throttle\":");
    if (thr >= 0)
        append(buf, len, &off, "%ld},", thr);
    else
        append(buf, len, &off, "null},");
    /* SoC load next to its temperature: CPU busy percent over the window
     * since the previous status read, memory used percent by the
     * kernel's MemAvailable estimate. */
    double cpu = cpu_used_pct();
    double mem = mem_used_pct();
    append(buf, len, &off, "\"sys\":{\"cpu_pct\":");
    if (cpu >= 0)
        append(buf, len, &off, "%.1f", cpu);
    else
        append(buf, len, &off, "null");
    append(buf, len, &off, ",\"mem_pct\":");
    if (mem >= 0)
        append(buf, len, &off, "%.1f},", mem);
    else
        append(buf, len, &off, "null},");
    char gf_latest[32], gf_tested[32];
    read_gf_latest(gf_latest, sizeof(gf_latest), gf_tested, sizeof(gf_tested));
    if (gf_latest[0] && gf_tested[0])
        append(buf, len, &off,
            "\"gfsvc\":{\"latest\":\"%s\",\"tested\":\"%s\"},",
            gf_latest, gf_tested);
    /* Head presence is the head driver having probed (its sysfs group
     * exists), never EV_SW bit 7 - that line is not presence (a connected
     * head reads it inactive; it pulses while the head MCU reboots). */
    char hall[16];
    int head_present = rd_attr("head/hall_sensor", hall, sizeof(hall)) == 0;
    if (extra && extra[0])
        append(buf, len, &off, "%s,", extra);
    append(buf, len, &off,
        "\"switches\":{\"lid\":%s,\"button\":%s,\"interlock_ok\":%s,"
        "\"head\":%s,\"hv_enable\":%s}}",
        sw.lid ? "true" : "false",
        sw.button ? "true" : "false",
        sw.interlock_ok ? "true" : "false",
        head_present ? "true" : "false",
        sw.hv_enable ? "true" : "false");
    return 0;
}
