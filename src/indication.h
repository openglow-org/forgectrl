/*
 * indication.h - what the running controller's light says (see indication.c)
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 */
#ifndef FORGECTRL_INDICATION_H
#define FORGECTRL_INDICATION_H

#include <stddef.h>

/* The lamp: off, press (a job waits for the press), run, wait (a job waits
 * on the machine), act (a job is held for the operator), alarm (the
 * controller is in an alarm). */
typedef enum { IND_OFF = 0, IND_PRESS, IND_RUN, IND_WAIT, IND_ACT, IND_ALARM, IND_LAMP_N } ind_lamp_t;
/* Why, beside the lamp: none, arm, pause, cooling, feed, service, sender,
 * mcode, lid, alarm. */
typedef enum {
    IND_WHY_NONE = 0, IND_WHY_ARM, IND_WHY_PAUSE, IND_WHY_COOLING, IND_WHY_FEED, IND_WHY_SERVICE,
    IND_WHY_SENDER, IND_WHY_MCODE, IND_WHY_LID, IND_WHY_ALARM, IND_WHY_N
} ind_why_t;

#define IND_LAMP_MAX 8      /* the longest lamp word and its NUL */
#define IND_WHY_MAX  12     /* the longest why word and its NUL */

/* A word of the vocabulary, or -1 for one that is not. The empty why is
 * IND_WHY_NONE; the empty lamp is no lamp. */
int indication_lamp_parse(const char *s);
int indication_why_parse(const char *s);
const char *indication_lamp_name(int lamp);
const char *indication_why_name(int why);

/* The indication member of a GRBL controller's state document
 * ("indication":{"lamp":"press","why":"pause"}): 0 with the two, or a
 * document without the member, or with a word outside the vocabulary,
 * reads as off and no why. */
void indication_from_grbl_state(const char *doc, int *lamp, int *why);

/* What the controller the supervisor runs says: the GRBL controller's
 * state file (jobstream_grbl_state, current or nothing), or the cloud
 * client's last job-state report (cool_report_indication); off and no why
 * with no controller running, a state nobody vouches for, or a stale
 * report. */
void indication_now(int *lamp, int *why);
void indication_get(char *lamp, size_t ln, char *why, size_t wn);
/* "indication":{"lamp":"...","why":"..."}, the member /status carries. */
int indication_json(char *buf, size_t len);

#endif
