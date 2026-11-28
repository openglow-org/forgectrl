/*
 * picsnap_test.c - host test: the PIC sampler's snapshot, taken only while it is current
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * A round is served from pic/snapshot only for 42 bytes whose read time
 * is no more than 100 ms old by the reader's clock and is not the read the
 * reader took last; a refusal, a read that fails, a short read, an absent
 * attribute, an older read, a repeated one or one ahead of the clock leave
 * the round to the attributes, and nothing of an earlier round is served
 * after it. The registers come in the kernel's register order,
 * little-endian. The consumers' own cases (cool_engine_test "D8",
 * jobrun_test "snapshot") judge through it.
 */
#include "../src/picsnap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

static int failures;

#define CHECK(cond, name) do { \
    if (cond) printf("ok   %s\n", name); \
    else { printf("FAIL %s\n", name); failures++; } } while (0)

#define MS 1000000LL

/* A snapshot as the kernel packs it: the time, then register i holding
 * 100 + i, and 0x1234 in register 15 (the high byte read too). */
static void pack(unsigned char *b, long long t)
{
    for (int i = 0; i < 8; i++)
        b[i] = (unsigned char)((unsigned long long)t >> (8 * i));
    for (int i = 0; i < PICSNAP_REGS; i++) {
        unsigned v = i == 15 ? 0x1234u : 100u + (unsigned)i;
        b[8 + 2 * i] = (unsigned char)(v & 0xff);
        b[9 + 2 * i] = (unsigned char)(v >> 8);
    }
}

static long long mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

int main(void)
{
    unsigned char b[PICSNAP_LEN];
    picsnap_t s = { 0 };
    long v = -1;
    const long long now = 5000 * MS;

    pack(b, now - 20 * MS);
    CHECK(picsnap_judge(&s, b, PICSNAP_LEN, now) == 1, "a read 20 ms old serves the round");
    CHECK(picsnap_get(&s, "pic/water_temp_1", &v) && v == 101, "water_temp_1 is register 1");
    CHECK(picsnap_get(&s, "pic/water_temp_2", &v) && v == 102, "water_temp_2 is register 2");
    CHECK(picsnap_get(&s, "pic/tec_temp", &v) && v == 103, "tec_temp is register 3");
    CHECK(picsnap_get(&s, "pic/pwr_temp", &v) && v == 104, "pwr_temp is register 4");
    CHECK(picsnap_get(&s, "pic/lid_ir_1", &v) && v == 105 && picsnap_get(&s, "pic/lid_ir_4", &v) && v == 108,
          "lid_ir_1 to lid_ir_4 are registers 5 to 8");
    CHECK(picsnap_get(&s, "pic/hv_current", &v) && v == 0x1234, "hv_current is register 15, little-endian");
    CHECK(picsnap_get(&s, "pic/hv_voltage", &v) && v == 116, "hv_voltage is register 16");
    CHECK(!picsnap_get(&s, "pic/id", &v) && !picsnap_get(&s, "cnc/state", &v),
          "an attribute the snapshot does not serve is read by the caller");

    pack(b, now + 10 * MS);
    CHECK(picsnap_judge(&s, b, PICSNAP_LEN, now + 10 * MS) == 1, "a newer read serves the next round");
    CHECK(picsnap_judge(&s, b, PICSNAP_LEN, now + 30 * MS) == 0 && !picsnap_get(&s, "pic/lid_ir_1", &v),
          "the read taken last does not serve again: no read is judged twice");

    pack(b, now - 101 * MS);
    CHECK(picsnap_judge(&s, b, PICSNAP_LEN, now) == 0 && !picsnap_get(&s, "pic/water_temp_1", &v),
          "a read 101 ms old leaves the round to the attributes");
    pack(b, now - 100 * MS);
    CHECK(picsnap_judge(&s, b, PICSNAP_LEN, now) == 1, "a read 100 ms old still serves");

    pack(b, now + 50 * MS);
    CHECK(picsnap_judge(&s, b, -1, now + 60 * MS) == 0 && !picsnap_get(&s, "pic/water_temp_2", &v),
          "a read that fails (ENODATA) leaves the round to the attributes, and nothing of the last round");
    CHECK(picsnap_judge(&s, b, PICSNAP_LEN - 1, now + 60 * MS) == 0, "a short read does not serve");

    pack(b, now + 1 * MS);
    CHECK(picsnap_judge(&s, b, PICSNAP_LEN, now) == 0, "a read ahead of the reader's clock does not serve");
    pack(b, 0);
    CHECK(picsnap_judge(&s, b, PICSNAP_LEN, 50 * MS) == 0, "a read time of 0 (no read) does not serve");

    /* The file itself, against the clock read after it. */
    char root[64], path[96];
    snprintf(root, sizeof(root), "/tmp/picsnap_test.%d/", (int)getpid());
    snprintf(path, sizeof(path), "%spic", root);
    mkdir(root, 0755);
    mkdir(path, 0755);
    picsnap_t f = { 0 };
    snprintf(path, sizeof(path), "%spic/snapshot", root);
    pack(b, mono_ns());
    FILE *fp = fopen(path, "wb");
    if (fp) {
        fwrite(b, 1, sizeof(b), fp);
        fclose(fp);
    }
    CHECK(picsnap_take(&f, root) == 1 && picsnap_get(&f, "pic/lid_ir_2", &v) && v == 106,
          "a snapshot written now, read from its file: it serves the round");
    unlink(path);
    CHECK(picsnap_take(&f, root) == 0 && !picsnap_get(&f, "pic/lid_ir_1", &v),
          "no pic/snapshot (an older module): the round reads the attributes, nothing of the last");

    char cmd[128];
    snprintf(cmd, sizeof(cmd), "rm -rf /tmp/picsnap_test.%d", (int)getpid());
    if (system(cmd) != 0) { }
    printf(failures ? "picsnap_test: %d FAILED\n" : "picsnap_test: all passed\n", failures);
    return failures ? 1 : 0;
}
