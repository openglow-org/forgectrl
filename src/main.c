/*
 * main.c - forgectrl: ForgeFIRM system control daemon
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * The machine-services daemon of ForgeFIRM: the HTTP service on ports 80 and 443
 * that supervises the controller and brokers the pulse device, runs the
 * cooling engine, the cameras, telemetry, settings, diagnostics, logging,
 * the web control panel, and the A/B update system. The contract, every
 * route included, is the forgectrl page of the documentation site
 * (https://docs.forgefirm.org/technical/forgefirm/forgectrl/); the panel
 * sources are in src/ui/.
 *
 * Invocation: forgectrl [--render-syslog]. --render-syslog writes the
 * rsyslog rules and log directories from the settings and exits; the
 * boot sequence runs it before rsyslog starts (see logs.c).
 *
 * The two cameras share the hardware mux; the newest request wins it. A
 * STREAM request for the other camera preempts the current stream
 * clients (their streams end cleanly - viewers freeze on the last frame)
 * and switches. A SNAPSHOT of the other camera does not switch: the
 * engine borrows the mux for one frame and the stream freezes briefly.
 * Environment: FORGECTRL_PORT (80), FORGECTRL_TLS_PORT (443), FORGECTRL_STREAM_Q (75),
 * FORGECTRL_LAMP (132), FORGECTRL_STREAM_FPS (0 = sensor max; 1 or more
 * is also realized as CSI hardware frame skip), FORGECTRL_H264_KBPS
 * (1500), FORGECTRL_H264_GOP (30), and the fallback switches
 * FORGECTRL_NO_VPU, FORGECTRL_NO_H264, FORGECTRL_NO_GPU,
 * FORGECTRL_NO_HW_SKIP, FORGECTRL_NO_CACHED_BUFS, FORGECTRL_NO_NEON.
 * The start notice names every variable of the list in ENV_OVERRIDES
 * that is set, and every test hook of TEST_HOOKS that is set in a
 * host-test run (FORGECTRL_HOST_TEST=1), where the daemon honors it; a
 * test hook set in any other run is named as ignored.
 *
 * ulfius runs libmicrohttpd in thread-per-connection mode, so each stream
 * callback may block waiting for the next frame.
 */
#define _GNU_SOURCE
#include "advisories.h"
#include "auth.h"
#include "builtin.h"
#include "button.h"
#include "cam.h"
#include "camkey.h"
#include "setup.h"
#include "mp4mux.h"
#include "cool.h"
#include "flowrun.h"
#include "curverec.h"
#include "btnres.h"
#include "diag.h"
#include "events.h"
#include "extpkg.h"
#include "fflog.h"
#include "gates.h"
#include "grblport.h"
#include "mcode.h"
#include "senderout.h"
#include "hooks.h"
#include "jobpost.h"
#include "jobrun.h"
#include "indication.h"
#include "jobstream.h"
#include "lease.h"
#include "led.h"
#include "sound.h"
#include "logs.h"
#include "paths.h"
#include "peer.h"
#include "senslog.h"
#include "session.h"
#include "settings.h"
#include "sha256.h"
#include "sheetid.h"
#include "status.h"
#include "stopsig.h"
#include "super.h"
#include "tls.h"
#include "tokens.h"
#include "tray.h"
#include "ui.h"
#include "update.h"
#include "users.h"
#include "wiz.h"
#include "wizdark.h"
#include "wizpkg.h"
#include "testhook.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <pthread.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <microhttpd.h>
#include <ulfius.h>
#include <unistd.h>
#include <zlib.h>

#define DEFAULT_PORT 80             /* HTTP: the read-only routes, this host, the redirect */
/* Each listener's connection slots, and the most one address holds. The
 * peers off this host hold no more than HTTP_LAN_SLOTS of them, so this
 * host's clients (the controllers' cooling reports, the extension host,
 * the init scripts) find one while the LAN holds its share: their
 * reserve is one address's limit, and a LAN connection past the share
 * holds a slot for the moment its thread takes to shut it down. */
#define HTTP_SLOTS 64
#define HTTP_SLOTS_PER_ADDR 16
#define HTTP_LAN_SLOTS (HTTP_SLOTS - HTTP_SLOTS_PER_ADDR)
/* A connection that sends and receives nothing for this long is closed.
 * Longer than the longest route found to answer late, a package from the
 * catalog: the host's index (EXTPKG_TIMEOUT_S), the fetch
 * (EXTPKG_PKG_FETCH_S) and the inspection (EXTPKG_TIMEOUT_S), 360 s in
 * all; a stream writes far more often (the event stream's keep-alive is
 * 5 s). */
#define HTTP_IDLE_S 420
_Static_assert(HTTP_IDLE_S > 2 * EXTPKG_TIMEOUT_S + EXTPKG_PKG_FETCH_S,
               "the idle timeout must outlast a package fetched from the catalog");
#define HTTP_FIELD_MAX (16 * 1024)  /* the longest form field a request may carry */
#define DEFAULT_TLS_PORT 443        /* HTTPS: the login, the panel, every state change */
#define BOUNDARY     "forgectrl-frame"
#define SNAP_Q_DEF   75

static unsigned tls_port = DEFAULT_TLS_PORT;
static int cb_http_redirect(const struct _u_request *req, struct _u_response *res,
                            void *user_data);

/* ------------------------------------------------------------- helpers */

static cam_id_t parse_cam(const struct _u_request *req, int *ok)
{
    const char *v = u_map_get(req->map_url, "cam");
    *ok = 1;
    if (!v || !strcmp(v, "lid"))
        return CAM_LID;
    if (!strcmp(v, "head"))
        return CAM_HEAD;
    *ok = 0;
    return CAM_LID;
}

static int reply_error(struct _u_response *res, unsigned status,
                       const char *msg)
{
    ulfius_set_string_body_response(res, status, msg);
    ulfius_add_header_to_response(res, "Content-Type", "text/plain");
    return U_CALLBACK_CONTINUE;
}

/* ------------------------------------------------------------ streaming */

struct stream_ctx {
    cam_client_t *cl;
    uint8_t      *chunk;    /* current multipart chunk being drained */
    size_t        chunk_cap;
    size_t        chunk_len;
    size_t        off;
    int           opened;   /* the opening delimiter has been sent */
    int           background; /* a program's stream: it ends when a job arms */
};

static ssize_t stream_cb(void *cls, uint64_t pos, char *buf, size_t max)
{
    (void)pos;
    struct stream_ctx *sc = cls;

    if (sc->off >= sc->chunk_len) {
        /* A program's stream waits out an armed window as its snapshot
         * does (cb_snapshot): it ends at the frame after the arm. */
        if (sc->background && cool_armed())
            return U_STREAM_END;
        const uint8_t *jpg;
        long len = cam_client_next(sc->cl, &jpg);
        if (len < 0)
            return U_STREAM_END;

        /* Each part ends with the delimiter that opens the next: a
         * viewer that finds a part's end by the boundary (a browser's
         * <img>) shows the frame as soon as it arrives, not when the
         * next one starts. */
        static const char delim[] = "\r\n--" BOUNDARY "\r\n";
        char head[128];
        int headlen = snprintf(head, sizeof(head), "%s"
                               "Content-Type: image/jpeg\r\n"
                               "Content-Length: %ld\r\n\r\n",
                               sc->opened ? "" : "--" BOUNDARY "\r\n", len);
        sc->opened = 1;
        size_t need = (size_t)headlen + (size_t)len + sizeof(delim) - 1;
        if (sc->chunk_cap < need) {
            uint8_t *nb = realloc(sc->chunk, need);
            if (!nb)
                return U_STREAM_ERROR;
            sc->chunk = nb;
            sc->chunk_cap = need;
        }
        memcpy(sc->chunk, head, (size_t)headlen);
        memcpy(sc->chunk + headlen, jpg, (size_t)len);
        memcpy(sc->chunk + headlen + len, delim, sizeof(delim) - 1);
        sc->chunk_len = need;
        sc->off = 0;
    }

    size_t n = sc->chunk_len - sc->off;
    if (n > max)
        n = max;
    memcpy(buf, sc->chunk + sc->off, n);
    sc->off += n;
    return (ssize_t)n;
}

static void stream_free_cb(void *cls)
{
    struct stream_ctx *sc = cls;
    cam_client_close(sc->cl);
    free(sc->chunk);
    free(sc);
}

/* ------------------------------------------------- H.264 (fMP4) stream */

static unsigned cam_err_status(const char *err);

struct h264_ctx {
    cam_h264_client_t *cl;
    mp4mux_t          *mux;
    uint32_t           frag_seq;
    uint64_t           pts_base;    /* first frame's clock: fragments are
                                     * zero-based so any player starts at
                                     * the top of its timeline */
    uint64_t           prev_pts;
    uint8_t           *chunk;       /* current fMP4 piece being drained */
    size_t             chunk_len;
    size_t             off;
    uint8_t           *pending;     /* init segment queued before frame 1 */
    size_t             pending_len;
};

/* Pull one access unit and wrap it as a moof+mdat chunk. */
static int h264_next_chunk(struct h264_ctx *hc)
{
    const uint8_t *au;
    uint64_t pts;
    int key;
    long len = cam_h264_next(hc->cl, &au, &pts, &key);
    if (len < 0)
        return -1;
    uint32_t dur = 90000 / 15;
    if (hc->frag_seq > 0 && pts > hc->prev_pts &&
        pts - hc->prev_pts < 90000)
        dur = (uint32_t)(pts - hc->prev_pts);
    hc->prev_pts = pts;
    free(hc->chunk);
    hc->chunk = mp4mux_fragment(hc->mux, ++hc->frag_seq,
                                pts - hc->pts_base, dur, key,
                                au, (size_t)len, &hc->chunk_len);
    hc->off = 0;
    return hc->chunk ? 0 : -1;
}

static ssize_t h264_cb(void *cls, uint64_t pos, char *buf, size_t max)
{
    (void)pos;
    struct h264_ctx *hc = cls;

    if (hc->off >= hc->chunk_len) {
        if (hc->pending) {
            free(hc->chunk);
            hc->chunk = hc->pending;
            hc->chunk_len = hc->pending_len;
            hc->pending = NULL;
            hc->off = 0;
        } else if (h264_next_chunk(hc)) {
            return U_STREAM_END;
        }
    }
    size_t n = hc->chunk_len - hc->off;
    if (n > max)
        n = max;
    memcpy(buf, hc->chunk + hc->off, n);
    hc->off += n;
    return (ssize_t)n;
}

static void h264_free_cb(void *cls)
{
    struct h264_ctx *hc = cls;
    cam_h264_client_close(hc->cl);
    mp4mux_free(hc->mux);
    free(hc->chunk);
    free(hc->pending);
    free(hc);
}

static int do_h264(cam_id_t cam, int local, struct _u_response *res)
{
    char err[256];
    cam_h264_client_t *cl = cam_h264_client_open(cam, local, err, sizeof(err));
    if (!cl)
        return reply_error(res, cam_err_status(err), err);

    struct h264_ctx *hc = calloc(1, sizeof(*hc));
    if (!hc) {
        cam_h264_client_close(cl);
        return reply_error(res, 500, "out of memory");
    }
    hc->cl = cl;

    /* Block for the first access unit here, so the codec string (from
     * the SPS) can travel in a response header and the init segment
     * precedes frame one. A machine whose H.264 encoder is missing or
     * refused answers 503 instead of an empty stream. */
    const uint8_t *au;
    uint64_t pts;
    int key;
    long len = cam_h264_next(cl, &au, &pts, &key);
    uint8_t params[512];
    size_t plen = len < 0 ? 0 : cam_h264_params(params, sizeof(params));
    if (len < 0 || plen == 0) {
        h264_free_cb(hc);
        return reply_error(res, 503, "H.264 stream unavailable "
                           "(the MJPEG stream still works)");
    }
    struct cam_status st;
    cam_get_status(&st);
    hc->mux = mp4mux_new(st.stream_w, st.stream_h);
    if (!hc->mux || !mp4mux_feed_params(hc->mux, params, plen)) {
        h264_free_cb(hc);
        return reply_error(res, 500, "H.264 parameter sets unusable");
    }
    size_t init_len = 0, frag_len = 0;
    uint8_t *init = mp4mux_init_segment(hc->mux, &init_len);
    hc->pts_base = pts;
    hc->prev_pts = pts;
    uint8_t *frag = mp4mux_fragment(hc->mux, ++hc->frag_seq, 0,
                                    90000 / 15, key, au, (size_t)len,
                                    &frag_len);
    if (!init || !frag) {
        free(init);
        free(frag);
        h264_free_cb(hc);
        return reply_error(res, 500, "out of memory");
    }
    hc->chunk = init;
    hc->chunk_len = init_len;
    hc->off = 0;
    hc->pending = frag;
    hc->pending_len = frag_len;

    ulfius_add_header_to_response(res, "Content-Type", "video/mp4");
    ulfius_add_header_to_response(res, "X-H264-Codec",
                                  mp4mux_codec(hc->mux));
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    ulfius_set_stream_response(res, 200, h264_cb, h264_free_cb,
                               U_STREAM_SIZE_UNKNOWN, 64 * 1024, hc);
    return U_CALLBACK_CONTINUE;
}

/* Camera failures that reflect machine state rather than a fault answer
 * 409 (the request conflicts with how the machine is right now, and the
 * fix is to change that): the mux is held by another viewer, or the lid
 * is open and the privacy gate refuses to capture. Everything else is a
 * 503 - the camera could not be brought up. */
static unsigned cam_err_status(const char *err)
{
    return (strstr(err, "busy") || !strcmp(err, CAM_ERR_LID)) ? 409 : 503;
}

static int do_stream(cam_id_t cam, int local, double fps, int lamp, int background,
                     struct _u_response *res)
{
    char err[256];
    cam_client_t *cl = cam_client_open(cam, local, fps, lamp, err, sizeof(err));
    if (!cl)
        return reply_error(res, cam_err_status(err), err);

    struct stream_ctx *sc = calloc(1, sizeof(*sc));
    if (!sc) {
        cam_client_close(cl);
        return reply_error(res, 500, "out of memory");
    }
    sc->cl = cl;
    sc->background = background;

    ulfius_add_header_to_response(res, "Content-Type",
        "multipart/x-mixed-replace; boundary=" BOUNDARY);
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    ulfius_set_stream_response(res, 200, stream_cb, stream_free_cb,
                               U_STREAM_SIZE_UNKNOWN, 64 * 1024, sc);
    return U_CALLBACK_CONTINUE;
}

static int do_snapshot(cam_id_t cam, int full, int quality, int lamp, int local,
                       struct _u_response *res)
{
    uint8_t *jpg = NULL;
    size_t len = 0;
    char err[256];
    if (cam_snapshot(cam, full, quality, lamp, local, &jpg, &len, err, sizeof(err)))
        return reply_error(res, cam_err_status(err), err);
    ulfius_set_binary_body_response(res, 200, (const char *)jpg, len);
    ulfius_add_header_to_response(res, "Content-Type", "image/jpeg");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    free(jpg);
    return U_CALLBACK_CONTINUE;
}

/* ------------------------------------------------------------ callbacks */

