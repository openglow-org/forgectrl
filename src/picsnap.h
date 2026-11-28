/*
 * picsnap.h - the PIC sampler's newest read, taken only while it is current
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * pic/snapshot is the kernel sampler's newest read of every PIC register
 * in one binary read: the read's CLOCK_MONOTONIC time in nanoseconds
 * (little-endian, 64-bit), then the 17 registers from register 0 up
 * (little-endian, 16-bit each), 42 bytes. The kernel refuses it with
 * ENODATA while the sampler is off and once its newest read is older than
 * its stale age (one second at the default rate). Every reader of the PIC's
 * sensor attributes takes one round of readings at a time: picsnap_take at
 * the round's start, then picsnap_get for each attribute, and the
 * attribute itself (one PIC read each) for every one picsnap_get does not
 * serve.
 *
 * A round is served from the snapshot only when the read is current by
 * this side's own clock: no more than PICSNAP_MAX_AGE_NS old when it is
 * taken, and not the read the same reader took last (no read is judged
 * twice). A refusal, a read that fails or is short, an absent attribute, a
 * read older than that or one taken already: the round reads the
 * attributes, as a reader with no sampler does.
 */
#ifndef FORGECTRL_PICSNAP_H
#define FORGECTRL_PICSNAP_H

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PICSNAP_REGS 17
#define PICSNAP_LEN (8 + 2 * PICSNAP_REGS)
/* The oldest read a round takes: 100 ms, five periods at the sampler's
 * default 50 reads a second. */
#define PICSNAP_MAX_AGE_NS 100000000LL

/* One reader's state: the read it took last, and whether this round has
 * one. */
typedef struct {
    long long taken_ns;         /* the read time last taken, 0 for none */
    int have;                   /* this round is served from the snapshot */
    long reg[PICSNAP_REGS];
} picsnap_t;

/* The register an attribute reads, or -1 for one the snapshot does not
 * serve (register order: the kernel's uapi/glowforge.h enum pic_register). */
static inline int picsnap_reg_of(const char *attr)
{
    static const struct { const char *attr; int reg; } map[] = {
        { "pic/water_temp_1", 1 }, { "pic/water_temp_2", 2 }, { "pic/tec_temp", 3 },
        { "pic/pwr_temp", 4 },     { "pic/lid_ir_1", 5 },     { "pic/lid_ir_2", 6 },
        { "pic/lid_ir_3", 7 },     { "pic/lid_ir_4", 8 },     { "pic/hv_current", 15 },
        { "pic/hv_voltage", 16 },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (!strcmp(attr, map[i].attr))
            return map[i].reg;
    return -1;
}

/* The round's judgment of n bytes read (n < 0: the read failed) at now_ns:
 * 1 when they serve the round (their registers taken), else 0. Either way
 * nothing of an earlier round is served after it. */
static inline int picsnap_judge(picsnap_t *s, const unsigned char *b, long n, long long now_ns)
{
    s->have = 0;
    if (n != PICSNAP_LEN)
        return 0;
    unsigned long long u = 0;
    for (int i = 0; i < 8; i++)
        u |= (unsigned long long)b[i] << (8 * i);
    long long t = (long long)u;
    if (t <= 0 || t == s->taken_ns || now_ns - t < 0 || now_ns - t > PICSNAP_MAX_AGE_NS)
        return 0;
    for (int i = 0; i < PICSNAP_REGS; i++)
        s->reg[i] = (long)b[8 + 2 * i] | ((long)b[9 + 2 * i] << 8);
    s->taken_ns = t;
    s->have = 1;
    return 1;
}

/* A round's start: pic/snapshot under root (which ends with '/') read and
 * judged against CLOCK_MONOTONIC taken after the read. 1 when the round
 * is served from it. */
static inline int picsnap_take(picsnap_t *s, const char *root)
{
    char path[192];
    unsigned char b[PICSNAP_LEN + 1];
    long n = -1;
    snprintf(path, sizeof(path), "%spic/snapshot", root);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        n = (long)read(fd, b, sizeof(b));
        close(fd);
    }
    if (n != PICSNAP_LEN) {
        s->have = 0;
        return 0;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return picsnap_judge(s, b, n, (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec);
}

/* The round's reading of attr into *v: 1 when the snapshot serves it, 0
 * when the caller reads the attribute itself. */
static inline int picsnap_get(const picsnap_t *s, const char *attr, long *v)
{
    int r = s->have ? picsnap_reg_of(attr) : -1;
    if (r < 0)
        return 0;
    *v = s->reg[r];
    return 1;
}

#endif
