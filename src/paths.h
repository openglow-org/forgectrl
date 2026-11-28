/*
 * paths.h - the daemon's persistent and runtime directories
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * /data/forgefirm holds ForgeFIRM's own persistent files (the panel
 * token, the account record, the setup record, the sheet salt,
 * the TLS key and certificate, the GRBL controller's settings store);
 * /run/forgefirm holds the runtime markers and the login sessions. Host
 * tests point both at a scratch tree through the environment: the data
 * directory through FORGECTRL_DATA_DIR, the run directory through the
 * test hook GF_RUN_DIR, honored in a host-test run alone (testhook.h).
 * Every reader of the kernel module's sysfs tree takes its root from
 * ff_sysfs_root: the test hook GF_SYSFS_ROOT in a host-test run, else
 * GF_SYSFS, which a unit test that includes a source defines first.
 */
#ifndef FORGECTRL_PATHS_H
#define FORGECTRL_PATHS_H
#include <stdlib.h>
#include "testhook.h"

/* The data directory goes into shell lines (update.c): an override with
 * any character but a letter, a digit, '/', '.', '_' or '-' is not
 * taken. */
static inline const char *ff_data_dir(void)
{
    const char *d = getenv("FORGECTRL_DATA_DIR");
    if (!d || !*d)
        return "/data/forgefirm";
    for (const char *p = d; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
              *p == '/' || *p == '.' || *p == '_' || *p == '-'))
            return "/data/forgefirm";
    return d;
}

static inline const char *ff_run_dir(void)
{
    const char *d = ff_test_hook("GF_RUN_DIR");
    return d ? d : "/run/forgefirm";
}

/* The kernel module's sysfs tree; it ends with '/'. */
#ifndef GF_SYSFS
#define GF_SYSFS "/sys/glowforge/"
#endif
static inline const char *ff_sysfs_root(void)
{
    const char *r = ff_test_hook("GF_SYSFS_ROOT");
    return r ? r : GF_SYSFS;
}
#endif