static int cb_stream(const struct _u_request *req, struct _u_response *res,
                     void *user_data)
{
    (void)user_data;
    if (!auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    int ok;
    cam_id_t cam = parse_cam(req, &ok);
    if (!ok)
        return reply_error(res, 400, "cam must be 'lid' or 'head'");
    /* fps paces this viewer alone (1 to 15; none: every frame the engine
     * makes); lamp lights the camera while it watches (0 to 1023). */
    double fps = 0;
    int lamp = -1;
    const char *v;
    if ((v = u_map_get(req->map_url, "fps")) != NULL) {
        char *end;
        fps = strtod(v, &end);
        if (*end || !(fps >= 1 && fps <= 15))
            return reply_error(res, 400, "fps must be 1..15");
    }
    if ((v = u_map_get(req->map_url, "lamp")) != NULL) {
        lamp = atoi(v);
        if (lamp < 0 || lamp > 1023)
            return reply_error(res, 400, "lamp must be 0..1023");
    }
    /* background=1 marks a program's stream (a package page's), as on a
     * snapshot: refused while a job is armed, and ended when one arms. The
     * operator's own live view is unmarked. */
    int background = 0;
    if ((v = u_map_get(req->map_url, "background")) != NULL) {
        if (strcmp(v, "1") && strcmp(v, "0"))
            return reply_error(res, 400, "background must be '0' or '1'");
        background = !strcmp(v, "1");
        if (background && cool_armed())
            return reply_error(res, 409, CAM_ERR_ARMED);
    }
    return do_stream(cam, auth_local_viewer(req), fps, lamp, background, res);
}

static int cb_h264(const struct _u_request *req, struct _u_response *res,
                   void *user_data)
{
    (void)user_data;
    if (!auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    int ok;
    cam_id_t cam = parse_cam(req, &ok);
    if (!ok)
        return reply_error(res, 400, "cam must be 'lid' or 'head'");
    return do_h264(cam, auth_local_viewer(req), res);
}

static int cb_snapshot(const struct _u_request *req, struct _u_response *res,
                       void *user_data)
{
    (void)user_data;
    if (!auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    int ok;
    cam_id_t cam = parse_cam(req, &ok);
    if (!ok)
        return reply_error(res, 400, "cam must be 'lid' or 'head'");

    int full = 1;
    const char *v = u_map_get(req->map_url, "res");
    if (v) {
        if (!strcmp(v, "half"))
            full = 0;
        else if (strcmp(v, "full"))
            return reply_error(res, 400, "res must be 'full' or 'half'");
    }
    int quality = SNAP_Q_DEF;
    if ((v = u_map_get(req->map_url, "q")) != NULL) {
        quality = atoi(v);
        if (quality < 1 || quality > 100)
            return reply_error(res, 400, "q must be 1..100");
    }
    int lamp = -1;
    if ((v = u_map_get(req->map_url, "lamp")) != NULL) {
        lamp = atoi(v);
        if (lamp < 0 || lamp > 1023)
            return reply_error(res, 400, "lamp must be 0..1023");
    }
    /* background=1 marks a capture nobody is waiting for - a program's,
     * not an operator's. It yields to a viewer rather than freezing one:
     * a snapshot borrows the mux for a frame, and a stream stutters for
     * a few seconds while it does. An operator's own snapshot is
     * unmarked and still wins, as it always did.
     *
     * It also waits out an armed window. A capture costs kernel-side work
     * beside the step stream that a thread priority does not cover, which
     * is why no extension service runs through a window either; a program
     * that wants a picture is not the person standing at the machine, and
     * its picture can wait for the cut to end. */
    if ((v = u_map_get(req->map_url, "background")) != NULL) {
        if (strcmp(v, "1") && strcmp(v, "0"))
            return reply_error(res, 400, "background must be '0' or '1'");
        if (!strcmp(v, "1")) {
            if (cool_armed())
                return reply_error(res, 409, CAM_ERR_ARMED);
            struct cam_status st;
            cam_get_status(&st);
            if (st.clients + st.h264_clients > 0)
                return reply_error(res, 409, CAM_ERR_WATCHED);
        }
    }
    return do_snapshot(cam, full, quality, lamp, auth_local_viewer(req), res);
}

static int cb_status(const struct _u_request *req, struct _u_response *res,
                     void *user_data)
{
    (void)user_data;
    if (!auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    struct cam_status st;
    cam_get_status(&st);
    char body[1024];
    snprintf(body, sizeof(body),
             "{\"running\":%s,\"cam\":\"%s\",\"clients\":%d,"
             "\"frames\":%llu,\"fps\":%.1f,\"fps_cap\":%.1f,"
             "\"hw_fps_skip\":%s,"
             "\"encoder\":\"%s\",\"convert\":\"%s\",\"buffers\":\"%s\","
             "\"sensor\":\"%s\","
             "\"stream\":{\"width\":%d,\"height\":%d},"
             "\"snapshot\":{\"width\":%d,\"height\":%d},"
             "\"h264\":{\"active\":%s,\"clients\":%d},"
             "\"health\":{\"captured\":%llu,\"corrupt\":%llu,"
             "\"restarts\":%u,\"withheld\":%llu},"
             "\"timing\":{\"latency_ms\":%.1f,\"convert_ms\":%.1f,"
             "\"copy_ms\":%.1f,\"encode_ms\":%.1f,\"skipped\":%llu},"
             "\"capture_allowed\":%s,\"stopped_by_lid\":%s}",
             st.running ? "true" : "false", cam_name(st.cam), st.clients,
             (unsigned long long)st.seq, st.fps, st.fps_cap,
             st.hw_skip ? "true" : "false",
             st.vpu ? "vpu" : "software",
             st.gpu ? "gpu" : "cpu",
             st.cached ? "cached" : "uncached", st.sensor,
             st.stream_w, st.stream_h, st.snap_w, st.snap_h,
             st.h264_up ? "true" : "false", st.h264_clients,
             (unsigned long long)st.frames, (unsigned long long)st.corrupt,
             st.recoveries, (unsigned long long)st.withheld,
             st.latency_ms, st.convert_ms, st.copy_ms, st.encode_ms,
             (unsigned long long)st.skipped,
             st.lid_closed ? "true" : "false",
             st.lid_stopped ? "true" : "false");
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

/* ------------------------------------------------------------- settings */

/* Machine settings shared with the grblHAL-glowforge controller and the
 * gfhome homing runner through /data/forgefirm/forgefirm.conf. The controller
 * re-reads the file on every $H and the runner at every session start,
 * so changes apply without restarts. Every key is validated here; an
 * empty value removes the key (back to the built-in default) and must
 * arrive as a query parameter - zero-length form-body values never
 * reach the body map. Secret keys are write-only: GET reports
 * "<key>_set" instead of the value. */

static int valid_homing_mode(const char *v)
{
    /* manual needs no cloud, no camera, and no hardware: it is always
     * available. It is never a fallback, though: it asserts a position the
     * machine cannot verify, so only the operator chooses it. */
    return !strcmp(v, "none") || !strcmp(v, "gfcloud") ||
           !strcmp(v, "manual") || !strcmp(v, "switches");
}

static int valid_controller_mode(const char *v)
{
    /* grbl = grblHAL over TCP:23; cloud = the Glowforge web-service stack
     * (gfcloud daemon). The two are mutually exclusive; the boot-time init
     * scripts dispatch on this key, so a change applies on the next
     * controller restart. */
    return !strcmp(v, "grbl") || !strcmp(v, "cloud");
}

/* Numeric values are short by construction; a long-but-valid string
 * (e.g. "000...0033.0") is rejected here so the settings-report buffer
 * math can never be driven to overflow by an accepted value. */
#define VALUE_MAX_LEN 16

static int valid_mm(const char *v)
{
    char *end;
    if (strlen(v) > VALUE_MAX_LEN)
        return 0;
    double f = strtod(v, &end);
    return end != v && *end == '\0' && f >= -1000.0 && f <= 1000.0;
}

/* The work envelope's far edge in X or Y, as the bed check measured it;
 * the controller holds it to its own bound (the travel plus 30 mm). */
static int valid_envelope(const char *v)
{
    char *end;
    if (strlen(v) > VALUE_MAX_LEN)
        return 0;
    double f = strtod(v, &end);
    return end != v && *end == '\0' && f >= 50.0 && f <= 600.0;
}

/* A manual home's offset: how far X0 Y0 lies in front of the gantry stops.
 * Never negative. */
static int valid_mm_nonneg(const char *v)
{
    char *end;
    if (strlen(v) > VALUE_MAX_LEN)
        return 0;
    double f = strtod(v, &end);
    return end != v && *end == '\0' && f >= 0.0 && f <= 1000.0;
}

static int valid_timeout(const char *v)
{
    char *end;
    if (strlen(v) > VALUE_MAX_LEN)
        return 0;
    long t = strtol(v, &end, 10);
    return end != v && *end == '\0' && t >= 30 && t <= 3600;
}

static int valid_serial(const char *v)
{
    size_t n = strlen(v);
    if (n < 1 || n > 12)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (v[i] < '0' || v[i] > '9')
            return 0;
    return 1;
}

static int valid_password(const char *v)
{
    if (strlen(v) != 64)
        return 0;
    for (int i = 0; i < 64; i++)
        if (!isxdigit((unsigned char)v[i]))
            return 0;
    return 1;
}

static int valid_units(const char *v)
{
    return !strcmp(v, "metric") || !strcmp(v, "imperial");
}

/* WiFi regulatory region: ISO 3166-1 alpha-2, or "00" for the world
 * domain */
static int valid_country(const char *v)
{
    if (!strcmp(v, "00"))
        return 1;
    return strlen(v) == 2 &&
           v[0] >= 'A' && v[0] <= 'Z' && v[1] >= 'A' && v[1] <= 'Z';
}

/* Cooling tunables (consumed by the controller per flood start). The
 * ranges are wide on purpose - these exist for per-machine calibration
 * (pump wear, replacement coolant) - but still bounded to values the
 * hardware can mean something by. */
static int valid_range(const char *v, double lo, double hi)
{
    char *end;
    if (strlen(v) > VALUE_MAX_LEN)
        return 0;
    double f = strtod(v, &end);
    return end != v && *end == '\0' && f >= lo && f <= hi;
}

/* The coolant flow watch's hold: the step and the duty limits, to the
 * ranges flowcalc.h gives the reasons for (the watch holds the same). */
static int valid_flow_hold_c(const char *v)
{
    return valid_range(v, FLOWCALC_HOLD_C_LO, FLOWCALC_HOLD_C_HI);
}
static int valid_flow_duty_min(const char *v)
{
    return valid_range(v, FLOWCALC_DUTY_MIN_LO, FLOWCALC_DUTY_MIN_HI);
}
static int valid_flow_duty_max(const char *v)
{
    return valid_range(v, FLOWCALC_DUTY_MAX_LO, FLOWCALC_DUTY_MAX_HI);
}

/* The gate settings (the coolant ceiling and its resume gate, the
 * floors and the watches) validate against the one table in gates.c:
 * a wide legal range whose far end turns the gate off by value, and a
 * recommended band the panel warns outside of. The rest of the cooling
 * keys are bounded to what the engine can mean by them. */
static int valid_gate(const char *key, const char *v)
{
    return gate_parse(gate_setting_find(key), v, NULL);
}
static int valid_temp_max(const char *v)   { return valid_gate("cool_temp_max", v); }
static int valid_temp_resume(const char *v){ return valid_gate("cool_temp_resume", v); }
static int valid_temp_critical(const char *v){ return valid_gate("cool_temp_critical_c", v); }
static int valid_temp_min(const char *v)   { return valid_gate("cool_temp_min", v); }
static int valid_temp_start(const char *v) { return valid_gate("cool_temp_start", v); }
static int valid_tec_on(const char *v)     { return valid_gate("cool_tec_on_c", v); }
static int valid_tec_off(const char *v)    { return valid_gate("cool_tec_off_c", v); }
static int valid_tec_present(const char *v){ return !strcmp(v, "0") || !strcmp(v, "1"); }
/* The intake fans fitted: the setup's airflow check writes it. */
static int valid_intake_fans(const char *v){ return !strcmp(v, "1") || !strcmp(v, "2"); }
/* The coolant sensors' per-machine correction, a settings-file value
 * within COOL_TEMP_OFFSET_MAX_C either way, held to the same length as
 * every numeric value; no setup step writes it. The engine reads it to
 * the same rule. */
static int valid_temp_offset(const char *v)
{
    return valid_range(v, -COOL_TEMP_OFFSET_MAX_C, COOL_TEMP_OFFSET_MAX_C);
}
static int valid_fire_q1a(const char *v)   { return valid_gate("cool_fire_q1_alert", v); }
static int valid_fire_q1c(const char *v)   { return valid_gate("cool_fire_q1_critical", v); }
static int valid_fire_q2a(const char *v)   { return valid_gate("cool_fire_q2_alert", v); }
static int valid_fire_q2c(const char *v)   { return valid_gate("cool_fire_q2_critical", v); }
static int valid_accel_xa(const char *v)   { return valid_gate("cool_accel_x_alert", v); }
static int valid_accel_ya(const char *v)   { return valid_gate("cool_accel_y_alert", v); }
static int valid_accel_ab(const char *v)   { return valid_gate("cool_accel_abort", v); }
static int valid_exhaust_rpm(const char *v) { return valid_gate("cool_tach_exhaust_min_rpm", v); }
static int valid_intake_rpm(const char *v)  { return valid_gate("cool_tach_intake_min_rpm", v); }
static int valid_air_rpm(const char *v)     { return valid_gate("cool_tach_air_assist_min_rpm", v); }
static int valid_purge_cur(const char *v)   { return valid_gate("cool_purge_min_current", v); }
static int valid_grace_s(const char *v)     { return valid_gate("cool_fan_grace_s", v); }
/* ADC counts at the air-assist run duty; the bench measured about 20. */
static int valid_aa_offset(const char *v)  { return valid_range(v, 0, COOL_AA_OFFSET_MAX_COUNTS); }
static int valid_cool_s(const char *v)     { return valid_range(v, 0, COOL_COOLDOWN_SETTING_MAX_S); }

/* GRBL-mode tunables, read by the controller from the same file. The
 * button wait runs with the laser latch unlocked and the controller
 * refuses an unbounded value, so the range here matches its clamp; the
 * disarm grace and the rail settle are bounded to what the machine can
 * mean by them. */
static int valid_button_s(const char *v)   { return valid_range(v, 1, 3600); }
static int valid_disarm_s(const char *v)   { return valid_range(v, 1, 3600); }

/* The laser dose floor in percent of full (loaded into $35 at every
 * precompute: the lowest density that marks), and the density model's
 * base period and shortest pulse in machine ticks (the stream caps the
 * period at 1024). Density is the only dose model; the analog rendering
 * exists solely as the controller's host-test reference. */
static int valid_floor_pct(const char *v)  { return valid_range(v, 0, 100); }
/* The measured dose curve: "off" or density:light percent pairs
 * ("10:0.5,...,100:100"); the controller validates the shape and falls
 * back loudly, this only bounds the alphabet and the length. */
static int valid_corner_gamma(const char *v) { return valid_range(v, 0.25, 4); }
/* The focus model in the lens's half-steps from its bottom stop: the
 * step where the lens is 2 in from the bed (under it when negative)
 * and the half-steps per mm of material (the count over the carriage's
 * 12.32 mm of travel, about 2.8). */
static int valid_edge_z(const char *v)      { return valid_range(v, -20, 20); }
static int valid_park_z(const char *v)      { return valid_range(v, -5, 10); }
static int valid_stop_steps(const char *v)  { return valid_range(v, 1, 40); }
static int valid_dose_curve(const char *v)
{
    size_t n = strlen(v);
    if (n == 0 || n > 180)
        return 0;
    if (!strcmp(v, "off"))
        return 1;
    for (size_t i = 0; i < n; i++)
        if (!((v[i] >= '0' && v[i] <= '9') || v[i] == ':' || v[i] == ',' || v[i] == '.'))
            return 0;
    return 1;
}
static int valid_pulse_ticks(const char *v){ return valid_range(v, 1, 1024); }
static int valid_settle_s(const char *v)   { return valid_range(v, 0, 30); }

/* The lid lamp's idle level (PWM 0-255; unset = 240). Applied live. */
static int valid_lamp(const char *v)       { return valid_range(v, 0, 255); }

/* The speaker's volume, a whole number 0-100 (unset = 60); 0 leaves only
 * the siren, which plays at full level whatever this says. The player
 * reads it at a play's start. */
static int valid_volume(const char *v)
{
    if (!v[0] || strlen(v) > 3)
        return 0;
    for (const char *p = v; *p; p++)
        if (*p < '0' || *p > '9')
            return 0;
    return atoi(v) <= 100;
}

/* Cloud-mode print pause: pulse ticks retraced (laser off) on the button
 * press, and the laser-off lead the resume runs before re-enabling
 * (unset = the factory's 2000 / 1950). The kernel reserves 32 KiB of
 * ring for the backtrack; both stay well inside it. The floor is the
 * resume's acceleration at a 10 kHz print tick and the kernel's default
 * ramp (424 ticks), rounded up: a smaller value cannot lead a print at that
 * tick out of the ramp. It is a floor only. The cloud client lengthens a
 * lead to the ramp at the tick and ramp in force, and the kernel refuses
 * a lead shorter than that. */
static int valid_ticks(const char *v)      { return valid_range(v, 500, 30000); }
/* How long a cloud print may be held on the cooling verdict before it is
 * canceled: the engine's fail tiers never offer a resume. */
static int valid_hold_s(const char *v)     { return valid_range(v, 60, 7200); }

/* Cloud-mode download guards: bytes of pulse body the client will hold in
 * memory (unset = 32 MiB warn, 128 MiB refuse; 0 lifts either). The body is
 * the job as the service compressed it, tens to one, so these bound this
 * machine's memory and not the length of a job: a job longer than the ring
 * is fed as it plays. A gigabyte is well past any real ceiling and is here
 * so a typo cannot ask for one. */
static int valid_pulse_bytes(const char *v) { return valid_range(v, 0, 1073741824); }

/* GRBL mode: what a lid or interlock open does to a running job -
 * "cancel" (the factory's abort + return to the job start; unset = this)
 * or "hold" (stock grblHAL door hold, cycle start resumes). */
static int valid_lid_policy(const char *v) { return !strcmp(v, "cancel") || !strcmp(v, "hold"); }

/* The XY microstep mode (8, 16 or 32; unset = 32). One number both
 * controllers read at their start: the GRBL controller derives
 * $100/$101, its machine tick and the kernel stop ramp from it. The
 * key is applied at the next controller start; a change from the panel
 * restarts an idle GRBL controller on the spot. Cloud mode runs at the
 * service's own x8 whatever the key says. */
static int valid_xy_microsteps(const char *v)
{
    return !strcmp(v, "8") || !strcmp(v, "16") || !strcmp(v, "32");
}
/* The mode an unset key runs at: the GRBL controller's
 * XY_MICROSTEPS_DEFAULT (grblHAL-glowforge src/boards/glowforge.h). */
#define XY_MICROSTEPS_UNSET "32"

/* Two 0/1 switches. cloud_enabled: the owner's decision from the cloud
 * wizard; while it is 0 the cloud controller, the cloud homing method
 * and the cloud tab do not exist. panel_open_reads: the read-only
 * routes (status, the cameras) answer any LAN client (unset = 1, so
 * a Grbl sender reads the camera); 0 closes them to a login or this host. */
static int valid_bool(const char *v)       { return !strcmp(v, "0") || !strcmp(v, "1"); }

/* Logging: per-logger disk and remote levels (each off|error|warning|
 * notice|info|debug) and the remote syslog target. Read at boot by
 * `forgectrl --render-syslog` (rsyslog rules) and by each process for
 * its own emit level, so a change applies at the next reboot. */

static const struct {
    const char *key;
    int (*valid)(const char *);
    int secret;
} setting_defs[] = {
    { "controller_mode",        valid_controller_mode, 0 },
    { "homing_mode",            valid_homing_mode, 0 },
    { "gfcloud_home_x",         valid_mm,          0 },
    { "gfcloud_home_y",         valid_mm,          0 },
    { "manual_home_x",          valid_mm_nonneg,   0 },
    { "manual_home_y",          valid_mm_nonneg,   0 },
    { "manual_home_release",    valid_bool,        0 },
    { "envelope_x_mm",          valid_envelope,    0 },
    { "envelope_y_mm",          valid_envelope,    0 },
    { "gfcloud_home_timeout_s", valid_timeout,     0 },
    { "gf_serial",              valid_serial,      0 },
    { "gf_password",            valid_password,    1 },
    { "ui_units",               valid_units,       0 },
    { "wifi_country",           valid_country,     0 },
    { "cool_aa_offset_counts",  valid_aa_offset,   0 },
    { "cool_temp_max",          valid_temp_max,    0 },
    { "cool_temp_resume",       valid_temp_resume, 0 },
    { "cool_temp_critical_c",   valid_temp_critical, 0 },
    { "cool_temp_min",          valid_temp_min,    0 },
    { "cool_temp_start",        valid_temp_start,  0 },
    { "cool_tec_present",       valid_tec_present, 0 },
    { "cool_flow_watch",        valid_bool,        0 },
    { "cool_flow_hold_c",       valid_flow_hold_c, 0 },
    { "cool_flow_duty_min",     valid_flow_duty_min, 0 },
    { "cool_flow_duty_max",     valid_flow_duty_max, 0 },
    { "cool_temp_offset_c",     valid_temp_offset, 0 },
    { "cool_tec_on_c",          valid_tec_on,      0 },
    { "cool_tec_off_c",         valid_tec_off,     0 },
    { "cool_fire_q1_alert",     valid_fire_q1a,    0 },
    { "cool_fire_q1_critical",  valid_fire_q1c,    0 },
    { "cool_fire_q2_alert",     valid_fire_q2a,    0 },
    { "cool_fire_q2_critical",  valid_fire_q2c,    0 },
    { "cool_accel_x_alert",     valid_accel_xa,    0 },
    { "cool_accel_y_alert",     valid_accel_ya,    0 },
    { "cool_accel_abort",       valid_accel_ab,    0 },
    { "cool_cooldown_s",        valid_cool_s,      0 },
    { "cool_cooldown_max_s",    valid_cool_s,      0 },
    { "cool_tach_exhaust_min_rpm",    valid_exhaust_rpm, 0 },
    { "cool_tach_intake_min_rpm",     valid_intake_rpm,  0 },
    { "cool_intake_fans",             valid_intake_fans, 0 },
    { "cool_tach_air_assist_min_rpm", valid_air_rpm,     0 },
    { "cool_purge_min_current",       valid_purge_cur,   0 },
    { "cool_fan_grace_s",             valid_grace_s,     0 },
    { "laser_button_timeout_s", valid_button_s,    0 },
    { "laser_disarm_s",         valid_disarm_s,    0 },
    { "laser_floor_density",    valid_floor_pct,   0 },
    { "laser_dose_curve",       valid_dose_curve,  0 },
    { "laser_corner_gamma",     valid_corner_gamma, 0 },
    { "lens_hall_edge_z_mm",    valid_edge_z,      0 },
    { "lens_park_z_mm",         valid_park_z,      0 },
    { "lens_stop_below_steps",  valid_stop_steps,  0 },
    { "lens_stop_above_steps",  valid_stop_steps,  0 },
    { "tray_offset_mm",         tray_offset_valid, 0 },
    { "laser_pulse_ticks",      valid_pulse_ticks, 0 },
    { "laser_pulse_min_ticks",  valid_pulse_ticks, 0 },
    { "rail_settle_s",          valid_settle_s,    0 },
    { "lid_lamp_idle",          valid_lamp,        0 },
    { "lid_cam_mirror",         valid_bool,        0 },
    { "lid_cam_flip",           valid_bool,        0 },
    { "sound_volume",           valid_volume,      0 },
    { "cloud_pause_backtrack_ticks", valid_ticks,  0 },
    { "cloud_resume_lead_ticks",     valid_ticks,  0 },
    { "cloud_hold_max_s",            valid_hold_s, 0 },
    { "pulse_warn_threshold_bytes",   valid_pulse_bytes, 0 },
    { "pulse_reject_threshold_bytes", valid_pulse_bytes, 0 },
    { "lid_policy",             valid_lid_policy,  0 },
    { "xy_microsteps",          valid_xy_microsteps, 0 },
    { "cloud_enabled",          valid_bool,        0 },
    { "ext_enabled",            valid_bool,        0 },
    { "panel_open_reads",       valid_bool,        0 },
    { "log_forgectrl_disk",     logs_valid_level,  0 },
    { "log_forgectrl_remote",   logs_valid_level,  0 },
    { "log_sensors_disk",       logs_valid_level,  0 },
    { "log_sensors_remote",     logs_valid_level,  0 },
    { "log_grblhal_disk",       logs_valid_level,  0 },
    { "log_grblhal_remote",     logs_valid_level,  0 },
    { "log_gfcloud_disk",       logs_valid_level,  0 },
    { "log_gfcloud_remote",     logs_valid_level,  0 },
    { "log_gfhome_disk",        logs_valid_level,  0 },
    { "log_gfhome_remote",      logs_valid_level,  0 },
    { "log_forgeext_disk",      logs_valid_level,  0 },
    { "log_forgeext_remote",    logs_valid_level,  0 },
    { "log_kernel_disk",        logs_valid_level,  0 },
    { "log_kernel_remote",      logs_valid_level,  0 },
    { "log_system_disk",        logs_valid_level,  0 },
    { "log_system_remote",      logs_valid_level,  0 },
    { "syslog_server",          logs_valid_server, 0 },
    { "syslog_port",            logs_valid_port,   0 },
    { "syslog_proto",           logs_valid_proto,  0 },
};
#define N_SETTINGS (sizeof(setting_defs) / sizeof(*setting_defs))

int setting_valid(const char *key, const char *val)
{
    if (!key || !val)
        return 0;
    for (size_t i = 0; i < N_SETTINGS; i++)
        if (!strcmp(setting_defs[i].key, key))
            return !val[0] || setting_defs[i].valid(val);
    return 0;
}

/* The settings as text for the log export: one "key = value" per line,
 * secrets shown only as set/unset. */
static void settings_snapshot(FILE *out)
{
    char val[192];            /* the longest legal value: a 180-character dose curve */
    for (size_t i = 0; i < N_SETTINGS; i++) {
        int have = settings_get(setting_defs[i].key, val, sizeof(val)) == 0 &&
                   setting_defs[i].valid(val);
        if (setting_defs[i].secret)
            fprintf(out, "%s = %s\n", setting_defs[i].key,
                    have ? "<set>" : "<unset>");
        else
            fprintf(out, "%s = %s\n", setting_defs[i].key, have ? val : "");
    }
}

/* The setup record for the log export, indented so the
 * sanitizer sees one value per line. */
static void record_snapshot(FILE *out)
{
    char *text = setup_record_dump(1);
    if (!text)
        return;
    fputs(text, out);
    fputc('\n', out);
    free(text);
}

/* The record for a sanitized export: the account's name is the owner's
 * own and goes, as the machine's identifiers do. The sanitizer takes it
 * as a known value across the bundle (logs.c), and it is taken out of
 * the record by its key as well, which also covers a name too short
 * for the known-value pass. A full export keeps it. */
static void record_snapshot_sanitized(FILE *out)
{
    json_t *rec = setup_record_copy();
    if (!rec)
        return;
    json_t *a = json_object_get(rec, "account");
    if (json_is_object(a) && json_object_get(a, "name"))
        json_object_set_new(a, "name", json_string("<ACCOUNT>"));
    char *text = json_dumps(rec, JSON_INDENT(2) | JSON_SORT_KEYS);
    json_decref(rec);
    if (!text)
        return;
    fputs(text, out);
    fputc('\n', out);
    free(text);
}

/* WiFi radio policy, applied at startup and whenever the wifi_country
 * setting changes. The stored region (unset = "00", the world domain)
 * goes to cfg80211 as the user regulatory hint; power save is pinned
 * off - on a mains-powered machine it only adds latency. */
void apply_wifi(int set_region)
{
    if (ff_host_test())     /* a host-test run leaves the radio alone */
        return;
    char cc[8], cmd[48];
    if (settings_get("wifi_country", cc, sizeof(cc)) != 0 ||
        !valid_country(cc))
        snprintf(cc, sizeof(cc), "00");
    /* Reload the database first: when cfg80211 initialized before the
     * rootfs was mounted, its boot-time regulatory.db load failed and
     * stays failed until an explicit reload. */
    (void)!system("iw reg reload >/dev/null 2>&1");
    /* The kernel already defaults to the world domain; hinting 00 on
     * top of it only produces a cosmetic "country 98" intersection.
     * 00 is set only to revert from a previously applied region. */
    if (set_region || strcmp(cc, "00")) {
        snprintf(cmd, sizeof(cmd), "iw reg set %s >/dev/null 2>&1", cc);
        if (system(cmd) != 0)
            fflog(LOG_ERR, "iw reg set %s failed", cc);
    }
    if (system("iw dev wlan0 set power_save off >/dev/null 2>&1") != 0)
        fflog(LOG_ERR, "wifi power_save off failed");
}

/* Machine identity, derived from the i.MX6 OCOTP fuses exactly like
 * the factory firmware: the serial is fuse word HW_OCOTP_MAC0 (nvmem
 * word 34 on the mainline imx-ocotp driver; hex text on the legacy
 * fsl_otp path), and the factory hostname is that serial encoded
 * base-23 over the alphabet BCDFGHJKMQRTVWXY2346789, up to six
 * characters, split XXX-YYY. The GUI always identifies the machine by
 * this fuse identity - the gf_serial setting overrides only what is
 * sent to the Glowforge cloud. GF_FUSE_SERIAL, set and not empty, is
 * the serial instead (a host has no fuses): an integer that is not 0
 * (base 0), else no serial; the fuses are not read either way. Read
 * once, at the first call. */
unsigned long fuse_serial(void)
{
    static unsigned long cached;
    static int tried;
    if (!tried) {
        tried = 1;
        const char *ov = getenv("GF_FUSE_SERIAL");
        if (ov && *ov) {
            char *end;
            errno = 0;
            unsigned long v = strtoul(ov, &end, 0);
            cached = isdigit((unsigned char)ov[0]) && !*end && !errno ? v : 0;
            return cached;
        }
        FILE *f = fopen("/sys/bus/nvmem/devices/imx-ocotp0/nvmem", "rb");
        if (f) {
            unsigned char w[4];
            if (fseek(f, 136, SEEK_SET) == 0 && fread(w, 1, 4, f) == 4)
                cached = (unsigned long)w[0] | ((unsigned long)w[1] << 8) |
                         ((unsigned long)w[2] << 16) |
                         ((unsigned long)w[3] << 24);
            fclose(f);
        } else if ((f = fopen("/sys/fsl_otp/HW_OCOTP_MAC0", "r")) != NULL) {
            if (fscanf(f, "%lx", &cached) != 1)
                cached = 0;
            fclose(f);
        }
    }
    return cached;
}

/* Fuse password: the eight SRK words (nvmem bank 3 words 0-7, byte
 * offset 96) as 64 hex digits - what the machine signs in to the
 * Glowforge service with. Read on demand only (the fuse-identity
 * viewer), never included in routine polls. */
int fuse_password(char *buf, size_t len)
{
    buf[0] = '\0';
    if (len < 65)
        return -1;
    FILE *f = fopen("/sys/bus/nvmem/devices/imx-ocotp0/nvmem", "rb");
    if (f) {
        unsigned char w[32];
        int ok = fseek(f, 96, SEEK_SET) == 0 && fread(w, 1, 32, f) == 32;
        fclose(f);
        if (!ok)
            return -1;
        for (int i = 0; i < 8; i++)
            snprintf(buf + i * 8, 9, "%08lx",
                     (unsigned long)w[i * 4] |
                     ((unsigned long)w[i * 4 + 1] << 8) |
                     ((unsigned long)w[i * 4 + 2] << 16) |
                     ((unsigned long)w[i * 4 + 3] << 24));
        return 0;
    }
    for (int i = 0; i < 8; i++) {
        char path[48];
        unsigned long v;
        snprintf(path, sizeof(path), "/sys/fsl_otp/HW_OCOTP_SRK%d", i);
        if ((f = fopen(path, "r")) == NULL)
            return -1;
        int ok = fscanf(f, "%lx", &v) == 1;
        fclose(f);
        if (!ok)
            return -1;
        snprintf(buf + i * 8, 9, "%08lx", v);
    }
    return 0;
}

void machine_id(char *buf, size_t len)
{
    static char cached[16];
    if (!cached[0]) {
        unsigned long serial = fuse_serial();
        if (serial) {
            static const char alpha[] = "BCDFGHJKMQRTVWXY2346789";
            char enc[8];
            int n = 0;
            while (serial > 0 && n < 6) {
                enc[n++] = alpha[serial % 23];
                serial /= 23;
            }
            int o = 0;
            for (int i = n - 1; i >= 0; i--) {
                cached[o++] = enc[i];
                if (i == n - 3 && i > 0)
                    cached[o++] = '-';
            }
            cached[o] = '\0';
        }
    }
    snprintf(buf, len, "%s", cached);
}

/* /etc/forgefirm-version: written by the image build (release version,
 * or build timestamp + dev tag). Sanitized for direct JSON embedding. */
void read_fw_version(char *buf, size_t len)
{
    buf[0] = '\0';
    FILE *f = fopen("/etc/forgefirm-version", "r");
    if (!f)
        return;
    if (!fgets(buf, (int)len, f))
        buf[0] = '\0';
    fclose(f);
    size_t o = 0;
    for (size_t i = 0; buf[i]; i++)
        if (buf[i] >= ' ' && buf[i] != '"' && buf[i] != '\\')
            buf[o++] = buf[i];
    while (o > 0 && buf[o - 1] == ' ')
        o--;
    buf[o] = '\0';
}

/* Append into a fixed buffer, keeping the running offset within bounds:
 * snprintf returns the would-have-written length, so an unclamped
 * accumulator can run past the buffer and underflow the next
 * `size - off`. Clamped here so every subsequent append is a safe no-op
 * once the buffer is full. */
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

/* A gate setting's value as the file holds it, or its default. */
static double setting_gate_value(const gate_setting_t *g, void *ctx)
{
    (void)ctx;
    char v[128];
    double out;
    if (settings_get(g->key, v, sizeof(v)) == 0 && gate_parse(g, v, &out))
        return out;
    return g->def;
}

static int reply_settings(struct _u_response *res)
{
    char body[8192], val[192], mid[16], fwver[48];
    size_t off = 0;

    read_fw_version(fwver, sizeof(fwver));
    machine_id(mid, sizeof(mid));

    append(body, sizeof(body), &off, "{");
    for (size_t i = 0; i < N_SETTINGS; i++) {
        /* A value that fails its own validator (hand-edited file) is
         * reported as unset rather than leaking arbitrary bytes into
         * the JSON. */
        int have = settings_get(setting_defs[i].key, val, sizeof(val)) == 0 &&
                   setting_defs[i].valid(val);
        if (setting_defs[i].secret)
            append(body, sizeof(body), &off, "\"%s_set\":%s,",
                   setting_defs[i].key, have ? "true" : "false");
        else
            append(body, sizeof(body), &off, "\"%s\":\"%s\",",
                   setting_defs[i].key, have ? val : "");
    }
    /* The gate settings with their ranges, bands and states, from the
     * file's values (the default where unset): what the panel renders
     * its warnings from, and the record of any gate that is off by
     * value. The engine reports the same from its resolved tunables in
     * /cool/status and /status. */
    char gates[3072];
    if (gates_json(gates, sizeof(gates), setting_gate_value, NULL) > 0)
        append(body, sizeof(body), &off, "\"gates\":%s,", gates);
    append(body, sizeof(body), &off,
           "\"version\":\"%s\",\"machine_id\":\"%s\","
           "\"tls_fingerprint\":\"%s\"}", fwver, mid, tls_fingerprint());
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

static int cb_settings_get(const struct _u_request *req,
                           struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    return reply_settings(res);
}

static int cb_machine_status(const struct _u_request *req,
                             struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char body[3072], gates[128];
    cool_gates_off_json(gates, sizeof(gates));
    char extra[256], ind[96];
    indication_json(ind, sizeof(ind));
    snprintf(extra, sizeof(extra), "\"gates_off\":%s,%s", gates, ind);
    machine_status_json(body, sizeof(body), extra);
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

/* Scoped tokens (tokens.h): the panel's token manager. Write class, all
 * three: the list names what reaches the machine, and no scoped token
 * reaches any of them. */
static const char *setting_param(const struct _u_request *req, const char *key);

static int cb_tokens_list(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char body[6144];
    if (tokens_json(body, sizeof(body)) != 0)
        return reply_error(res, 500, "the token list does not fit");
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    return U_CALLBACK_CONTINUE;
}

static int cb_tokens_create(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char token[TOKENS_TEXT_LEN + 1], id[TOKENS_ID_HEX + 1], err[160], body[256];
    const char *name = setting_param(req, "name"), *caps = setting_param(req, "caps");
    if (tokens_create(name, caps, token, id, err, sizeof(err)) != 0)
        return reply_error(res, strstr(err, "at most") ? 409 : 400, err);
    /* The one time the token leaves the machine. */
    snprintf(body, sizeof(body), "{\"id\":\"%s\",\"token\":\"%s\"}", id, token);
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    return U_CALLBACK_CONTINUE;
}

static int cb_tokens_revoke(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char err[96];
    if (tokens_revoke(setting_param(req, "id"), err, sizeof(err)) != 0)
        return reply_error(res, 404, err);
    ulfius_set_string_body_response(res, 200, "{\"revoked\":true}");
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

/* ------------------------------------------------- extension packages */

/* The operator's door to the packages (extpkg.h): what is installed and
 * how the host is doing, and one action on one package. Both are the
 * logged-in operator's and no scoped token's. The actions are taken at any
 * time, a job included: disabling a package or removing it is the way out
 * of a hold it has on that job. */
static int cb_ext_status(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char *doc = extpkg_status_json(settings_get_bool("ext_enabled", 0));
    if (!doc)
        return reply_error(res, 500, "out of memory");
    ulfius_set_string_body_response(res, 200, doc);
    free(doc);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    return U_CALLBACK_CONTINUE;
}

/* A package's interface, for the panel to put in a sandboxed frame.
 * What comes back is JSON with the page as a string: this daemon never
 * composes markup out of a package's file, and the panel is what builds
 * the frame, with the policy as the document's first element. */
static int cb_ext_ui(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    if (!settings_get_bool("ext_enabled", 0))
        return reply_error(res, 409, "extensions are off");
    char why[300];
    int status = 500;
    char *doc = extpkg_ui_json(setting_param(req, "id"), &status, why, sizeof(why));
    if (!doc)
        return reply_error(res, (unsigned)status, why[0] ? why : "no interface");
    ulfius_set_string_body_response(res, 200, doc);
    free(doc);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    return U_CALLBACK_CONTINUE;
}

/* A package's own settings, for the operator and for the package's own
 * page through the bridge. The host owns the schema and judges every
 * value; this route carries the request and nothing more. */
static int cb_ext_settings(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    const char *patch = setting_param(req, "set");
    /* A GET reads; a change is a POST. */
    if (patch && strcmp(req->http_verb, "POST"))
        return reply_error(res, 405, "a change of a package's settings is a POST");
    if (!settings_get_bool("ext_enabled", 0))
        return reply_error(res, 409, "extensions are off");
    char why[300];
    int status = 500;
    char *doc = extpkg_settings_json(setting_param(req, "id"), patch, &status, why, sizeof(why));
    if (!doc)
        return reply_error(res, (unsigned)status, why[0] ? why : "no settings");
    if (patch)
        fflog(LOG_NOTICE, "ext: the settings of %s were changed through the panel",
              setting_param(req, "id"));
    ulfius_set_string_body_response(res, 200, doc);
    free(doc);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    return U_CALLBACK_CONTINUE;
}

/* A destination the operator names for a package, or takes away: the
 * operator's own act, on the package's card, and never a frame's. */
static int cb_ext_dest(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    const char *id = setting_param(req, "id"), *action = setting_param(req, "action"), *dest = setting_param(req, "dest");
    char why[300];
    int status;
    if (extpkg_dest(id, action, dest, &status, why, sizeof(why)) != 0)
        return reply_error(res, (unsigned)status, why);
    fflog(LOG_NOTICE, "ext: %s %s: %s (by the operator, through the panel)", id, action, dest);
    return cb_ext_status(req, res, NULL);
}

/* A package's page asking its own service, through the bridge. The page
 * names the call and the panel names the package: the bridge knows which
 * frame asked, and a page reaches no service but its own. The host holds
 * the call to its form and waits a bounded time for the answer. */
static int cb_ext_call(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    if (!settings_get_bool("ext_enabled", 0))
        return reply_error(res, 409, "extensions are off");
    char why[300];
    int status = 500;
    char *doc = extpkg_call_json(setting_param(req, "id"), setting_param(req, "method"), setting_param(req, "path"),
                                 setting_param(req, "body"), &status, why, sizeof(why));
    if (!doc)
        return reply_error(res, (unsigned)status, why[0] ? why : "no answer");
    ulfius_set_string_body_response(res, 200, doc);
    free(doc);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    return U_CALLBACK_CONTINUE;
}

static int cb_ext_package(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    const char *id = setting_param(req, "id"), *action = setting_param(req, "action");
    char why[300];
    int status;
    /* A package turned off or removed asks for no press from the
     * operator's click on, whatever its service still calls before the
     * host has stopped it: its ask ends and its next ones are refused,
     * pending while the host is asked (which can take EXTPKG_TIMEOUT_S),
     * and for good once the host has taken the action, until it is turned
     * on again (btnres.h). A host that refuses the action or does not
     * answer has left the package on, so the pending entry is lifted and
     * the operator is told; a package already turned off stays so. An id
     * of no package's form bars nothing. */
    int off = id && action && extpkg_id_ok(id) &&
              (!strcmp(action, "disable") || !strcmp(action, "remove") || !strcmp(action, "remove-keep-data"));
    int pending = off && btnres_ask_bar_pending(id);
    if (extpkg_action(id, action, &status, why, sizeof(why)) != 0) {
        char said[400];
        if (pending)
            btnres_ask_unbar(id);
        if (!off)
            return reply_error(res, (unsigned)status, why);
        snprintf(said, sizeof(said), "%s: the package %s", why, status == 502 ? "may still be on" : "is still on");
        return reply_error(res, (unsigned)status, said);
    }
    if (off)
        btnres_ask_bar(id);
    if (!strcmp(action, "enable"))
        btnres_ask_unbar(id);
    fflog(LOG_NOTICE, "ext: %s %s (by the operator, through the panel)", action, id);
    return cb_ext_status(req, res, NULL);
}

/* The clock for timeouts: CLOCK_MONOTONIC, which no step of the wall
 * clock moves. */
static double mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

/* Installing a package: the archive is staged by the file sink, the host
 * says what it is, and the install carries the grants and the consent its
 * tier takes (extpkg.h). One upload at a time; one whose sender went away
 * is abandoned after a minute of silence. The staging write is gated as
 * the firmware upload's is: the machine idle and no lease in the way. */
static pthread_mutex_t extup_mu = PTHREAD_MUTEX_INITIALIZER;
static FILE *extup_fp;
static const struct _u_request *extup_owner;
static uint64_t extup_bytes;
static int extup_error;
static double extup_last;               /* the upload's last chunk, on mono_s()'s clock */
static char extup_refusal[96];
static int extup_opened;                /* extup_owner opened the staging file: its own to discard */
static int extcat_busy;                 /* a package is being fetched from the catalog into the staging file */
static int extinst_busy;                /* a package is being installed from the staging file */

static int ext_upload_sink(const struct _u_request *req, const char *data, uint64_t off, size_t size)
{
    if (!req->http_url || strncmp(req->http_url, "/ext/upload", 11) != 0 ||
        (req->http_url[11] != '\0' && req->http_url[11] != '?'))
        return 0;                       /* not ours */
    if (!auth_write_permitted(req))
        return 1;                       /* unauthorized bytes touch nothing; the handler answers them */
    pthread_mutex_lock(&extup_mu);
    if (off == 0) {
        if (extup_fp && extup_owner != req && mono_s() - extup_last < 60) {
            pthread_mutex_unlock(&extup_mu);
            return 1;                   /* the handler reports the refusal */
        }
        if (extup_fp) {
            fclose(extup_fp);
            extup_fp = NULL;
        }
        extup_owner = req;
        extup_refusal[0] = '\0';
        extup_bytes = 0;
        extup_opened = 0;
        if (lease_refusal(extup_refusal, sizeof(extup_refusal)))
            ;                           /* the holder, in words */
        else if (extcat_busy)
            snprintf(extup_refusal, sizeof(extup_refusal), "a package is being fetched from the catalog");
        else if (extinst_busy)
            snprintf(extup_refusal, sizeof(extup_refusal), "a package is being installed");
        else if (!machine_is_idle())
            snprintf(extup_refusal, sizeof(extup_refusal), "the machine is not idle");
        if (!extup_refusal[0]) {
            char dir[300];
            snprintf(dir, sizeof(dir), "%s", extpkg_stage_path());
            char *slash = strrchr(dir, '/');
            if (slash && slash != dir) {
                *slash = '\0';
                (void)mkdir(dir, 0700);
            }
            extup_fp = fopen(extpkg_stage_path(), "wb");
            if (!extup_fp)
                snprintf(extup_refusal, sizeof(extup_refusal), "cannot open the staging file");
            extup_opened = extup_fp != NULL;
        }
        extup_error = extup_refusal[0] != '\0';
    }
    if (extup_fp && extup_owner == req && !extup_error) {
        extup_last = mono_s();
        if (extup_bytes + size > EXTPKG_UPLOAD_MAX) {
            extup_error = 1;
            snprintf(extup_refusal, sizeof(extup_refusal), "the archive exceeds the size limit");
        } else if (size && fwrite(data, 1, size, extup_fp) != size) {
            extup_error = 1;
            snprintf(extup_refusal, sizeof(extup_refusal), "writing the staging file failed");
        } else {
            extup_bytes += size;
        }
    }
    pthread_mutex_unlock(&extup_mu);
    return 1;
}

static int cb_ext_upload(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    pthread_mutex_lock(&extup_mu);
    if (extup_fp && extup_owner != req) {
        pthread_mutex_unlock(&extup_mu);
        return reply_error(res, 409, "another upload is in progress");
    }
    if (extup_fp) {
        fclose(extup_fp);
        extup_fp = NULL;
    }
    int mine = extup_owner == req, err = extup_error;
    /* A request the sink refused at its first chunk opened nothing: the
     * staged package (which an install may be reading) is not its to
     * discard. */
    int opened = mine && extup_opened;
    uint64_t bytes = mine ? extup_bytes : 0;
    char why[300];
    snprintf(why, sizeof(why), "%s", mine && extup_refusal[0] ? extup_refusal : "no file data received");
    extup_owner = NULL;
    extup_opened = 0;
    pthread_mutex_unlock(&extup_mu);
    if (!mine || err || bytes == 0) {
        if (opened)
            extpkg_stage_discard();
        return reply_error(res, err && strstr(why, "idle") ? 409 : 400, why);
    }
    int status;
    char *doc = extpkg_inspect_json(&status, why, sizeof(why));
    if (!doc)
        return reply_error(res, (unsigned)status, why);
    fflog(LOG_NOTICE, "ext: a package archive of %llu bytes is staged", (unsigned long long)bytes);
    ulfius_set_string_body_response(res, 200, doc);
    free(doc);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    return U_CALLBACK_CONTINUE;
}

static int cb_ext_install(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char why[300];
    int status;
    if (lease_refusal(why, sizeof(why)))
        return reply_error(res, 409, why);
    if (!machine_is_idle())
        return reply_error(res, 409, "the machine is not idle");
    /* The press is the consent for a package nobody the machine trusts
     * signed: a job that would take it as its own refuses the install
     * before any press is taken. */
    if (job_takes_button(why, sizeof(why)))
        return reply_error(res, 409, why);
    /* One install at a time, and none while the staging file is being
     * written (an upload streaming, a catalog fetch): the install reads
     * that file, and each of them refuses while an install runs. */
    pthread_mutex_lock(&extup_mu);
    if ((extup_fp && mono_s() - extup_last < 60) || extcat_busy || extinst_busy) {
        pthread_mutex_unlock(&extup_mu);
        return reply_error(res, 409, extinst_busy ? "a package is being installed already"
                                     : extcat_busy ? "a package is being fetched from the catalog"
                                                   : "an upload is in progress");
    }
    extinst_busy = 1;
    pthread_mutex_unlock(&extup_mu);
    /* The package installed is the one the dialog showed: sha256, when the
     * request names it, is held to the staged file, and
     * the host holds the install to the digest the upload answered with.
     * The consent is the press made for this install's own dialog, of this
     * session, for this archive: with none named the install goes on
     * without it (a package that needs none installs; one that does is
     * refused in its own words), and a consent named that cannot be taken
     * refuses the install in its words. */
    const char *sha = setting_param(req, "sha256");
    const char *digest = setting_param(req, "digest");
    int pressed = 0, rc = -1;
    char what[120] = "";
    if (sha && *sha && extpkg_stage_matches(sha, &status, why, sizeof(why)) != 0)
        ;
    else if (setting_param(req, "consent") && (status = panel_consent_take(req, "install", why, sizeof(why))) != 0)
        ;
    else {
        pressed = setting_param(req, "consent") != NULL;
        rc = extpkg_install(setting_param(req, "grants"), setting_param(req, "phrase"), digest, pressed, what,
                            sizeof(what), &status, why, sizeof(why));
    }
    pthread_mutex_lock(&extup_mu);
    extinst_busy = 0;
    pthread_mutex_unlock(&extup_mu);
    if (rc != 0)
        return reply_error(res, (unsigned)status, why);
    char peer[64];
    auth_peer_text(req, peer, sizeof(peer));
    fflog(LOG_NOTICE, "ext: %s was installed, its archive %s (by the operator from %s, through the panel%s; grants: %s)",
          what, digest, peer[0] ? peer : "?", pressed ? ", the button pressed for it" : "",
          setting_param(req, "grants") && setting_param(req, "grants")[0] ? setting_param(req, "grants") : "none");
    return cb_ext_status(req, res, NULL);
}

/* The owner's keys. Adding one takes the machine's button pressed for it:
 * a key added here is what the machine will trust from then on. Gated as
 * the install is (the lease, an idle machine), and a job that would take
 * the press as its own refuses it before any press is taken. */
static int cb_ext_key(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    const char *key = setting_param(req, "key");
    char why[300];
    int status;
    if (lease_refusal(why, sizeof(why)))
        return reply_error(res, 409, why);
    if (!machine_is_idle())
        return reply_error(res, 409, "the machine is not idle");
    if (job_takes_button(why, sizeof(why)))
        return reply_error(res, 409, why);
    /* The press made for this key's own dialog, of this session, for this
     * name and key: with none named the host is not asked (refused in the
     * key's own words), and one that cannot be taken refuses in its. */
    int pressed = 0;
    if (setting_param(req, "consent")) {
        int st = panel_consent_take(req, "key", why, sizeof(why));
        if (st != 0)
            return reply_error(res, (unsigned)st, why);
        pressed = 1;
    }
    char kid[80] = "";
    if (extpkg_key_add(setting_param(req, "name"), key, key ? strlen(key) : 0, pressed, kid, sizeof(kid), &status, why,
                       sizeof(why)) != 0)
        return reply_error(res, (unsigned)status, why);
    char peer[64];
    auth_peer_text(req, peer, sizeof(peer));
    fflog(LOG_NOTICE, "ext: the owner's key %s (%s) was added (by the operator from %s, the button pressed for it)",
          setting_param(req, "name"), kid[0] ? kid : "?", peer[0] ? peer : "?");
    return cb_ext_status(req, res, NULL);
}

static int cb_ext_key_remove(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char why[300];
    int status;
    if (extpkg_key_remove(setting_param(req, "name"), &status, why, sizeof(why)) != 0)
        return reply_error(res, (unsigned)status, why);
    fflog(LOG_NOTICE, "ext: the owner's key %s was removed (by the operator)", setting_param(req, "name"));
    return cb_ext_status(req, res, NULL);
}

static int cb_ext_upload_discard(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    extpkg_stage_discard();
    ulfius_set_string_body_response(res, 200, "{\"discarded\":true}");
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

/* The catalog (extpkg.h): the index this machine keeps, the operator's
 * fetch of a fresh one, and the fetch of one listed package into the
 * staging file, after which the install is the upload's. Nothing here
 * reaches the network unless the operator asked for it. */
static int cb_ext_catalog(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char why[300];
    int status;
    char *doc = extpkg_catalog_json(&status, why, sizeof(why));
    if (!doc)
        return reply_error(res, (unsigned)status, why);
    ulfius_set_string_body_response(res, 200, doc);
    free(doc);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    return U_CALLBACK_CONTINUE;
}

static pthread_mutex_t extcat_fetch_mu = PTHREAD_MUTEX_INITIALIZER;

static int cb_ext_catalog_refresh(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    if (pthread_mutex_trylock(&extcat_fetch_mu) != 0)
        return reply_error(res, 409, "the catalog is being fetched already");
    char why[300], version[40];
    int status, n;
    int rc = extpkg_catalog_refresh(&n, version, sizeof(version), &status, why, sizeof(why));
    pthread_mutex_unlock(&extcat_fetch_mu);
    if (rc != 0) {
        fflog(LOG_NOTICE, "ext: the catalog was not kept: %s", why);
        return reply_error(res, (unsigned)status, why);
    }
    fflog(LOG_NOTICE, "ext: the catalog %s is kept: %d package%s (fetched for the operator)", version, n,
          n == 1 ? "" : "s");
    return cb_ext_catalog(req, res, NULL);
}

static int cb_ext_catalog_get(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char why[300];
    int status;
    /* Gated as the upload's staging write is, and the one staging file is
     * the upload's or this fetch's, never both at once. */
    if (lease_refusal(why, sizeof(why)))
        return reply_error(res, 409, why);
    if (!machine_is_idle())
        return reply_error(res, 409, "the machine is not idle");
    pthread_mutex_lock(&extup_mu);
    if ((extup_fp && mono_s() - extup_last < 60) || extcat_busy || extinst_busy) {
        pthread_mutex_unlock(&extup_mu);
        return reply_error(res, 409, extcat_busy ? "a package is being fetched from the catalog already"
                                     : extinst_busy ? "a package is being installed"
                                                    : "an upload is in progress");
    }
    extcat_busy = 1;
    pthread_mutex_unlock(&extup_mu);
    const char *id = setting_param(req, "id");
    char *doc = extpkg_catalog_get(id, &status, why, sizeof(why));
    pthread_mutex_lock(&extup_mu);
    extcat_busy = 0;
    pthread_mutex_unlock(&extup_mu);
    if (!doc)
        return reply_error(res, (unsigned)status, why);
    fflog(LOG_NOTICE, "ext: %s was fetched from the catalog and is staged", id);
    ulfius_set_string_body_response(res, 200, doc);
    free(doc);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    return U_CALLBACK_CONTINUE;
}

/* The one file sink the framework has: every multipart file part of
 * every request lands here, and each owner knows its own route. On the
 * plain listener (user_data is plain_listener) a part from off this
 * host touches nothing: the route sends such a request to HTTPS, and a
 * staged upload would hold its sink's slot for nothing. */
static int plain_listener;

static int upload_sink(const struct _u_request *req, const char *key, const char *filename,
                       const char *content_type, const char *transfer_encoding,
                       const char *data, uint64_t off, size_t size, void *user_data)
{
    if (user_data == &plain_listener && !auth_peer_local(req))
        return U_OK;
    if (jobpost_sink(req, key, data, off, size))
        return U_OK;
    if (ext_upload_sink(req, data, off, size))
        return U_OK;
    return update_upload_sink(req, key, filename, content_type, transfer_encoding,
                              data, off, size, user_data);
}

static int cb_curve_record(const struct _u_request *req,
                           struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char err[96] = "";
    if (curverec_start(err, sizeof(err)) != 0)
        return reply_error(res, 409, err);
    char body[1024];
    curverec_status_json(body, sizeof(body));
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

static int cb_curve_stop(const struct _u_request *req,
                         struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    curverec_stop();
    char body[1024];
    curverec_status_json(body, sizeof(body));
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

static int cb_curve_status(const struct _u_request *req,
                           struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char body[1024];
    curverec_status_json(body, sizeof(body));
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

static int cb_curve_ladder(const struct _u_request *req,
                           struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char body[2048];
    if (curverec_ladder_gcode(body, sizeof(body)) != 0)
        return reply_error(res, 500, "ladder does not fit");
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "text/plain");
    ulfius_add_header_to_response(res, "Content-Disposition",
                                  "attachment; filename=\"dose-ladder.gcode\"");
    return U_CALLBACK_CONTINUE;
}

static int cb_grbl_settings(const struct _u_request *req,
                            struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char body[4096];
    if (grbl_settings_text(body, sizeof(body)) != 0)
        return reply_error(res, 404, "no grbl controller");
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "text/plain");
    return U_CALLBACK_CONTINUE;
}

static const char *setting_param(const struct _u_request *req,
                                 const char *key)
{
    const char *v = u_map_get(req->map_post_body, key);
    return v ? v : u_map_get(req->map_url, key);
}

/* Effective value of a cooling gate key for cross-field checks: the
 * request value if this POST sets it, else the persisted value, else the
 * gate table's compiled default. Always sets *out. */
static void effective_temp(const struct _u_request *req, const char *key,
                           double *out)
{
    const gate_setting_t *g = gate_setting_find(key);
    double dflt = g ? g->def : 0.0;
    const char *v = setting_param(req, key);
    char stored[128];
    if (v && v[0])
        *out = strtod(v, NULL);
    else if (v && !v[0])
        *out = dflt;                    /* this POST clears it */
    else if (settings_get(key, stored, sizeof(stored)) == 0 && stored[0])
        *out = strtod(stored, NULL);
    else
        *out = dflt;
}

/* A settings request as the table of built-ins asks about it. */
static const char *request_param(void *ctx, const char *key)
{
    return setting_param((const struct _u_request *)ctx, key);
}

/* The built-in extensions (builtin.h), with what is on and which of their
 * providers is selected. */
static int cb_extensions(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char body[2048];
    if (builtin_json(body, sizeof(body)) != 0)
        return reply_error(res, 500, "the extension list does not fit");
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    return U_CALLBACK_CONTINUE;
}

static int cb_settings_post(const struct _u_request *req,
                            struct _u_response *res, void *user_data)
{
    (void)user_data;
    int present = 0;

    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;

    /* Settings are locked whenever the machine is not idle: the
     * controller and the homing runner both read this file mid-run.
     * A running diagnostic owns the hardware and locks them too. */
    char held[160];
    if (lease_refusal_locks(held, sizeof(held))) {
        strncat(held, " - settings are locked", sizeof(held) - strlen(held) - 1);
        return reply_error(res, 409, held);
    }
    if (!machine_is_idle())
        return reply_error(res, 409,
            "machine is not idle - settings are locked");

    /* Validate the whole request before writing anything. */
    for (size_t i = 0; i < N_SETTINGS; i++) {
        const char *v = setting_param(req, setting_defs[i].key);
        if (!v)
            continue;
        present++;
        if (v[0] && !setting_defs[i].valid(v)) {
            char err[96];
            snprintf(err, sizeof(err), "invalid value for %s",
                     setting_defs[i].key);
            return reply_error(res, 400, err);
        }
    }
    if (!present)
        return reply_error(res, 400, "no known setting in request");

    /* Cross-field cooling safety: the resume ceiling must not sit at or
     * above the over-temp ceiling, or the hysteresis inverts and the
     * machine can resume into an over-temperature it never leaves. The
     * per-key validators already cap each to a bounded range; this pins
     * their relationship across a multi-key POST. */
    /* Nothing may point at the cloud while cloud mode is off: the
     * effective cloud_enabled (this request's value, else the stored
     * one) must be 1 for controller_mode=cloud or homing_mode=gfcloud. */
    /* Extensions are the owner's decision, made over their own advisory:
     * turning them on takes the hash of the text as it stands (so what was
     * read is what is agreed to) and the typed phrase, and records both.
     * Re-sending 1 while it stands asks nothing; 0 asks nothing. The
     * acceptance is recorded below, once the whole request has been found
     * good, and before the settings are written. */
    const char *xe = setting_param(req, "ext_enabled"), *ext_accept = NULL;
    if (xe && !strcmp(xe, "1") && !settings_get_bool("ext_enabled", 0)) {
        const advisory_t *d = advisories_find("extensions");
        const char *hash = setting_param(req, "advisory");
        const char *phrase = setting_param(req, "phrase");
        if (!d || !hash || strcmp(hash, d->hash))
            return reply_error(res, 409,
                "read the Extensions advisory first: turning extensions on agrees to it");
        if (!phrase || strcmp(phrase, d->phrase))
            return reply_error(res, 400, "type I UNDERSTAND to turn extensions on");
        ext_accept = hash;
    }
    /* The tray offset changes only while the tray is in: the controller's
     * live frame is shifted by the offset it switched with (tray.h). */
    {
        char why[128];
        if (tray_offset_refusal(setting_param(req, "tray_offset_mm"), why, sizeof(why)))
            return reply_error(res, 409, why);
    }
    const char *ce = setting_param(req, "cloud_enabled");
    {
        /* The key is the owner's decision from the cloud step, never a
         * plain switch: turning it on here takes the step's typed
         * acknowledgment too. Re-sending 1 while it stands changes
         * nothing and asks nothing. */
        if (ce && !strcmp(ce, "1") && !settings_get_bool("cloud_enabled", 0)) {
            const char *phrase = setting_param(req, "phrase");
            if (!phrase || strcmp(phrase, WIZ_CLOUD_PHRASE))
                return reply_error(res, 400,
                    "type I UNDERSTAND to turn cloud mode on");
        }
        /* A provider whose extension is off does not exist: the table of
         * built-ins knows which those are, and the words. */
        const char *why;
        if (builtin_request_refused(request_param, (void *)req, &why))
            return reply_error(res, 409, why);
    }

    /* The checks between keys, on the values the write would leave
     * (gates.h). */
    gate_pairs_t pairs;
    effective_temp(req, "cool_temp_max", &pairs.temp_max);
    effective_temp(req, "cool_temp_resume", &pairs.temp_resume);
    effective_temp(req, "cool_temp_critical_c", &pairs.temp_critical);
    effective_temp(req, "cool_temp_min", &pairs.temp_min);
    effective_temp(req, "cool_temp_start", &pairs.temp_start);
    effective_temp(req, "cool_tec_on_c", &pairs.tec_on);
    effective_temp(req, "cool_tec_off_c", &pairs.tec_off);
    effective_temp(req, "cool_fire_q1_alert", &pairs.fire_q1_alert);
    effective_temp(req, "cool_fire_q1_critical", &pairs.fire_q1_critical);
    effective_temp(req, "cool_fire_q2_alert", &pairs.fire_q2_alert);
    effective_temp(req, "cool_fire_q2_critical", &pairs.fire_q2_critical);
    const char *pair_why = gate_pairs_refused(&pairs);
    if (pair_why)
        return reply_error(res, 400, pair_why);

    /* The XY microstep mode is read by the GRBL controller at its start
     * only: a change of the stored value restarts an idle GRBL
     * controller after the write, so the panel's save is the whole
     * change. Any other controller picks it up at its next start. */
    int restart_grbl = 0;
    {
        const char *xm = setting_param(req, "xy_microsteps");
        if (xm) {
            char cur[16];
            const char *now = settings_get("xy_microsteps", cur, sizeof(cur)) == 0
                              ? cur : XY_MICROSTEPS_UNSET;
            const char *want = xm[0] ? xm : XY_MICROSTEPS_UNSET;
            restart_grbl = strcmp(now, want) != 0 && super_grbl_running();
        }
    }

    /* One atomic write for the whole request: no reader (grblHAL at $H,
     * gfhome at session start) can observe it half-applied, and a
     * concurrent writer cannot interleave between the keys. */
    const char *keys[N_SETTINGS], *vals[N_SETTINGS];
    size_t nset = 0;
    for (size_t i = 0; i < N_SETTINGS; i++) {
        const char *v = setting_param(req, setting_defs[i].key);
        if (!v)
            continue;
        keys[nset] = setting_defs[i].key;
        vals[nset] = v;
        nset++;
    }
    /* Off takes the cloud choices down with it, as the cloud step does,
     * so nothing points at a cloud that is off: the driver's $H reads
     * homing_mode alone. A choice the request sets itself was checked
     * above and stands as sent. */
    const char *swept_keys[4], *swept_vals[4];
    size_t nswept = builtin_request_sweep(request_param, (void *)req, swept_keys, swept_vals, 4);
    for (size_t i = 0; i < nswept; i++) {
        keys[nset] = swept_keys[i];
        vals[nset] = swept_vals[i];
        nset++;
    }
    /* The stored mode and the mode that runs stay one: a write that would
     * select cloud mode is POST /mode's (its checks are the switch's), and
     * one that leaves it switches to GRBL first, refused with the switch. */
    const char *rcm = NULL;
    for (size_t i = 0; i < nset; i++)
        if (!strcmp(keys[i], "controller_mode"))
            rcm = vals[i];
    if (rcm || ce) {
        char cm[16] = "", why[160];
        if (!rcm)
            rcm = settings_get("controller_mode", cm, sizeof(cm)) == 0 ? cm : "grbl";
        int cloud_on = ce ? !strcmp(ce, "1") : settings_get_bool("cloud_enabled", 0);
        int to_cloud = !strcmp(rcm, "cloud") && cloud_on;
        if (to_cloud && !super_cloud_selected())
            return reply_error(res, 409, "switch to cloud mode with POST /mode");
        if (!to_cloud && super_mode_leave_cloud(why, sizeof(why)) != 0) {
            char msg[200];
            snprintf(msg, sizeof(msg), "cannot leave cloud mode: %s", why);
            return reply_error(res, 409, msg);
        }
    }
    if (ext_accept) {
        if (setup_on_demand_accept("extensions", ext_accept, "typed") != 0)
            return reply_error(res, 500, "cannot record the acceptance");
        fflog(LOG_NOTICE, "settings: the Extensions advisory was accepted (typed)");
    }
    if (settings_set_many(keys, vals, nset) != 0)
        return reply_error(res, 500, "cannot write settings file");
    if (ext_accept && settings_dir_searchable() != 0)
        fflog(LOG_WARNING, "settings: the data directory cannot be opened for search: no package's account reaches its files");
    for (size_t i = 0; i < N_SETTINGS; i++) {
        const char *v = setting_param(req, setting_defs[i].key);
        if (!v)
            continue;
        fflog(LOG_NOTICE, "%s %s", setting_defs[i].key,
              !v[0] ? "cleared" :
              setting_defs[i].secret ? "set" : v);
    }
    for (size_t i = 0; i < nswept; i++)
        fflog(LOG_NOTICE, "%s %s (its extension was turned off)", swept_keys[i], swept_vals[i]);
    if (setting_param(req, "wifi_country"))
        apply_wifi(1);
    if (setting_param(req, "lid_lamp_idle"))
        cam_lamp_apply_idle();
    if (setting_param(req, "lid_cam_mirror") || setting_param(req, "lid_cam_flip"))
        cam_lid_orient_apply();
    if (restart_grbl) {
        /* Idle by the gate above: the supervisor stops the controller the
         * deliberate way (its safed exit) and starts it again with the new
         * mode, as at the engine's fail tier. Whatever holds supervision
         * (the operator's stop, a check's takeover) stands: with no
         * controller running nothing starts, and the key applies at the
         * next start. The reply waits for the old controller to be gone. */
        long was = super_grbl_pid();
        super_controller_restart("xy_microsteps changed");
        for (int i = 0; was && i < 150 && super_grbl_pid() == was; i++)
            usleep(100 * 1000);
        if (was && super_grbl_pid() == was)
            fflog(LOG_WARNING, "xy_microsteps: controller did not stop in 15 s; "
                               "the mode applies at its next start");
    }
    return reply_settings(res);
}

/* Manual emergency lever (the controller init scripts route their
 * stop/start here): stop the active controller and HOLD supervision
 * suspended - a bare pkill would be safed and respawned seconds later.
 * Deliberately NOT idle-gated: an emergency stop must work mid-job (the
 * supervisor's exit safing writes cnc/stop + laser latch). */
static int cb_controller_stop(const struct _u_request *req,
                              struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    int rc = super_controller_stop();
    if (rc == 1)
        return reply_error(res, 409, "a controller forgectrl did not start holds the machine: the run in "
                                     "progress is stopped and the laser latched, and forgectrl ends that "
                                     "controller once the machine is idle");
    if (rc != 0)
        return reply_error(res, 500, "the controller did not exit in 15 s of its stop signal: the stop "
                                     "stands, and the supervisor ends it");
    ulfius_set_string_body_response(res, 200, "{\"stopped\":true}");
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

static int cb_controller_start(const struct _u_request *req,
                               struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    /* A diagnostic or a wizard stopped the controller on purpose and
     * starts it again when it is done; an update job is about to change
     * what would be started. */
    char held[128];
    if (lease_refusal_locks(held, sizeof(held)))
        return reply_error(res, 409, held);
    super_controller_start();
    ulfius_set_string_body_response(res, 200, "{\"started\":true}");
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

/* The burned-in identity, on demand for the GF Cloud tab's viewer.
 * The values are irrevocable (fuses), so they are fetched only when
 * the operator explicitly asks to see them. */
static int cb_fuse_identity(const struct _u_request *req,
                            struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    /* The SRK password is irrevocable and never rotates - reveal it only
     * to someone physically at the machine, on a press of the button made
     * for this view's own dialog. A job that would take the press as its
     * own refuses the view before any press is taken. */
    char taken[200];
    if (job_takes_button(taken, sizeof(taken)))
        return reply_error(res, 409, taken);
    if (!setting_param(req, "consent"))
        return reply_error(res, 403, "press the machine's button to reveal the fuse identity, when the panel asks for it");
    int st = panel_consent_take(req, "fuse", taken, sizeof(taken));
    if (st != 0)
        return reply_error(res, (unsigned)st, taken);
    char body[192], mid[16], pw[65];
    unsigned long serial = fuse_serial();
    machine_id(mid, sizeof(mid));
    fuse_password(pw, sizeof(pw));
    if (serial)
        snprintf(body, sizeof(body),
                 "{\"serial\":\"%lu\",\"hostname\":\"%s\","
                 "\"password\":\"%s\"}", serial, mid, pw);
    else
        snprintf(body, sizeof(body),
                 "{\"serial\":\"\",\"hostname\":\"\",\"password\":\"\"}");
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    return U_CALLBACK_CONTINUE;
}

/* ---------------------------------------------------------------- mode */

static int cb_mode_get(const struct _u_request *req,
                       struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char body[512];                     /* the gate's why alone can reach 300 */
    super_status_json(body, sizeof(body));
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

static int cb_mode_post(const struct _u_request *req,
                        struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    const char *mode = setting_param(req, "controller");
    if (!mode)
        return reply_error(res, 400, "controller is required");
    char err[96];
    if (super_mode_switch(mode, NULL, err, sizeof(err)) != 0)
        return reply_error(res, strstr(err, "must be") ? 400 : 409, err);
    return cb_mode_get(req, res, NULL);
}

/* -------------------------------------------------------------- motion */

/* The controller port's operations (grblport.h). Each route names the
 * operation set it speaks for, here and nowhere later: the jog, the
 * cancel, and the state are the package set; the release, the energize,
 * and the manual home are the panel's alone. */
static int motion_port(struct _u_response *res, grblport_set_t set,
                       grblport_op_t op, const char *arg, const char *as)
{
    char reply[512], why[160];
    if (!super_grbl_running())
        return reply_error(res, 409, "the GRBL controller is not running");
    /* Whoever holds the machine moves it alone: a job of the daemon's own
     * is a sender the port would jog beside in any pause of its lines.
     * The state and the cancel are always answered; a log export only
     * reads, and a jog does not disturb it. An extension that keeps the
     * sender out holds the machine, and its own jogs (as) are its own. */
    if (op != GRBLPORT_STATE && op != GRBLPORT_CANCEL && lease_refusal_locks_for(as, why, sizeof(why)))
        return reply_error(res, 409, why);
    int rc = grblport_request(set, op, arg, reply, sizeof(reply));
    if (rc == GRBLPORT_FORBIDDEN)
        return reply_error(res, 403, reply);
    if (rc != GRBLPORT_OK)
        return reply_error(res, 503, reply);
    if (op == GRBLPORT_STATE) {
        if (reply[0] != '{')
            return reply_error(res, 502, "the controller's answer was not understood");
        ulfius_set_string_body_response(res, 200, reply);
    } else {
        int status = grblport_explain(reply, why, sizeof(why));
        if (status)
            return reply_error(res, (unsigned)status, why);
        ulfius_set_string_body_response(res, 200, "{\"ok\":true}");
    }
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    return U_CALLBACK_CONTINUE;
}

static int cb_motion_state(const struct _u_request *req,
                           struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    return motion_port(res, GRBLPORT_SET_PACKAGE, GRBLPORT_STATE, NULL, NULL);
}

/* The lease owner a request speaks for: "ext:<id>" when the extension
 * host sends it for a package, whose id is the host's word and no one
 * else's; NULL otherwise. */
static const char *motion_as(const struct _u_request *req, char *buf, size_t len)
{
    const char *id = setting_param(req, "id");
    if (!auth_by_host() || !senderout_id_ok(id))
        return NULL;
    snprintf(buf, len, "ext:%s", id);
    return buf;
}

/* Whose jog or cancel a request is: "ext:<id>" from the extension host for
 * a package (its id is the host's word), "page:<id>" from the panel's
 * bridge for a package's page (the bridge adds page=<id> to every call a
 * page makes, and the page cannot take it off), "panel" for the panel's
 * own. A request the host makes for no valid package is no package's: "". */
static const char *motion_who(const struct _u_request *req, char *buf, size_t len)
{
    const char *id = setting_param(req, "id"), *page = setting_param(req, "page");
    if (auth_by_host())
        snprintf(buf, len, "%s%s", senderout_id_ok(id) ? "ext:" : "", senderout_id_ok(id) ? id : "");
    else if (page)
        snprintf(buf, len, "page:%s", page);
    else
        snprintf(buf, len, "panel");
    return buf;
}

/* The owner of the last port jog this daemon relayed (motion_who): a
 * package's cancel ends only its own. */
static pthread_mutex_t jog_owner_mu = PTHREAD_MUTEX_INITIALIZER;
static char jog_owner[LEASE_OWNER_MAX + 8];

/* A number in a request: absent reads as the default, and anything that
 * is not wholly a number is an error, never a zero. */
static int motion_num(const struct _u_request *req, const char *key,
                      double dflt, double *out)
{
    const char *v = setting_param(req, key);
    *out = dflt;
    if (!v || !*v)
        return 0;
    char *end;
    *out = strtod(v, &end);
    return *end ? -1 : 0;
}

#define MOTION_JOG_FEED_DEFAULT 3000.0  /* mm/min */

/* One bounded, relative jog in millimeters: x, y, z, and feed (mm/min).
 * It is a jog and nothing else, because a jog is the one motion that
 * ships dark whatever the laser's modal state is. */
static int cb_motion_jog(const struct _u_request *req,
                         struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    double x, y, z, feed;
    if (motion_num(req, "x", 0, &x) || motion_num(req, "y", 0, &y) ||
        motion_num(req, "z", 0, &z) || motion_num(req, "feed", MOTION_JOG_FEED_DEFAULT, &feed))
        return reply_error(res, 400, "x, y, z, and feed must be numbers");
    char words[96], err[96], as[LEASE_OWNER_MAX], who[LEASE_OWNER_MAX + 8];
    if (grblport_jog_words(x, y, z, feed, words, sizeof(words), err, sizeof(err)) != 0)
        return reply_error(res, 400, err);
    /* No package jogs inside the laser's armed window: a job can sit at
     * Idle there, and its next cut would start where the jog left the
     * head. The controller refuses every port jog there too; this keeps a
     * package's from reaching it. */
    motion_who(req, who, sizeof(who));
    if (strcmp(who, "panel") && cool_armed())
        return reply_error(res, 409, "the laser's armed window is open: a package does not jog inside it");
    int rc = motion_port(res, GRBLPORT_SET_PACKAGE, GRBLPORT_JOG, words, motion_as(req, as, sizeof(as)));
    if (res->status == 200) {           /* the controller took it: the jog that runs is this one */
        pthread_mutex_lock(&jog_owner_mu);
        snprintf(jog_owner, sizeof(jog_owner), "%s", who);
        pthread_mutex_unlock(&jog_owner_mu);
    }
    return rc;
}

/* A cancel ends the port jog that runs. The panel's own cancel ends any
 * (the operator's key-up, whoever started it); a package's, from the host
 * or from its page, ends only a jog that package started. */
static int cb_motion_cancel(const struct _u_request *req,
                            struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char who[LEASE_OWNER_MAX + 8];
    motion_who(req, who, sizeof(who));
    pthread_mutex_lock(&jog_owner_mu);
    int theirs = !strcmp(who, "panel") || (who[0] && !strcmp(who, jog_owner));
    pthread_mutex_unlock(&jog_owner_mu);
    if (!theirs)
        return reply_error(res, 409, "the jog that runs is not this package's");
    return motion_port(res, GRBLPORT_SET_PACKAGE, GRBLPORT_CANCEL, NULL, NULL);
}

/* An extension package keeps the Grbl sender out (senderout.h). The
 * package's own requests come through the extension host and name it
 * (id): out=1 keeps the sender out, out=0 lets it back in, and a GET
 * says how its claim stands. The operator's own, from the panel: out=0
 * lets the sender back in whoever keeps it out, notice=clear clears the
 * notice of one that stopped while it did. A scoped token reaches none of
 * it: the route's capability is the host's. */
static int cb_motion_sender(const struct _u_request *req,
                            struct _u_response *res, void *user_data)
{
    int post = !strcmp(req->http_verb, "POST");
    (void)user_data;
    if (post ? !auth_write_ok(req, res) : !auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    if (auth_by_scoped())
        return reply_error(res, 403, "no scoped token reaches this route");
    const char *id = setting_param(req, "id"), *out = setting_param(req, "out");
    const char *notice = setting_param(req, "notice");
    char body[512], why[200];
    int rc = 0;
    if (id && !auth_by_host())
        return reply_error(res, 403, "only the extension host speaks for a package");
    if (!post) {
        if (id ? senderout_pkg_json(id, body, sizeof(body)) < 0 : senderout_json(body, sizeof(body), 0) < 0)
            return reply_error(res, 500, "the answer does not fit");
    } else if (id) {
        if (!out || (strcmp(out, "1") && strcmp(out, "0")))
            return reply_error(res, 400, "out is 1 (keep the sender out) or 0 (let it back in)");
        rc = !strcmp(out, "1") ? senderout_claim(id, why, sizeof(why)) : senderout_end(id, why, sizeof(why));
        if (rc)
            return reply_error(res, (unsigned)rc, why);
        senderout_pkg_json(id, body, sizeof(body));
    } else {
        if (auth_by_host())
            return reply_error(res, 400, "the extension host names the package (id)");
        if (notice && !strcmp(notice, "clear"))
            senderout_notice_clear();
        else if (out && !strcmp(out, "0"))
            senderout_release(why, sizeof(why));
        else
            return reply_error(res, 400, "out=0 lets the sender back in, notice=clear clears the notice");
        senderout_json(body, sizeof(body), 0);
    }
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    return U_CALLBACK_CONTINUE;
}

/* The panel's own: release, energize, home, and the crumb tray's mode,
 * tray=in or tray=out (user_data names which). */
static int cb_motion_panel(const struct _u_request *req,
                           struct _u_response *res, void *user_data)
{
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    const char *which = user_data;
    if (!strcmp(which, "tray")) {
        const char *v = setting_param(req, "tray");
        if (!v || (strcmp(v, "in") && strcmp(v, "out")))
            return reply_error(res, 400, "tray=in or tray=out");
        return motion_port(res, GRBLPORT_SET_PANEL, GRBLPORT_TRAY, v, NULL);
    }
    grblport_op_t op = !strcmp(which, "release")  ? GRBLPORT_RELEASE
                     : !strcmp(which, "energize") ? GRBLPORT_ENERGIZE
                                                  : GRBLPORT_HOME;
    return motion_port(res, GRBLPORT_SET_PANEL, op, NULL, NULL);
}

/* -------------------------------------------------------------- events */

static int motors_released_now(void)
{
    char marker[256];
    snprintf(marker, sizeof(marker), "%s/motors.released", ff_run_dir());
    return access(marker, F_OK) == 0;
}

static void snap_str(json_t *o, const char *key, char *dst, size_t len)
{
    const char *v = json_string_value(json_object_get(o, key));
    if (v)
        snprintf(dst, len, "%s", v);
}

/* hooks.h. Two sources, both state the daemon already holds: the running
 * controller's report (the cooling engine's, either controller's), as
 * last reported whatever its age (a controller gone silent still holds
 * its job): its armed flag, which rises with the wait for the press, and
 * its mode, "run" from a job's arm to its end, a cloud print paused past
 * its grace included (its window closed, a press re-arms it); and the GRBL
 * controller's own state file while the supervisor holds one, which
 * names the wait itself and a job that runs or is held with its window
 * closed, and which refuses when it is not current. */
int job_takes_button(char *why, size_t len)
{
    static const char waits[] = "a job waits for the button press: cancel it first";
    if (cool_report_armed()) {
        snprintf(why, len, "%s", waits);
        return 1;
    }
    if (cool_report_mode() == 1) {
        snprintf(why, len, "a job is in progress (the controller reports it running or paused): "
                           "finish or cancel it first");
        return 1;
    }
    if (!super_grbl_running())
        return 0;
    /* The live controller's own file, current or not known: one it has
     * stopped writing could hide a job that waits, runs or is paused. */
    char body[JOBSTREAM_STATE_MAX], state[12] = "";
    json_t *o = jobstream_grbl_state(body, sizeof(body)) == 0 ? json_loads(body, 0, NULL) : NULL;
    if (!o) {
        snprintf(why, len, "the GRBL controller's state cannot be read, so a job could be waiting "
                           "for the button press: try again, or restart the controller");
        return 1;
    }
    snap_str(o, "state", state, sizeof(state));
    int arming = json_is_true(json_object_get(json_object_get(o, "laser"), "arming"));
    json_decref(o);
    if (arming)
        snprintf(why, len, "%s", waits);
    else if (!strcmp(state, "Run") || !strcmp(state, "Hold"))
        snprintf(why, len, "a job is running or paused: finish or cancel it first");
    else
        return 0;
    return 1;
}

/* The kinds of the panel's consents (btnres.h), and what each is bound to,
 * read from the request's own parameters by one function, so that the
 * dialog's registration (POST /button/reserve, for=<kind>) and the action
 * that takes its press name the same thing: an install the digest of the
 * archive it was shown, an owner's key its name and its text, a firmware
 * install on the button's word (unsigned, an older version, or both) the
 * staged file, the slot, the archive's SHA-256 and what it skips, the
 * factory return its slot. The fuse view and the reset of every setting
 * are bound to their kind alone. 0 with the subject in @out,
 * -1 with the refusal in @why. A route that takes a press for a new action
 * adds its kind here. */
static int consent_subject(const struct _u_request *req, const char *kind, char *out, size_t len, char *why,
                           size_t wlen)
{
    out[0] = '\0';
    if (!kind) {
        snprintf(why, wlen, "for names what the press is for");
        return -1;
    }
    if (!strcmp(kind, "install")) {
        const char *d = setting_param(req, "digest");
        if (!d || strlen(d) != 64 || strspn(d, "0123456789abcdef") != 64) {
            snprintf(why, wlen, "digest is the one the upload answered with (64 hex digits): a client that sends none is older than this firmware (update tools/ffx)");
            return -1;
        }
        snprintf(out, len, "%s", d);
        return 0;
    }
    if (!strcmp(kind, "key")) {
        const char *name = setting_param(req, "name"), *key = setting_param(req, "key");
        if (!name || !key) {
            snprintf(why, wlen, "a key's consent names the key: name and key");
            return -1;
        }
        sha256_ctx c;
        unsigned char d[SHA256_LEN];
        sha256_init(&c);
        sha256_update(&c, name, strlen(name));
        sha256_update(&c, "\n", 1);
        sha256_update(&c, key, strlen(key));
        sha256_final(&c, d);
        if (len < 2 * SHA256_LEN + 1)
            return -1;
        sha256_hex(d, SHA256_LEN, out);
        return 0;
    }
    if (!strcmp(kind, "firmware")) {
        const char *file = setting_param(req, "file"), *slot = setting_param(req, "slot");
        const char *sha = setting_param(req, "sha256");
        const char *cu = setting_param(req, "confirm_unsigned"), *dg = setting_param(req, "downgrade");
        if (!file || !slot || (strcmp(file, "upload") && strcmp(file, "download")) || (strcmp(slot, "a") && strcmp(slot, "b")) ||
            !sha || strlen(sha) != 2 * SHA256_LEN || strspn(sha, "0123456789abcdef") != 2 * SHA256_LEN) {
            snprintf(why, wlen, "a firmware install's consent names the file (upload or download), the slot (a or b) "
                                "and the archive's sha256");
            return -1;
        }
        snprintf(out, len, "%s:%s:%s:%c%c", file, slot, sha, cu && !strcmp(cu, "1") ? 'u' : '-',
                 dg && !strcmp(dg, "1") ? 'd' : '-');
        return 0;
    }
    if (!strcmp(kind, "factory")) {
        const char *slot = setting_param(req, "slot");
        if (slot && strcmp(slot, "a") && strcmp(slot, "b")) {
            snprintf(why, wlen, "the factory return's consent names the slot (a or b) or none");
            return -1;
        }
        snprintf(out, len, "%s", slot ? slot : "");
        return 0;
    }
    if (!strcmp(kind, "fuse") || !strcmp(kind, "reset"))
        return 0;
    snprintf(why, wlen, "no consent of the panel's is for %.40s", kind);
    return -1;
}

/* A consent as this request names it: its kind, its subject, and who asks. */
static int consent_of_request(const struct _u_request *req, const char *nonce, const char *kind, btnres_consent_t *c,
                              char subject[BTNRES_SUBJECT_MAX], char holder[BTNRES_HOLDER_MAX], char peer[BTNRES_PEER_MAX],
                              char *why, size_t wlen)
{
    if (consent_subject(req, kind, subject, BTNRES_SUBJECT_MAX, why, wlen) != 0)
        return -1;
    auth_holder(req, holder, BTNRES_HOLDER_MAX);
    auth_peer_text(req, peer, BTNRES_PEER_MAX);
    c->nonce = nonce;
    c->kind = kind;
    c->subject = subject;
    c->holder = holder;
    c->peer = peer;
    return 0;
}

/* hooks.h. */
int panel_consent_take(const struct _u_request *req, const char *kind, char *why, size_t len)
{
    const char *nonce = setting_param(req, "consent");
    char subject[BTNRES_SUBJECT_MAX], holder[BTNRES_HOLDER_MAX], peer[BTNRES_PEER_MAX];
    btnres_consent_t c;
    if (!nonce) {
        snprintf(why, len, "press the machine's button for this when the control panel asks for it");
        return 403;
    }
    if (consent_of_request(req, nonce, kind, &c, subject, holder, peer, why, len) != 0)
        return 400;
    switch (btnres_consent_take(&c, why, len)) {
    case BTNRES_TAKEN:
        fflog(LOG_NOTICE, "button: the press made for the %s was taken (by the operator from %s)", kind, peer);
        return 0;
    case BTNRES_NOT_PRESSED:
        return 403;
    case BTNRES_MISMATCH:
        fflog(LOG_WARNING, "button: a request from %s for the %s named a consent given for something else, or by "
                           "another session: refused, and that consent ended", peer, kind);
        return 409;
    default:
        return 409;
    }
}

/* btnres.h: who else waits on the button when a consent would come in
 * force or is pressed. A job first, then this daemon's own wait for a
 * press (the Setup page's), then the machine's lease in anybody's hands (a
 * press under it is its holder's to judge). Asked under btnres.c's lock:
 * it calls nothing of btnres. */
static int consent_refused(char *why, size_t len)
{
    if (job_takes_button(why, len))
        return 1;
    if (!strcmp(button_state(), "waiting")) {
        snprintf(why, len, "the machine waits for a press of the button for its own setup");
        return 1;
    }
    return lease_refusal(why, len);
}

/* POST /button/reserve: the panel's consent (btnres.h): one hold dialog
 * registers what its press is for (for=<kind>, with the parameters its
 * action will carry, consent_subject) under the caller's own id
 * (id=<nonce>), and renews it while the dialog stands (on=1); on=0 ends
 * it. The answer says whether the dialog may ask for the press now
 * ("ready": in force, and no job that would take the press as its own),
 * whether it was made ("pressed"), and who waits ("waits"). A second
 * session's consent while one stands refuses both, and the log names the
 * two. A package's page reserves nothing: the route names no package. */
static int cb_button_reserve(const struct _u_request *req,
                             struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    const char *on = setting_param(req, "on");
    const char *nonce = setting_param(req, "id");
    if (!on || (strcmp(on, "0") && strcmp(on, "1")))
        return reply_error(res, 400, "on must be 0 or 1");
    if (setting_param(req, "pkg"))
        return reply_error(res, 409, "a package's page reserves nothing: reload the control panel");
    char who[BTNRES_WHO_MAX], why[200] = "";
    snprintf(who, sizeof(who), "panel:%s", nonce ? nonce : "");
    if (!btnres_name_ok(who))
        return reply_error(res, 400, "id names the prompt: 1 to 32 of letters, digits, '-' and '_'");
    int st = -1;
    if (!strcmp(on, "0")) {
        btnres_consent_close(nonce);
    } else {
        char subject[BTNRES_SUBJECT_MAX], holder[BTNRES_HOLDER_MAX], peer[BTNRES_PEER_MAX], other[120];
        const char *kind = setting_param(req, "for");
        btnres_consent_t c;
        if (consent_of_request(req, nonce, kind, &c, subject, holder, peer, why, sizeof(why)) != 0)
            return reply_error(res, 400, why);
        st = btnres_consent_open(&c, why, sizeof(why), other, sizeof(other));
        if (st < 0) {
            if (other[0])
                fflog(LOG_WARNING, "button: two consents at once, the %s standing and a %s from %s: both refused",
                      other, kind, peer);
            return reply_error(res, 409, why);
        }
    }
    int reserved = btnres_stands(who);
    int pressed = st == BTNRES_CONSENT_PRESSED;
    int waits = st >= 0 && !pressed && (job_takes_button(why, sizeof(why)) || st == BTNRES_CONSENT_WAITING);
    int ready = st == BTNRES_CONSENT_READY && !waits;
    json_t *o = json_pack("{s:b, s:b, s:b, s:s}", "reserved", reserved, "ready", ready, "pressed", pressed, "waits",
                          waits ? why : "");
    char *body = o ? json_dumps(o, JSON_COMPACT) : NULL;
    json_decref(o);
    if (!body)
        return reply_error(res, 500, "out of memory");
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    free(body);
    return U_CALLBACK_CONTINUE;
}

/* btnres.h: who else waits on the button, for a package's ask. A job
 * first (the question every hold-gated route asks), then this daemon's
 * own wait for a press (the Setup page's, button.h), then the machine's
 * lease: a wizard, a diagnostic or a job runner holds the machine, and a
 * press made under it is its own to judge (the Setup page's Switches
 * check reads the button under the lease). The package's own hold of the
 * machine (it keeps the Grbl sender out, senderout.h) refuses nothing.
 * Asked under btnres.c's lock: it calls nothing of btnres. */
static int ask_refused(const char *pkg, char *why, size_t len)
{
    char as[LEASE_OWNER_MAX];
    if (job_takes_button(why, len))
        return 1;
    if (!strcmp(button_state(), "waiting")) {
        snprintf(why, len, "the machine waits for a press of the button for its own setup");
        return 1;
    }
    snprintf(as, sizeof(as), "ext:%s", pkg);
    return lease_refusal_for(as, why, len);
}

/* btnres.h. */
static int daemon_waits(void)
{
    return !strcmp(button_state(), "waiting");
}

/* btnres.h: the button's level, from the switch word. */
static int ask_button(void)
{
    unsigned long bits;
    if (machine_switch_read(&bits) != 0)
        return -1;
    return (bits >> 2) & 1;
}

/* POST /button/ask?id=<package>: a package asks for a press of the
 * machine's button, or keeps asking (btnres.h, btnres_ask), the one way a
 * package gets a press. The extension host's call alone, in the
 * package's name: it holds the package to its `button` capability. The
 * answer is the ask's state ("waiting", "ready", or "pressed", said
 * once), or 409 with who holds the button. end=1 withdraws an ask that
 * has had no press. */
static int cb_button_ask(const struct _u_request *req,
                         struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    if (!auth_by_host())
        return reply_error(res, 403, "only the extension host asks for a package");
    const char *id = setting_param(req, "id"), *end = setting_param(req, "end");
    const char *state = "ended";
    char why[200] = "", body[48];
    if (!id || !senderout_id_ok(id))
        return reply_error(res, 400, "id is a package id");
    if (end && !strcmp(end, "1")) {
        btnres_ask_end(id);
    } else {
        int rc = btnres_ask(id, &state, why, sizeof(why));
        if (rc != 0)
            return reply_error(res, rc == -2 ? 400 : 409, why);
    }
    snprintf(body, sizeof(body), "{\"state\":\"%s\"}", state);
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    return U_CALLBACK_CONTINUE;
}

/* The event stream's view of the machine: state the daemon already
 * holds (the supervisor, the cooling engine's last tick) and the files
 * in the run directory. No sensor is read for it. */
static void events_gather_state(events_snap_t *s)
{
    char body[COOL_STATUS_JSON_MAX];
    json_t *o;

    s->switches = machine_switch_bits();

    if (super_status_json(body, sizeof(body)) >= 0 && (o = json_loads(body, 0, NULL))) {
        snap_str(o, "mode", s->mode, sizeof(s->mode));
        snap_str(o, "controller", s->controller, sizeof(s->controller));
        json_decref(o);
    }
    /* The engine's published fields, read under its lock (cool_view), the
     * two temperatures to the hundredth as GET /cool/status carries them. */
    cool_view_t cv;
    cool_view(&cv);
    snprintf(s->verdict, sizeof(s->verdict), "%s", cv.verdict);
    snprintf(s->phase, sizeof(s->phase), "%s", cv.phase);
    s->fire_ok = cv.fire_ok;
    s->armed = cv.armed;
    char num[48];
    snprintf(num, sizeof(num), "%.2f", cv.down_c);
    s->down_c = strtod(num, NULL);
    snprintf(num, sizeof(num), "%.2f", cv.up_c);
    s->up_c = strtod(num, NULL);

    /* The GRBL controller's own report, while one runs. A file that is
     * not current keeps what it last said (no edge comes of it), and the
     * button is nobody's to report: a job could be waiting for it. */
    s->grbl_unknown = 0;
    if (super_grbl_running()) {
        char body[JOBSTREAM_STATE_MAX];
        if (jobstream_grbl_state(body, sizeof(body)) == 0 && (o = json_loads(body, 0, NULL))) {
            s->gstate[0] = '\0';
            snap_str(o, "state", s->gstate, sizeof(s->gstate));
            s->alarm = (int)json_integer_value(json_object_get(o, "alarm"));
            s->arming = json_is_true(json_object_get(json_object_get(o, "laser"), "arming"));
            json_decref(o);
        } else
            s->grbl_unknown = 1;
    } else {
        s->gstate[0] = '\0';
        s->alarm = s->arming = 0;
    }

    machine_home_state(&s->homed_axes, s->home_source, sizeof(s->home_source));

    s->released = motors_released_now();

    if (!lease_holder(s->lease, sizeof(s->lease)))
        s->lease[0] = '\0';

    /* The press is somebody else's while this daemon waits for one (the
     * Setup page's) and while the panel's consent reserves the button,
     * with the linger after its press: nobody listening is told of it. */
    s->button_wait = !strcmp(button_state(), "waiting") || btnres_any("panel:");
    update_newer_release(s->update, sizeof(s->update));
    s->gate_open = setup_gate_open(s->gate_why, sizeof(s->gate_why));
}

struct events_ctx {
    events_client_t *cl;
};

static ssize_t events_cb(void *cls, uint64_t pos, char *buf, size_t max)
{
    (void)pos;
    struct events_ctx *ec = cls;
    long n = events_next(ec->cl, buf, max);
    return n < 0 ? U_STREAM_END : (ssize_t)n;
}

static void events_free_cb(void *cls)
{
    struct events_ctx *ec = cls;
    events_close(ec->cl);
    free(ec);
}

/* Server-sent events. Capped (events.h): the refusal is a 503 in words. */
static int cb_events(const struct _u_request *req, struct _u_response *res,
                     void *user_data)
{
    (void)user_data;
    if (!auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char peer[64], why[128];
    auth_peer_text(req, peer, sizeof(peer));
    /* The extension host asks for its own slot, outside the cap. Only a
     * loopback peer may: see events.h for why that is the whole check. */
    const char *client = u_map_get_case(req->map_header, EVENTS_HOST_HEADER);
    int host = client && strcmp(client, EVENTS_HOST_CLIENT) == 0 && auth_peer_local(req);
    struct events_ctx *ec = calloc(1, sizeof(*ec));
    if (!ec)
        return reply_error(res, 500, "out of memory");
    ec->cl = host ? events_open_host(why, sizeof(why)) : events_open(peer, why, sizeof(why));
    if (!ec->cl) {
        free(ec);
        return reply_error(res, 503, why);
    }
    ulfius_add_header_to_response(res, "Content-Type", "text/event-stream");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    ulfius_set_stream_response(res, 200, events_cb, events_free_cb,
                               U_STREAM_SIZE_UNKNOWN, 1024, ec);
    return U_CALLBACK_CONTINUE;
}

/* ------------------------------------------------------------- cooling */

/* Level-triggered job-state report from the active controller (~1 Hz).
 * Query/form parameters: mode=idle|run|cooldown, armed=0|1, an optional
 * per-job run fan profile (air_assist, exhaust, intake), and what the
 * controller's light says (lamp, why). */
static int cb_cool_state(const struct _u_request *req,
                         struct _u_response *res, void *user_data)
{
    (void)user_data;
    /* The thermal-safety report channel: only the controller on this
     * same host writes it. Restricting it to a loopback peer keeps a LAN
     * client from spoofing a stand-down that drops the exhaust mid-cut. */
    if (!auth_loopback_ok(req, res))
        return U_CALLBACK_COMPLETE;
    /* ...and on this host, only the controller the supervisor spawned:
     * anything that runs here is a loopback peer, and a forged idle
     * report would drop the exhaust as surely from inside the machine.
     * The reporter's generation is read first, and the report is stored
     * only under it (cool_state_report_for): one that passes here and
     * whose controller is stopped or reaped before the store leaves the
     * stop's forgetting standing. */
    unsigned gen = cool_report_generation();
    if (!super_report_secret_ok(u_map_get_case(req->map_header, "X-ForgeFIRM-Report")))
        return reply_error(res, 403, "the report channel is the running controller's alone");
    ff_test_pause("report");
    const char *mode = setting_param(req, "mode");
    if (!mode)
        return reply_error(res, 400, "mode is required");

    const char *v = setting_param(req, "armed");
    int armed = v && atoi(v) != 0;
    long duty[3] = {-1, -1, -1};
    static const char *duty_key[3] = {"air_assist", "exhaust", "intake"};
    for (int i = 0; i < 3; i++)
        if ((v = setting_param(req, duty_key[i])) != NULL)
            duty[i] = atol(v);

    /* The job's limits, when the report carries them (cloud mode): each
     * a number the engine takes only where it is stricter than its own;
     * absent or unparsable reads as absent. */
    cool_limits_t lim = {-1, -1, -1, -1, -1};
    static const char *lim_key[5] = {"coolant_max_c", "coolant_min_c",
                                     "exhaust_min_rpm", "intake_min_rpm",
                                     "air_assist_min_rpm"};
    double *lim_val[5] = {&lim.coolant_max_c, &lim.coolant_min_c,
                          &lim.exhaust_min_rpm, &lim.intake_min_rpm,
                          &lim.air_assist_min_rpm};
    for (int i = 0; i < 5; i++) {
        if ((v = setting_param(req, lim_key[i])) == NULL)
            continue;
        char *end;
        double d = strtod(v, &end);
        if (end != v && *end == '\0')
            *lim_val[i] = d;
    }

    /* What the controller's light says (indication.h): each word of the
     * vocabulary or absent (off, no why). */
    const char *lamp = setting_param(req, "lamp"), *why = setting_param(req, "why");
    if (lamp && indication_lamp_parse(lamp) < 0)
        return reply_error(res, 400, "lamp must be off, press, run, wait, act, alarm, resume or armed");
    if (why && indication_why_parse(why) < 0)
        return reply_error(res, 400, "why must be empty, arm, pause, cooling, feed, service, sender, mcode, "
                                     "lid or alarm");
    int rc = cool_state_report_for(gen, mode, armed, duty[0], duty[1], duty[2], &lim, lamp, why);
    if (rc == -2)
        return reply_error(res, 409, "the controller that sent the report has stopped");
    if (rc != 0)
        return reply_error(res, 400, "mode must be idle, run or cooldown");
    ulfius_set_string_body_response(res, 200, "{\"ok\":true}");
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

/* The quiet hold for a listening to the head accelerometer (the bench's
 * tools): on=1 takes every fan off, the hold the setup finder
 * uses; pump=1 with it takes the coolant pump and the TEC off too, the
 * machine silent. Taken only from an idle machine with no diagnostic
 * running; released here, or by the engine itself when a run session
 * opens or the hold runs out of time (cool.h), so a listener that died
 * cannot leave the machine quiet. */
/* The operator's acknowledgment of a failure that blocks the next job (the
 * verdict ACK): refused while its cause still stands. */
static int cb_cool_attention_ack(const struct _u_request *req,
                                 struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    if (cool_attention_ack() != 0)
        return reply_error(res, 409, "the failure still stands");
    ulfius_set_string_body_response(res, 200, "{\"acknowledged\":true}");
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

/* The notices of faults that cleared on their own, dismissed up to and
 * including upto (every one when it is left out). */
static int cb_cool_notices_dismiss(const struct _u_request *req,
                                   struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    const char *v = setting_param(req, "upto");
    cool_notices_dismiss(v ? (unsigned)strtoul(v, NULL, 10) : UINT_MAX);
    ulfius_set_string_body_response(res, 200, "{\"dismissed\":true}");
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

static int cb_cool_quiet(const struct _u_request *req,
                         struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    const char *on = setting_param(req, "on");
    const char *pump = setting_param(req, "pump");
    if (!on || (strcmp(on, "0") && strcmp(on, "1")))
        return reply_error(res, 400, "on must be 0 or 1");
    if (pump && strcmp(pump, "0") && strcmp(pump, "1"))
        return reply_error(res, 400, "pump must be 0 or 1");
    if (!strcmp(on, "1")) {
        char held[128];
        if (lease_refusal_locks(held, sizeof(held)))
            return reply_error(res, 409, held);
        if (!machine_is_idle())
            return reply_error(res, 409, "machine is not idle");
    }
    switch (cool_quiet_hold_try(!strcmp(on, "1"), pump && !strcmp(pump, "1"))) {
    case -1:
        return reply_error(res, 409, "a run session is open");
    case -2:
        return reply_error(res, 409, "the cooling engine is not idle (a job's smoke clear, its cooldown, "
                                     "or a diagnostic): the fans stay on");
    case -3:
        return reply_error(res, 409, "the coolant is over its temperature limit and the fans are cooling it: "
                                     "try again once it has cooled");
    default:
        break;
    }
    char body[48];
    snprintf(body, sizeof(body), "{\"quiet_hold\":%s}",
             cool_quiet_held() ? "true" : "false");
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

static int cb_cool_status(const struct _u_request *req,
                          struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char body[COOL_STATUS_JSON_MAX];
    if (cool_status_json(body, sizeof(body)) < 0)
        return reply_error(res, 500, "cool status document too long");
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

/* The coolant flow watch, as it stands (flowwatch.h): opt-in, logged,
 * enforcing nothing. */
static int cb_cool_flow(const struct _u_request *req,
                        struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char body[512];
    if (flowrun_status_json(body, sizeof(body)) < 0)
        return reply_error(res, 500, "flow watch document too long");
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

/* --------------------------------------------------------- diagnostics */

static int cb_diag_start(const struct _u_request *req,
                         struct _u_response *res, void *user_data)
{
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char why[128];
    switch (diag_start((const char *)user_data, why, sizeof(why))) {
    case 0:
        ulfius_set_string_body_response(res, 202, "{\"started\":true}");
        ulfius_add_header_to_response(res, "Content-Type",
                                      "application/json");
        return U_CALLBACK_CONTINUE;
    case -1:
        return reply_error(res, 409, "a diagnostic is already running");
    case -2:
        return reply_error(res, 409, "machine is not idle");
    case -4:
        return reply_error(res, 409, why);      /* the lease's holder, in words */
    case -5:
        return reply_error(res, 409, "the coolant is over its temperature limit and the fans are cooling it: try again once it has cooled");
    default:
        return reply_error(res, 400, "unknown diagnostic");
    }
}

static int cb_diag_abort(const struct _u_request *req,
                         struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    diag_abort();
    ulfius_set_string_body_response(res, 200, "{\"aborting\":true}");
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

static int cb_diag_status(const struct _u_request *req,
                          struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char body[4096];
    diag_status_json(body, sizeof(body));
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}


/* --------------------------------------------------------------- pages */

/* The three pages: each an embedded gzip bundle inflated once, with the
 * per-machine token spliced in place of the __FFTOKEN__ placeholder.
 * Serving the token inside a page (rather than from an endpoint any LAN
 * client could call) is what lets the origin checks keep it out of a
 * rebinding attacker's reach; and the panel and the wizard are served
 * only into a session (or before an account exists), so the token
 * travels only where the login did. A dev image's pages carry the dev
 * bar in place of the <!--FFDEV--> mark at the top of each (embed.cmake
 * holds the pages to it); a release image's pages lose the mark. The
 * splices happen on the inflated text, never inside the compressed
 * stream. */
enum { PAGE_PANEL = 0, PAGE_WIZARD, PAGE_LOGIN, PAGE_COUNT };

#define PAGE_DEV_MARK "<!--FFDEV-->"
#define PAGE_DEV_BAR_HEAD \
    "<div class=\"ff-devbar\" role=\"status\"><strong>DEVELOPMENT IMAGE</strong>: " \
    "SSH open with passwordless root logon"

/* The dev bar's second line: where this boot's settings, extensions and
 * logs are, as forgefirm-data found it at boot (one word in
 * /run/forgefirm-data.state). A bench boot from the SD card is the
 * card's own configuration only when the card's data partition is
 * mounted; the line says so either way, and from an eMMC slot too. */
static const char *page_dev_data_line(void)
{
    const char *hook = ff_test_hook("GF_DATA_STATE");
    char w[32] = "";
    FILE *f = fopen(hook ? hook : "/run/forgefirm-data.state", "r");
    if (f) {
        if (!fgets(w, sizeof(w), f))
            w[0] = '\0';
        w[strcspn(w, "\r\n")] = '\0';
        fclose(f);
    }
    if (!strcmp(w, "card"))
        return "<strong>DATA Mount</strong>: SD Card";
    if (!strcmp(w, "emmc"))
        return "<strong>DATA Mount</strong>: eMMC";
    if (!strcmp(w, "card-none"))
        return "<strong>DATA Mount</strong>: eMMC";
    if (!strcmp(w, "card-failed"))
        return "<strong>DATA Mount</strong>: SD card failed - nothing is saved this boot (see logs); "
               "controllers held";
    return "<strong>DATA Mount</strong>: UNKNOWN (error - see logs); controllers held";
}

const char *page_dev_bar_inline(void)
{
    static char bar[768];
    if (!auth_dev_image())
        return "";
    snprintf(bar, sizeof(bar),
             "<div class=\"ff-devbar\" role=\"status\" style=\"background:#b00020;color:#fff;"
             "padding:6px 14px;font:600 14px/1.4 system-ui,sans-serif;text-align:center\">"
             "%s<br>%s</div>",
             PAGE_DEV_BAR_HEAD + strlen("<div class=\"ff-devbar\" role=\"status\">"),
             page_dev_data_line());
    return bar;
}

/* html with its first mark replaced by with, in a new string; NULL when
 * html has no mark or there is no memory. */
static char *page_splice(const char *html, const char *mark, const char *with)
{
    const char *at = strstr(html, mark);
    if (!at)
        return NULL;
    size_t pre = (size_t)(at - html), mlen = strlen(mark), wlen = strlen(with);
    char *out = malloc(strlen(html) - mlen + wlen + 1);
    if (!out)
        return NULL;
    memcpy(out, html, pre);
    memcpy(out + pre, with, wlen);
    strcpy(out + pre + wlen, at + mlen);
    return out;
}

static const char *page_html(int which)
{
    static char *pages[PAGE_COUNT];
    static pthread_mutex_t page_mu = PTHREAD_MUTEX_INITIALIZER;
    static const char fallback[] =
        "<!doctype html><title>ForgeFIRM</title>"
        "forgectrl: the page could not be unpacked";
    const unsigned char *gz;
    unsigned gz_len, len;
    switch (which) {
    case PAGE_WIZARD: gz = wizard_html_gz; gz_len = wizard_html_gz_len; len = wizard_html_len; break;
    case PAGE_LOGIN:  gz = login_html_gz;  gz_len = login_html_gz_len;  len = login_html_len;  break;
    default:          gz = index_html_gz;  gz_len = index_html_gz_len;  len = index_html_len;  which = PAGE_PANEL; break;
    }
    /* One inflate per page for the daemon's life, whichever request
     * thread gets there first; the others wait rather than inflate. */
    pthread_mutex_lock(&page_mu);
    if (pages[which]) {
        pthread_mutex_unlock(&page_mu);
        return pages[which];
    }

    char *html = malloc((size_t)len + 1);
    if (!html) {
        pthread_mutex_unlock(&page_mu);
        return fallback;
    }
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, 15 + 16) != Z_OK) {   /* 16: gzip wrapper */
        free(html);
        pthread_mutex_unlock(&page_mu);
        return fallback;
    }
    zs.next_in = (Bytef *)gz;
    zs.avail_in = gz_len;
    zs.next_out = (Bytef *)html;
    zs.avail_out = len;
    int rc = inflate(&zs, Z_FINISH);
    size_t n = zs.total_out;
    inflateEnd(&zs);
    if (rc != Z_STREAM_END) {
        free(html);
        pthread_mutex_unlock(&page_mu);
        return fallback;
    }
    html[n] = '\0';

    char bar[640] = "";
    if (auth_dev_image())
        snprintf(bar, sizeof(bar), "%s<br>%s</div>", PAGE_DEV_BAR_HEAD, page_dev_data_line());
    char *s = page_splice(html, PAGE_DEV_MARK, bar);
    if (s) {
        free(html);
        html = s;
    }
    const char *tok = auth_token();
    if (tok[0] && (s = page_splice(html, "__FFTOKEN__", tok))) {
        free(html);
        html = s;
    }
    pages[which] = html;                /* no token: the page is served inert */
    pthread_mutex_unlock(&page_mu);
    return html;
}

/* A package's page renders in a frame of the panel's (src/ui/ext.js), and
 * the frame's own policy governs what it loads, not where it goes: a page
 * can still navigate its frame to another address and carry what it was
 * shown in the URL. Navigating a frame is the embedding page's to allow,
 * so the pages allow no frame to go anywhere. A srcdoc frame still renders
 * under it; no page of the panel frames anything else. No page of another
 * origin may frame the panel's (frame-ancestors). */
#define PAGE_POLICY "frame-src 'none'; frame-ancestors 'self'"

static int serve_page(struct _u_response *res, int which)
{
    ulfius_set_string_body_response(res, 200, page_html(which));
    ulfius_add_header_to_response(res, "Content-Type", "text/html; charset=utf-8");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    ulfius_add_header_to_response(res, "Content-Security-Policy", PAGE_POLICY);
    return U_CALLBACK_CONTINUE;
}

static int redirect_to(struct _u_response *res, const char *path)
{
    ulfius_set_string_body_response(res, 302, "");
    ulfius_add_header_to_response(res, "Location", path);
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    return U_CALLBACK_CONTINUE;
}

/* A path the login may return to: this origin's own, absolute, printable. */
static int next_path_ok(const char *p)
{
    if (!p || p[0] != '/' || p[1] == '/' || p[1] == '\\' || strlen(p) > 200)
        return 0;
    for (const unsigned char *c = (const unsigned char *)p; *c; c++)
        if (*c < 0x21 || *c > 0x7e)
            return 0;
    return 1;
}

/* To the login, carrying the path (with its query) that asked, so the
 * login can return there. */
static int redirect_login(const struct _u_request *req, struct _u_response *res)
{
    const char *path = req->http_url ? req->http_url : "/";
    char loc[512] = "/login";
    if (next_path_ok(path) && strcmp(path, "/") != 0) {
        char enc[440];
        size_t n = 0;
        for (const unsigned char *c = (const unsigned char *)path; *c && n + 4 < sizeof(enc); c++) {
            if (isalnum(*c) || strchr("-._~/", *c))
                enc[n++] = (char)*c;
            else
                n += (size_t)snprintf(enc + n, sizeof(enc) - n, "%%%02X", *c);
        }
        enc[n] = '\0';
        snprintf(loc, sizeof(loc), "/login?next=%s", enc);
    }
    return redirect_to(res, loc);
}

/* Which page a browser at "/" gets: the wizard while the first run is
 * incomplete (into a session once an account exists), the login page
 * without a session, else the panel. */
static int cb_root_page(const struct _u_request *req, struct _u_response *res,
                        void *user_data)
{
    (void)user_data;
    if (!auth_origin_ok(req, res))
        return U_CALLBACK_COMPLETE;
    int session = auth_session_ok(req);
    if (setup_first_run() || users_reset_pending()) {
        if (users_exist() && !session)
            return redirect_login(req, res);
        return serve_page(res, PAGE_WIZARD);
    }
    if (!session && !auth_peer_local(req))
        return redirect_login(req, res);
    wiz_panel_opened();
    return serve_page(res, PAGE_PANEL);
}

/* The wizard on demand, after the first run (re-runs, the Setup
 * tab's "continue"). */
static int cb_setup_page(const struct _u_request *req, struct _u_response *res,
                         void *user_data)
{
    (void)user_data;
    if (!auth_origin_ok(req, res))
        return U_CALLBACK_COMPLETE;
    if (users_exist() && !auth_session_ok(req) && !auth_peer_local(req))
        return redirect_login(req, res);
    return serve_page(res, PAGE_WIZARD);
}

static int cb_login_page(const struct _u_request *req, struct _u_response *res,
                         void *user_data)
{
    (void)user_data;
    if (!auth_origin_ok(req, res))
        return U_CALLBACK_COMPLETE;
    /* An account record in fault is no machine without an account: the
     * login page stays, and "/" would send the browser back here. */
    if (!users_exist() && !users_fault())
        return redirect_to(res, "/");
    if (auth_session_ok(req)) {
        const char *next = u_map_get(req->map_url, "next");
        return redirect_to(res, next_path_ok(next) ? next : "/");
    }
    return serve_page(res, PAGE_LOGIN);
}

/* POST /login: name and password; a session cookie on success. The
 * token is not required here (the page that carries it is behind the
 * login), so this is the one state-changing route without it; the
 * per-address throttle and the constant-time verify are its guards.
 * Every answer is JSON: the login page shows its "error". */
static int login_reply(struct _u_response *res, unsigned status, const char *body)
{
    ulfius_set_string_body_response(res, status, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

static int cb_login(const struct _u_request *req, struct _u_response *res,
                    void *user_data)
{
    (void)user_data;
    if (!auth_origin_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char peer[64];
    auth_peer_text(req, peer, sizeof(peer));
    int left = 0;
    if (login_locked(peer, &left)) {
        char body[96];
        snprintf(body, sizeof(body),
                 "{\"error\":\"too many attempts; wait %d s\",\"wait\":%d}",
                 left, left);
        return login_reply(res, 429, body);
    }
    const char *name = setting_param(req, "name");
    const char *pw = setting_param(req, "password");
    if (!users_verify(name, pw)) {
        login_failed(peer);
        fflog(LOG_WARNING, "login failed from %s", peer[0] ? peer : "?");
        return login_reply(res, 401, "{\"error\":\"wrong name or password\"}");
    }
    login_succeeded(peer);
    char sid[SESSION_ID_HEX + 1], cookie[256];
    if (session_create(name, peer, sid, sizeof(sid)) != 0)
        return login_reply(res, 500, "{\"error\":\"cannot create a session\"}");
    session_cookie_set(sid, cookie, sizeof(cookie));
    ulfius_add_header_to_response(res, "Set-Cookie", cookie);
    fflog(LOG_NOTICE, "login from %s", peer[0] ? peer : "?");
    return login_reply(res, 200, "{\"ok\":true}");
}

static int cb_logout(const struct _u_request *req, struct _u_response *res,
                     void *user_data)
{
    (void)user_data;
    if (!auth_origin_ok(req, res))
        return U_CALLBACK_COMPLETE;
    const char *cookie = u_map_get_case(req->map_header, "Cookie");
    char id[SESSION_ID_HEX + 1], clear[128];
    if (cookie && session_from_cookie(cookie, id, sizeof(id)))
        session_end(id);
    session_cookie_clear(clear, sizeof(clear));
    ulfius_add_header_to_response(res, "Set-Cookie", clear);
    ulfius_set_string_body_response(res, 200, "{\"ok\":true}");
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    return U_CALLBACK_CONTINUE;
}

/* --------------------------------------------------------- certificate */

/* The certificate, checkable before the browser's warning is accepted:
 * served over plain HTTP too, with no redirect and no login, so a
 * person can read the fingerprint from the machine's own address and
 * compare it with what the HTTPS warning shows. Origin checks only: the
 * fingerprint is public, and a page that needs a session cannot help
 * someone who has not trusted the certificate yet. */
static int cb_cert_page(const struct _u_request *req, struct _u_response *res,
                        void *user_data)
{
    (void)user_data;
    if (!auth_origin_ok(req, res))
        return U_CALLBACK_COMPLETE;
    const char *fp = tls_fingerprint();
    char mid[16], body[4096];
    machine_id(mid, sizeof(mid));
    snprintf(body, sizeof(body),
        "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>ForgeFIRM certificate</title>"
        "<style>body{margin:0;font:15px/1.55 system-ui,-apple-system,'Segoe UI',Roboto,sans-serif;"
        "color:#222;background:#f0f1f4}main{max-width:720px;margin:0 auto;padding:28px 20px}"
        "h1{font-size:22px;color:#2b2b5e;margin:0 0 10px}p{margin:0 0 12px}"
        "a{color:#0088cc}dl{display:grid;grid-template-columns:max-content 1fr;gap:6px 16px}"
        "dt{color:#767a82}dd{margin:0}code{font-family:ui-monospace,Consolas,monospace;"
        "font-size:14px;word-break:break-all}"
        "@media(prefers-color-scheme:dark){body{color:#d9dce3;background:#15161c}"
        "h1{color:#b9bcd8}a{color:#2ea3e0}dt{color:#9296a2}}</style></head><body>%s<main>"
        "<h1>This machine's certificate</h1>"
        "<p>The control panel is served over HTTPS with a certificate the machine "
        "signed itself. Your browser will warn once and ask you to continue. Before you "
        "do, compare the fingerprint the warning shows with this one. They must match; "
        "if they do not, you reached another device.</p>"
        "<dl><dt>Machine</dt><dd>%s</dd>"
        "<dt>SHA-256</dt><dd><code>%s</code></dd>"
        "<dt>Names</dt><dd>%s</dd>"
        "<dt>Valid from</dt><dd>%s</dd>"
        "<dt>Valid until</dt><dd>%s</dd></dl>"
        "<p>%s</p>"
        "<p>The same fingerprint is on the panel's System tab and on the setup's "
        "welcome screen once you are in.</p></main></body></html>",
        page_dev_bar_inline(),
        mid[0] ? mid : "(unknown)",
        fp[0] ? fp : "not available: this image serves HTTP only",
        tls_names()[0] ? tls_names() : "(none)",
        tls_valid_from()[0] ? tls_valid_from() : "(unknown)",
        tls_valid_until()[0] ? tls_valid_until() : "(unknown)",
        fp[0] ? "<a href=\"/cert.pem\">Download the certificate (PEM)</a> to add it to a "
                "browser or a device that should trust it." : "");
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "text/html; charset=utf-8");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    return U_CALLBACK_CONTINUE;
}

static int cb_cert_pem(const struct _u_request *req, struct _u_response *res,
                       void *user_data)
{
    (void)user_data;
    if (!auth_origin_ok(req, res))
        return U_CALLBACK_COMPLETE;
    const char *pem = tls_cert_pem();
    if (!pem)
        return reply_error(res, 404, "this image serves HTTP only");
    ulfius_set_string_body_response(res, 200, pem);
    ulfius_add_header_to_response(res, "Content-Type", "application/x-pem-file");
    ulfius_add_header_to_response(res, "Content-Disposition",
                                  "attachment; filename=\"forgefirm.pem\"");
    return U_CALLBACK_CONTINUE;
}

/* ------------------------------------------------------------ licenses */

/* The license texts ride with the software: the image packs its license
 * manifest (every installed package with its license) and the texts into
 * one tar.gz, and the panel serves it here so an owner can read or pass
 * on the texts the licenses ask to travel with the binaries. Read-only,
 * open to the LAN like the status: the bundle is public by nature. */
#define LICENSES_BUNDLE "/usr/share/forgefirm/licenses.tar.gz"
#define LICENSES_MAX (16UL * 1024 * 1024)

static const char *licenses_path(void)
{
    const char *p = getenv("FORGECTRL_LICENSES");
    return p && *p ? p : LICENSES_BUNDLE;
}

/* The bundle streams from the file, a few downloads at a time: an open
 * read route reaches it from the LAN, and each download costs a read of
 * the whole file. */
#define LICENSES_STREAMS 2
static atomic_int licenses_streams;

static ssize_t licenses_stream_cb(void *cls, uint64_t pos, char *buf, size_t max)
{
    (void)pos;
    size_t n = fread(buf, 1, max, (FILE *)cls);
    if (n == 0)
        return ferror((FILE *)cls) ? U_STREAM_ERROR : U_STREAM_END;
    return (ssize_t)n;
}

static void licenses_stream_free(void *cls)
{
    fclose((FILE *)cls);
    atomic_fetch_sub(&licenses_streams, 1);
}

static int cb_licenses(const struct _u_request *req, struct _u_response *res,
                       void *user_data)
{
    (void)user_data;
    if (!auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    FILE *f = fopen(licenses_path(), "rb");
    if (!f)
        return reply_error(res, 404, "this image carries no license bundle");
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    if (n <= 0 || (unsigned long)n > LICENSES_MAX) {
        fclose(f);
        return reply_error(res, 500, "the license bundle has an unexpected size");
    }
    if (atomic_fetch_add(&licenses_streams, 1) >= LICENSES_STREAMS) {
        atomic_fetch_sub(&licenses_streams, 1);
        fclose(f);
        ulfius_add_header_to_response(res, "Retry-After", "10");
        return reply_error(res, 503, "the license bundle is being downloaded already; try again shortly");
    }
    char fwver[48], fn[128];
    read_fw_version(fwver, sizeof(fwver));
    for (char *p = fwver; *p; p++)
        if (*p == ' ' || *p == '(' || *p == ')' || *p == '"')
            *p = '_';
    snprintf(fn, sizeof(fn), "attachment; filename=\"forgefirm-licenses-%s.tar.gz\"",
             fwver[0] ? fwver : "unknown");
    ulfius_add_header_to_response(res, "Content-Type", "application/gzip");
    ulfius_add_header_to_response(res, "Content-Disposition", fn);
    if (ulfius_set_stream_response(res, 200, licenses_stream_cb, licenses_stream_free,
                                   (uint64_t)n, 64 * 1024, f) != U_OK) {
        licenses_stream_free(f);
        return reply_error(res, 500, "cannot send the license bundle");
    }
    return U_CALLBACK_CONTINUE;
}

/* The manifest text, pulled out of the bundle into a malloc'd buffer
 * (NUL-terminated; *len excludes it). Returns 0, or -1 with no bundle
 * or no manifest. The bundle is the image's and does not change: the
 * manifest is pulled out once, and each answer is a copy. */
static pthread_mutex_t manifest_mu = PTHREAD_MUTEX_INITIALIZER;
static char *manifest_text;
static size_t manifest_len;
static int licenses_manifest_pull(char **out, size_t *len);

static int licenses_manifest_read(char **out, size_t *len)
{
    *out = NULL;
    *len = 0;
    pthread_mutex_lock(&manifest_mu);
    if (!manifest_text && licenses_manifest_pull(&manifest_text, &manifest_len) != 0)
        manifest_text = NULL;
    char *copy = manifest_text ? malloc(manifest_len + 1) : NULL;
    if (copy) {
        memcpy(copy, manifest_text, manifest_len + 1);
        *out = copy;
        *len = manifest_len;
    }
    pthread_mutex_unlock(&manifest_mu);
    return copy ? 0 : -1;
}

static int licenses_manifest_pull(char **out, size_t *len)
{
    *out = NULL;
    *len = 0;
    if (access(licenses_path(), R_OK) != 0)
        return -1;
    char cmd[400];
    snprintf(cmd, sizeof(cmd),
             "tar -xzOf '%s' common-licenses/license.manifest 2>/dev/null",
             licenses_path());
    FILE *p = popen(cmd, "r");
    if (!p)
        return -1;
    size_t cap = 512 * 1024, n = 0;
    char *buf = malloc(cap);
    if (!buf) {
        pclose(p);
        return -1;
    }
    size_t got;
    while ((got = fread(buf + n, 1, cap - n - 1, p)) > 0) {
        n += got;
        if (n + 1 >= cap)
            break;
    }
    pclose(p);
    buf[n] = '\0';
    if (!n) {
        free(buf);
        return -1;
    }
    *out = buf;
    *len = n;
    return 0;
}

/* The manifest alone, as text. */
static int cb_licenses_manifest(const struct _u_request *req,
                                struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char *buf;
    size_t len;
    if (licenses_manifest_read(&buf, &len) != 0)
        return reply_error(res, 404, "this image carries no license bundle");
    ulfius_set_binary_body_response(res, 200, buf, len);
    free(buf);
    ulfius_add_header_to_response(res, "Content-Type", "text/plain; charset=utf-8");
    return U_CALLBACK_CONTINUE;
}

/* The Licenses page every page's footer links: the manifest, readable,
 * with the download of the whole bundle above it. */
static int cb_licenses_page(const struct _u_request *req,
                            struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_read_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char *man = NULL;
    size_t mlen = 0;
    int have = licenses_manifest_read(&man, &mlen) == 0;
    char fwver[48];
    read_fw_version(fwver, sizeof(fwver));
    /* Escape the manifest for HTML (it is plain text from the build). */
    size_t cap = mlen * 6 + 4096;
    char *page = malloc(cap);
    if (!page) {
        free(man);
        return reply_error(res, 500, "out of memory");
    }
    size_t o = (size_t)snprintf(page, cap,
        "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>ForgeFIRM licenses</title>"
        "<style>body{margin:0;font:14px/1.5 system-ui,-apple-system,'Segoe UI',Roboto,sans-serif;"
        "color:#222;background:#f0f1f4}main{max-width:900px;margin:0 auto;padding:24px 20px}"
        "h1{font-size:22px;color:#2b2b5e;margin:0 0 6px}p{margin:0 0 12px}"
        "a{color:#0088cc}pre{background:#fff;border:1px solid #dde0e6;border-radius:8px;"
        "padding:14px;overflow:auto;font-size:12.5px}"
        "@media(prefers-color-scheme:dark){body{color:#d9dce3;background:#15161c}"
        "h1{color:#b9bcd8}a{color:#2ea3e0}pre{background:#1e2028;border-color:#32353f}}"
        "</style></head><body>%s<main><h1>Licenses</h1>"
        "<p>ForgeFIRM %s. Every software package on this machine, with its license, "
        "is listed below. The full text of every license is in the bundle: "
        "<a href=\"/system/licenses\">download the license bundle (.tar.gz)</a>. "
        "The bundle is what the licenses ask to travel with the software; you can pass it "
        "on with the machine. The project's own components and their licenses are in the "
        "Licenses and notices document of the setup.</p>",
        page_dev_bar_inline(), fwver[0] ? fwver : "");
    if (have) {
        o += (size_t)snprintf(page + o, cap - o, "<pre>");
        for (size_t i = 0; i < mlen && o + 8 < cap; i++) {
            char c = man[i];
            if (c == '<')
                o += (size_t)snprintf(page + o, cap - o, "&lt;");
            else if (c == '>')
                o += (size_t)snprintf(page + o, cap - o, "&gt;");
            else if (c == '&')
                o += (size_t)snprintf(page + o, cap - o, "&amp;");
            else
                page[o++] = c;
        }
        o += (size_t)snprintf(page + o, cap - o, "</pre>");
    } else
        o += (size_t)snprintf(page + o, cap - o,
                              "<p>This image carries no license bundle.</p>");
    snprintf(page + o, cap - o, "</main></body></html>");
    free(man);
    ulfius_set_string_body_response(res, 200, page);
    free(page);
    ulfius_add_header_to_response(res, "Content-Type", "text/html; charset=utf-8");
    return U_CALLBACK_CONTINUE;
}

/* ----------------------------------------------------------------- ssh */

/* SSH is off at boot and on until the next reboot when the owner turns
 * it on here: the flag in /run gates the sshd init script, and the
 * daemon starts or stops sshd through it. */
#define SSH_FLAG_NAME "ssh-enabled"

/* The override's form: an absolute path of letters, digits and / . _ -
 * (the stand-in a host test names). Anything else runs nothing. */
static int sshd_init_path_ok(const char *p)
{
    if (!p || p[0] != '/')
        return 0;
    for (; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '/' || c == '.' || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

/* sshd's init script start or stop, or a test's stand-in for it: run as
 * a program with the action as its one argument, never through a shell,
 * its output to /dev/null. -1 when it is not run or does not exit 0. */
static int ssh_init(const char *action)
{
    const char *v = getenv("FORGECTRL_SSHD_INIT");
    const char *path = v && *v ? v : "/etc/init.d/sshd";
    if (!sshd_init_path_ok(path)) {
        fflog(LOG_ERR, "ssh: FORGECTRL_SSHD_INIT is not an absolute path of letters, "
                       "digits, / . _ and -: sshd's init is not run");
        return -1;
    }
    int ceiling = stopsig_fd_ceiling();     /* for the child's close, read before the fork */
    pid_t pid = stopsig_fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        int null = open("/dev/null", O_RDWR);
        if (null >= 0) {
            dup2(null, 0);
            dup2(null, 1);
            dup2(null, 2);
        }
        /* Nothing of forgectrl's goes along (extpkg.c's spawn does the same). */
        stopsig_close_inherited(ceiling);
        execl(path, path, action, (char *)NULL);
        _exit(127);
    }
    int st;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
        ;
    return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1;
}

static int ssh_running(void)
{
    return system("pgrep -x sshd >/dev/null 2>&1") == 0;
}

static int ssh_reply(struct _u_response *res)
{
    char flag[256], body[160];
    snprintf(flag, sizeof(flag), "%s/" SSH_FLAG_NAME, ff_run_dir());
    int enabled = access(flag, F_OK) == 0;
    snprintf(body, sizeof(body),
             "{\"enabled\":%s,\"running\":%s,\"dev_image\":%s}",
             enabled ? "true" : "false", ssh_running() ? "true" : "false",
             auth_dev_image() ? "true" : "false");
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    return U_CALLBACK_CONTINUE;
}

/* ---------------------------------------------------------- camera key */

/* The key a camera consumer puts in its URL, with the URLs ready to
 * paste; behind the login, since the key is a read credential. */
static int camkey_reply(const struct _u_request *req, struct _u_response *res)
{
    const char *host = u_map_get_case(req->map_header, "Host");
    char hb[160] = "";
    if (host) {
        size_t o = 0;
        if (host[0] == '[') {
            const char *e = strchr(host, ']');
            size_t n = e ? (size_t)(e - host + 1) : strlen(host);
            snprintf(hb, sizeof(hb), "%.*s", (int)n, host);
        } else {
            for (; host[o] && host[o] != ':' && o + 1 < sizeof(hb); o++)
                hb[o] = host[o];
            hb[o] = '\0';
        }
    }
    const char *k = camkey_get();
    char body[768];
    snprintf(body, sizeof(body),
             "{\"key\":\"%s\",\"stream\":\"http://%s/?action=stream&key=%s\","
             "\"snapshot\":\"http://%s/cam/snapshot?cam=lid&key=%s\","
             "\"stream_https\":\"https://%s/cam/stream?cam=lid&key=%s\"}",
             k, hb, k, hb, k, hb, k);
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    return U_CALLBACK_CONTINUE;
}

static int cb_camkey_get(const struct _u_request *req, struct _u_response *res,
                         void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    if (!camkey_get()[0])
        return reply_error(res, 503, "no camera key on this machine");
    return camkey_reply(req, res);
}

static int cb_camkey_rotate(const struct _u_request *req, struct _u_response *res,
                            void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    const char *r = setting_param(req, "rotate");
    if (!r || strcmp(r, "1"))
        return reply_error(res, 400, "rotate=1 required");
    if (camkey_rotate() != 0)
        return reply_error(res, 500, "cannot make a new key");
    return camkey_reply(req, res);
}

static int cb_ssh_get(const struct _u_request *req, struct _u_response *res,
                      void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    return ssh_reply(res);
}

static int cb_ssh_post(const struct _u_request *req, struct _u_response *res,
                       void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    const char *e = setting_param(req, "enable");
    if (!e || (strcmp(e, "0") && strcmp(e, "1")))
        return reply_error(res, 400, "enable must be 0 or 1");
    char flag[256];
    snprintf(flag, sizeof(flag), "%s/" SSH_FLAG_NAME, ff_run_dir());
    if (!strcmp(e, "1")) {
        mkdir(ff_run_dir(), 0755);
        int fd = open(flag, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0)
            return reply_error(res, 500, "cannot write the ssh flag");
        close(fd);
        if (ssh_init("start") != 0)
            fflog(LOG_ERR, "ssh: sshd did not start");
        fflog(LOG_NOTICE, "ssh: enabled until the next reboot");
    } else {
        unlink(flag);
        (void)!ssh_init("stop");
        fflog(LOG_NOTICE, "ssh: disabled");
    }
    return ssh_reply(res);
}

/* ---------------------------------------------------------------- logs */

static int cb_logs_list(const struct _u_request *req,
                        struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    char *body = logs_list_json();
    if (!body)
        return reply_error(res, 500, "out of memory");
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    free(body);
    return U_CALLBACK_CONTINUE;
}

/* Log content is token-gated like a write: it can carry network
 * addresses and protocol detail the open status endpoints never do. */
static int cb_logs_tail(const struct _u_request *req,
                        struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    const char *name = u_map_get(req->map_url, "name");
    const char *l = u_map_get(req->map_url, "lines");
    const char *f = u_map_get(req->map_url, "from");
    long lines = l ? atol(l) : 200;
    long long from = f ? atoll(f) : -1;
    if (!name)
        return reply_error(res, 400, "name required");
    char *body = logs_tail_json(name, lines, from);
    if (!body)
        return reply_error(res, 404, "unknown logger");
    ulfius_set_string_body_response(res, 200, body);
    ulfius_add_header_to_response(res, "Content-Type", "application/json");
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    free(body);
    return U_CALLBACK_CONTINUE;
}

static ssize_t export_stream_cb(void *cls, uint64_t pos, char *buf,
                                size_t max)
{
    (void)pos;
    ssize_t n = logs_export_read(cls, buf, max);
    if (n < 0)
        return U_STREAM_ERROR;
    if (n == 0)
        return U_STREAM_END;
    return n;
}

static void export_stream_free(void *cls)
{
    logs_export_end(cls);
}

/* Bundle every logger's files plus a system snapshot into a tar.gz.
 * Sanitized by default (for public issue reports); ?sanitize=0 keeps
 * everything. Streams; the staging area is removed when the stream
 * ends, however it ends. */
static int cb_logs_export(const struct _u_request *req,
                          struct _u_response *res, void *user_data)
{
    (void)user_data;
    if (!auth_write_ok(req, res))
        return U_CALLBACK_COMPLETE;
    const char *sv = setting_param(req, "sanitize");
    int sanitize = !(sv && (!strcmp(sv, "0") || !strcmp(sv, "false") ||
                            !strcmp(sv, "no")));
    /* Before the account, the page's token reaches whoever loads it:
     * the sanitized bundle alone. */
    if (!sanitize && auth_by_setup())
        return reply_error(res, 403, "make the account first: until then the bundle is the sanitized one");
    /* A CPU-bound pass over every log on the single core: not during a
     * cut, where the cooling engine shares the daemon's priority. */
    if (!machine_is_idle())
        return reply_error(res, 409, "the machine is busy; export logs when it is idle");
    char err[160];
    logs_export_t *e = logs_export_begin(sanitize, settings_snapshot,
                                        sanitize ? record_snapshot_sanitized : record_snapshot,
                                        err, sizeof(err));
    if (!e)
        return reply_error(res, !strcmp(err, "busy") || strstr(err, "holds the machine") ? 409 : 500, err);
    char fn[96], ts[24];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(ts, sizeof(ts), "%Y%m%d-%H%M%S", &tm);
    snprintf(fn, sizeof(fn), "attachment; filename=\"forgefirm-logs-%s%s"
             ".tar.gz\"", ts, sanitize ? "" : "-full");
    ulfius_add_header_to_response(res, "Content-Type", "application/gzip");
    ulfius_add_header_to_response(res, "Content-Disposition", fn);
    ulfius_add_header_to_response(res, "Cache-Control", "no-store");
    ulfius_set_stream_response(res, 200, export_stream_cb, export_stream_free,
                               U_STREAM_SIZE_UNKNOWN, 16 * 1024, e);
    return U_CALLBACK_CONTINUE;
}

/* "/" serves the UI (src/ui/), plus the mjpg-streamer-compatible
 * ?action=stream / ?action=snapshot aliases many clients expect. */
/* "/" on the HTTPS listener: the mjpg-streamer aliases, else a page. */
static int cb_root(const struct _u_request *req, struct _u_response *res,
                   void *user_data)
{
    (void)user_data;
    const char *action = u_map_get(req->map_url, "action");
    /* The camera aliases are reads; the page has its own checks
     * (cb_root_page), so closed reads still lead to the login or the
     * setup. */
    if (action) {
        if (!auth_read_ok(req, res))
            return U_CALLBACK_COMPLETE;
        if (!strcmp(action, "stream"))
            return do_stream(CAM_LID, 0, 0, -1, 0, res);
        if (!strcmp(action, "snapshot"))
            return do_snapshot(CAM_LID, 1, SNAP_Q_DEF, -1, 0, res);
        return reply_error(res, 400, "unknown action");
    }
    return cb_root_page(req, res, NULL);
}

/* "/" on the HTTP listener: the aliases stay (a Grbl sender's camera URL);
 * a browser is sent to HTTPS, where the pages live. */
static int cb_root_http(const struct _u_request *req, struct _u_response *res,
                        void *user_data)
{
    (void)user_data;
    const char *action = u_map_get(req->map_url, "action");
    if (action)
        return cb_root(req, res, NULL);
    /* A loopback peer gets every route on this listener, the page too. */
    if (auth_peer_local(req))
        return cb_root_page(req, res, NULL);
    return cb_http_redirect(req, res, NULL);
}

/* Everything not read-only on the HTTP listener from a non-local peer:
 * a redirect to the same path on HTTPS. */
static int cb_http_redirect(const struct _u_request *req, struct _u_response *res,
                            void *user_data)
{
    (void)user_data;
    const char *host = u_map_get_case(req->map_header, "Host");
    char hb[160] = "";
    if (host) {
        /* Strip a port: the HTTPS listener has its own. */
        size_t o = 0;
        if (host[0] == '[') {
            const char *e = strchr(host, ']');
            size_t n = e ? (size_t)(e - host + 1) : strlen(host);
            snprintf(hb, sizeof(hb), "%.*s", (int)n, host);
        } else {
            for (; host[o] && host[o] != ':' && o + 1 < sizeof(hb); o++)
                hb[o] = host[o];
            hb[o] = '\0';
        }
    }
    char loc[512];
    const char *path = req->http_url ? req->http_url : "/";
    if (tls_port == 443)
        snprintf(loc, sizeof(loc), "https://%s%s", hb, path);
    else
        snprintf(loc, sizeof(loc), "https://%s:%u%s", hb, tls_port, path);
    return redirect_to(res, loc);
}

/* A write route reached over HTTP: this host only (the init scripts,
 * the controllers, the acceptance tool); anyone else is sent to HTTPS. */
struct route {
    const char *method;
    const char *path;
    int (*cb)(const struct _u_request *, struct _u_response *, void *);
    void *ud;
    int read_only;                  /* served to the LAN on HTTP too */
    const char *cap;                /* what a scoped token needs here; NULL: none reaches it */
};

/* Every route is called through one of these, so the guards know which
 * route a request is on (auth_route_begin()): the capability a scoped
 * token needs, and whether the request came over plain HTTP. */
static int cb_route(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    const struct route *r = user_data;
    auth_route_begin(r->cap, 0);
    auth_route_at(r->method, r->path);
    int rc = r->cb(req, res, r->ud);
    auth_route_end();
    return rc;
}

static int cb_route_plain(const struct _u_request *req, struct _u_response *res, void *user_data)
{
    const struct route *r = user_data;
    auth_route_begin(r->cap, 1);
    auth_route_at(r->method, r->path);
    int rc = r->cb(req, res, r->ud);
    auth_route_end();
    return rc;
}

/* A write route on the plain listener: this host's; from anyone else, a
 * scoped token is judged as one that crossed the network in the clear
 * (refused, and the log names it), and anything else goes to HTTPS. */
static int cb_http_local(const struct _u_request *req, struct _u_response *res,
                         void *user_data)
{
    if (!auth_peer_local(req)) {
        const struct route *r = user_data;
        auth_route_begin(r->cap, 1);
        int answered = auth_plain_write_refused(req, res);
        auth_route_end();
        return answered ? U_CALLBACK_COMPLETE : cb_http_redirect(req, res, NULL);
    }
    return cb_route_plain(req, res, user_data);
}

/* ------------------------------------------------------------------ main */

/* A requirement's fact outside the machine block: the cloud decision. */
static int setup_fact(const char *fact)
{
    if (!strcmp(fact, "cloud_enabled"))
        return settings_get_bool("cloud_enabled", 0);
    return 0;
}

/* The setup gate's machine fact: the intake fan count has a value. */
static int setup_fans_counted(void)
{
    char v[8] = "";
    settings_get("cool_intake_fans", v, sizeof(v));
    return v[0] != '\0';
}

/* libmicrohttpd's own messages (MHD_USE_ERROR_LOG): a client that drops
 * a stream, a TLS handshake a browser probes and abandons. Through fflog
 * at debug, not to stderr, where the service log took them as warnings. */
static void mhd_log(void *cls, const char *fmt, va_list ap)
{
    (void)cls;
    char msg[256];
    vsnprintf(msg, sizeof(msg), fmt, ap);
    size_t n = strlen(msg);
    while (n && (msg[n - 1] == '\n' || msg[n - 1] == '\r'))
        msg[--n] = '\0';
    if (n)
        fflog(LOG_DEBUG, "mhd: %s", msg);
}

/* The connections each listener holds from off this host (its count is
 * the callback's cls). One past HTTP_LAN_SLOTS is shut down as it starts,
 * before it is read: the listener closes it, and its slot is free again.
 * This host's are never refused here, up to the listener's own limits.
 * shutdown() ends the connection's traffic and leaves the descriptor to
 * the listener, which closes it. */
static atomic_int lan_conns_http, lan_conns_tls;

static void lan_count(void *cls, struct MHD_Connection *c, void **socket_context,
                      enum MHD_ConnectionNotificationCode code)
{
    atomic_int *n = cls;
    if (code == MHD_CONNECTION_NOTIFY_STARTED) {
        const union MHD_ConnectionInfo *ci = MHD_get_connection_info(c, MHD_CONNECTION_INFO_CLIENT_ADDRESS);
        int lan = !ci || !peer_is_loopback(ci->client_addr);
        *socket_context = lan ? (void *)n : NULL;
        if (lan && atomic_fetch_add(n, 1) >= HTTP_LAN_SLOTS) {
            const union MHD_ConnectionInfo *fi = MHD_get_connection_info(c, MHD_CONNECTION_INFO_CONNECTION_FD);
            if (fi)
                shutdown(fi->connect_fd, SHUT_RDWR);
        }
    } else if (code == MHD_CONNECTION_NOTIFY_CLOSED && *socket_context) {
        atomic_fetch_sub(n, 1);
        *socket_context = NULL;
    }
}

/* The idle timeout, or a host test's shorter one (GF_HTTP_IDLE_S). */
static unsigned http_idle_s(void)
{
    const char *v = ff_test_hook("GF_HTTP_IDLE_S");
    return v && atoi(v) > 0 ? (unsigned)atoi(v) : HTTP_IDLE_S;
}

/* The account reset's hold at start, or a host test's shorter one
 * (GF_RESET_HOLD_S). */
#define RESET_HOLD_S 10
static int reset_hold_s(void)
{
    const char *v = ff_test_hook("GF_RESET_HOLD_S");
    return v && atoi(v) > 0 ? atoi(v) : RESET_HOLD_S;
}

/* Every environment variable the daemon reads, in one place: the start
 * notice names the ones that are set (names only), and test_routes.py
 * holds this list to the sources. The camera and port knobs are on the
 * developer page; the rest are the host tests' seams and the cooling
 * engine's bench overrides, and nothing on a machine sets one. The
 * test hooks are listed apart, below. */
static const char *const ENV_OVERRIDES[] = {
    "FFLOG_CONF", "FFLOG_LEVEL", "FFLOG_SOCK", "FFLOG_STDERR", "FORGECTRL_CLOUD_BIN", "FORGECTRL_CONF",
    "FORGECTRL_DATA_DIR", "FORGECTRL_EXT_HOST_TOKEN", "FORGECTRL_FLAG_EVERY", "FORGECTRL_GPU_CHECK",
    "FORGECTRL_GPU_PASSES", "FORGECTRL_GRBL_BIN", "FORGECTRL_H264_GOP", "FORGECTRL_H264_KBPS",
    "FORGECTRL_HOST_TEST", "FORGECTRL_LAMP", "FORGECTRL_LICENSES", "FORGECTRL_NEON_CHECK",
    "FORGECTRL_NO_CACHED_BUFS", "FORGECTRL_NO_GPU", "FORGECTRL_NO_H264", "FORGECTRL_NO_HW_SKIP",
    "FORGECTRL_NO_NEON", "FORGECTRL_NO_VPU", "FORGECTRL_PORT", "FORGECTRL_RELCHECK_DOWNLOAD_FMT",
    "FORGECTRL_RELCHECK_URL", "FORGECTRL_SSHD_INIT", "FORGECTRL_STREAM_FPS", "FORGECTRL_STREAM_Q",
    "FORGECTRL_TLS_PORT",
    "GFCOOL_AA_OFFSET_COUNTS", "GFCOOL_ACCEL_ABORT", "GFCOOL_ACCEL_X_ALERT", "GFCOOL_ACCEL_Y_ALERT",
    "GFCOOL_COOLDOWN_MAX_S", "GFCOOL_COOLDOWN_S", "GFCOOL_FAN_GRACE_S",
    "GFCOOL_FIRE_Q1_ALERT", "GFCOOL_FIRE_Q1_CRIT", "GFCOOL_FIRE_Q2_ALERT", "GFCOOL_FIRE_Q2_CRIT",
    "GFCOOL_INTAKE_FANS", "GFCOOL_PURGE_MIN",
    "GFCOOL_TACH_AIR_MIN", "GFCOOL_TACH_EXHAUST_MIN", "GFCOOL_TACH_INTAKE_MIN", "GFCOOL_TEC_OFF",
    "GFCOOL_TEC_ON", "GFCOOL_TEC_PRESENT", "GFCOOL_TEMP_CRITICAL", "GFCOOL_TEMP_MAX",
    "GFCOOL_TEMP_MIN", "GFCOOL_TEMP_OFFSET_C", "GFCOOL_TEMP_RESUME", "GFCOOL_TEMP_START",
    "GF_FUSE_SERIAL", "GF_LOGS_EFFECTIVE", "GF_LOGS_ROOT", "GF_LOGS_RSYSLOG", "GF_LOGS_STAGE",
};

/* The test hooks, which the sources read only through ff_test_hook
 * (testhook.h): the machine paths a host test moves. The daemon honors
 * them in a host-test run alone, so the notice names the ones set there
 * with the overrides, and the ones set in any other run as ignored.
 * test_routes.py holds this list to the sources too. */
static const char *const TEST_HOOKS[] = {
    "GF_DATA_STATE", "GF_DEV_MARKER", "GF_GRBL_PORT", "GF_GRBL_RETURN_S", "GF_HTTP_IDLE_S", "GF_IIO_ROOT",
    "GF_LED_ROOT", "GF_CONSENT_LINGER_S", "GF_LENS_STEP_US", "GF_NOHUNT_MARKER", "GF_PAUSE_DIR",
    "GF_PRESS_DEBOUNCE_MS", "GF_PRESS_RES_S",
    "GF_PRESS_TIMEOUT_S", "GF_PROC_STAT", "GF_PULSE_DEV", "GF_REBOOT_FILE", "GF_RESET_HOLD_S",
    "GF_RUN_DIR", "GF_RUN_END_GAP_MS", "GF_SLOT_LIST", "GF_SOUND_DEV", "GF_SWITCH_DEV", "GF_SWITCH_WORD_FILE",
    "GF_SYSFS_ROOT", "GF_USERS_REPLAY", "GF_RELEASE_HTTP", "GF_SLOT_DIR", "GF_VERSION_FILE",
    "GF_THREAD_FAIL_FILE",
    "FORGECTRL_CURL", "FORGECTRL_EXT_INDEX_URL", "FORGECTRL_EXT_STAGE", "FORGECTRL_EXT_STATUS",
    "FORGECTRL_FORGEEXT", "FORGECTRL_WIZ_SHOTS",
};

/* Adds a name to a notice line: 0 when the line has no room. */
static int notice_add(char *line, size_t len, size_t *off, const char *name)
{
    int n = snprintf(line + *off, len - *off, "%s%s", *off ? " " : "", name);
    if (n < 0 || (size_t)n >= len - *off)
        return 0;
    *off += (size_t)n;
    return 1;
}

/* One line at start naming the overrides that are set, names only, never
 * a value, and the test hooks in force with them; a second line names
 * the test hooks set and ignored, when the run is no host test. Nothing
 * here calls setenv, so what is set at start is set for the process, the
 * lazily read ones included. Silent when none is. */
static void say_env_overrides(void)
{
    char line[2048], ignored[512];
    size_t off = 0, ioff = 0;
    int room = 1, iroom = 1;
    for (size_t i = 0; room && i < sizeof(ENV_OVERRIDES) / sizeof(*ENV_OVERRIDES); i++)
        if (getenv(ENV_OVERRIDES[i]))
            room = notice_add(line, sizeof(line), &off, ENV_OVERRIDES[i]);
    for (size_t i = 0; i < sizeof(TEST_HOOKS) / sizeof(*TEST_HOOKS); i++) {
        if (ff_test_hook(TEST_HOOKS[i])) {
            if (room)
                room = notice_add(line, sizeof(line), &off, TEST_HOOKS[i]);
        } else if (getenv(TEST_HOOKS[i]) && iroom) {
            iroom = notice_add(ignored, sizeof(ignored), &ioff, TEST_HOOKS[i]);
        }
    }
    if (off)
        fflog(LOG_NOTICE, "environment overrides in force: %s", line);
    if (ioff)
        fflog(LOG_WARNING, "test hooks set and ignored, not a host-test run: %s", ignored);
}

/* The daemon's stop, after a termination signal or a listener that did not
 * start (the HTTP instances that started, or NULL). The supervisor's stop
 * begins first: the safing pair lands, a running job decelerates with FIRE
 * severed, and nothing starts, before anything waits on a connection
 * thread. Then the wizards, the streams and the listeners; a posted
 * program, a diagnostic and the controller end in order; the engine, which
 * watches until then, stops last but the cameras. */
static void daemon_stop(struct _u_instance *inst, struct _u_instance *tls)
{
    fflog(LOG_NOTICE, "shutting down");
    super_shutdown_begin();
    wiz_abort_all();
    wizdark_shutdown();
    events_shutdown();          /* the open streams end, so their threads can */
    if (inst) {
        ulfius_stop_framework(inst);
        ulfius_clean_instance(inst);
    }
    if (tls) {
        ulfius_stop_framework(tls);
        ulfius_clean_instance(tls);
    }
    /* A recording in progress ends here and puts the floor and curve
     * it overrode back; left running, the raw curve would be in force
     * for every job after the restart. A posted program ends with its
     * soft reset. */
    curverec_stop();
    tokens_flush();
    char none[8];
    jobrun_program_abort(none, sizeof(none));
    update_shutdown();          /* a slot write ends, its slot left marked incomplete */
    diag_shutdown();
    sound_stop();               /* it reads the supervisor and the engine: before them */
    super_shutdown();
    senslog_stop();
    cool_shutdown();
    cam_engine_shutdown();
}

int main(int argc, char **argv)
{
    unsigned port = DEFAULT_PORT;
    const char *v = getenv("FORGECTRL_PORT");
    if (v && atoi(v) > 0 && atoi(v) < 65536)
        port = (unsigned)atoi(v);
    v = getenv("FORGECTRL_TLS_PORT");
    if (v && atoi(v) > 0 && atoi(v) < 65536)
        tls_port = (unsigned)atoi(v);

    /* Boot-time helper: render the rsyslog rules from the settings and
     * leave. Runs before rsyslog (and before this daemon) starts. */
    if (argc > 1 && !strcmp(argv[1], "--render-syslog")) {
        char err[160];
        if (logs_render(err, sizeof(err)) != 0) {
            fprintf(stderr, "forgectrl: render-syslog: %s\n", err);
            return 1;
        }
        return 0;
    }
    if (argc > 1) {
        fprintf(stderr, "usage: forgectrl [--render-syslog]\n");
        return 2;
    }

    fflog_init("forgectrl");
    say_env_overrides();

    /* Stay well below the motion feeder (SCHED_FIFO) and the controller;
     * best effort. */
    (void)!nice(5);

    /* The daemon is the dead-man for hung controllers and the sole
     * cooling-hardware writer: under memory pressure it must outlive
     * the processes it supervises. Controllers respawn at -500 (see
     * super.c), so they are reclaimed first and the daemon safes and
     * respawns them. */
    int ofd = ff_host_test() ? -1 : open("/proc/self/oom_score_adj", O_WRONLY);
    if (ofd >= 0) {
        (void)!write(ofd, "-900", 4);
        close(ofd);
    }

    /* Raise the descriptor ceiling: the daemon is thread-per-connection,
     * so a connection flood must not exhaust the fd table and make
     * sysfs reads fail - machine_is_idle() fails closed on that now, but
     * a higher ceiling keeps the daemon serving through the flood. */
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < 4096) {
        rl.rlim_cur = rl.rlim_max < 4096 ? rl.rlim_max : 4096;
        (void)setrlimit(RLIMIT_NOFILE, &rl);
    }

    /* Installed before any thread or child exists: a termination that
     * lands during a slow init must still run the shutdown path. */
    stopsig_init();
    signal(SIGPIPE, SIG_IGN);

    auth_init();
    tokens_init();
    {
        /* The extension host's credential, minted fresh for this run of
         * the daemon: the host reads it from a file only root can. */
        char terr[200];
        if (tokens_host_mint(terr, sizeof(terr)) != 0)
            fflog(LOG_WARNING, "the extension host's credential was not made: %s", terr);
    }
    advisories_init();
    if (settings_get_bool("ext_enabled", 0) && settings_dir_searchable() != 0)
        fflog(LOG_WARNING, "the data directory cannot be opened for search: no package's account reaches its files");
    sheetid_init();
    camkey_init();
    users_init();
    {
        char sp[256];
        mkdir(ff_run_dir(), 0755);
        snprintf(sp, sizeof(sp), "%s/sessions", ff_run_dir());
        session_set_store(sp);
    }
    /* The gate's hooks before its first evaluation (setup_init), and
     * before any thread reads them: an unset hook reads as satisfied. */
    setup_fact_hook = setup_fact;
    setup_fans_hook = setup_fans_counted;
    users_record_named = setup_account_named;
    /* A reset request still in the folder was not carried out: the boot
     * takes it (forgefirm-data, before anything reads the folder), so one
     * left now would be carried out by some later boot, of whatever image.
     * It is withdrawn, and said. */
    {
        char rr[256];
        snprintf(rr, sizeof(rr), "%s/reset-requested", ff_data_dir());
        if (access(rr, F_OK) == 0) {
            if (unlink(rr) == 0)
                fflog(LOG_WARNING, "update: a reset of every setting was requested and not carried out "
                      "at this boot; the request is withdrawn");
            else
                fflog(LOG_ERR, "update: a reset of every setting was requested and not carried out at this "
                      "boot, and it cannot be withdrawn (%s): a later boot of this data folder carries it out",
                      strerror(errno));
        }
    }
    /* The dev image's SD card starts as a finished first run: its seed
     * becomes the record once, with the account its record holds. */
    {
        char acct[USERS_NAME_MAX + 1] = "";
        if (users_name(acct, sizeof(acct)) != 0)
            acct[0] = '\0';
        /* The dev image's alone: a release rootfs written to a dev card
         * must not start as a finished setup with a published login. */
        char seed[256];
        snprintf(seed, sizeof(seed), "%s/setup.seed", ff_data_dir());
        if (auth_dev_image())
            setup_seed(acct, USERS_UID);
        else if (access(seed, F_OK) == 0)
            fflog(LOG_WARNING, "setup: a setup seed on a release image is ignored");
    }
    /* The account reset: the button held through the daemon's start,
     * for ten seconds (RESET_HOLD_S), with the LED blinking amber while
     * it counts. The old password stops working at once; the wizard's
     * account step runs again. A press that is not a hold costs nothing. */
    if (button_held()) {
        led_set(LED_BLINK_AMBER);
        if (button_held_for(reset_hold_s())) {
            users_mark_reset();
            setup_init();
            setup_clear_account();
            /* A session a restart without a reboot kept is the old
             * owner's: it goes with the password. */
            session_end(NULL);
            fflog(LOG_WARNING, "account reset by the button hold at start");
        }
        led_release();
    }
    setup_init();
    int have_tls = tls_init() == 0;
    cam_engine_init();
    wiz_init();             /* its machine check reads the sensor the camera engine resolved: after it */
    curverec_init();
    cool_button_reserved = btnres_withheld;     /* read from the engine's first tick */
    btnres_pkg_holds = senderout_keeps_machine;
    btnres_ask_refused = ask_refused;
    btnres_daemon_waits = daemon_waits;
    btnres_session_reported = cool_armed;
    btnres_on_file_s = cool_button_on_file_s;
    btnres_button = ask_button;
    btnres_consent_refused = consent_refused;
    button_wait_judge = wiz_press_judge;
    button_wait_ended = wiz_press_ended;
    extpkg_installed = btnres_ask_unbar;
    wizpkg_on_file_s = cool_button_on_file_s;
    wizpkg_job_waits = job_takes_button;
    cool_init();
    cool_fail_tier_stop = super_controller_restart;
    senslog_start();        /* samples the engine: after it */
    super_init();
    diag_init();            /* its marker recovery drives the supervisor: after it */
    wizdark_init();
    update_init();
    lease_sender_connected = jobstream_sender_blocks;
    jobrun_sender_out = senderout_runner_out;
    jobrun_sender_in = senderout_runner_in;
    jobrun_tray_mode = tray_mode;
    jobrun_wire(super_grbl_pid, &grblport_alarm_touched);
    lease_motors_released = motors_released_now;
    events_gather = events_gather_state;
    events_switches = machine_switch_bits;
    events_init();
    sound_switches = machine_switch_bits;
    sound_start();          /* reads the engine and the supervisor: after both */
    indication_start();     /* the same two */
    mcode_init();
    senderout_init();
    status_senderout_json = senderout_json;
    apply_wifi(0);
    cam_lamp_apply_idle();

    /* Every route, once. The HTTPS listener serves all of them; the
     * HTTP listener serves the read-only ones to the LAN (the camera
     * for a Grbl sender, the status), the write ones to this host only
     * (the init scripts, the controllers, the acceptance tool on the
     * board), and sends every other request to HTTPS. */
    static const struct route routes[] = {
        { "GET",  "/",                     cb_root,             NULL, 0, NULL },
        { "GET",  "/setup",                cb_setup_page,       NULL, 0, NULL },
        { "GET",  "/login",                cb_login_page,       NULL, 0, NULL },
        { "POST", "/login",                cb_login,            NULL, 0, NULL },
        { "POST", "/logout",               cb_logout,           NULL, 0, NULL },
        { "GET",  "/cam/stream",           cb_stream,           NULL, 1, "camera" },
        { "GET",  "/cam/h264",             cb_h264,             NULL, 1, "camera" },
        { "GET",  "/cam/snapshot",         cb_snapshot,         NULL, 1, "camera" },
        { "GET",  "/cam/status",           cb_status,           NULL, 1, "camera.any" },
        { "GET",  "/settings",             cb_settings_get,     NULL, 1, NULL },
        { "GET",  "/grbl/settings",        cb_grbl_settings,    NULL, 1, "machine.read" },
        { "POST", "/curve/record",         cb_curve_record,     NULL, 0, NULL },
        { "POST", "/curve/stop",           cb_curve_stop,       NULL, 0, NULL },
        { "GET",  "/curve/status",         cb_curve_status,     NULL, 1, NULL },
        { "GET",  "/curve/ladder.gcode",   cb_curve_ladder,     NULL, 1, NULL },
        { "POST", "/job",                  cb_job_post,         NULL, 0, "motion.job" },
        { "GET",  "/job",                  cb_job_status,       NULL, 1, "machine.read" },
        { "GET",  "/extensions",           cb_extensions,       NULL, 1, NULL },
        { "GET",  "/tokens",               cb_tokens_list,      NULL, 0, NULL },
        { "POST", "/tokens",               cb_tokens_create,    NULL, 0, NULL },
        { "POST", "/tokens/revoke",        cb_tokens_revoke,    NULL, 0, NULL },
        { "GET",  "/ext/status",           cb_ext_status,       NULL, 0, NULL },
        { "GET",  "/ext/ui",               cb_ext_ui,           NULL, 0, NULL },
        { "GET",  "/ext/settings",         cb_ext_settings,     NULL, 0, NULL },
        { "POST", "/ext/settings",         cb_ext_settings,     NULL, 0, NULL },
        { "POST", "/ext/package",          cb_ext_package,      NULL, 0, NULL },
        { "POST", "/ext/call",             cb_ext_call,         NULL, 0, NULL },
        { "POST", "/ext/dest",             cb_ext_dest,         NULL, 0, NULL },
        { "POST", "/ext/upload",           cb_ext_upload,       NULL, 0, NULL },
        { "POST", "/ext/upload/discard",   cb_ext_upload_discard, NULL, 0, NULL },
        { "GET",  "/ext/catalog",          cb_ext_catalog,      NULL, 0, NULL },
        { "POST", "/ext/catalog/refresh",  cb_ext_catalog_refresh, NULL, 0, NULL },
        { "POST", "/ext/catalog/get",      cb_ext_catalog_get,  NULL, 0, NULL },
        { "POST", "/ext/install",          cb_ext_install,      NULL, 0, NULL },
        { "POST", "/ext/key",              cb_ext_key,          NULL, 0, NULL },
        { "POST", "/ext/key/remove",       cb_ext_key_remove,   NULL, 0, NULL },
        { "POST", "/job/abort",            cb_job_abort,        NULL, 0, "motion.job" },
        { "POST", "/settings",             cb_settings_post,    NULL, 0, NULL },
        { "GET",  "/status",               cb_machine_status,   NULL, 1, "machine.read" },
        { "GET",  "/fuse-identity",        cb_fuse_identity,    NULL, 0, NULL },
        { "POST", "/button/reserve",       cb_button_reserve,   NULL, 0, NULL },
        { "POST", "/button/ask",           cb_button_ask,       NULL, 0, "motion.jog" },
        { "GET",  "/mode",                 cb_mode_get,         NULL, 1, "machine.read" },
        { "POST", "/mode",                 cb_mode_post,        NULL, 0, NULL },
        { "POST", "/controller/stop",      cb_controller_stop,  NULL, 0, NULL },
        { "POST", "/controller/start",     cb_controller_start, NULL, 0, NULL },
        { "GET",  "/events",               cb_events,           NULL, 1, "events" },
        { "GET",  "/motion/state",         cb_motion_state,     NULL, 1, "machine.read" },
        { "POST", "/motion/jog",           cb_motion_jog,       NULL, 0, "motion.jog" },
        { "POST", "/motion/cancel",        cb_motion_cancel,    NULL, 0, "motion.jog" },
        { "GET",  "/motion/sender",        cb_motion_sender,    NULL, 0, "host" },
        { "POST", "/motion/sender",        cb_motion_sender,    NULL, 0, "host" },
        { "POST", "/motion/release",       cb_motion_panel,     "release", 0, NULL },
        { "POST", "/motion/energize",      cb_motion_panel,     "energize", 0, NULL },
        { "POST", "/motion/home",          cb_motion_panel,     "home", 0, NULL },
        { "POST", "/motion/tray",          cb_motion_panel,     "tray", 0, NULL },
        { "POST", "/cool/state",           cb_cool_state,       NULL, 0, NULL },
        { "GET",  "/cool/status",          cb_cool_status,      NULL, 1, "machine.read" },
        { "GET",  "/cool/flow",            cb_cool_flow,        NULL, 1, "machine.read" },
        { "POST", "/cool/quiet",           cb_cool_quiet,       NULL, 0, NULL },
        { "POST", "/cool/attention/ack",   cb_cool_attention_ack, NULL, 0, NULL },
        { "POST", "/cool/notices/dismiss", cb_cool_notices_dismiss, NULL, 0, NULL },
        { "POST", "/diag/aa-offset-calibrate", cb_diag_start,   "aa-offset-calibrate", 0, NULL },
        { "POST", "/diag/abort",           cb_diag_abort,       NULL, 0, NULL },
        { "GET",  "/diag/status",          cb_diag_status,      NULL, 1, NULL },
        { "GET",  "/slots",                cb_slots,            NULL, 1, NULL },
        { "POST", "/boot",                 cb_boot_select,      NULL, 0, NULL },
        { "POST", "/system/reboot",        cb_system_reboot,    NULL, 0, NULL },
        { "POST", "/system/reset",         cb_system_reset,     NULL, 0, NULL },
        { "GET",  "/system/ssh",           cb_ssh_get,          NULL, 0, NULL },
        { "POST", "/system/ssh",           cb_ssh_post,         NULL, 0, NULL },
        { "GET",  "/system/camera-key",    cb_camkey_get,       NULL, 0, NULL },
        { "GET",  "/cert",                 cb_cert_page,        NULL, 1, NULL },
        { "GET",  "/cert.pem",             cb_cert_pem,         NULL, 1, NULL },
        { "GET",  "/licenses",             cb_licenses_page,    NULL, 1, NULL },
        { "GET",  "/system/licenses",      cb_licenses,         NULL, 1, NULL },
        { "GET",  "/system/licenses/manifest", cb_licenses_manifest, NULL, 1, NULL },
        { "POST", "/system/camera-key",    cb_camkey_rotate,    NULL, 0, NULL },
        { "POST", "/update/check",         cb_update_check,     NULL, 0, NULL },
        { "GET",  "/update/release",       cb_update_release,   NULL, 0, NULL },
        { "POST", "/update/dismiss",       cb_update_dismiss,   NULL, 0, NULL },
        { "POST", "/update/download",      cb_update_download,  NULL, 0, NULL },
        { "POST", "/update/apply",         cb_update_apply,     NULL, 0, NULL },
        { "POST", "/update/upload",        cb_update_upload,    NULL, 0, NULL },
        { "POST", "/restore/factory",      cb_restore_factory,  NULL, 0, NULL },
        { "POST", "/restore/factory-return", cb_restore_factory_return, NULL, 0, NULL },
        { "GET",  "/update/status",        cb_update_status,    NULL, 1, NULL },
        { "GET",  "/logs",                 cb_logs_list,        NULL, 0, NULL },
        { "GET",  "/logs/tail",            cb_logs_tail,        NULL, 0, NULL },
        { "POST", "/logs/export",          cb_logs_export,      NULL, 0, NULL },
        { "GET",  "/wiz",                  cb_wiz_status,       NULL, 1, NULL },
        { "GET",  "/wiz/record",           cb_wiz_record,       NULL, 0, NULL },
        { "GET",  "/wiz/record.html",      cb_wiz_record_html,  NULL, 0, NULL },
        { "POST", "/wiz/changed",          cb_wiz_changed,      NULL, 0, NULL },
        { "GET",  "/advisories/:id",       cb_advisory_get,    NULL, 1, NULL },
        { "POST", "/wiz/advisories/accept", cb_wiz_agree,       NULL, 0, NULL },
        { "POST", "/wiz/advisories/press", cb_wiz_press_start,  NULL, 0, NULL },
        { "GET",  "/wiz/advisories/press", cb_wiz_press_status, NULL, 1, NULL },
        { "POST", "/wiz/advisories/press/take", cb_wiz_press_take, NULL, 0, NULL },
        { "POST", "/wiz/advisories/press/cancel", cb_wiz_press_cancel, NULL, 0, NULL },
        { "POST", "/wiz/account",          cb_wiz_account,      NULL, 0, NULL },
        { "POST", "/wiz/preferences",      cb_wiz_preferences,  NULL, 0, NULL },
        { "POST", "/wiz/machine",          cb_wiz_machine,      NULL, 0, NULL },
        { "POST", "/wiz/cloud",            cb_wiz_cloud,        NULL, 0, NULL },
        { "POST", "/wiz/complete",         cb_wiz_complete,     NULL, 0, NULL },
        { "GET",  "/wiz/dark",             cb_wiz_dark_status,  NULL, 1, NULL },
        { "GET",  "/wiz/shot",             cb_wiz_shot,         NULL, 1, NULL },
        { "GET",  "/wiz/sheet.svg",        cb_wiz_sheet_svg,    NULL, 1, NULL },
        { "GET",  "/wiz/sheet.gcode",      cb_wiz_sheet_gcode,  NULL, 1, NULL },
        { "POST", "/wiz/:id/start",        cb_wiz_dark_start,   NULL, 0, NULL },
        { "POST", "/wiz/:id/answer",       cb_wiz_dark_answer,  NULL, 0, NULL },
        { "POST", "/wiz/:id/abort",        cb_wiz_dark_abort,   NULL, 0, NULL },
        { "POST", "/wiz/:id/takeover",     cb_wiz_dark_takeover, NULL, 0, NULL },
    };

    struct _u_instance inst, tls;
    /* Dual-stack listeners: one socket each serves IPv4 and IPv6. */
    /* A listener that does not start ends the daemon through its stop: the
     * engine and the supervisor run already, and an exit without the stop
     * would skip the engine's last writes. The supervisor moves nothing and
     * starts no controller before the HTTP listener is up
     * (super_listening), so such a daemon has moved nothing. */
    if (ulfius_init_instance_ipv6(&inst, port, NULL, U_USE_ALL, NULL) != U_OK) {
        fflog(LOG_ERR, "ulfius init failed");
        daemon_stop(NULL, NULL);
        return 1;
    }
    if (have_tls &&
        ulfius_init_instance_ipv6(&tls, tls_port, NULL, U_USE_ALL, NULL) != U_OK) {
        fflog(LOG_ERR, "ulfius init failed (https)");
        have_tls = 0;
    }
    /* Cap the body the framework keeps in memory. ulfius accumulates
     * every POST body into its own buffer before any endpoint callback
     * runs, so before the token check; its default is 0, which means no
     * limit, and an unauthenticated client on the network could stream
     * until the board ran out of memory and took this process, and any
     * job with it. The ceiling bounds that to this much per connection,
     * against the 64-connection and 16-per-IP limits set below.
     *
     * Safe for the firmware upload, which is much larger than this: the
     * cap truncates only the framework's own copy, and its post
     * processor still receives every chunk in full, so the multipart
     * file parts reach upload_sink and stream to disk as before (a
     * firmware archive to the updater, a posted program to the job
     * runner).
     * Nothing here reads that raw copy - the form routes read the
     * parsed body map, which the post processor fills either way.
     *
     * The form fields are bounded too, before any route or guard runs
     * (the image's ulfius, patched): a field longer than HTTP_FIELD_MAX
     * (a key sent more than once counts as its values joined), fields
     * that together pass the body cap, or more than 256 fields end the
     * request with no answer, and a field is never cut. The panel's own
     * settings save carries its keys in the URL query, not in a body;
     * the longest form fields it sends are a package's settings change
     * (POST /ext/settings, set=) and a package call's body. */
    inst.max_post_body_size = 64 * 1024;
    tls.max_post_body_size = 64 * 1024;
    inst.max_post_param_size = HTTP_FIELD_MAX;
    tls.max_post_param_size = HTTP_FIELD_MAX;
    /* Every answer: its type is the one it names, and a link followed
     * from a page sends no address of this machine to another host. */
    u_map_put(inst.default_headers, "X-Content-Type-Options", "nosniff");
    u_map_put(inst.default_headers, "Referrer-Policy", "same-origin");
    if (have_tls) {
        u_map_put(tls.default_headers, "X-Content-Type-Options", "nosniff");
        u_map_put(tls.default_headers, "Referrer-Policy", "same-origin");
    }
    /* The path goes in as the endpoint's url_format, not its url_prefix:
     * ulfius matches both, but fills map_url with the :name parameters
     * of the format only (/advisories/:id). */
    /* "/" on the HTTP listener: the camera aliases and this host's page,
     * else HTTPS; through the plain wrapper like every other route there,
     * so its guards know the request came over plain HTTP. */
    static const struct route root_http = { "GET", "/", cb_root_http, NULL, 0, NULL };
    for (size_t i = 0; i < sizeof(routes) / sizeof(*routes); i++) {
        const struct route *r = &routes[i];
        if (have_tls)
            ulfius_add_endpoint_by_val(&tls, r->method, NULL, r->path, 0, cb_route, (void *)r);
        if (!strcmp(r->path, "/") && !strcmp(r->method, "GET"))
            ulfius_add_endpoint_by_val(&inst, "GET", NULL, "/", 0, cb_route_plain,
                                       (void *)(have_tls ? &root_http : r));
        else if (r->read_only || !have_tls)
            ulfius_add_endpoint_by_val(&inst, r->method, NULL, r->path, 0, cb_route_plain, (void *)r);
        else
            ulfius_add_endpoint_by_val(&inst, r->method, NULL, r->path, 0,
                                       cb_http_local, (void *)r);
    }
    if (have_tls) {
        ulfius_set_default_endpoint(&inst, cb_http_redirect, NULL);
        ulfius_set_upload_file_callback_function(&tls, &upload_sink, NULL);
    }
    /* With HTTPS up, the plain listener's uploads are this host's alone. */
    ulfius_set_upload_file_callback_function(&inst, &upload_sink, have_tls ? (void *)&plain_listener : NULL);

    /* The flags ulfius computes for this configuration (a thread per
     * connection, its error log, the internal polling thread, dual
     * stack from U_USE_ALL), reproduced verbatim so only the caps are
     * new: a connection ceiling and a per-IP ceiling bound a flood at
     * the accept side (uncapped, a 500-connection flood plateaued at
     * 379 fds). Peers off this host hold at most HTTP_LAN_SLOTS of a
     * listener's slots (lan_count), so a LAN client that
     * holds connections open never shuts out the controllers' cooling
     * reports, which come from this host; a connection idle for
     * HTTP_IDLE_S is closed. MHD's own messages (a client that drops a
     * stream, a TLS handshake a browser probes and abandons) go through
     * fflog at debug, not to stderr as warnings. */
    struct MHD_OptionItem mhd_ops[] = {
        /* ulfius' own connection plumbing, required by its dispatcher
         * and externalized for exactly this call: the per-request state
         * is created by its URI logger and freed by its completion
         * callback. */
        { MHD_OPTION_NOTIFY_COMPLETED, (intptr_t)mhd_request_completed, NULL },
        { MHD_OPTION_URI_LOG_CALLBACK, (intptr_t)ulfius_uri_logger, NULL },
        { MHD_OPTION_EXTERNAL_LOGGER, (intptr_t)mhd_log, NULL },
        { MHD_OPTION_CONNECTION_LIMIT, HTTP_SLOTS, NULL },
        { MHD_OPTION_PER_IP_CONNECTION_LIMIT, HTTP_SLOTS_PER_ADDR, NULL },
        { MHD_OPTION_NOTIFY_CONNECTION, (intptr_t)lan_count, &lan_conns_http },
        { MHD_OPTION_CONNECTION_TIMEOUT, (intptr_t)http_idle_s(), NULL },
        { MHD_OPTION_END, 0, NULL },
    };
    unsigned int mhd_flags = MHD_USE_THREAD_PER_CONNECTION |
                             MHD_USE_ERROR_LOG |
                             MHD_USE_INTERNAL_POLLING_THREAD |
                             MHD_USE_DUAL_STACK;
    if (ulfius_start_framework_with_mhd_options(&inst, mhd_flags,
                                                mhd_ops) != U_OK) {
        fflog(LOG_ERR, "cannot start HTTP on port %u", port);
        ulfius_clean_instance(&inst);
        if (have_tls)
            ulfius_clean_instance(&tls);
        daemon_stop(NULL, NULL);
        return 1;
    }
    fflog(LOG_NOTICE, "listening on port %u", port);
    super_listening();
    if (have_tls) {
        /* The same options plus the key, the certificate, and the
         * cipher order (tls.c); TLS is libmicrohttpd's, whatever ulfius
         * was built with. */
        struct MHD_OptionItem tls_ops[] = {
            { MHD_OPTION_NOTIFY_COMPLETED, (intptr_t)mhd_request_completed, NULL },
            { MHD_OPTION_URI_LOG_CALLBACK, (intptr_t)ulfius_uri_logger, NULL },
            { MHD_OPTION_EXTERNAL_LOGGER, (intptr_t)mhd_log, NULL },
            { MHD_OPTION_CONNECTION_LIMIT, HTTP_SLOTS, NULL },
            { MHD_OPTION_PER_IP_CONNECTION_LIMIT, HTTP_SLOTS_PER_ADDR, NULL },
            { MHD_OPTION_NOTIFY_CONNECTION, (intptr_t)lan_count, &lan_conns_tls },
            { MHD_OPTION_CONNECTION_TIMEOUT, (intptr_t)http_idle_s(), NULL },
            { MHD_OPTION_HTTPS_MEM_KEY, 0, (void *)tls_key_pem() },
            { MHD_OPTION_HTTPS_MEM_CERT, 0, (void *)tls_cert_pem() },
            { MHD_OPTION_HTTPS_PRIORITIES, 0, (void *)tls_priorities() },
            { MHD_OPTION_END, 0, NULL },
        };
        if (ulfius_start_framework_with_mhd_options(&tls, mhd_flags | MHD_USE_TLS,
                                                    tls_ops) != U_OK) {
            fflog(LOG_ERR, "cannot start HTTPS on port %u", tls_port);
            ulfius_clean_instance(&tls);
            have_tls = 0;
        } else
            fflog(LOG_NOTICE, "listening on port %u (https, %s)", tls_port,
                  tls_fingerprint());
    }
    if (!have_tls)
        fflog(LOG_WARNING, "HTTPS unavailable: every route is on HTTP");

    stopsig_wait();
    daemon_stop(&inst, have_tls ? &tls : NULL);
    return 0;
}
