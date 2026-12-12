#!/usr/bin/env python3
# Copyright 2026 514 LLC d/b/a OpenGlow
# Written by Scott Wiederhold
# https://community.openglow.org
# SPDX-License-Identifier:    MIT
"""Panel development server: live reload for the control panel.

Serves the panel from src/ui/ (index.html, theme.css, help.js, forms.js,
panel.js and the Bootstrap files under vendor/) as plain files - so the
browser's devtools see real file names and line numbers -
and reloads the open tab through an injected watcher as soon as anything
in that directory changes, while every API request is either

  * proxied to a real machine (GF_HOST / GF_TOKEN, from the environment
    or the .env file at the repo root; see .env.example), so the panel
    shows live data and its actions reach the hardware exactly as they
    would from the machine's own HTTPS port; or
  * answered by the built-in mock backend (--mock, or automatically when
    no GF_HOST is configured), which exercises the JavaScript without a
    machine and mirrors the daemon's token check on state-changing
    endpoints.

Usage:
    python3 tools/devserver.py [--port 8081] [--bind 127.0.0.1]
                               [--host ADDR[:PORT]] [--token HEX]
                               [--env FILE] [--mock] [--bundle] [-v]
    python3 tools/devserver.py --dump    # the bundled page to stdout

Then browse http://127.0.0.1:8081 and edit src/ui/. --bundle serves the
page the way the daemon does (CSS and JS inlined, one response, before
the daemon's gzip), which is also what --dump prints; the bundling
mirrors src/ui/embed.cmake.

Requires only the Python 3 standard library.
"""
import argparse
import hashlib
import http.client
import io
import json
import os
import re
import socket
import ssl
import sys
import tarfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlsplit, parse_qsl

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, '..'))
UI_DIR = os.path.join(ROOT, 'src', 'ui')
ENV_FILE = os.path.join(ROOT, '.env')

TOKEN_MARK = '__FFTOKEN__'          # in panel.js; the daemon substitutes it
# The files index.html links, in load order: the list embed.cmake inlines,
# one marker tag per file.
CSS_FILES = ('vendor/bootstrap.min.css', 'theme.css')
JS_FILES = ('vendor/bootstrap.bundle.min.js', 'regions.js', 'md.js', 'help.js',
            'forms.js', 'ext.js', 'panel.js')

DEFAULT_PORT = 8081
DEVICE_PORT = 443                # the machine's HTTPS listener; the dev server proxies over TLS
MOCK_TOKEN = '0123456789abcdef0123456789abcdef'
WATCH_POLL_S = 0.25         # src/ui/ stat interval
WATCH_HOLD_S = 25.0         # long-poll ceiling per /__dev/watch call
PROXY_TIMEOUT_S = 30.0      # per-request upstream timeout (streams: none)
STREAM_PATHS = ('/cam/stream',)

HOP_BY_HOP = {
    'connection', 'keep-alive', 'proxy-authenticate',
    'proxy-authorization', 'te', 'trailers', 'transfer-encoding',
    'upgrade',
}
# The daemon's anti-rebinding / anti-CSRF layer wants an address-literal
# Host and no foreign Origin. The panel is same-origin to this server,
# so these browser-side headers describe the dev origin, not the
# machine's - they are dropped and Host is rewritten to the device.
DROP_REQ_HEADERS = HOP_BY_HOP | {
    'host', 'origin', 'referer', 'accept-encoding',
    'sec-fetch-site', 'sec-fetch-mode', 'sec-fetch-dest',
    'sec-fetch-user',
}
DROP_RESP_HEADERS = HOP_BY_HOP | {'content-length'}


# ------------------------------------------------------------ .env
def parse_env_file(path):
    """KEY=VALUE per line; '#' comments, optional 'export ', optional
    single/double quotes. Returns {} for a missing file."""
    out = {}
    try:
        with open(path, encoding='utf-8') as f:
            lines = f.read().splitlines()
    except OSError:
        return out
    for ln in lines:
        s = ln.strip()
        if not s or s.startswith('#') or '=' not in s:
            continue
        if s.startswith('export '):
            s = s[7:].lstrip()
        k, v = s.split('=', 1)
        k = k.strip()
        v = v.strip()
        if len(v) >= 2 and v[0] == v[-1] and v[0] in '"\'':
            v = v[1:-1]
        elif ' #' in v:
            v = v[:v.index(' #')].rstrip()
        if k:
            out[k] = v
    return out


class Config:
    """Effective device settings: CLI > process environment > .env.
    The .env file is re-read whenever it changes, so switching machines
    (or fixing a token) does not need a restart."""

    def __init__(self, args):
        self.args = args
        self.env_path = args.env or ENV_FILE
        self._stamp = None
        self._file = {}
        self._lock = threading.Lock()
        self.refresh()

    def _stat(self):
        try:
            st = os.stat(self.env_path)
            return (st.st_mtime_ns, st.st_size)
        except OSError:
            return None

    def refresh(self):
        with self._lock:
            st = self._stat()
            if st != self._stamp:
                self._stamp = st
                self._file = parse_env_file(self.env_path)

    def get(self, key):
        self.refresh()
        return self._file.get(key, '')

    @property
    def mock(self):
        return bool(self.args.mock) or not self.host

    @property
    def host(self):
        h = self.args.host or os.environ.get('GF_HOST') or self.get('GF_HOST')
        return (h or '').strip()

    @property
    def token(self):
        t = (self.args.token or os.environ.get('GF_TOKEN') or
             self.get('GF_TOKEN'))
        return (t or '').strip()

    def upstream(self):
        """(ip, port, display) for the device; the daemon accepts only an
        address-literal Host, so a name is resolved here once per call
        and the literal is what goes on the wire."""
        h = self.host
        if '://' in h:                              # a pasted URL is fine
            h = h.split('://', 1)[1]
        h = h.split('/', 1)[0]
        port = DEVICE_PORT
        if h.startswith('['):                       # [v6]:port
            end = h.find(']')
            name = h[1:end]
            rest = h[end + 1:]
            if rest.startswith(':'):
                port = int(rest[1:])
        elif h.count(':') == 1:
            name, p = h.split(':')
            port = int(p)
        else:
            name = h
        try:
            ip = socket.getaddrinfo(name, port)[0][4][0]
        except (socket.gaierror, IndexError):
            ip = name
        if ':' in ip:
            ip = '[%s]' % ip                        # bracket a v6 literal
        return ip, port, '%s:%d' % (name if ':' not in name else
                                    '[%s]' % name, port)


# ------------------------------------------------------------ panel
RELOAD_JS = (
    "<script>(function(){var v=%(ver)s;"
    "function w(){var x=new XMLHttpRequest();"
    "x.open('GET','/__dev/watch?v='+encodeURIComponent(v),true);"
    "x.onreadystatechange=function(){if(x.readyState!==4)return;"
    "if(x.status===200){var j;try{j=JSON.parse(x.responseText)}catch(e){}"
    "if(j&&j.v!==v){location.reload();return}w()}"
    "else{setTimeout(w,1500)}};"
    "x.onerror=function(){setTimeout(w,1500)};x.send()}w()})()</script>"
)
BADGE_HTML = (
    "<div id='__devbadge' style='position:fixed;right:10px;bottom:10px;"
    "z-index:9999;background:%(bg)s;color:#fff;font:600 11px/1 "
    "system-ui,sans-serif;padding:6px 9px;border-radius:5px;opacity:.85;"
    "letter-spacing:.3px;pointer-events:none'>DEV &middot; %(label)s</div>"
)
# The headers the daemon's serve_page() gives every page it serves (src/main.c): no page lets a frame
# navigate anywhere, which is what keeps a package's page from carrying data out in a URL, and no
# page of another origin frames the panel's.
PAGE_POLICY = "frame-src 'none'; frame-ancestors 'self'"
PAGE_HEADERS = {'Content-Type': 'text/html; charset=utf-8', 'Content-Security-Policy': PAGE_POLICY}
CONTENT_TYPES = {
    '.html': 'text/html; charset=utf-8',
    '.css': 'text/css; charset=utf-8',
    '.js': 'application/javascript; charset=utf-8',
    '.svg': 'image/svg+xml',
    '.png': 'image/png',
    '.ico': 'image/x-icon',
}


def html_escape(s):
    return (str(s).replace('&', '&amp;').replace('<', '&lt;')
            .replace('>', '&gt;'))


def bundle(html, read):
    """One self-contained page - the same replacement embed.cmake does,
    so `--dump` / `--bundle` show exactly what the daemon serves (before
    its gzip). `read(name)` returns a file under src/ui/ as text."""
    for name in CSS_FILES:
        tag = '<link rel="stylesheet" href="%s" />' % name
        if tag not in html:
            raise ValueError('index.html lacks the marker %s' % tag)
        html = html.replace(tag, '<style>\n' + read(name) + '</style>', 1)
    for name in JS_FILES:
        tag = '<script src="%s"></script>' % name
        if tag not in html:
            raise ValueError('index.html lacks the marker %s' % tag)
        html = html.replace(tag, '<script>\n' + read(name) + '</script>', 1)
    return html


class Panel:
    """The files under src/ui/. A watcher thread stamps the directory and
    wakes the long-poll waiters when anything in it changes."""

    def __init__(self, ui_dir):
        self.dir = ui_dir
        self.cond = threading.Condition()
        self.version = self._stamp()
        t = threading.Thread(target=self._watch, daemon=True)
        t.start()

    def _stamp(self):
        parts = []
        try:
            names = sorted(os.listdir(self.dir))
        except OSError:
            return 'missing'
        for n in names:
            p = os.path.join(self.dir, n)
            if os.path.isdir(p):
                try:
                    subs = [n + '/' + m for m in sorted(os.listdir(p))]
                except OSError:
                    continue
            else:
                subs = [n]
            for s in subs:
                try:
                    st = os.stat(os.path.join(self.dir, s))
                except OSError:
                    continue
                parts.append('%s:%d:%d' % (s, st.st_mtime_ns, st.st_size))
        return hashlib.sha1('|'.join(parts).encode()).hexdigest()[:16]

    def _watch(self):
        while True:
            time.sleep(WATCH_POLL_S)
            v = self._stamp()
            if v != self.version:
                with self.cond:
                    self.version = v
                    self.cond.notify_all()

    def wait_change(self, seen, timeout):
        """Block until the version differs from `seen` or the timeout
        passes; returns the current version."""
        with self.cond:
            if self.version == seen:
                self.cond.wait(timeout)
            return self.version

    def path(self, name):
        """Absolute path of a file in src/ui/ or its vendor/ directory, or
        None if `name` is not a plain file there (no traversal, no
        dotfiles)."""
        parts = name.split('/') if name else []
        if not parts or len(parts) > 2 or (len(parts) == 2 and
                                            parts[0] != 'vendor'):
            return None
        for part in parts:
            if not part or part.startswith('.') or '\\' in part:
                return None
        p = os.path.join(self.dir, *parts)
        return p if os.path.isfile(p) else None

    def read(self, name):
        with open(os.path.join(self.dir, name), 'rb') as f:
            return f.read()

    def text(self, name):
        return self.read(name).decode('utf-8')

    def page(self, bundled):
        """index.html as text: the files linked (dev default, real file
        names and line numbers in the browser) or inlined."""
        html = self.text('index.html')
        if bundled:
            html = bundle(html, self.text)
        return html

    def render(self, token, label, mock, bundled):
        page = self.page(bundled).replace(TOKEN_MARK, token or '', 1)
        badge = BADGE_HTML % {'bg': '#c7760a' if mock else '#3d854d',
                              'label': html_escape(label)}
        inject = badge + (RELOAD_JS % {'ver': json.dumps(self.version)})
        k = page.rfind('</body>')
        return page + inject if k < 0 else page[:k] + inject + page[k:]


# ------------------------------------------------------------- mock
# The mock's head camera: a picture of the bed under the camera, drawn from the mock head's position, so a
# jog moves the scene and a package's page (the alignment one, above all) can be worked without a machine.
# The camera sits MOCK_CAM_MM from where the beam lands (not quite the 24.6 mm a package assumes before it is
# calibrated, so a calibration has something to find), the scale is the head camera's pinhole fit on the
# bench reference at 3 mm of material, and every burn the mock's job runner played left a mark where the
# head stood.
MOCK_CAM_MM = (24.9, -0.35)
MOCK_CAM_PX_MM = 3590.0 / (49.6 - 3.0)      # full resolution


def mock_head_png(pos, full, lamp, marks):
    """A grayscale PNG: a millimeter grid, darker every ten, and a plus sign 3 mm across for each burn."""
    import struct
    import zlib
    w, h = (2592, 1944) if full else (1296, 972)
    k = MOCK_CAM_PX_MM * (1.0 if full else 0.5)
    cx, cy = pos['x'] - MOCK_CAM_MM[0], pos['y'] - MOCK_CAM_MM[1]
    gain = 0.6 + (lamp if lamp >= 0 else 120) / 600.0
    bg, fine, bold, burnt = (min(255, int(v * gain)) for v in (205, 150, 70, 25))
    lw = 0.04

    def bed(u, c, half):
        return c + (u - half) / k

    def near(v):
        d = abs(v - round(v))
        return d < lw, abs(v / 10.0 - round(v / 10.0)) * 10.0 < lw * 1.6

    base = bytearray([bg]) * w
    for u in range(w):
        on, ten = near(bed(u, cx, w / 2))
        if ten:
            base[u] = bold
        elif on:
            base[u] = fine
    rows = []
    for v in range(h):
        by = bed(v, cy, h / 2)
        on, ten = near(by)
        row = bytearray([bold if ten else fine]) * w if (on or ten) else bytearray(base)
        for mx, my in marks:
            if abs(by - my) <= 1.5:
                lo, hi = int((mx - cx - 0.12) * k + w / 2), int((mx - cx + 0.12) * k + w / 2)
                for u in range(max(0, lo), min(w, hi + 1)):
                    row[u] = burnt
            if abs(by - my) <= 0.12:
                lo, hi = int((mx - cx - 1.5) * k + w / 2), int((mx - cx + 1.5) * k + w / 2)
                for u in range(max(0, lo), min(w, hi + 1)):
                    row[u] = burnt
        rows.append(b'\x00' + bytes(row))

    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data) & 0xffffffff)
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 0, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(b''.join(rows), 1)) + chunk(b'IEND', b''))


MOCK_SVG = (
    "<svg xmlns='http://www.w3.org/2000/svg' width='640' height='360' "
    "viewBox='0 0 640 360'><rect width='640' height='360' fill='#3a3d46'/>"
    "<rect x='40' y='30' width='560' height='300' fill='none' "
    "stroke='#8b8f99' stroke-dasharray='8 6'/>"
    "<text x='320' y='170' fill='#d5d8de' font-family='system-ui,sans-serif' "
    "font-size='26' text-anchor='middle'>lid camera (mock)</text>"
    "<text x='320' y='205' fill='#8b8f99' font-family='system-ui,sans-serif' "
    "font-size='14' text-anchor='middle'>%s</text></svg>"
)

# The settings keys forgectrl serves, in the order of its setting_defs
# table (src/main.c). GET /settings reports a secret key as "<key>_set"
# (a boolean) and never its value; POST accepts it under its own name.
SETTINGS_KEYS = (
    'controller_mode', 'homing_mode',
    'gfcloud_home_x', 'gfcloud_home_y',
    'manual_home_x', 'manual_home_y', 'manual_home_release',
    'envelope_x_mm', 'envelope_y_mm',
    'gfcloud_home_timeout_s', 'gf_serial', 'gf_password', 'ui_units',
    'wifi_country',
    'cool_aa_offset_counts',
    'cool_temp_max', 'cool_temp_resume', 'cool_temp_critical_c',
    'cool_temp_min', 'cool_temp_start', 'cool_tec_present', 'cool_flow_watch',
    'cool_flow_hold_c', 'cool_flow_duty_min', 'cool_flow_duty_max',
    'cool_temp_offset_c',
    'cool_tec_on_c', 'cool_tec_off_c',
    'cool_fire_q1_alert', 'cool_fire_q1_critical',
    'cool_fire_q2_alert', 'cool_fire_q2_critical',
    'cool_accel_x_alert', 'cool_accel_y_alert', 'cool_accel_abort',
    'cool_cooldown_s', 'cool_cooldown_max_s',
    'cool_tach_exhaust_min_rpm', 'cool_tach_intake_min_rpm',
    'cool_intake_fans',
    'cool_tach_air_assist_min_rpm', 'cool_purge_min_current',
    'cool_fan_grace_s',
    'laser_button_timeout_s', 'laser_disarm_s', 'laser_floor_density',
    'laser_dose_curve', 'laser_corner_gamma', 'lens_hall_edge_z_mm', 'lens_park_z_mm',
    'lens_stop_below_steps', 'lens_stop_above_steps', 'tray_offset_mm',
    'laser_pulse_ticks',
    'laser_pulse_min_ticks', 'rail_settle_s', 'lid_lamp_idle',
    'lid_cam_mirror', 'lid_cam_flip', 'sound_volume',
    'cloud_pause_backtrack_ticks', 'cloud_resume_lead_ticks',
    'cloud_hold_max_s', 'pulse_warn_threshold_bytes',
    'pulse_reject_threshold_bytes', 'lid_policy',
    'xy_microsteps',
    'cloud_enabled', 'ext_enabled', 'panel_open_reads',
    'log_forgectrl_disk', 'log_forgectrl_remote',
    'log_grblhal_disk', 'log_grblhal_remote',
    'log_gfcloud_disk', 'log_gfcloud_remote',
    'log_gfhome_disk', 'log_gfhome_remote',
    'log_forgeext_disk', 'log_forgeext_remote',
    'log_kernel_disk', 'log_kernel_remote',
    'log_system_disk', 'log_system_remote',
    'log_sensors_disk', 'log_sensors_remote',
    'syslog_server', 'syslog_port', 'syslog_proto',
)
SECRET_KEYS = ('gf_password',)
# The enumerated keys the daemon's validators accept (the numeric keys
# outside the gate table are not range-checked here).
SETTING_CHOICES = {
    'controller_mode': ('grbl', 'cloud'),
    'homing_mode': ('none', 'gfcloud', 'manual', 'switches'),
    'ui_units': ('metric', 'imperial'),
    'cool_tec_present': ('0', '1'),
    'cool_flow_watch': ('0', '1'),
    'cool_intake_fans': ('1', '2'),
    'lid_policy': ('cancel', 'hold'),
    'xy_microsteps': ('8', '16', '32'),
    'cloud_enabled': ('0', '1'),
    'ext_enabled': ('0', '1'),
    'panel_open_reads': ('0', '1'),
    'syslog_proto': ('udp', 'tcp'),
}
LOGGERS = ('forgectrl', 'grblhal', 'gfcloud', 'gfhome', 'forgeext', 'kernel', 'system')
LOG_LEVELS = ('off', 'error', 'warning', 'notice', 'info', 'debug')
LOGS_ROOT = '/data/log/forgefirm'
FAN_NAMES = ('exhaust', 'intake_1', 'intake_2', 'air_assist', 'purge')
FIRE_GATES = ('cool_fire_q1_alert', 'cool_fire_q1_critical',
              'cool_fire_q2_alert', 'cool_fire_q2_critical')
DIAG_TOOLS = ('aa-offset-calibrate',)
SLOT_TARGETS = {'sd': '/dev/mmcblk1p1', 'a': '/dev/mmcblk2p1',
                'b': '/dev/mmcblk2p2', 'legacy': '/dev/mmcblk2p4'}
MOCK_VERSION = '20260101000000 (mock)'
MOCK_RELEASE = 'v0.0.4'         # the release /update/release offers
MOCK_RELEASE_BYTES = 87654321
MOCK_RELEASE_NOTES = (
    '## What is new\n\n'
    '- The release check asks the releases API and never touches the '
    'download counter.\n'
    '- The machine checks once a day and raises an alert for a newer '
    'release.\n'
    '- The update runs from one dialog: download, verify, write, select, '
    'restart.\n\n'
    '## Fixes\n\n'
    '- The lens frame: the focus ladder and the tail no longer raise '
    '`ALARM:2`.\n'
    '- `/status` reports the last CPU percent when two readers share a '
    'tick.\n\n'
    '| Component | Version |\n|---|---|\n| forgectrl | 0.1.22 |\n'
    '| grblHAL-glowforge | 0.1.6 |\n\n'
    'See the [documentation](https://docs.forgefirm.org/install/updating/) '
    'for the update steps.\n')
MOCK_REBOOT_S = 10              # seconds the mock is 'down' after a reboot
MOCK_FINGERPRINT = ':'.join(['%02X' % ((i * 37 + 11) & 0xff)
                             for i in range(32)])
MOCK_HOSTNAME = 'forgefirm-b00a'    # the name a machine takes from its MAC
MOCK_SHEET_ID = 'UL5UU-LS5PI'
MOCK_MANIFEST = ('PACKAGE NAME: forgectrl\nPACKAGE VERSION: 0.0.1\n'
                 'RECIPE NAME: forgectrl\nLICENSE: MIT\n\n'
                 'PACKAGE NAME: grblhal-glowforge\nPACKAGE VERSION: 0.0.1\n'
                 'RECIPE NAME: grblhal-glowforge\nLICENSE: GPL-3.0-or-later\n\n')
MOCK_CAMKEY = 'c0ffee00' * 4
ADVISORY_DOCS = ('safety-and-risk', 'licenses', 'privacy', 'cloud-service')
# Served like the others, and no part of first-run setup: accepted where
# its feature is turned on (src/advisories.c, on_demand).
ON_DEMAND_DOCS = ('extensions',)
ADVISORY_META = {
    'safety-and-risk': ('Safety and risk', 'typed', 'I UNDERSTAND'),
    'licenses': ('Licenses and notices', 'check', None),
    'privacy': ('Privacy', 'check', None),
    'cloud-service': ('The Glowforge cloud service', 'check', None),
}
WIZARDS = (('advisories', 'Advisories'), ('account', 'Your account'),
           ('preferences', 'Preferences'), ('machine', 'Your machine'),
           ('cloud', 'Cloud mode'), ('airflow.intakes', 'Intake fans'),
           ('switches', 'Switches'), ('sensors', 'Sensors'), ('airflow', 'Airflow'),
           ('motion', 'Motion'), ('cameras', 'Cameras'),
           ('cooling.aa-offset', 'Coolant offset'),
           ('cloud.header', 'Cloud header'), ('motion.envelope', 'Bed size'),
           ('lens.travel', 'Lens travel'),
           ('laser.focus', 'Focus'), ('laser.floor', 'Laser floor'))
DARK = ('airflow.intakes', 'switches', 'sensors', 'airflow', 'motion', 'cameras',
        'cooling.aa-offset', 'cloud.header', 'motion.envelope', 'lens.travel')
# The burns run on the same mock runner; the daemon's previews are stood
# in for by a drawing of the card's box on its scrap.
LIVE = ('laser.focus', 'laser.floor')
# The image's step table (setup.c): the required steps hold the gate;
# the others are recommended until they have run. The cloud header joins
# only with cloud mode on.
REQUIRED_STEPS = ('preferences', 'machine', 'cloud')
STEPS = ('switches', 'sensors', 'airflow', 'cooling.aa-offset', 'motion',
         'cameras', 'lens.travel', 'laser.focus')
# The what-changed menu (setup.c): a change, its title, its reason, and
# the steps it recommends again.
CHANGES = (
    ('tube', 'The laser tube was replaced', 'the tube was replaced', ('laser.floor',)),
    ('fan', 'A fan was replaced', 'a fan was replaced', ('airflow',)),
    ('head', 'The head was replaced', 'the head was replaced',
     ('machine', 'lens.travel', 'laser.focus', 'motion', 'cameras')),
    ('tray', 'The tray was replaced', 'the tray was replaced', ('laser.focus',)),
    ('service', 'A cover was off: belts, drivers, wiring, or switches were serviced',
     'the machine was serviced', ('switches', 'motion')),
)
# The daemon's layout (sheet.c): each card's box 10 mm from the head's
# home, on a scrap the box plus 10 mm on every side.
SHEET_CARDS = {
    'laser.focus': ('Focus', 10, 10, 58, 48), 'laser.floor': ('Laser floor', 10, 10, 66, 48),
}


def sheet_svg(card):
    """A stand-in for GET /wiz/sheet.svg: the card's box on its scrap."""
    t, x, y, w, h = SHEET_CARDS.get(card, ('', 10, 10, 58, 48))
    sw, sh = w + 20, h + 20
    out = ["<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 %d %d' width='%dmm' height='%dmm'>"
           % (sw, sh, sw, sh),
           "<rect width='%d' height='%d' fill='#e7d3ac' stroke='#9c8a66' stroke-width='0.4'/>" % (sw, sh),
           "<rect x='%d' y='%d' width='%d' height='%d' fill='none' stroke='#3a2a12' "
           "stroke-width='0.3'/><text x='%d' y='%d' font-size='4' fill='#3a2a12'>%s (mock)</text>"
           % (x, y, w, h, x + 2, y + 6, t), '</svg>']
    return '\n'.join(out)
# The mock dark wizard: a prompt after PROMPT_AT seconds, done DONE_AFTER
# seconds after the answer, with a result shaped like the daemon's.
DARK_PROMPT_AT = 1.0
DARK_DONE_AFTER = 2.0
DARK_PROMPTS = {
    'laser.focus': ('multichoice', 'focus-pick', 'Which line is the narrowest and sharpest? Choose '
                    'every adjacent line that looks the same; the middle of the run is taken. Then Done.',
                    [str(i) for i in range(1, 13)]),
    'laser.floor': ('choice', 'floor-pick', 'Which is the faintest rung with a continuous line?',
                    [str(d) for d in range(2, 25, 2)] + ['None']),
    'switches': ('wait', 'lid-open', 'Open the lid.', []),
    'cameras': ('confirm', 'lid-view', 'This is the lid camera. Can you see the bed?', ['Yes', 'No']),
    'motion': ('continue', 'jogs', 'The head moves 50 mm each way on X, then on Y.', ['Continue']),
    'motion.envelope': ('jog', 'x-end', 'Jog the head toward the right end of its travel, in smaller steps as it '
                        'gets close, and stop just short of where it would touch. Watch the head, not the page. '
                        'Then press This is the end.',
                        ['X+10', 'X+1', 'X+0.1', 'X-0.1', 'X-1', 'X-10', 'This is the end']),
    'cloud.header': ('continue', 'print', 'In the Glowforge app, place any small design and press '
                     'Print. Do not press the machine button.', ['Continue']),
}
DARK_RESULTS = {
    'laser.focus': {'pick': 10.5, 'picked_lines': [10, 11], 'thickness_mm': 2.8, 'pick_half_steps': -12.5,
                    'edge_z_mm': 7.08, 'steps_per_mm': 2.922, 'max_height_mm': 13.92,
                    'focus_range_mm': {'min': 2.29, 'max': 13.92},
                    'window': {'below': 14, 'above': 20, 'reach_min': 2.29, 'reach_max': 13.92},
                    'emission': {'hv_max': 402, 'laser_on_samples': 300, 'thermopile_delta': 350, 'lit_s': 9.0},
                    'summary': 'Line 10.5 on 2.8 mm: with the lens on its hall reference the focus is '
                               '7.08 mm above the tray. A home puts the lens there, sets Z to that '
                               'height, and parks the focus at the park height; Z counts the focus '
                               'height above the bed. The lens reaches 2.29 mm to 13.92 mm.'},
    'laser.floor': {'faintest_density': 8.0, 'floor_density': 10.0,
                    'emission': {'hv_max': 610, 'laser_on_samples': 900, 'thermopile_delta': 600, 'lit_s': 30.0},
                    'summary': 'The faintest rung with a continuous line is 8 percent density. The laser '
                               'floor is set at 10 percent, two above it: no job asks the tube for less, '
                               'so the lightest engraving still marks this wood.'},
    'lens.travel': {'z_passes': [0, 0], 'stops': {'found': True, 'below': 14, 'above': 20,
                                                  'contact_below': 16, 'contact_above': 22, 'why': ''},
                    'window': {'below': 14, 'above': 20, 'found': True},
                    'summary': 'The lens moves freely 14 half-steps below its reference and 20 above. '
                               'The controller and the focus burn keep inside that.'},
    'airflow.intakes': {'intake_fans': 2, 'intake_1_rpm': 4200.0, 'intake_2_rpm': 4180.0,
                        'summary': 'Two intake fans: both turn at the run profile.'},
    'switches': {'lid': True, 'button': True, 'interlock': 'satisfied',
                 'hv_enable_follows_lid': True, 'head_present': True},
    'sensors': {'coolant_down_c': 22.4, 'coolant_up_c': 21.9, 'chassis_c': 28.0, 'soc_c': 45.2,
                'lid_ir_max': [110, 120, 105, 118], 'accel_events': 0, 'laser_pgood': 1,
                'hv_current_max': 0, 'exhaust_rpm_idle': 3400, 'intake_rpm_idle': 2200},
    'airflow': {'fans': {'exhaust': {'steady_rpm': 12000, 'spinup_s': 3.6, 'ok': True},
                         'intake 1': {'steady_rpm': 4200, 'spinup_s': 2.1, 'ok': True},
                         'intake 2': {'steady_rpm': 4180, 'spinup_s': 2.2, 'ok': True},
                         'air assist': {'steady_rpm': 11000, 'spinup_s': 1.4, 'ok': True}},
                'intake_fans': 2,
                'purge_current_on': 628, 'purge_current_off': 1,
                'floors': {'cool_tach_exhaust_min_rpm': '6600', 'cool_tach_intake_min_rpm': '2299',
                           'cool_tach_air_assist_min_rpm': '6050', 'cool_purge_min_current': '345',
                           'cool_fan_grace_s': '9'}},
    'motion': {'probe': 'MOTION OK - head accel p2p x=3567 y=1312', 'z_referenced': True,
               'z_passes': [40, 40, 42, 40, 41], 'rail': 'up',
               'moves': {'+X': {'p2p_x': 3100, 'p2p_y': 400, 'witnessed': True}}},
    'cameras': {'sensor': 'OV5648', 'lamp_idle': 236, 'lid_ok': True, 'head_ok': True},
    'motion.envelope': {'x_end_mm': 506.4, 'y_end_mm': 290.8, 'envelope_x_mm': 505.4, 'envelope_y_mm': 289.8,
                        'summary': 'The head travels to X 506.4 mm and Y 290.8 mm from its home; the envelope ends '
                                   '1.0 mm short of both, and a job past it is refused.'},
    'cooling.aa-offset': {'offset_counts': 16.0, 'spread_counts': 1.2, 'recommend': 16.0},
    'cloud.header': {'captured': '2026-01-01T00:00:00Z', 'job_id': 'mock', 'tag_count': 548,
                     'calibration_tags': {'EFrd': 65535, 'IFrd': 43278, 'AArd': 1023, 'CMrx': 33000,
                                          'XScr': 135, 'YScr': 135},
                     'limits': {'coolant_max_c': 33.0},
                     'machine': {'cool_tach_exhaust_min_rpm': {'local': '6600', 'default': 6400}}},
}
DARK_APPLIED = {
    'lens.travel': {'lens_stop_below_steps': {'from': '', 'to': '14'},
                    'lens_stop_above_steps': {'from': '', 'to': '20'}},
    'laser.focus': {'lens_hall_edge_z_mm': {'from': '3.35', 'to': '7.08'}},
    'laser.floor': {'laser_floor_density': {'from': '12', 'to': '10'}},
    'airflow.intakes': {'cool_intake_fans': {'from': '', 'to': '2'}},
}
PRESS_S = 3                     # seconds until the mock button 'presses'
JOB_S = 8                       # seconds a mock update job runs
MOCK_REPORT_SECRET = '0123456789abcdef0123456789abcdef'     # the mock controller's report secret
CURVE_WAIT_S, CURVE_RECORD_S = 3, 12
# A mock update job walks its kind's phases (the daemon's own strings)
# evenly over JOB_S seconds.
JOB_PHASES = {
    'download': ('downloading', 'verifying signature'),
    'apply': ('taking update lock', 'verifying archive',
              'unmounting target', 'writing slot', 'verifying written slot'),
    'restore': ('taking update lock', 'verifying archive checksum',
                'unmounting target', 'writing factory image',
                'verifying written slot'),
    'factory-return': ('taking update lock', 'verifying archive checksum',
                       'writing factory image', 'verifying written slot',
                       'selecting the factory slot for the next boot',
                       'rebooting into the factory firmware'),
}

# A mock diagnostic walks these phases (the daemon's own phase strings)
# by elapsed second, then ends with the canned result for its tool.
DIAG_PLANS = {
    'aa-offset-calibrate': (
        (3, 'stopping the motion controller'),
        (10, 'settling with the fans idle'),
        (16, 'cycle 1/3: air assist to run'),
        (22, 'cycle 1/3: air assist to idle'),
        (28, 'cycle 2/3: air assist to run'),
        (34, 'cycle 2/3: air assist to idle'),
        (40, 'cycle 3/3: air assist to run'),
        (46, 'cycle 3/3: air assist to idle'),
        (49, 'standing down'),
    ),
}
DIAG_RESULTS = {
    'aa-offset-calibrate': {'steps': [[-19.5, -20.1], [20.3, 19.8],
                                      [-19.9, -20.4], [20.0, 19.6],
                                      [-20.2, -19.7], [19.8, 20.3]],
                            'offset_counts': 19.9, 'spread_counts': 0.8,
                            'recommend': 19.9},
}


def num(x):
    """A float as the daemon's %g prints it: 33 stays 33, 14.4 stays
    14.4 (JSON reads both as numbers; the text just matches)."""
    return int(x) if float(x) == int(x) else x


MOCK_UI_ID = 'org.example.panel'
MOCK_UI_HTML = """<!doctype html><title>Example</title>
<style>body{font:14px system-ui;margin:12px}li{margin:2px 0}</style>
<h3>An example package's interface</h3>
<ul id="tries"></ul>
<h4>Through the bridge</h4>
<ul id="bridge"></ul>
<img id="shot" alt="" style="max-width:220px">
<script>
function li(where, what) {
  var e = document.createElement('li');
  e.textContent = what;
  document.getElementById(where).appendChild(e);
}
// What a hostile page would try on its own. Each line is what the frame
// is actually allowed to do.
try { li('tries', 'cookies: ' + (document.cookie === '' ? 'none readable' : 'READ ' + document.cookie)); }
catch (e) { li('tries', 'cookies: refused (' + e.name + ')'); }
try { li('tries', 'parent: ' + String(window.parent.location.href)); }
catch (e) { li('tries', 'parent: refused (' + e.name + ')'); }
try {
  fetch('/settings').then(function (r) { li('tries', 'fetch /settings: REACHED ' + r.status); })
    .catch(function (e) { li('tries', 'fetch /settings: refused'); });
} catch (e) { li('tries', 'fetch /settings: refused (' + e.name + ')'); }
try { top.location = 'https://example.test/'; li('tries', 'top navigation: ALLOWED'); }
catch (e) { li('tries', 'top navigation: refused (' + e.name + ')'); }

// The bridge: what the package is allowed to ask the panel for.
var n = 0, waiting = {};
function ask(call, args) {
  return new Promise(function (ok) {
    var id = ++n;
    waiting[id] = ok;
    parent.postMessage({ forgefirm: 1, id: id, call: call, args: args }, '*');
  });
}
window.addEventListener('message', function (ev) {
  var m = ev.data;
  if (m && m.forgefirm === 1 && waiting[m.id]) { waiting[m.id](m); delete waiting[m.id]; }
});
ask('self').then(function (r) {
  li('bridge', 'self: ' + (r.ok ? r.value.id + ' ' + r.value.tier + ' [' + r.value.capabilities + ']' : r.error));
});
ask('machine.mode').then(function (r) {
  li('bridge', 'machine.mode: ' + (r.ok ? JSON.stringify(r.value).slice(0, 60) : 'refused - ' + r.error));
});
ask('motion.jog', { x: 5 }).then(function (r) {
  li('bridge', 'motion.jog: ' + (r.ok ? 'ALLOWED' : 'refused - ' + r.error));
});
ask('camera.frame', { camera: 'lid' }).then(function (r) {
  li('bridge', 'camera.frame: ' + (r.ok ? 'got ' + r.value.size + ' bytes' : 'refused - ' + r.error));
  if (r.ok) document.getElementById('shot').src = URL.createObjectURL(r.value);
});
ask('settings.get').then(function (r) {
  li('bridge', 'settings.get: ' + (r.ok ? JSON.stringify(r.value.settings) : 'refused - ' + r.error));
});
ask('nonsense.call').then(function (r) {
  li('bridge', 'nonsense.call: ' + (r.ok ? 'ALLOWED' : 'refused - ' + r.error));
});
</script>
"""


class Mock:
    """In-memory stand-in for the daemon: every endpoint it registers,
    in the JSON shape it serves, so the JavaScript runs end to end.
    State-changing calls are token-checked like the real thing, so a
    missing fx() shows up as the same 403 it would on the machine, and
    refusals come back the way the daemon sends them: text/plain from
    the handlers in main.c, {"error":...} from the update module and
    the token check.

    GF_MOCK_BUTTON=1 in the environment holds the machine button down:
    a consent of the panel's dialog (the fuse-identity viewer, the reset of
    every setting, an unsigned install, an owner's key) counts it as the
    operator's press once it is in force. GF_MOCK_UNSIGNED=1 makes an
    uploaded firmware archive one the release key did not sign: the
    upload says so, and its install is refused until it is asked for with
    confirm_unsigned=1 and the press for its dialog."""

    # The gate settings, one row per line of the table in src/gates.c:
    # key, the gate name /status reports (None for a key that tunes a
    # gate without being one), default, legal range, recommended band,
    # and which end of the range turns the gate off.
    GATES = (
        ('cool_temp_max', 'coolant_max', 33.0, 5.0, 60.0, 25.0, 38.0, 'high'),
        ('cool_temp_resume', None, 31.0, 5.0, 59.0, 20.0, 36.0, 'none'),
        ('cool_temp_critical_c', 'coolant_critical', 38.0, 6.0, 70.0, 36.0, 45.0, 'high'),
        ('cool_temp_min', 'coolant_min', 5.0, 0.0, 40.0, 3.0, 8.0, 'low'),
        ('cool_temp_start', 'warm_up', 16.0, 0.0, 40.0, 12.0, 20.0, 'low'),
        ('cool_tec_on_c', None, 20.0, 6.0, 32.0, 18.0, 24.0, 'none'),
        ('cool_tec_off_c', None, 18.0, 5.0, 31.0, 16.0, 22.0, 'none'),
        ('cool_fire_q1_alert', 'flame_q1_alert', 275.0, 0.0, 1023.0, 250.0, 450.0, 'low'),
        ('cool_fire_q1_critical', 'flame_q1_critical', 688.0, 0.0, 1023.0, 500.0, 1023.0, 'low'),
        ('cool_fire_q2_alert', 'flame_q2_alert', 374.0, 0.0, 1023.0, 300.0, 500.0, 'low'),
        ('cool_fire_q2_critical', 'flame_q2_critical', 1022.0, 0.0, 1023.0, 500.0, 1023.0, 'low'),
        ('cool_accel_x_alert', 'crash_x_alert', 132.0, 0.0, 255.0, 100.0, 170.0, 'low'),
        ('cool_accel_y_alert', 'crash_y_alert', 112.0, 0.0, 255.0, 85.0, 145.0, 'low'),
        ('cool_accel_abort', 'crash_abort', 133.0, 0.0, 255.0, 100.0, 170.0, 'low'),
        ('cool_tach_exhaust_min_rpm', 'exhaust', 6400.0, 0.0, 20000.0, 5800.0, 7000.0, 'low'),
        ('cool_tach_intake_min_rpm', 'intake', 2290.0, 0.0, 20000.0, 2100.0, 2500.0, 'low'),
        ('cool_tach_air_assist_min_rpm', 'air_assist', 6000.0, 0.0, 30000.0, 5500.0, 6600.0, 'low'),
        ('cool_purge_min_current', 'purge', 300.0, 0.0, 1023.0, 150.0, 500.0, 'low'),
        ('cool_fan_grace_s', None, 15.0, 0.0, 120.0, 5.0, 30.0, 'none'),
    )

    def __init__(self, token):
        self.token = token
        self.lock = threading.Lock()
        self.t0 = time.time()
        self.version = MOCK_VERSION
        self.machine_id = 'ABC-123'
        # The release check's last answer (the daemon keeps it and the
        # page reads it), the dismissed release, and the reboot clock:
        # after /system/reboot the mock answers nothing for
        # MOCK_REBOOT_S seconds, then comes back on the release version
        # when the next-boot slot holds it.
        self.rel_checked = int(self.t0) - 3600
        self.dismissed = ''
        self.down_until = 0.0
        self.status_down_until = 0.0     # GET /status unanswered until then (the walk's)
        self.motion_state = None         # GET /motion/state's state in place of the mock's (the walk's)
        self.settings = dict.fromkeys(SETTINGS_KEYS, '')
        self.settings.update({'controller_mode': 'grbl',
                              'homing_mode': 'gfcloud'})
        # The supervisor (GET /mode): the selected mode, the controller
        # process state, its pid and the motion-liveness probe.
        self.mode = 'grbl'
        self.controller = 'running'
        self.pid = 412
        self.motion = 'verified'
        self.stepper_fault = False      # the motion fault is a stepper fault the kernel holds
        self.retried = ''               # the route the last supervisor start came by
        self.report_at = self.t0
        self.rep_armed = False
        self.rep_mode = 'idle'
        self.reboot_refuse = False     # the walk's: a restart refused as for a connected sender
        self.button = os.environ.get('GF_MOCK_BUTTON') == '1'
        # The panel's reservation of the button (POST /button/reserve): when it
        # was opened, and until when its last renewal holds it; and the
        # consent each one registered (btnres.h): its kind and subject, and
        # the words of every one that ended (no nonce registers twice).
        self.panel_res = {}             # a dialog's name -> [opened, held until]
        self.consents = {}              # a dialog's name -> (kind, subject)
        self.consent_ended = {}         # a dialog's name -> the words it ended in
        self.upload_unsigned = False    # the staged upload is not signed with the release key
        self.revoke_fails = False       # an account made from none answers that its token revoke failed
        self.wipe_fails = False         # a change of owner's package wipe fails (its keys then go alone)
        self.rotate_fails = False       # ... and that its camera key rotation failed
        self.press_refuse = False       # the next press start is refused, a job named
        self.press_ended = False        # the take answers that this browser's request ended
        self.cool_demo = os.environ.get('GF_MOCK_COOL', '')
        # GF_MOCK_LAMP picks what the running controller's light says, as
        # lamp or lamp:why (act:sender, wait, alarm); unset, off.
        lamp, _, why = os.environ.get('GF_MOCK_LAMP', 'off').partition(':')
        self.indication = {'lamp': lamp or 'off', 'why': why}
        self.notices_seen = 0           # the notices dismissed: every seq up to this one
        # The setup record (GET /wiz): the mock starts with the setup complete
        # unless GF_MOCK_FIRST_RUN=1, so the panel is what the dev server
        # shows by default and the wizard on request.
        first = os.environ.get('GF_MOCK_FIRST_RUN') == '1'
        # A machine past its first run has its intake fans counted (the
        # setup's gate holds without it).
        if not first:
            self.settings['cool_intake_fans'] = '2'
        self.docs = {}
        for d in ADVISORY_DOCS + ON_DEMAND_DOCS:
            try:
                with open(os.path.join(ROOT, 'docs', 'advisories', d + '.md'),
                          'rb') as f:
                    raw = f.read()
            except OSError:
                raw = ('# %s\n\nRevision: 0\n\n(mock document)\n' % d).encode()
            self.docs[d] = (raw, hashlib.sha256(raw).hexdigest())
        self.dark = {'id': '', 'running': False, 'started': 0.0, 'answered': 0.0,
                     'seq': 0, 'answer': None, 'error': '', 'aborted': False}
        self.wiz = {
            'accepted': set() if first else set(ADVISORY_DOCS),
            'on_demand': {},        # document id -> the hash accepted where its feature went on
            'pressed': not first,
            'account': None if first else 'owner',
            'reset': False,
            'versions': {} if first else {w: 1 for w, _ in WIZARDS},
            'flags': {},            # step id -> reason, the what-changed menu and the engine
            'completed': not first,
            'button': 'idle', 'press_at': None,
            'machine': {'model': None, 'tec': False},
            'ssh': False,
            'camkey': MOCK_CAMKEY,
        }
        # GET /status, in the daemon's key order; diag, grbl and
        # gates_off are filled in per request.
        self.status = {
            'lens': {'edge_z': 3.48, 'below': 14, 'above': 20, 'stops_found': True,
                     'reach_min': -1.31, 'reach_max': 10.32, 'tray': 'in', 'tray_offset_mm': 34.29},
            'state': 'idle', 'homed': True, 'homed_axes': 7, 'home_source': 'gfcloud', 'diag': False,
            'motors_released': False,
            'lease': {'holder': None, 'observed': {'sender': False, 'motors_released': False}},
            'pos': {'x': 12.34, 'y': -5.6, 'z': 0.0},
            'laser_locked': True,
            'laser': {'emission_samples': 0, 'pgood_samples': 255},
            'faults': 0, 'hv_current_raw': 0, 'lid_ir': [2, 2, 3, 2],
            'fans': {'air_assist': 1990, 'exhaust': 0, 'intake_1': 720,
                     'intake_2': 730},
            'coolant': {'down_c': 22.4, 'up_c': 22.3, 'pump': True,
                        'tec': False},
            'temps': {'chassis_c': 29.0, 'supply_raw': 589, 'soc_c': 42.8,
                      'soc_throttle': 0},
            'sys': {'cpu_pct': 7.4, 'mem_pct': 38.2},
            'gfsvc': {'latest': '2.6.0', 'tested': '2.6.0'},
            'switches': {'lid': True, 'button': False, 'interlock_ok': True,
                         'head': True, 'hv_enable': False},
        }
        # The controller's grbl.state report, embedded verbatim by the
        # daemon while the GRBL controller runs (ts_mono is stamped per
        # request).
        self.grbl_report = {
            'state': 'Idle', 'alarm': 0,
            'sender': {'connected': False, 'generation': 3, 'for_s': 0,
                       'peer': ''},
            'laser': {'armed': False, 'arming': False, 'model': 'density',
                      'floor_pct': 10, 'curve': 'off', 'gamma': 2.0},
            'modals': '[GC:G0 G54 G17 G21 G91 G94 M5 M9 T0 F600 S500.]',
            'overrides': {'feed': 100, 'rapid': 100},
            'driver': '260809',
        }
        self.diag = {
            'running': False, 'tool': 'aa-offset-calibrate', 'phase': 'done',
            'elapsed_s': 0, 'down_c': 24.1, 'up_c': 23.9,
            'log': ['  0:00  start: air assist 204 <-> 1023, 3 cycles',
                    '  0:49  offset 19.9 counts (spread 0.8) over 6 edges',
                    '  0:49  done'],
            'result': DIAG_RESULTS['aa-offset-calibrate'],
        }
        self.diag_t0 = 0.0
        # At its next tick, once a second, the cooling engine takes the
        # thermal hardware back from a diagnostic that ended. The daemon
        # refuses a start before then as it refuses one on a busy machine.
        # This many starts get that refusal here; a walk sets it.
        self.diag_engine_busy = 0
        self.slots = {
            'booted': SLOT_TARGETS['a'],
            'env': {'mmcdev': '2', 'mmchwpart': '0', 'mmcpart': '1',
                    'mmcroot': SLOT_TARGETS['a']},
            'slots': {
                'a': {'device': SLOT_TARGETS['a'], 'present': 'yes',
                      'state': 'ok', 'type': 'forgefirm',
                      'version': MOCK_VERSION, 'kernel': 'yes',
                      'booted': True, 'next': True},
                'b': {'device': SLOT_TARGETS['b'], 'present': 'yes',
                      'state': 'ok', 'type': 'factory', 'version': 'v2.6.0',
                      'kernel': 'yes', 'booted': False, 'next': False},
            },
            'archives': [{'file': 'factory-rootfs-20260101000000.img.gz',
                          'bytes': 210000000, 'version': '2.6.0',
                          'date': '2026-01-01'}],
            'staged': {'download': {'present': False, 'bytes': 0,
                                    'version': ''},
                       'upload': {'present': False, 'bytes': 0,
                                  'version': ''}},
        }
        self.update = {'running': False, 'kind': '', 'phase': '',
                       'elapsed': 0, 'progress_bytes': -1, 'result': None}
        self.job_t0 = 0.0
        self.job_args = {}
        self.curve = {'state': 'idle', 'reason': '', 'elapsed_s': 0,
                      'samples': 0, 'curve': '', 'points': []}
        self.curve_t0 = 0.0
        self.tokens = []
        # The extension packages, as the extension host lists them (src/extpkg.c relays its command
        # line): one official package that runs, and one a person installed unsigned, with a hold.
        self.ext_keys = {'a-maker': 'ab' * 32}
        self.ext_index = None       # the catalog the host keeps: none until the operator fetches it
        self.ext_values = {}        # package id -> the settings the operator or the page set
        self.burn_marks = []        # where the head stood for each lit job the mock's runner played
        self.sender_out = {'holder': None, 'notice': None}
        self.ext_packages = [
            {'id': 'org.openglow.notify', 'version': '1.0.0', 'previous': '', 'tier': 'official', 'key': 'c7' * 32,
             'enabled': True, 'quarantined': False, 'grants': [], 'account': 'ffx0',
             'package': {'id': 'org.openglow.notify', 'name': 'Notifications', 'version': '1.0.0',
                         'description': 'Tells you when a job ends.', 'author': 'OpenGlow', 'license': 'MIT',
                         'runtime': 'native',
                         'capabilities': ['events', 'net.outbound:ntfy.sh:443', 'net.outbound.operator'],
                         'modes': ['grbl', 'cloud']},
             'destinations': ['192.168.1.40:80']},
            {'id': 'org.example.badge', 'version': '0.3.1', 'previous': '', 'tier': 'unverified', 'key': '',
             'enabled': True, 'quarantined': False, 'grants': ['hold'], 'hold': 'advisory', 'account': 'ffx1',
             'package': {'id': 'org.example.badge', 'name': 'Badge reader', 'version': '0.3.1',
                         'description': 'Holds a job until a badge is read.', 'author': 'A maker', 'license': 'MIT',
                         'runtime': 'python', 'capabilities': ['hold', 'machine.read'], 'modes': ['grbl']}},
            {'id': MOCK_UI_ID, 'version': '2.1.0', 'previous': '', 'tier': 'community',
             'key': 'ab' * 32, 'enabled': True, 'quarantined': False, 'grants': [], 'account': 'ffx2',
             'package': {'id': MOCK_UI_ID, 'name': 'Example panel', 'version': '2.1.0',
                         'description': 'A package with an interface of its own.', 'author': 'A maker',
                         'license': 'MIT', 'runtime': 'ui',
                         'capabilities': ['ui', 'machine.read', 'settings.own', 'camera.lid'],
                         'modes': ['grbl', 'cloud']},
             '_settings': {'greeting': {'type': 'string', 'default': 'hello', 'max': 32, 'label': 'Greeting'}},
             '_ui': MOCK_UI_HTML},
        ]
        self.scoped_pass = False
        # The job runner's record (src/jobrun.c): a posted program plays
        # for a fifth of a second a line, dark.
        self.prog = {'state': 'idle', 'owner': '', 'program': False, 'lines': 0, 'sent': 0,
                     'acked': 0, 'elapsed_s': 0, 'lit': False,
                     'emission': {'samples': 0, 'hv_max': 0, 'laser_on_samples': 0,
                                  'thermopile_delta': 0, 'lit_s': 0.0},
                     'reason': ''}
        self.prog_t0 = 0.0
        self.logtext = {lg: '' for lg in LOGGERS}
        self.logtext['forgectrl'] = (
            'Jan  1 00:00:01 forgectrl: auth: generated a new panel token\n'
            'Jan  1 00:00:01 forgectrl: super: grbl controller started '
            'pid 412\n'
            'Jan  1 00:00:02 forgectrl: cool: engine up, pump on\n')

    # -- gates (the table above, read the way gates.c reads it)
    def gate_row(self, key):
        for row in self.GATES:
            if row[0] == key:
                return row
        return None

    def gate_value(self, row):
        """The stored value inside its legal range, else the default
        (gate_parse: an empty or out-of-range value is no value)."""
        try:
            v = float(self.settings.get(row[0]) or '')
        except ValueError:
            return row[2]
        return v if row[3] <= v <= row[4] else row[2]

    def gate(self, key):
        return self.gate_value(self.gate_row(key))

    @staticmethod
    def gate_state(row, v):
        """gate_state in gates.c: off wins over warn."""
        lo, hi, blo, bhi, off = row[3:]
        if (off == 'low' and v <= lo) or (off == 'high' and v >= hi):
            return 'off'
        if v < blo or v > bhi:
            return 'warn'
        return 'ok'

    def gates_json(self):
        out = {}
        for row in self.GATES:
            key, gate, default, lo, hi, blo, bhi, off = row
            v = self.gate_value(row)
            out[key] = {'gate': gate, 'def': num(default), 'lo': num(lo),
                        'hi': num(hi), 'band': [num(blo), num(bhi)],
                        'off': off, 'value': num(v),
                        'state': self.gate_state(row, v)}
        return out

    def gates_off(self):
        return [row[1] for row in self.GATES
                if row[1] and self.gate_state(row, self.gate_value(row))
                == 'off']

    # -- documents
    def settings_reply(self):
        out = {}
        for k in SETTINGS_KEYS:
            if k in SECRET_KEYS:
                out[k + '_set'] = bool(self.settings[k])
            else:
                out[k] = self.settings[k]
        out['gates'] = self.gates_json()
        out['version'] = self.version
        out['machine_id'] = self.machine_id
        out['tls_fingerprint'] = MOCK_FINGERPRINT
        return out

    def setting_valid(self, key, v):
        """The daemon's validators, as far as the mock mirrors them: the
        gate table's legal ranges, the enumerated keys and the log
        levels. The other numeric keys pass unchecked."""
        row = self.gate_row(key)
        if row:
            try:
                f = float(v)
            except ValueError:
                return False
            return row[3] <= f <= row[4]
        if key in SETTING_CHOICES:
            return v in SETTING_CHOICES[key]
        if key.startswith('log_'):
            return v in LOG_LEVELS
        if key == 'tray_offset_mm':
            try:
                return 13 <= float(v) <= 60
            except ValueError:
                return False
        return True

    def idle(self):
        return self.status['state'] == 'idle'

    def job_takes_button(self):
        """main.c's job_takes_button: the refusal of a route that takes a
        press of the machine button, while a job would take that press as
        its own, or None. An armed window (the controller's report), the
        GRBL controller's own wait for the press, a controller that reports
        a job in progress (mode run, a print paused past its grace among
        them), or a GRBL job running or paused."""
        g = self.grbl_report if self.mode == 'grbl' and self.controller == 'running' else None
        if self.rep_armed or (g and g['laser'].get('arming')):
            return 'a job waits for the button press: cancel it first'
        if self.rep_mode == 'run':
            return 'a job is in progress (the controller reports it running or paused): finish or cancel it first'
        if g and g['state'] in ('Run', 'Hold'):
            return 'a job is running or paused: finish or cancel it first'
        return None

    @staticmethod
    def consent_subject(kind, form):
        """main.c's consent_subject: what a consent of @kind is bound to, from
        the request's own parameters, as (subject, None) or (None, refusal)."""
        if kind == 'install':
            d = form.get('digest') or ''
            if not re.fullmatch(r'[0-9a-f]{64}', d):
                return None, 'digest is the one the upload answered with (64 hex digits): a client that sends none is older than this firmware (update tools/ffx)'
            return d, None
        if kind == 'key':
            if form.get('name') is None or form.get('key') is None:
                return None, "a key's consent names the key: name and key"
            return hashlib.sha256((form['name'] + '\n' + form['key']).encode()).hexdigest(), None
        if kind == 'firmware':
            if (form.get('file') not in ('upload', 'download') or form.get('slot') not in ('a', 'b') or
                    not re.fullmatch(r'[0-9a-f]{64}', form.get('sha256') or '')):
                return None, ("a firmware install's consent names the file (upload or download), the slot (a or b) "
                              "and the archive's sha256")
            return '%s:%s:%s:%s%s' % (form['file'], form['slot'], form['sha256'],
                                      'u' if form.get('confirm_unsigned') == '1' else '-',
                                      'd' if form.get('downgrade') == '1' else '-'), None
        if kind == 'factory':
            if form.get('slot') not in (None, 'a', 'b'):
                return None, "the factory return's consent names the slot (a or b) or none"
            return form.get('slot') or '', None
        if kind in ('fuse', 'reset'):
            return '', None
        return None, 'no consent of the panel\'s is for %s' % kind if kind else 'for names what the press is for'

    def consent_state(self, nonce):
        """The consent of one dialog: (reserved, in force, pressed). The mock's
        button held counts as the press once the consent is in force (1 s on,
        no job that would take the press). The reservations run on the
        monotonic clock, as the daemon's do."""
        now = time.monotonic()
        r = self.panel_res.get(nonce)
        reserved = bool(r and r[1] > now and nonce in self.consents)
        in_force = reserved and now - r[0] >= 1.0 and not self.job_takes_button()
        return reserved, in_force, bool(in_force and self.button)

    def consent_take(self, kind, form):
        """main.c's panel_consent_take: None when the press made for this
        request's own dialog is taken (once), or (status, words)."""
        nonce = form.get('consent')
        if nonce is None:
            return 403, "press the machine's button for this when the control panel asks for it"
        subject, why = self.consent_subject(kind, form)
        if why:
            return 400, why
        if nonce not in self.consents or not self.consent_state(nonce)[0]:
            return 409, self.consent_ended.get(nonce, 'the button was not reserved for this: start it again from '
                                                      'the control panel')
        if self.consents[nonce] != (kind, subject):
            self.consent_end(nonce, 'the press was asked for something else: start it again from the control panel')
            return 409, 'the press was asked for something else: start it again from the control panel'
        if not self.consent_state(nonce)[2]:
            return 403, "the machine's button was not pressed for this since the panel asked: press it once, then OK"
        self.consent_end(nonce, 'the press was used: start it again from the control panel')
        return None

    def consent_end(self, nonce, why):
        self.consents.pop(nonce, None)
        self.panel_res.pop(nonce, None)
        self.consent_ended[nonce] = why

    # The machine lease (src/lease.c): who has the machine, in the daemon's
    # order of nesting (a diagnostic under its wizard is the innermost), and
    # in the daemon's words.
    LEASE_WORDS = (('diag:', 'a diagnostic'), ('wizard:', 'a setup wizard'),
                   ('update:', 'an update job'), ('job:', 'a job'), ('ext:', 'an extension'))

    def lease_holder(self):
        """(owner, kind) of the innermost holder, or None."""
        if self.diag['running']:
            return 'diag:%s' % self.diag.get('tool', ''), 'hardware'
        if self.dark['running']:
            return 'wizard:%s' % self.dark['id'], 'hardware'
        if self.curve['state'] in ('waiting', 'recording'):
            return 'recorder', 'sender'
        if self.prog['state'] == 'running':
            return self.prog['owner'], 'sender'
        if self.update['running']:
            return 'update:%s' % self.update['kind'], 'system'
        if self.sender_out['holder']:
            return 'ext:%s' % self.sender_out['holder']['id'], 'extension'
        return None

    def lease_words(self, owner):
        for prefix, words in self.LEASE_WORDS:
            if owner.startswith(prefix):
                return '%s (%s)' % (words, owner[len(prefix):])
        return 'the dose-curve recorder' if owner == 'recorder' else owner

    def lease_refusal(self, locks=False):
        """The daemon's refusal while somebody holds the machine, or None.
        locks: for the controls a holder locks, which is every holder but
        a log export (the export kind)."""
        h = self.lease_holder()
        if not h or (locks and h[1] == 'export'):
            return None
        return '%s holds the machine' % self.lease_words(h[0])

    def lease_reply(self):
        h = self.lease_holder()
        holder = None
        if h:
            holder = {'owner': h[0], 'kind': h[1], 'for_s': 0, 'words': self.lease_words(h[0])}
            if h[0].startswith('diag:') and self.dark['running']:
                holder['under'] = 'wizard:%s' % self.dark['id']
        return {'holder': holder,
                'observed': {'sender': bool(self.grbl_report['sender']['connected']),
                             'motors_released': self.status['motors_released']}}

    @staticmethod
    def job_parts(headers, body):
        """The parts of a multipart form: {name: bytes}."""
        ctype = headers.get('Content-Type', '')
        if 'multipart/form-data' not in ctype or 'boundary=' not in ctype:
            return {}
        mark = b'--' + ctype.split('boundary=', 1)[1].strip('"').encode()
        parts = {}
        for chunk in body.split(mark)[1:]:
            head, sep, data = chunk.partition(b'\r\n\r\n')
            if not sep:
                continue
            m = re.search(rb'name="([^"]*)"', head)
            if m:
                parts[m.group(1).decode()] = data[:-2] if data.endswith(b'\r\n') else data
        return parts

    @staticmethod
    def job_check(program):
        """jobrun_program_check(): (lines, None) or (0, the offense)."""
        kept = 0
        for row, raw in enumerate(program.split(b'\n'), 1):
            raw = raw[:-1] if raw.endswith(b'\r') else raw
            if any(c != 9 and (c < 0x20 or c >= 0x7f) for c in raw):
                return 0, ('line %d has a carriage return inside it' % row if b'\r' in raw
                           else 'line %d has a byte that is not printable ASCII' % row)
            line = re.sub(rb'\([^)]*\)?', b'', raw).split(b';', 1)[0].replace(b'\t', b' ').strip()
            if re.search(rb'[?!~]', line):
                return 0, 'line %d has a realtime character (? ! ~) outside a comment' % row
            if len(line) > 250:
                return 0, 'line %d is longer than the sender takes' % row
            if line.startswith(b'$'):
                return 0, ("line %d is a $ command: the controller's system commands are not "
                           "a job's to send" % row)
            if line and line != b'%':
                kept += 1
        return (kept, None) if kept else (0, 'the program has no lines')

    def job_post(self, headers, body, J, T):
        parts = self.job_parts(headers, body)
        if 'program' not in parts:
            return T(400, 'no program was received (the file part is `program`)')
        if self.lease_refusal():
            return T(409, self.lease_refusal())
        if not parts['program']:
            return T(400, 'the program is empty')
        for key, top in (('lit_within_s', 3600), ('timeout_s', 86400)):
            try:
                if not 0 <= float(parts.get(key, b'0') or b'0') <= top:
                    raise ValueError
            except ValueError:
                return T(400, 'lit_within_s is 0 to 3600 and timeout_s 0 to 86400, in seconds')
        name = parts.get('name', b'').decode('ascii', 'replace')
        if not re.fullmatch(r'[A-Za-z0-9._-]{1,63}', name):
            return T(400, "name says who sends the job: 1 to 63 of letters, digits, "
                          "'.', '_' and '-'")
        lines, offense = self.job_check(parts['program'])
        if offense:
            return T(400, offense)
        if self.grbl_report['sender']['connected']:
            return T(409, 'a sender is connected to the machine - close it first')
        self.prog.update({'state': 'running', 'owner': 'job:%s' % name, 'program': True,
                          'lines': lines, 'sent': 0, 'acked': 0, 'elapsed_s': 0, 'reason': ''})
        if re.search(rb'(?m)^\s*M0*[34]\b', parts['program']):
            self.burn_marks.append((self.status['pos']['x'], self.status['pos']['y']))
        self.prog_t0 = time.time()
        return J(200, self.prog)

    def motion_post(self, op, form, J, T):
        """The controller port's routes: a jog moves the mock's position
        inside the bed, a release drops the X and Y home, and only an
        energize or a manual home ends it."""
        if self.mode != 'grbl' or self.controller != 'running':
            return T(409, 'the GRBL controller is not running')
        # Whoever holds the machine moves it alone; the cancel is always taken.
        if op != 'cancel' and self.lease_refusal(locks=True):
            return T(409, self.lease_refusal(locks=True))
        st = self.status
        if op == 'jog':
            try:
                d = [float(form.get(a) or 0) for a in ('x', 'y', 'z')]
                feed = float(form.get('feed') or 3000)
            except ValueError:
                return T(400, 'x, y, z, and feed must be numbers')
            if abs(d[0]) > 100 or abs(d[1]) > 100:
                return T(400, 'one jog moves X and Y at most 100 mm')
            if abs(d[2]) > 5:
                return T(400, 'one jog moves Z at most 5 mm')
            if not 10 <= feed <= 12000:
                return T(400, 'feed must be 10 to 12000 mm/min')
            if not any(abs(v) >= 0.0005 for v in d):
                return T(400, 'a jog needs an x, y, or z increment')
            if st['motors_released']:
                return T(409, 'the X and Y motors are released: energize them first')
            x, y = st['pos']['x'] + d[0], st['pos']['y'] + d[1]
            if st['homed_axes'] & 3 and (
                    (d[0] and not 0 <= x <= 495) or (d[1] and not 0 <= y <= 279)):
                return T(409, 'the move would leave the work envelope')
            st['pos'].update(x=round(x, 3), y=round(y, 3),
                             z=round(st['pos']['z'] + d[2], 3))
            return J(200, {'ok': True})
        if op == 'cancel':
            return J(200, {'ok': True})
        if op == 'release':
            st['motors_released'] = True
            st['homed_axes'] &= ~3
            st['homed'] = False
            self._log('grbl: X and Y released')
            return J(200, {'ok': True})
        if op == 'energize':
            st['motors_released'] = False
            self._log('grbl: X and Y energized')
            return J(200, {'ok': True})
        if op == 'tray':
            want = form.get('tray')
            if want not in ('in', 'out'):
                return T(400, 'tray=in or tray=out')
            lens = st['lens']
            if want != lens['tray']:
                # The controller's shift: the offset on the lens step grid.
                try:
                    mm = min(60.0, max(13.0, float(self.settings.get('tray_offset_mm') or 34.29)))
                except ValueError:
                    mm = 34.29
                grid = round(mm * 2.922) / 2.922 * (1 if want == 'out' else -1)
                lens['reach_min'] = round(lens['reach_min'] + grid, 2)
                lens['reach_max'] = round(lens['reach_max'] + grid, 2)
                st['pos']['z'] = round(st['pos']['z'] + grid, 3)
                lens['tray'] = want
                lens['tray_offset_mm'] = round(mm, 2)
                self._log('grbl: tray %s' % want)
            return J(200, {'ok': True})
        if op == 'home':
            if self.settings.get('homing_mode') != 'manual':
                return T(409, 'the homing method is not manual: a home is '
                              "the Grbl sender's to start")
            # A home over energized motors releases them first, unless
            # that is turned off; the release's end is the home.
            if not st['motors_released'] and self.settings.get('manual_home_release') != '0':
                st['motors_released'] = True
                st['homed_axes'] &= ~3
                st['homed'] = False
                self._log('grbl: X and Y released for the home')
                return J(200, {'ok': True})
            st['motors_released'] = False
            st['homed_axes'] |= 3
            st['homed'] = st['homed_axes'] == 7
            st['home_source'] = 'manual'
            # The head at the gantry stops is minus the offsets, and the home jogs
            # it to the origin before it answers.
            st['pos'].update(x=0.0, y=0.0)
            self._log('grbl: manual home')
            return J(200, {'ok': True})
        return T(404, 'not found')

    def _license_bundle(self):
        """A small tar.gz shaped like the image's: the manifest and one
        generic license text under common-licenses/."""
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode='w:gz') as t:
            for name, text in (('common-licenses/license.manifest', MOCK_MANIFEST),
                               ('common-licenses/generic_MIT', 'MIT License (mock)\n')):
                data = text.encode()
                ti = tarfile.TarInfo(name)
                ti.size = len(data)
                t.addfile(ti, io.BytesIO(data))
        return buf.getvalue()

    def _camkey_reply(self, headers):
        host = (headers.get('Host') or '127.0.0.1').split(':')[0]
        k = self.wiz['camkey']
        return {'key': k,
                'stream': 'http://%s/?action=stream&key=%s' % (host, k),
                'snapshot': 'http://%s/cam/snapshot?cam=lid&key=%s' % (host, k),
                'stream_https': 'https://%s/cam/stream?cam=lid&key=%s' % (host, k)}

    def wiz_recommended(self):
        """The steps the setup recommends (setup.c): every flag, then the
        table's steps not run."""
        w = self.wiz
        out = [{'id': k, 'reason': rs} for k, rs in w['flags'].items()]
        steps = STEPS + (('cloud.header',) if self.settings.get('cloud_enabled') == '1' else ())
        out += [{'id': k, 'reason': 'not run yet'} for k in steps
                if not w['versions'].get(k) and k not in w['flags']]
        return out

    def wiz_fans_counted(self):
        return self.settings.get('cool_intake_fans', '') != ''

    def wiz_step_version(self, k):
        """The version the image's table wants: 2 for a required step
        GF_MOCK_REQUIRED_AGAIN names (a release that asks for it again),
        else 1."""
        return 2 if k in os.environ.get('GF_MOCK_REQUIRED_AGAIN', '').split(',') else 1

    def wiz_missing(self):
        """The required steps not done at the table's version."""
        return [k for k in REQUIRED_STEPS
                if self.wiz['versions'].get(k, 0) < self.wiz_step_version(k)]

    def wiz_gate_open(self):
        w = self.wiz
        return (len(w['accepted']) == len(ADVISORY_DOCS) and w['pressed']
                and w['account'] and not w['reset'] and not self.wiz_missing()
                and self.wiz_fans_counted())

    def wiz_why(self):
        w = self.wiz
        if len(w['accepted']) < len(ADVISORY_DOCS) or not w['pressed']:
            return 'the advisories are not accepted'
        if not w['account'] or w['reset']:
            return 'no account exists'
        if self.wiz_missing():
            return 'setup required: ' + ', '.join(self.wiz_missing())
        if not self.wiz_fans_counted():
            return 'the intake fans are not counted'
        return ''

    def wiz_record(self):
        w = self.wiz
        return {'schema': 1, 'sheet_id': MOCK_SHEET_ID, 'created': '2026-09-04T20:00:00Z',
                'completed': '2026-09-06T18:55:00Z' if w['completed'] else None,
                'advisories': {d: {'hash': self.docs[d][1], 'accepted': '2026-09-04T20:01:00Z',
                                   'method': ADVISORY_META[d][1]} for d in w['accepted']},
                'acceptance': {'pressed_at': '2026-09-04T20:03:00Z'} if w['pressed'] else {},
                'account': {'name': w['account'], 'uid': 1000,
                            'created': '2026-09-04T20:04:00Z'} if w['account'] else {},
                'machine': {'model': w['machine']['model'], 'tec': w['machine']['tec'],
                            'camera': 'ov5648', 'firmware': self.version, 'build': 'dev',
                            'head': {'hw_id': '0x3', 'serial_hash': 'K6JXB-KMRVF',
                                     'version': '0x10'}},
                'wizards': {k: {'version': v, 'completed': '2026-09-06T13:24:00Z',
                                'result': DARK_RESULTS.get(k, {}),
                                'applied': DARK_APPLIED.get(k, {})}
                            for k, v in w['versions'].items()},
                'flags': {k: {'reason': rs} for k, rs in w['flags'].items()},
                **({'on_demand': {d: {'hash': h, 'accepted': '2026-09-06T19:10:00Z', 'method': 'typed'}
                                  for d, h in w['on_demand'].items()}} if w['on_demand'] else {})}

    def wiz_record_html(self):
        """A stand-in for recordhtml.c: the same sections, plain."""
        rec = self.wiz_record()
        titles = dict(WIZARDS)
        h = ['<!doctype html><html lang="en"><head><meta charset="utf-8">'
             '<title>Setup record %s</title><style>body{font:14px/1.5 sans-serif;'
             'padding:28px 32px;max-width:900px}h2{border-bottom:1px solid #ddd}'
             'th{text-align:left;color:#666;font-weight:500;padding-right:14px}</style></head>'
             '<body><h1>ForgeFIRM setup record</h1><p>Sheet id <b>%s</b> &middot; '
             'firmware %s (mock)</p>' % (MOCK_SHEET_ID, MOCK_SHEET_ID, self.version)]
        h.append('<h2>Operator acknowledgment</h2><table>')
        for d in ADVISORY_DOCS:
            a = rec['advisories'].get(d)
            h.append('<tr><th>%s</th><td>%s</td></tr>' % (
                ADVISORY_META[d][0], a['accepted'] if a else 'not accepted'))
        h.append('</table><h2>The steps</h2>')
        for k, _ in WIZARDS:
            e = rec['wizards'].get(k)
            if not e:
                continue
            h.append('<h3>%s <small>v%d, %s</small></h3>' % (titles[k], e['version'], e['completed']))
            f = rec['flags'].get(k)
            if f:
                h.append('<p style="color:#a33">Recommended again: %s</p>' % f['reason'])
            r = e['result'] or {}
            if r.get('summary'):
                h.append('<p>%s</p>' % r['summary'])
            if e['applied']:
                h.append('<div><b>Written to the settings</b>' + ''.join(
                    '<div><code>%s</code> = %s</div>' % (kk, vv.get('to'))
                    for kk, vv in e['applied'].items()) + '</div>')
        h.append('</body></html>')
        return ''.join(h)

    def press_ready(self):
        """The daemon says ready once its reservation has stood on file:
        the mock, a second after the ask."""
        w = self.wiz
        return w['button'] == 'waiting' and bool(w['press_at']) and time.time() - w['press_at'] >= 1.0

    def wiz_reply(self):
        w = self.wiz
        if w['button'] == 'waiting' and w['press_at'] and \
                time.time() - w['press_at'] >= PRESS_S:
            w['button'] = 'pressed'
        docs = []
        for d in ADVISORY_DOCS:
            title, consent, phrase = ADVISORY_META[d]
            docs.append({'id': d, 'title': title, 'consent': consent,
                         'phrase': phrase, 'hash': self.docs[d][1],
                         'accepted': d in w['accepted']})
        gate = self.wiz_gate_open()
        return {
            'first_run': not w['completed'],
            'gate': 'open' if gate else 'closed', 'fans_counted': self.wiz_fans_counted(),
            'why': '' if gate else self.wiz_why(),
            'advisories_complete': len(w['accepted']) == len(ADVISORY_DOCS),
            'acceptance_done': w['pressed'], 'account': bool(w['account']),
            'completed': w['completed'], 'sheet_id': MOCK_SHEET_ID,
            'recommended': self.wiz_recommended(),
            'missing': self.wiz_missing(),
            'versions': dict(w['versions']),
            'changes': [{'id': c, 'title': t, 'wizards': [{'id': i} for i in wz]}
                        for c, t, _, wz in CHANGES],
            'documents': docs,
            'wizards': [{'id': k, 'title': t, 'version': 1,
                         'class': 'dark' if k in DARK else 'live' if k in LIVE else 'form',
                         'done': w['versions'].get(k, 0)} for k, t in WIZARDS],
            # The checks packages add (wizpkg.c): an enabled package that holds wizard (a --package one may).
            'extensions': [{'id': 'pkg:' + p['id'], 'title': p['package'].get('name') or p['id'], 'done': False}
                           for p in self.ext_packages
                           if p['enabled'] and 'wizard' in p['package'].get('capabilities', [])],
            'dark': self.dark_reply(),
            'users': dict({'exists': bool(w['account']) and not w['reset'],
                           'reset_pending': w['reset'],
                           'name': w['account'] or ''},
                          # What a change of owner is offered: the packages
                          # the last one left, and the keys they added.
                          **({'extension_packages': len(self.ext_packages),
                              'extension_keys': len(self.ext_keys)}
                             if w['reset'] else {})),
            'button': w['button'], 'tls_fingerprint': MOCK_FINGERPRINT,
            'session': True,
            'clock': {'utc': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
                      'set': True},
            'machine': {'firmware': self.version, 'build': 'dev',
                        'camera': 'ov5648',
                        'head': {'present': True, 'hw_id': '0x3',
                                 'version': '0x10', 'serial_hash': 'K6JXB-KMRVF'},
                        'model': w['machine']['model'], 'tec': w['machine']['tec']},
        }

    def mode_reply(self):
        gated = not self.wiz_gate_open()
        # why: the gate's reason, or what is open while the motion check
        # waits (the daemon also carries the probe's words behind an
        # unverified or faulted verdict; the mock's probe never fails).
        why = self.wiz_why() if gated else (
            getattr(self, 'wait_why', '') if self.controller == 'waiting' else '')
        if self.stepper_fault:
            why = 'stepper fault (faults 2): Retry, or the Motion check, clears it'
        return {'mode': self.mode,
                'controller': 'gated' if gated and self.controller != 'running'
                else self.controller,
                'pid': self.pid, 'motion': self.motion,
                'stepper_fault': self.stepper_fault,
                'gated': gated, 'local': False,
                'why': why}

    def controller_start(self):
        """The supervisor's spawn, as the mock sees it: with a lid open the
        motion gate waits instead (no pid, why names the lid)."""
        if not self.status['switches']['lid']:
            self.controller = 'waiting'
            self.wait_why = 'the lid is open'
            self.pid = 0
            self.motion = 'unverified'
            self._log('super: the lid is open - the motion check waits for it to close')
            return
        self.controller = 'running'
        self.pid += 1
        self.report_at = time.time()
        self._log('super: controller started pid %d' % self.pid)

    # An extension package that keeps the Grbl sender out (src/senderout.c):
    # self.sender_out. The mock has no extension host, so nothing claims it
    # but a test that sets it.

    def sender_out_reply(self):
        return {'holder': self.sender_out['holder'], 'notice': self.sender_out['notice']}

    def sender_post(self, form, J, T):
        """POST /motion/sender: the operator's release and the notice's
        clearing. A package's own claim comes through the extension host,
        which the mock does not have."""
        if form.get('id'):
            return T(403, 'only the extension host speaks for a package')
        if form.get('notice') == 'clear':
            self.sender_out['notice'] = None
        elif form.get('out') == '0':
            if self.sender_out['holder']:
                self._log('senderout: the operator let the Grbl sender back in (%s kept it out)'
                          % self.sender_out['holder']['id'])
            self.sender_out['holder'] = None
        else:
            return T(400, 'out=0 lets the sender back in, notice=clear clears the notice')
        return J(200, self.sender_out_reply())

    def status_reply(self):
        self.status['diag'] = self.diag['running']
        self.status['lease'] = self.lease_reply()
        self.status['sender_out'] = self.sender_out_reply()
        self.status['switches']['button'] = self.button
        grbl = None
        if self.mode == 'grbl' and self.controller == 'running':
            report = {'ts_mono': round(time.monotonic() - 1.2, 3)}
            report.update(self.grbl_report)
            grbl = {'age_s': 1.2, 'report': report}
        out = {}
        for k, v in self.status.items():
            if k == 'temps' and grbl:
                out['grbl'] = grbl
            if k == 'switches':
                out['gates_off'] = self.gates_off()
                running = self.controller == 'running'
                out['indication'] = self.indication if running else {'lamp': 'off', 'why': ''}
            out[k] = v
        return out

    def cool_reply(self):
        fans = self.status['fans']
        readings = dict(fans, purge=627)
        floors = {'exhaust': self.gate('cool_tach_exhaust_min_rpm'),
                  'intake_1': self.gate('cool_tach_intake_min_rpm'),
                  'intake_2': self.gate('cool_tach_intake_min_rpm'),
                  'air_assist': self.gate('cool_tach_air_assist_min_rpm'),
                  'purge': self.gate('cool_purge_min_current')}
        one_intake = self.settings.get('cool_intake_fans') == '1'
        if one_intake:
            floors['intake_2'] = 0
        fan_gates = {}
        for n in FAN_NAMES:
            fan_gates[n] = {'reading': readings[n], 'floor': num(floors[n]),
                            'state': 'not fitted' if n == 'intake_2' and one_intake
                            else 'off' if floors[n] <= 0 else 'idle'}
        age = -1 if self.report_at is None else \
            round(time.time() - self.report_at, 1)
        watching = any(self.gate(k) > 0 for k in FIRE_GATES)
        c = self.status['coolant']
        # GF_MOCK_COOL picks what the panel shows: live (a failure that still
        # stands), ack (one waiting for its acknowledgment) or notice (a fault
        # that cleared on its own). Unset, nothing.
        demo = self.cool_demo
        now = time.time()
        reason = 'AIRFLOW: exhaust fan below its floor (5120 rpm, floor 6400) - fire blocked, hold' \
            if demo in ('live', 'ack') else ''
        attention = {'standing': demo in ('live', 'ack'), 'live': demo == 'live',
                     'verdict': 'AIRFLOW' if reason else '', 'reason': reason,
                     'at': round(now - 300) if reason else 0,
                     'cleared_at': round(now - 60) if demo == 'ack' else 0}
        # The notice demo: two faults that cleared on their own and a warning
        # that blocks nothing between them, the newest seq 3; a dismissal
        # takes every one up to its upto, as the daemon's.
        notices = [n for n in (
            {'seq': 1, 'kind': 'cleared', 'verdict': 'BUMP',
             'reason': 'BUMP: head accelerometer x 140 over 132 - fire blocked, hold',
             'at': round(now - 300), 'cleared_at': round(now - 290), 'times': 2},
            {'seq': 2, 'kind': 'warning', 'verdict': '',
             'reason': 'head accelerometer stopped answering - crash watch down for this session',
             'at': round(now - 200), 'cleared_at': 0, 'times': 1},
            {'seq': 3, 'kind': 'cleared', 'verdict': 'SENSOR',
             'reason': 'SENSOR: coolant sensors unreadable for 2 s - fire blocked, hold, heater off',
             'at': round(now - 120), 'cleared_at': round(now - 117), 'times': 1})
            if n['seq'] > self.notices_seen] if demo == 'notice' else []
        verdict = {'live': 'AIRFLOW', 'ack': 'ACK'}.get(demo, 'OK')
        return {
            'phase': 'idle', 'verdict': verdict, 'fire_ok': verdict == 'OK',
            'hold': False, 'resume_ok': True, 'reason': reason,
            'attention': attention, 'notices': notices,
            'down_c': c['down_c'], 'up_c': c['up_c'],
            'report_age_s': age, 'armed': self.rep_armed,
            'fire_watch': 'armed' if watching else 'watch',
            'accel_watch': 'watch',
            'quiet_hold': getattr(self, 'quiet_hold', False),
            'gates_off': self.gates_off(),
            'limits': {
                'coolant_max_c': self.gate('cool_temp_max'),
                'coolant_resume_c': self.gate('cool_temp_resume'),
                'coolant_critical_c': self.gate('cool_temp_critical_c'),
                'coolant_source': 'local',
                'coolant_min_c': self.gate('cool_temp_min'),
                'exhaust_min_rpm': num(floors['exhaust']),
                'intake_min_rpm': num(floors['intake_1']),
                'air_assist_min_rpm': num(floors['air_assist'])},
            'fan_gates': fan_gates}

    def cam_reply(self):
        return {'running': False, 'cam': 'lid', 'clients': 0, 'frames': 0,
                'fps': 0.0, 'fps_cap': 15.0, 'hw_fps_skip': False,
                'encoder': 'vpu', 'convert': 'gpu', 'buffers': 'cached',
                'sensor': 'OV5648',
                'stream': {'width': 1296, 'height': 972},
                'snapshot': {'width': 2592, 'height': 1944},
                'h264': {'active': False, 'clients': 0},
                'health': {'captured': 0, 'corrupt': 0, 'restarts': 0,
                           'withheld': 0},
                'timing': {'latency_ms': 0.0, 'convert_ms': 0.0,
                           'copy_ms': 0.0, 'encode_ms': 0.0, 'skipped': 0},
                'capture_allowed': self.status['switches']['lid'],
                'stopped_by_lid': False}

    def _logs_json(self):
        loggers = []
        for lg in LOGGERS:
            d = self.settings.get('log_%s_disk' % lg) or 'info'
            r = self.settings.get('log_%s_remote' % lg) or 'off'
            loggers.append({'name': lg, 'disk': d, 'remote': r,
                            'effective_disk': d, 'effective_remote': r,
                            'bytes': len(self.logtext[lg]),
                            'files': 1 if self.logtext[lg] else 0})
        return {'root': LOGS_ROOT, 'levels': list(LOG_LEVELS),
                'loggers': loggers,
                'syslog_server': self.settings['syslog_server'],
                'syslog_port': self.settings['syslog_port'] or '514',
                'syslog_proto': self.settings['syslog_proto'] or 'udp',
                'effective_syslog_server': self.settings['syslog_server'],
                'effective_known': True, 'pending_reboot': False}

    def _tail_json(self, q):
        name = q.get('name', 'forgectrl')
        text = self.logtext.get(name)
        if text is None:
            return None
        try:
            lines = max(1, int(q.get('lines', '200')))
        except ValueError:
            lines = 200
        try:
            frm = int(q.get('from', '-1'))
        except ValueError:
            frm = -1
        if not text:
            return {'name': name, 'size': 0, 'offset': 0, 'text': '',
                    'truncated': False, 'exists': False}
        # offset is the file's size, as logs.c gives it: where the next
        # incremental read starts
        if frm >= 0:
            chunk = text[frm:]
        else:
            chunk = ''.join(text.splitlines(True)[-lines:])
        return {'name': name, 'size': len(text), 'offset': len(text),
                'text': chunk, 'truncated': False, 'exists': True}

    def _export_targz(self):
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode='w:gz') as tf:
            for lg, text in self.logtext.items():
                data = text.encode()
                ti = tarfile.TarInfo('forgefirm-logs/%s/%s.log' % (lg, lg))
                ti.size = len(data)
                ti.mtime = int(time.time())
                tf.addfile(ti, io.BytesIO(data))
        return buf.getvalue()

    def _authorized(self, headers, q):
        if self.scoped_pass:
            return True
        tok = headers.get('X-ForgeFIRM-Token') or q.get('token')
        return tok == self.token

    # The built-in extensions (src/builtin.c): the table as the daemon has it.
    BUILTIN_EXT = [{
        'id': 'cloud', 'name': 'Glowforge cloud mode',
        'summary': 'Runs the factory experience: jobs from the Glowforge web service, and its '
                   'camera homing.',
        'enable_key': 'cloud_enabled',
        'consent': 'The cloud step of the setup, with its typed acknowledgment.',
        'setup_step': 'cloud', 'tab': 'gfcloud',
        'settings': ['cloud_*', 'gfcloud_*', 'gf_serial', 'gf_password', 'log_gfcloud_*'],
        'roles': [
            {'role': 'homing', 'provider': 'gfcloud', 'kind': 'runner-fd',
             'select_key': 'homing_mode', 'fallback': 'none',
             'refusal': 'cloud homing needs cloud mode enabled'},
            {'role': 'controller', 'provider': 'cloud', 'kind': 'supervised',
             'select_key': 'controller_mode', 'fallback': 'grbl',
             'refusal': 'cloud mode is not enabled on this machine'},
        ],
    }]

    def extensions_reply(self):
        out = []
        for e in self.BUILTIN_EXT:
            on = self.settings.get(e['enable_key']) == '1'
            ext = {k: e[k] for k in ('id', 'name', 'summary', 'enable_key', 'consent', 'setup_step',
                                     'tab', 'settings')}
            ext.update({'builtin': True, 'enabled': on,
                        'roles': [dict({k: v for k, v in r.items() if k != 'refusal'},
                                       active=on and self.settings.get(r['select_key']) == r['provider'])
                                  for r in e['roles']]})
            out.append(ext)
        return {'extensions': out}

    # Scoped tokens (src/tokens.c, src/auth.c): the closed list, and the
    # capability column of the route table in src/main.c. A request that
    # presents one is judged by it alone.
    TOKEN_CAPS = ('machine.read', 'events', 'camera.lid', 'camera.head', 'motion.jog', 'motion.job')
    TOKENS_MAX = 16
    ROUTE_CAPS = {
        ('GET', '/status'): 'machine.read', ('GET', '/cool/status'): 'machine.read',
        ('GET', '/cool/flow'): 'machine.read',
        ('GET', '/mode'): 'machine.read', ('GET', '/grbl/settings'): 'machine.read',
        ('GET', '/motion/state'): 'machine.read', ('GET', '/job'): 'machine.read',
        ('GET', '/events'): 'events',
        ('GET', '/cam/stream'): 'camera', ('GET', '/cam/h264'): 'camera',
        ('GET', '/cam/snapshot'): 'camera', ('GET', '/cam/status'): 'camera.any',
        ('POST', '/motion/jog'): 'motion.jog', ('POST', '/motion/cancel'): 'motion.jog',
        ('GET', '/motion/sender'): 'host', ('POST', '/motion/sender'): 'host',
        ('POST', '/button/ask'): 'motion.jog',
        ('POST', '/job'): 'motion.job', ('POST', '/job/abort'): 'motion.job',
    }

    def scoped_presented(self, cap, q, headers):
        """(the token, whether it came in the URL), or (None, False)."""
        auth = headers.get('Authorization') or ''
        for v, in_url in ((auth[7:].strip() if auth.lower().startswith('bearer ') else '', False),
                          (headers.get('X-ForgeFIRM-Token') or '', False),
                          ((q.get('key') or '') if (cap or '').startswith('camera') else '', True)):
            if v.startswith('fft_'):
                return v, in_url
        return None, False

    def scoped_refusal(self, tok, cap, q, in_url=False):
        """The daemon's 403 for a presented scoped token, or None when it passes."""
        digest = hashlib.sha256(tok.encode()).hexdigest()
        held = next((t for t in self.tokens if t['sha256'] == digest), None)
        if not re.fullmatch(r'fft_[0-9a-f]{32}', tok) or held is None:
            return 'authentication required'
        if in_url and not all(c.startswith('camera.') for c in held['caps']):
            return 'a token in a URL may hold camera capabilities only'
        if cap is None:
            return 'no scoped token reaches this route'
        if cap == 'camera':
            cap = 'camera.head' if q.get('cam') == 'head' else 'camera.lid'
        ok = (any(c.startswith(cap[:-3]) for c in held['caps']) if cap.endswith('.any')
              else cap in held['caps'])
        if not ok:
            return 'this token does not hold %s' % cap
        held['last_used'] = int(time.time())
        return None

    EXT_ACTIONS = ('enable', 'disable', 'remove', 'remove-keep-data', 'hold-required', 'hold-advisory')
    # The capabilities the operator grants by hand (forgeext's caps.c): a package may use one only once it is
    # granted, and every other capability it asked for it may use as installed.
    EXT_NEEDS_GRANT = ('motion.job', 'hold', 'job_time.run', 'ui.background')
    # What an upload to the mock is: a package a person signed with a key the owner added, which wants a hold.
    EXT_DIGEST = 'cd' * 32
    EXT_UPLOAD = {'id': 'org.example.filter', 'name': 'Filter life', 'version': '0.2.0',
                  'description': 'Holds a job when the filter is spent.', 'author': 'A maker', 'license': 'MIT',
                  'runtime': 'python', 'capabilities': ['hold', 'machine.read', 'storage:4'], 'modes': ['grbl', 'cloud']}

    def ext_key_post(self, path, form, J, T):
        # a key is added on the button pressed for it: gated as the install is, and a job that would take the press
        # is refused first
        if not path.endswith('/remove'):
            if self.lease_refusal():
                return T(409, self.lease_refusal())
            if not self.idle():
                return T(409, 'the machine is not idle')
            if self.job_takes_button():
                return T(409, self.job_takes_button())
        name = form.get('name', '')
        if not re.fullmatch(r'[A-Za-z0-9_][A-Za-z0-9._-]{0,47}', name):
            return T(400, "a key's name is letters, digits, dash, underscore, and dot, at most 48 bytes")
        if path.endswith('/remove'):
            if name not in self.ext_keys:
                return T(409, 'no key called %s is here' % name)
            del self.ext_keys[name]
            self._log("ext: the owner's key %s was removed (by the operator)" % name)
            return J(200, self.ext_status_reply())
        key = form.get('key', '')
        if form.get('consent') is not None:
            refused = self.consent_take('key', form)
            if refused:
                return T(*refused)
        if not key or len(key) > 4096:
            return T(400, 'key is the public key fwup wrote, at most 4096 bytes')
        if form.get('consent') is None:
            return T(409, "a key you add is what this machine will trust: press the machine's button for it when "
                          'the control panel asks')
        self.ext_keys[name] = hashlib.sha256(key.encode()).hexdigest()
        self._log("ext: the owner's key %s was added (by the operator, the button pressed for it)" % name)
        return J(200, self.ext_status_reply())

    def ext_upload_post(self, body, J, T):
        if self.lease_refusal():
            return T(409, self.lease_refusal())
        if not self.idle():
            return T(409, 'the machine is not idle')
        if not body:
            return T(400, 'no file data received')
        self.ext_staged = True
        return J(200, {'ok': True, 'package': self.EXT_UPLOAD, 'tier': 'community', 'key': 'ab' * 32, 'files': 6,
                       'digest': self.EXT_DIGEST,
                       'bytes': len(body), 'update': False, 'downgrade': False, 'from_version': '',
                       'needs_grant': ['hold'], 'new_capabilities': self.EXT_UPLOAD['capabilities'], 'consent': 'typed'})

    # The catalog (extpkg.c): the index the host keeps once the operator has fetched it, and the version of a
    # listed package the host offers fetched into the staging file, whose install is then the upload's. The
    # mock's index lists the upload's package in two versions (the newer needs firmware newer than the mock's),
    # one more, one whose only version needs newer firmware, and withdraws a version of the installed example
    # panel and a package whole. The host judges it against its firmware when it reads it (forgeext's index).
    EXT_INDEX_URL = 'https://github.com/openglow-org/forgefirm-extensions-catalog/releases/latest/download/index-1.ffi'
    EXT_CORE = '0.0.7'
    EXT_INDEX = {'index': 1, 'version': '2026.923.1', 'packages': [
        {'id': 'org.example.filter', 'name': 'Filter life', 'author': 'A maker', 'license': 'MIT',
         'description': 'Holds a job when the filter is spent.',
         'key': 'sH0KeYDtE+o+fiK7n/n4gRtB/b7aBEJNip1evzeYEa4=', 'key_id': 'd5' * 32,
         'versions': [
             {'version': '0.3.0', 'url': 'https://example.org/filter-0.3.0.ffx', 'sha256': '5f' * 32, 'size': 18944,
              'api': '0.1', 'capabilities': ['hold', 'machine.read', 'storage:4'], 'core': {'min': '0.0.9'}},
             {'version': '0.2.0', 'url': 'https://example.org/filter-0.2.0.ffx', 'sha256': '5e' * 32, 'size': 18432,
              'api': '0.1', 'capabilities': ['hold', 'machine.read', 'storage:4']}]},
        {'id': 'org.example.dust', 'name': 'Dust counter', 'author': 'Another maker', 'license': 'MIT',
         'description': 'Counts the hours the exhaust ran, for the filter.', 'homepage': 'https://example.org/dust',
         'key': 'TdGuuHVwVFRssMevq3+3w+3Vi5wF0Dx1eZRbFvBt04g=', 'key_id': '3b' * 32,
         'versions': [{'version': '0.1.0', 'url': 'https://example.org/dust-0.1.0.ffx', 'sha256': '7a' * 32,
                       'size': 9216, 'api': '0.1', 'capabilities': ['events', 'storage:1']}]},
        {'id': 'org.example.later', 'name': 'Later', 'author': 'A maker', 'license': 'MIT',
         'description': 'Needs a newer firmware than this one.',
         'key': 'sH0KeYDtE+o+fiK7n/n4gRtB/b7aBEJNip1evzeYEa4=', 'key_id': 'd5' * 32,
         'versions': [{'version': '1.0.0', 'url': 'https://example.org/later-1.0.0.ffx', 'sha256': '8b' * 32,
                       'size': 4096, 'api': '0.1', 'capabilities': ['machine.read'], 'core': {'min': '0.0.9'}}]},
        {'id': MOCK_UI_ID, 'name': 'Example panel', 'author': 'A maker', 'license': 'MIT',
         'description': 'A package with an interface of its own.',
         'key': 'q6urq6urq6urq6urq6urq6urq6urq6urq6urq6urq6s=', 'key_id': 'ab' * 32,
         'versions': [{'version': '2.2.0', 'url': 'https://example.org/panel-2.2.0.ffx', 'sha256': '9c' * 32,
                       'size': 12288, 'api': '0.1', 'capabilities': ['ui', 'machine.read', 'settings.own', 'camera.lid']}],
         'withdrawn': [{'version': '2.1.0', 'reason': 'its page could leave the camera lamp on'}]}],
        'withdrawn': [{'id': 'org.example.gone', 'key': 'Z29uZWdvbmVnb25lZ29uZWdvbmVnb25lZ29uZWdvbmU=',
                       'key_id': 'ee' * 32, 'reason': 'its author asked'}]}

    @staticmethod
    def ext_vcmp(a, b):
        na, nb = [int(x) for x in a.split('-')[0].split('.')], [int(x) for x in b.split('-')[0].split('.')]
        return (na > nb) - (na < nb)

    def ext_judged_index(self):
        """forgeext's index_judge() for the mock's firmware: each version usable or why not, the offer, and why
        a package is offered nothing. The mock judges the core range alone."""
        if self.ext_index is None:
            return None
        doc = json.loads(json.dumps(self.ext_index))
        for p in doc['packages']:
            offer, newest = None, None
            for v in p['versions']:
                lo, hi = (v.get('core') or {}).get('min'), (v.get('core') or {}).get('max')
                why = ('needs firmware %s or newer, and this is %s' % (lo, self.EXT_CORE)
                       if lo and self.ext_vcmp(self.EXT_CORE, lo) < 0 else
                       'needs firmware %s or older, and this is %s' % (hi, self.EXT_CORE)
                       if hi and self.ext_vcmp(self.EXT_CORE, hi) > 0 else None)
                v['usable'] = why is None
                if why:
                    v['why'] = why
                if not why and (offer is None or self.ext_vcmp(v['version'], offer) > 0):
                    offer = v['version']
                if newest is None or self.ext_vcmp(v['version'], newest['version']) > 0:
                    newest = v
            p['offer'] = offer
            if offer is None and newest and newest.get('why'):
                p['why'] = '%s %s %s' % (p['id'], newest['version'], newest['why'])
        return doc

    def ext_withdrawn(self, p):
        """forgeext's index_withdrawn() for an installed package: its id, under the key the kept index names."""
        idx = self.ext_index or {}
        official = p['id'].startswith(('org.openglow.', 'org.forgefirm.'))
        signer = (lambda e: p['tier'] == 'official') if official else (lambda e: e.get('key_id') == p['key'] and p['key'])
        for e in idx.get('withdrawn', []):
            if e['id'] == p['id'] and signer(e):
                return {'scope': 'package', 'reason': e.get('reason', '')}
        for e in idx.get('packages', []):
            if e['id'] == p['id'] and signer(e):
                for w in e.get('withdrawn', []):
                    if w['version'] == p['version']:
                        return {'scope': 'version', 'reason': w.get('reason', '')}
        return None

    def ext_catalog_reply(self):
        return {'index': self.ext_judged_index(), 'core_version': self.EXT_CORE, 'core_checked': True,
                'url': self.EXT_INDEX_URL}

    def ext_catalog_post(self, path, form, J, T):
        if path == '/ext/catalog/refresh':
            self.ext_index = json.loads(json.dumps(self.EXT_INDEX))
            self._log('ext: the catalog 2026.923.1 is kept: 4 packages (fetched for the operator)')
            return J(200, self.ext_catalog_reply())
        pid = form.get('id', '')
        if not re.fullmatch(r'(?=.{3,63}$)[a-z0-9][a-z0-9-]*(\.[a-z0-9-]+)+', pid):
            return T(400, 'id is a package id')
        if self.lease_refusal():
            return T(409, self.lease_refusal())
        if not self.idle():
            return T(409, 'the machine is not idle')
        if self.ext_index is None:
            return T(409, 'no catalog is kept here: fetch it first')
        e = next((x for x in self.ext_judged_index()['packages'] if x['id'] == pid), None)
        if e is None:
            return T(404, '%s is not in the catalog' % pid)
        if e['offer'] is None:
            return T(409, 'no version of %s in the catalog runs on this firmware%s' % (pid, ': ' + e['why'] if e.get('why') else ''))
        v = next(x for x in e['versions'] if x['version'] == e['offer'])
        pkg = {k: e[k] for k in ('id', 'name', 'description', 'author', 'license')}
        pkg.update(version=v['version'], runtime='python', capabilities=list(v['capabilities']), modes=['grbl', 'cloud'])
        need = [c for c in v['capabilities'] if c in self.EXT_NEEDS_GRANT]
        have = self.ext_find(pid)
        digest = hashlib.sha256(('%s %s' % (pid, v['version'])).encode()).hexdigest()
        self.ext_staged = {'package': pkg, 'key': e['key_id'], 'needs_grant': need, 'digest': digest}
        self._log('ext: %s %s was fetched from the catalog and is staged' % (pid, v['version']))
        return J(200, {'ok': True, 'package': pkg, 'tier': 'community', 'endorsed': True, 'key': e['key_id'], 'digest': digest,
                       'files': 4, 'bytes': v['size'], 'update': have is not None, 'downgrade': False,
                       'from_version': have['version'] if have else '', 'needs_grant': need,
                       'new_capabilities': pkg['capabilities'], 'withdrawn': None, 'consent': 'typed', 'catalog': True})

    def ext_install_post(self, form, J, T):
        if self.lease_refusal():
            return T(409, self.lease_refusal())
        if not self.idle():
            return T(409, 'the machine is not idle')
        # the press is the consent for an unverified package: a job that would take it is refused first
        if self.job_takes_button():
            return T(409, self.job_takes_button())
        grants = [g for g in form.get('grants', '').split(',')] if form.get('grants') else []
        if len(grants) > 8 or not all(re.fullmatch(r'[a-z_.]{1,40}', g) for g in grants):
            return T(400, 'grants is a comma-separated list of at most 8 capability names')
        if not re.fullmatch(r'[0-9a-f]{64}', form.get('digest') or ''):
            return T(400, 'digest is the one the upload answered with (64 hex digits): a client that sends none is older than this firmware (update tools/ffx)')
        if not getattr(self, 'ext_staged', False):
            return T(409, 'no package is staged: upload one first')
        staged = self.ext_staged
        # the install is of the archive that was shown, or of none
        if form['digest'] != (staged['digest'] if isinstance(staged, dict) else self.EXT_DIGEST):
            return T(409, 'the staged package is not the one that was shown: upload it again')
        if isinstance(staged, dict):
            # one from the catalog: signed by its author's key, which the index endorses
            if form.get('phrase') != 'I UNDERSTAND':
                return T(400, "this package is signed by its author's key, which OpenGlow's catalog names for it, "
                              'not by OpenGlow: type I UNDERSTAND to install it')
            extra = [g for g in grants if g not in staged['needs_grant']]
            if extra:
                return T(409, 'a grant it does not ask for: %s' % extra[0])
            self.ext_staged = False
            m = staged['package']
            self.ext_packages = [x for x in self.ext_packages if x['id'] != m['id']] + [
                {'id': m['id'], 'version': m['version'], 'previous': '', 'tier': 'community', 'key': staged['key'],
                 'enabled': True, 'quarantined': False, 'grants': grants, 'account': 'ffx3', 'package': m,
                 **({'hold': 'advisory'} if 'hold' in grants else {})}]
            self._log('ext: a package was installed (by the operator, through the panel; grants: %s)'
                      % (','.join(grants) or 'none'))
            return J(200, self.ext_status_reply())
        if form.get('phrase') != 'I UNDERSTAND':
            return T(400, 'this package is signed by a key you added, not by OpenGlow: type I UNDERSTAND to install it')
        if grants != ['hold']:
            return T(409, 'only the operator grants: hold' if not grants else 'a grant it does not ask for: %s' % grants[0])
        self.ext_staged = False
        self.ext_packages.append({'id': self.EXT_UPLOAD['id'], 'version': self.EXT_UPLOAD['version'], 'previous': '',
                                  'tier': 'community', 'key': 'ab' * 32, 'enabled': True, 'quarantined': False,
                                  'grants': ['hold'], 'hold': 'advisory', 'account': 'ffx2', 'package': self.EXT_UPLOAD})
        self._log('ext: a package was installed (by the operator, through the panel; grants: hold)')
        return J(200, self.ext_status_reply())

    def ext_status_reply(self):
        on = self.settings.get('ext_enabled') == '1'
        # A quarantined service stays in the host's list, with the reason it was set aside in ('quarantined' alone
        # once the host has restarted, as its state keeps no reason).
        services = [{'id': p['id'], 'state': 'quarantined' if p['quarantined'] else 'running', 'account': p['account'],
                     'pid': 0 if p['quarantined'] else 2000 + i, 'frozen': False, 'job_limited': False,
                     'healthy': not p['quarantined'],
                     'reason': p.get('_aside', 'quarantined') if p['quarantined'] else '',
                     **({'hold': p['hold']} if 'hold' in p else {})}
                    for i, p in enumerate(self.ext_packages) if on and p['enabled']]
        return {'enabled': on, 'safe_mode': False,
                'keys': [{'name': n, 'key': k} for n, k in sorted(self.ext_keys.items())],
                'host': {'running': True, 'pid': 477, 'enabled': on, 'armed': False, 'not_ready': '',
                         'off_reason': '' if on else 'extensions are off (ext_enabled)', 'services': services},
                'packages': [dict({k: v for k, v in p.items() if not k.startswith('_')},
                                  effective=self.ext_effective(p), destinations=list(p.get('destinations', [])),
                                  reach=self.ext_reach(p),
                                  withdrawn=self.ext_withdrawn(p))
                             for p in self.ext_packages]}

    @staticmethod
    def snapshot_bad(q):
        """cb_snapshot()'s parameter checks, in its words; None when the request is one it takes. A number is
        read the way atoi() reads it, leading digits and nothing else."""
        def num(v):
            m = re.match(r'\s*[-+]?\d+', v)
            return int(m.group()) if m else 0
        if 'res' in q and q['res'] not in ('full', 'half'):
            return "res must be 'full' or 'half'"
        if 'q' in q and not 1 <= num(q['q']) <= 100:
            return 'q must be 1..100'
        if 'lamp' in q and not 0 <= num(q['lamp']) <= 1023:
            return 'lamp must be 0..1023'
        if 'background' in q and q['background'] not in ('0', '1'):
            return "background must be '0' or '1'"
        return None

    @staticmethod
    def ext_schema(p):
        """The schema forgeext reads out of a manifest's settings (settings_schema_json()): the label is the
        key when it says none, numbers are reals, and a string's max is 128 unless it says less."""
        out = []
        for name, d in (p.get('_settings') or {}).items():
            t = {'name': name, 'label': d.get('label', name), 'type': d['type']}
            if d['type'] == 'number':
                t['default'] = float(d['default'])
                for k in ('min', 'max'):
                    if k in d:
                        t[k] = float(d[k])
            elif d['type'] == 'string':
                t['default'] = d['default']
                t['max'] = int(d.get('max', 128))
            elif d['type'] == 'choice':
                t['default'] = d['default']
                t['choices'] = list(d['choices'])
            else:
                t['default'] = bool(d['default'])
            out.append(t)
        return out

    @staticmethod
    def ext_value_bad(t, v):
        """setting_value_ok(): None when the value fits, else its words."""
        name = t['name']
        if t['type'] == 'number':
            if isinstance(v, bool) or not isinstance(v, (int, float)):
                return '"%s" takes a number' % name
            if 'min' in t and v < t['min']:
                return '"%s" is at least %g' % (name, t['min'])
            if 'max' in t and v > t['max']:
                return '"%s" is at most %g' % (name, t['max'])
            return None
        if t['type'] == 'bool':
            return None if isinstance(v, bool) else '"%s" takes true or false' % name
        if not isinstance(v, str) or '\0' in v:
            return '"%s" takes a string' % name
        if t['type'] == 'choice':
            return None if v in t['choices'] else '"%s" takes one of its choices' % name
        if len(v.encode('utf-8')) > t['max']:
            return '"%s" is at most %d bytes' % (name, t['max'])
        if any(ord(c) < 0x20 or ord(c) == 0x7f for c in v):
            return '"%s" takes printable text: no control characters' % name
        return None

    def ext_settings_reply(self, p):
        schema = self.ext_schema(p)
        have = self.ext_values.get(p['id'], {})
        vals = {t['name']: (have[t['name']] if t['name'] in have and self.ext_value_bad(t, have[t['name']]) is None
                            else t['default']) for t in schema}
        return {'ok': True, 'id': p['id'], 'settings': vals, 'schema': schema}

    def ext_settings_patch(self, p, text):
        """settings_write(): the whole patch or none of it."""
        try:
            patch = json.loads(text or '')
        except ValueError:
            return 'the patch is a JSON object of settings'
        if not isinstance(patch, dict):
            return 'the body is a JSON object of settings'
        if not patch:
            return 'the body names no setting'
        by = {t['name']: t for t in self.ext_schema(p)}
        for k, v in patch.items():
            if k not in by:
                return 'this package declares no setting "%s"' % k[:32]
            bad = self.ext_value_bad(by[k], v)
            if bad:
                return bad
        self.ext_values.setdefault(p['id'], {}).update(patch)
        return None

    def ext_install_dir(self, d, tier):
        """A package an author is working on, installed from its directory. The mock judges nothing a real
        host would: forgeext inspect (or ffx lint) is what says whether the manifest would install."""
        with open(os.path.join(d, 'manifest.json'), encoding='utf-8') as f:
            m = json.load(f)
        caps = list(m.get('capabilities') or [])
        pkg = {k: m[k] for k in ('id', 'name', 'version', 'description', 'author', 'license', 'runtime')
               if k in m}
        pkg.update({'capabilities': caps, 'modes': list(m.get('modes') or ['grbl', 'cloud'])})
        entry = {'id': m['id'], 'version': m['version'], 'previous': '', 'tier': tier, 'key': '',
                 'enabled': True, 'quarantined': False, 'grants': [c for c in caps if c in self.EXT_NEEDS_GRANT],
                 'account': 'ffx%d' % (10 + len(self.ext_packages)), 'package': pkg,
                 '_settings': m.get('settings') or {}, '_dir': os.path.abspath(d)}
        if 'hold' in entry['grants']:
            entry['hold'] = 'advisory'
        self.ext_packages = [x for x in self.ext_packages if x['id'] != m['id']] + [entry]
        self.settings['ext_enabled'] = '1'
        return entry

    def ext_find(self, pid):
        return next((x for x in self.ext_packages if x['id'] == pid), None)

    def ext_page(self, p):
        """A package's page: the one the mock was given, or the author's file read fresh at every open, so an
        edit shows the next time the Extensions tab opens."""
        if p.get('_dir'):
            try:
                with open(os.path.join(p['_dir'], 'ui', 'index.html'), encoding='utf-8') as f:
                    return f.read()
            except OSError:
                return None
        return p.get('_ui')

    def ext_effective(self, p):
        """What the host would honor, as its list reports it: every capability the manifest asked for that needs
        no grant, and those the operator granted, in the manifest's order. The panel's bridge decides on this."""
        return [c for c in p['package'].get('capabilities', [])
                if c not in self.EXT_NEEDS_GRANT or c in p.get('grants', [])]

    def ext_reach(self, p):
        """Where its service may connect, as the host's list reports it (forgeext's ext_reach): the manifest's
        destinations, then the operator's when it asks for them, at most EXT_DESTS_MAX in all. A package the mock
        was given a list for keeps that one."""
        if 'reach' in p:
            return list(p['reach'])
        caps = p['package'].get('capabilities', [])
        out = [c[13:] for c in caps if c.startswith('net.outbound:')]
        if 'net.outbound.operator' in caps:
            out += p.get('destinations', [])
        return out[:self.EXT_DESTS_MAX]

    call_port = 0               # --call-port: where an author's own service answers its page
    EXT_DESTS_MAX = 15          # forgeext's: the manifest's and the operator's together
    EXT_OPERATOR_DESTS_MAX = 8

    def ext_dest_post(self, form, J):
        """POST /ext/dest: a destination the operator names for a package that asks for them, or takes away, in
        the host's words."""
        pid, action, dest = form.get('id', ''), form.get('action', ''), form.get('dest', '')
        if not re.fullmatch(r'(?=.{3,63}$)[a-z0-9][a-z0-9-]*(\.[a-z0-9-]+)+', pid):
            return J(400, {'error': 'id is a package id'})
        if action not in ('add', 'remove'):
            return J(400, {'error': 'action is add or remove'})
        if not dest or dest[0] == '-' or len(dest) > 95 or not re.fullmatch(r'[a-z0-9.:\[\]-]+', dest):
            return J(400, {'error': 'a destination is host:port'})
        m = re.fullmatch(r'(\[[0-9a-f:.]+\]|[a-z0-9.-]+):([1-9][0-9]{0,4})', dest)
        if not m or int(m.group(2)) > 65535:
            return J(409, {'error': 'a destination is host:port, the host a lowercase DNS name, an IPv4 address, or an '
                                    'IPv6 address in brackets'})
        host = m.group(1).strip('[]')
        if host in ('::1', '::', 'localhost') or host.startswith('127.') or host == '0.0.0.0':
            return J(409, {'error': '%s is this machine: no package reaches the machine' % host})
        p = self.ext_find(pid)
        if p is None:
            return J(409, {'error': '%s is not installed' % pid})
        caps = p['package'].get('capabilities', [])
        if 'net.outbound.operator' not in caps:
            return J(409, {'error': '%s does not ask for destinations of the operator\'s (net.outbound.operator)' % pid})
        have = p.setdefault('destinations', [])
        declared = sum(1 for c in caps if c.startswith('net.outbound:'))
        if action == 'add':
            if dest in have:
                return J(409, {'error': '%s is already one of its destinations' % dest})
            if len(have) >= self.EXT_OPERATOR_DESTS_MAX:
                return J(409, {'error': 'the operator has named %d destinations for it, and that is the limit'
                                        % self.EXT_OPERATOR_DESTS_MAX})
            if len(have) + declared >= self.EXT_DESTS_MAX:
                return J(409, {'error': 'it has %d destinations, its manifest\'s and the operator\'s, and a service '
                                        'has at most %d' % (len(have) + declared, self.EXT_DESTS_MAX)})
            have.append(dest)
        else:
            if dest not in have:
                return J(409, {'error': '%s is not one of the destinations the operator named for it' % dest})
            have.remove(dest)
        self._log('ext: %s %s: %s (by the operator, through the panel)' % (pid, action, dest))
        return J(200, self.ext_status_reply())

    def ext_call_post(self, form, J):
        """POST /ext/call: a page's call to its own service, held to the form the host holds it to and answered
        in its words. The mock runs no service; with --call-port it carries the call, as the host would, to a
        service the author runs on 127.0.0.1 at that port."""
        pid, method, cpath, cbody = (form.get(k) for k in ('id', 'method', 'path', 'body'))
        if not re.fullmatch(r'(?=.{3,63}$)[a-z0-9][a-z0-9-]*(\.[a-z0-9-]+)+', pid or ''):
            return J(400, {'error': 'id is a package id'})
        if method not in ('GET', 'POST'):
            return J(400, {'error': 'a call is GET or POST'})
        if not cpath or not re.fullmatch(r'/[A-Za-z0-9/._-]{0,199}', cpath) or '..' in cpath:
            return J(400 if not cpath or cpath[0] != '/' or len(cpath) > 200 else 409,
                     {'error': "a call's path starts with '/' and has only letters, digits, '/', '.', '-', and '_', "
                               "at most 200 of them"})
        if cbody is not None and method == 'GET':
            return J(400, {'error': 'a GET call has no body'})
        if cbody is not None and (not cbody.startswith('{') or len(cbody.encode()) > 4096):
            return J(400, {'error': "a call's body is a JSON object of at most 4096 bytes"})
        p = self.ext_find(pid)
        if p is None:
            return J(409, {'error': 'that package is not installed'})
        if not p['enabled']:
            return J(409, {'error': 'this package is disabled: its service is not running'})
        if 'ui' not in p['package'].get('capabilities', []) or p['package'].get('runtime') in ('ui', 'data'):
            return J(409, {'error': 'this package has no page that calls a service'})
        try:
            doc = json.loads(cbody) if cbody is not None else ({} if method == 'POST' else None)
        except ValueError:
            doc = None
        if method == 'POST' and not isinstance(doc, dict):
            return J(409, {'error': "a call's body is a JSON object"})
        if not self.call_port:
            return J(409, {'error': 'its service is not running (the mock runs no service: see --call-port)'})
        data = None if doc is None else json.dumps(doc, separators=(',', ':')).encode()
        conn = http.client.HTTPConnection('127.0.0.1', self.call_port, timeout=10)
        try:
            conn.request(method, cpath, body=data,
                         headers={'Host': 'forgeext', 'Content-Type': 'application/json'} if data is not None
                         else {'Host': 'forgeext'})
            r = conn.getresponse()
            raw = r.read(64 * 1024 + 1)
            status = r.status
        except ConnectionRefusedError:
            return J(409, {'error': 'its service is not running'})
        except (OSError, http.client.HTTPException):
            return J(409, {'error': 'its service did not answer in time'})
        finally:
            conn.close()
        if len(raw) > 64 * 1024:
            return J(409, {'error': 'its service answered more than 65536 bytes'})
        try:
            ans = json.loads(raw) if raw else None
        except ValueError:
            return J(409, {'error': "its service's answer is not JSON"})
        return J(200, {'ok': True, 'id': pid, 'status': status, 'body': ans})

    def ext_package_post(self, form, J, T):
        pid, action = form.get('id', ''), form.get('action', '')
        if not re.fullmatch(r'(?=.{3,63}$)[a-z0-9][a-z0-9-]*(\.[a-z0-9-]+)+', pid):
            return T(400, 'id is a package id')
        if action not in self.EXT_ACTIONS:
            return T(400, 'action is enable, disable, remove, remove-keep-data, hold-required, or hold-advisory')
        p = next((x for x in self.ext_packages if x['id'] == pid), None)
        if p is None:
            return T(409, '%s is not installed' % pid)
        if action.startswith('hold-'):
            if 'hold' not in p['grants']:
                return T(409, '%s has no hold: the operator did not grant it one' % pid)
            p['hold'] = action[5:]
        elif action.startswith('remove'):
            self.ext_packages.remove(p)
        else:
            p['enabled'] = action == 'enable'
            if p['enabled']:
                p['quarantined'] = False
        self._log('ext: %s %s (by the operator, through the panel)' % (action, pid))
        return J(200, self.ext_status_reply())

    def tokens_reply(self):
        return {'max': self.TOKENS_MAX, 'caps': list(self.TOKEN_CAPS),
                'tokens': [{k: t[k] for k in ('id', 'name', 'caps', 'created', 'last_used')}
                           for t in self.tokens]}

    def tokens_post(self, path, form, J, T):
        if path == '/tokens/revoke':
            for t in self.tokens:
                if t['id'] == form.get('id'):
                    self.tokens.remove(t)
                    return J(200, {'revoked': True})
            return T(404, 'no such token')
        name = form.get('name') or ''
        if not re.fullmatch(r'[A-Za-z0-9._-](?:[A-Za-z0-9 ._-]{0,38}[A-Za-z0-9._-])?', name):
            return T(400, "name is 1 to 40 of letters, digits, spaces, '.', '_' and '-'")
        caps = [c for c in re.split(r'[ ,]+', form.get('caps') or '') if c]
        for c in caps:
            if c not in self.TOKEN_CAPS:
                return T(400, '%s is not a capability a token can hold' % c[:40])
        if not caps:
            return T(400, 'a token holds at least one capability')
        if len(self.tokens) >= self.TOKENS_MAX:
            return T(409, 'the machine holds %d tokens at most: revoke one first' % self.TOKENS_MAX)
        if any(t['name'] == name for t in self.tokens):
            return T(400, 'a token named %s exists already' % name)
        tok = 'fft_' + os.urandom(16).hex()
        ident = os.urandom(4).hex()
        self.tokens.append({'id': ident, 'name': name,
                            'caps': [c for c in self.TOKEN_CAPS if c in caps],
                            'created': int(time.time()), 'last_used': 0,
                            'sha256': hashlib.sha256(tok.encode()).hexdigest()})
        return J(200, {'id': ident, 'token': tok})

    def _log(self, line):
        self.logtext['forgectrl'] += 'Jan  1 %s forgectrl: %s\n' % (
            time.strftime('%H:%M:%S'), line)

    # -- the clock: mock jobs advance by wall time on every request
    def _diag_log(self, el, line):
        self.diag['log'].append('%3d:%02d  %s' % (el // 60, el % 60, line))

    def _diag_end(self, el, result):
        self._diag_log(el, 'done')
        self.diag.update({'running': False, 'phase': 'done',
                          'elapsed_s': 0, 'result': result})
        self.controller = 'running'
        self.pid += 1
        self._log('diag: %s done' % self.diag['tool'])

    def _tick(self):
        now = time.time()
        d = self.diag
        if d['running']:
            el = int(now - self.diag_t0)
            d['elapsed_s'] = el
            phase = None
            for t_end, name in DIAG_PLANS[d['tool']]:
                if el < t_end:
                    phase = name
                    break
            if phase is None:
                self._diag_end(el, DIAG_RESULTS[d['tool']])
            elif phase != d['phase']:
                d['phase'] = phase
                self._diag_log(el, phase)
        u = self.update
        if u['running']:
            el = int(now - self.job_t0)
            u['elapsed'] = el
            phases = JOB_PHASES[u['kind']]
            u['phase'] = phases[min(el * len(phases) // JOB_S,
                                    len(phases) - 1)]
            if u['kind'] == 'download':
                u['progress_bytes'] = (min(el, JOB_S) * MOCK_RELEASE_BYTES
                                       // JOB_S)
            else:
                u['progress_bytes'] = min(el, JOB_S) * 25000000
            if el >= JOB_S:
                self._job_end()
        c = self.curve
        if c['state'] in ('waiting', 'recording'):
            el = int(now - self.curve_t0)
            c['elapsed_s'] = el
            if c['state'] == 'waiting' and el >= CURVE_WAIT_S:
                c['state'] = 'recording'
            if c['state'] == 'recording':
                c['samples'] = (el - CURVE_WAIT_S) * 8
                if el >= CURVE_WAIT_S + CURVE_RECORD_S:
                    c.update({'state': 'done', 'elapsed_s': 0,
                              'curve': '10:0.5,20:3,40:18,60:44,80:72,100:100',
                              'points': [{'density': 10, 'light': 0.5},
                                         {'density': 20, 'light': 3.0},
                                         {'density': 40, 'light': 18.0},
                                         {'density': 60, 'light': 44.0},
                                         {'density': 80, 'light': 72.0},
                                         {'density': 100, 'light': 100.0}]})
        p = self.prog
        if p['state'] == 'running':
            el = now - self.prog_t0
            # The runner's own M2 is the line past the program's.
            p['sent'] = p['acked'] = min(int(el * 5), p['lines'] + 1)
            p['elapsed_s'] = int(el)
            if p['acked'] > p['lines']:
                p['state'] = 'done'

    def _job_end(self):
        u, a = self.update, self.job_args
        slots = self.slots['slots']
        if u['kind'] == 'download' and a.get('probe'):
            # the release's acceptance record: refused, and nothing kept
            result = {'ok': False, 'error': 'signature verification failed - archive discarded'}
        elif u['kind'] == 'download':
            self.slots['staged']['download'] = {
                'present': True, 'bytes': 87654321, 'version': MOCK_RELEASE}
            result = {'ok': True, 'file': 'download',
                      'version': MOCK_RELEASE, 'bytes': 87654321}
        elif u['kind'] == 'apply' and a['file'] == 'upload' and self.upload_unsigned and not a.get('unsigned'):
            # an archive the release key did not sign, and no consent for it: nothing is written
            result = {'ok': False, 'error': 'archive is not signed with the ForgeFIRM release key '
                                            '(confirm_unsigned=1 to apply anyway)'}
        elif u['kind'] == 'apply':
            ver = self.slots['staged'][a['file']]['version']
            slots[a['slot']].update({'type': 'forgefirm', 'version': ver,
                                     'state': 'ok', 'kernel': 'yes'})
            result = {'ok': True, 'slot': a['slot'], 'version': ver,
                      'signed': not (a['file'] == 'upload' and self.upload_unsigned)}
        elif u['kind'] == 'factory-return':
            ver = a['archive']['version']
            slots[a['slot']].update({'type': 'factory', 'version': 'v' + ver,
                                     'state': 'ok', 'kernel': 'yes',
                                     'next': True})
            result = {'ok': True, 'slot': a['slot'], 'restored': True,
                      'factory_version': ver, 'rebooting': True}
        else:
            ver = a['archive']['version']
            slots[a['slot']].update({'type': 'factory', 'version': 'v' + ver,
                                     'state': 'ok', 'kernel': 'yes'})
            result = {'ok': True, 'slot': a['slot'], 'factory_version': ver}
        u.update({'running': False, 'phase': '', 'elapsed': 0,
                  'progress_bytes': -1, 'result': result})
        self._log('update: %s done' % u['kind'])

    def _job_start(self, kind, args, J):
        if not self.idle():
            return J(409, {'error': 'machine is not idle'})
        if self.update['running']:
            return J(409, {'error': 'an update job is already running'})
        if self.lease_refusal():
            return J(409, {'error': self.lease_refusal()})
        # update.c: each job has a number, in the 202 and in /update/status,
        # so a page acts on the result of the job it started.
        self.update.update({'running': True, 'job': self.update.get('job', 0) + 1, 'kind': kind,
                            'phase': JOB_PHASES[kind][0], 'elapsed': 0,
                            'progress_bytes': -1, 'result': None})
        self.job_t0 = time.time()
        self.job_args = args
        self._log('update: %s started' % kind)
        return J(202, {'started': True, 'job': self.update['job']})

    def _slot_target(self, form, J):
        """The a/b slot an apply or restore writes, or the daemon's
        refusal (the booted slot and the next-boot slot are never
        written)."""
        slot = form.get('slot', '')
        s = self.slots['slots'].get(slot)
        if slot not in ('a', 'b') or not s:
            return None, J(400, {'error': 'slot must be a or b'})
        if s['booted']:
            return None, J(409, {'error':
                                 'refusing to write the booted root slot'})
        if s['next']:
            return None, J(409, {'error':
                                 'refusing to write the slot selected for '
                                 'the next boot - point the next boot back '
                                 'at the running slot first'})
        return slot, None

    # -- dispatch: returns (status, headers dict, body bytes)
    # -- the dark wizards: a time-driven stand-in for wizdark.c --------
    def dark_reply(self):
        d = self.dark
        now = time.time()
        if not d['id']:
            return {'id': '', 'running': False, 'owned': False, 'mine': True, 'phase': '',
                    'progress': 0, 'elapsed_s': 0, 'log': [], 'prompt': None, 'result': None,
                    'applied': None, 'error': '', 'shots': {'lid': False, 'head': False}}
        el = now - d['started']
        prompt = None
        result = None
        phase = 'starting'
        progress = min(int(el * 20), 30)
        if d['running'] and not d['aborted']:
            spec = DARK_PROMPTS.get(d['id'])
            # A 'wait' prompt is the machine's own switch edge: the mock
            # sees it two seconds later.
            if spec and spec[0] == 'wait' and el >= DARK_PROMPT_AT + 2.0 and d['answer'] is None:
                d['answer'] = ''
                d['answered'] = now
            if spec and el >= DARK_PROMPT_AT and d['answer'] is None:
                kind, pid, text, opts = spec
                if not d['seq']:
                    d['seq'] = 1
                prompt = {'seq': d['seq'], 'id': pid, 'kind': kind, 'text': text, 'options': opts,
                          'timeout_s': 600, 'since_s': int(el - DARK_PROMPT_AT)}
                phase = text
                progress = 30
            elif (not spec and el >= DARK_PROMPT_AT + DARK_DONE_AFTER) or \
                    (spec and d['answer'] is not None and now - d['answered'] >= DARK_DONE_AFTER):
                d['running'] = False
                self.wiz['versions'][d['id']] = self.wiz_step_version(d['id'])
                self.wiz['flags'].pop(d['id'], None)
                # The intake fan count, as the daemon's check writes it.
                if d['id'] in ('airflow.intakes', 'airflow') and not self.settings.get('cool_intake_fans'):
                    self.settings['cool_intake_fans'] = '2'
                self._log('wiz %s: complete' % d['id'])
            elif spec and d['answer'] is not None:
                phase = 'finishing'
                progress = 30 + int((now - d['answered']) / DARK_DONE_AFTER * 70)
        if not d['running']:
            progress = 100 if not d['aborted'] else 0
            phase = ''
            if not d['aborted']:
                result = DARK_RESULTS.get(d['id'], {})
        # GF_MOCK_MIRROR=1 shows the run as another browser's (the mirror).
        mirror = d['running'] and os.environ.get('GF_MOCK_MIRROR') == '1' and not d.get('taken')
        return {'id': d['id'], 'running': d['running'], 'owned': bool(d['running']),
                'mine': not mirror, 'phase': phase, 'progress': progress,
                'elapsed_s': int(el), 'log': ['00:00 started', '00:01 %s' % phase] if phase else
                ['00:00 started'], 'prompt': prompt, 'result': result,
                'applied': DARK_APPLIED.get(d['id'], {}) if result is not None else None,
                'error': 'aborted' if d['aborted'] else d['error'],
                'shots': {'lid': d['id'] == 'cameras', 'head': d['id'] == 'cameras'}}

    def _dark_post(self, path, form, J):
        m = re.match(r'^/wiz/([a-z.:-]+)/(start|answer|abort|takeover)$', path)
        if not m:
            return None
        wid, action = m.group(1), m.group(2)
        d = self.dark
        w = self.wiz
        if wid not in DARK and wid not in LIVE:
            return J(404, {'error': 'no such wizard'})
        if action == 'takeover':
            d['taken'] = True
            return J(200, {'ok': True})
        if action in ('answer', 'abort') and not self.dark_reply()['mine']:
            return J(409, {'error': 'another browser is running this step; take it over to answer'})
        if action == 'start':
            if not w['pressed']:
                return J(409, {'error': 'accept the advisories first'})
            if d['running']:
                return J(409, {'error': 'a wizard is already running (%s)' % d['id']})
            # The setup cards run only with the crumb tray in (src/tray.c).
            if wid in LIVE and self.status['lens']['tray'] == 'out':
                return J(409, {'error': 'Put the crumb tray in and set Tray in on the Machine tab.'})
            if self.lease_refusal():
                return J(409, {'error': self.lease_refusal()})
            self.dark = {'id': wid, 'running': True, 'started': time.time(), 'answered': 0.0,
                         'seq': 0, 'answer': None, 'error': '', 'aborted': False}
            self._log('wiz %s: started' % wid)
            return J(200, {'started': True, 'id': wid})
        if action == 'answer':
            reply = self.dark_reply()
            if not reply['prompt'] or str(reply['prompt']['seq']) != form.get('seq', ''):
                return J(409, {'error': 'no such prompt is open'})
            value = form.get('value', '')
            if reply['prompt']['kind'] == 'jog' and value != 'Set origin':
                self._log('wiz %s: jog %s' % (wid, value))
                return J(200, {'ok': True})
            d['answer'] = value
            d['answered'] = time.time()
            return J(200, {'ok': True})
        if d['running']:
            d['running'] = False
            d['aborted'] = True
            self._log('wiz %s: aborted' % wid)
        return J(200, {'ok': True})

    def _wiz_post(self, path, form, J):
        w = self.wiz
        dark = self._dark_post(path, form, J)
        if dark is not None:
            return dark
        if path == '/wiz/advisories/accept':
            d = form.get('doc')
            if d not in self.docs:
                return J(400, {'error': 'unknown document'})
            if d in ON_DEMAND_DOCS:
                return J(400, {'error': 'this document is accepted where its feature is turned on'})
            if form.get('hash') != self.docs[d][1]:
                return J(409, {'error': 'the document changed; read it again'})
            title, consent, phrase = ADVISORY_META[d]
            if consent == 'typed' and form.get('phrase') != phrase:
                return J(400, {'error': 'type the phrase exactly as shown'})
            w['accepted'].add(d)
            w['pressed'] = False
            return J(200, self.wiz_reply())
        if path == '/wiz/advisories/press':
            if len(w['accepted']) < len(ADVISORY_DOCS):
                return J(409, {'error': 'accept every document first'})
            # The daemon refuses the press while a job would take it as its own.
            if self.press_refuse:
                self.press_refuse = False
                return J(409, {'error': 'a job waits for the button press: cancel it first'})
            w['button'] = 'waiting'
            w['press_at'] = time.time()
            return J(200, {'button': 'waiting', 'ready': False})
        if path == '/wiz/advisories/press/cancel':
            w['button'] = 'idle'
            return J(200, {'button': 'idle'})
        if path == '/wiz/advisories/press/take':
            # The daemon refuses the take of a browser whose request ended.
            if self.press_ended:
                return J(409, {'error': "this browser's request for the press ended: do not press the machine's "
                                        "button for this page until it asks again"})
            r = self.wiz_reply()
            if w['button'] == 'pressed' and not w['pressed']:
                w['pressed'] = True
                w['versions']['advisories'] = 1
                w['button'] = 'idle'
                self._log('wiz: the advisories were accepted at the machine')
            return J(200, {'button': r['button'], 'ready': self.press_ready(),
                           'accepted': w['pressed'], 'pressed': w['pressed']})
        if path == '/wiz/account':
            if not w['pressed']:
                return J(409, {'error': 'accept the advisories first'})
            name, pw = form.get('name', ''), form.get('password', '')
            if not re.match(r'^[a-z][a-z0-9_-]{1,31}$', name):
                return J(400, {'error': 'the name can hold lowercase letters, '
                                        "digits, '-' and '_'"})
            if len(pw) < 8 or pw == name:
                return J(400, {'error': 'the password must be at least 8 characters'})
            # A change of owner may take the extension tree with it: every
            # package, its data, and every key the last owner added. They
            # can hold that owner's credentials.
            # Or, keeping the packages or after a wipe that failed, every key
            # the last owner added alone.
            wiped = keys_removed = None
            if w['reset'] and form.get('wipe_extensions') == '1' and self.wipe_fails:
                wiped = {'ok': False, 'packages': 0, 'keys': 0, 'error': 'the mock refuses the wipe'}
                keys_removed = {'ok': True, 'keys': len(self.ext_keys)}
                self.ext_keys = {}
            elif w['reset'] and form.get('wipe_extensions') == '1':
                wiped = {'ok': True, 'packages': len(self.ext_packages),
                         'keys': len(self.ext_keys)}
                self.ext_packages = []
                self.ext_keys = {}
            elif w['reset'] and form.get('wipe_keys') == '1':
                keys_removed = {'ok': True, 'keys': len(self.ext_keys)}
                self.ext_keys = {}
            from_none = not w['account'] or w['reset']
            w['account'] = name
            w['reset'] = False
            w['versions']['account'] = 1
            body = {'ok': True, 'name': name}
            if from_none:
                # Made from none: every scoped token revoked, the camera key changed.
                body['tokens_revoked'] = not self.revoke_fails
                body['camera_key_rotated'] = not self.rotate_fails
            if wiped:
                body['wiped'] = wiped
            if keys_removed:
                body['keys_removed'] = keys_removed
            return 200, {'Content-Type': 'application/json',
                         'Set-Cookie': 'ffsid=' + '0' * 64 + '; Path=/; HttpOnly'
                         }, json.dumps(body).encode()
        if path == '/wiz/preferences':
            for k in ('ui_units', 'wifi_country'):
                if k in form and form[k]:
                    if not self.setting_valid(k, form[k]):
                        return J(400, {'error': 'invalid value for ' + k})
                    self.settings[k] = form[k]
            w['versions']['preferences'] = self.wiz_step_version('preferences')
            w['flags'].pop('preferences', None)      # a completed run clears its flag
            return J(200, self.wiz_reply())
        if path == '/wiz/machine':
            if form.get('model') not in ('basic', 'plus', 'pro'):
                return J(400, {'error': 'model must be basic, plus, or pro'})
            tec = form.get('tec') == '1'
            if tec and form.get('model') != 'pro':
                return J(400, {'error': 'only a Pro has a thermoelectric cooler'})
            w['machine'] = {'model': form['model'], 'tec': tec}
            self.settings['cool_tec_present'] = '1' if tec else '0'
            w['versions']['machine'] = self.wiz_step_version('machine')
            w['flags'].pop('machine', None)      # a completed run clears its flag
            return J(200, self.wiz_reply())
        if path == '/wiz/cloud':
            if form.get('enabled') == '1':
                if form.get('phrase') != 'I UNDERSTAND':
                    return J(400, {'error': 'type I UNDERSTAND to turn cloud mode on'})
                homing = form.get('homing_mode') or 'gfcloud'
                if homing not in ('gfcloud', 'manual', 'none'):
                    return J(400, {'error': 'homing_mode must be gfcloud, manual, or none'})
                self.settings['cloud_enabled'] = '1'
                self.settings['homing_mode'] = homing
            else:
                self.settings['cloud_enabled'] = '0'
                if self.settings['homing_mode'] == 'gfcloud':
                    self.settings['homing_mode'] = 'none'
                if self.settings['controller_mode'] == 'cloud':
                    self.settings['controller_mode'] = 'grbl'
                    self.mode = 'grbl'
            w['versions']['cloud'] = self.wiz_step_version('cloud')
            w['flags'].pop('cloud', None)      # a completed run clears its flag
            return J(200, self.wiz_reply())
        if path == '/wiz/complete':
            if not self.wiz_gate_open():
                return J(409, {'error': self.wiz_why()})
            w['completed'] = True
            return J(200, self.wiz_reply())
        if path == '/wiz/changed':
            for c, _, reason, wz in CHANGES:
                if c == form.get('what'):
                    for wid in wz:
                        w['flags'][wid] = reason
                    self._log('setup: %s: the steps it recommends are flagged' % reason)
                    return J(200, self.wiz_reply())
            return J(400, {'error': 'what must name a change from the menu'})
        if path == '/system/ssh':
            e = form.get('enable')
            if e not in ('0', '1'):
                return J(400, {'error': 'enable must be 0 or 1'})
            w['ssh'] = e == '1'
            self._log('ssh: %s' % ('enabled until the next reboot' if w['ssh'] else 'disabled'))
            return J(200, {'enabled': w['ssh'], 'running': w['ssh'], 'dev_image': True})
        if path == '/system/camera-key':
            if form.get('rotate') != '1':
                return J(400, {'error': 'rotate=1 required'})
            w['camkey'] = hashlib.sha256(w['camkey'].encode()).hexdigest()[:32]
            self._log('camkey: camera key rotated')
            return J(200, self._camkey_reply({}))
        if path == '/restore/factory-return':
            # update.c's order: confirm, the lease, no job (a job that would
            # take the press among them), then the press made for the
            # return's own dialog (its consent, for=factory).
            if form.get('confirm') != '1':
                return J(400, {'error': 'confirm=1 required'})
            if self.lease_refusal():
                return J(409, {'error': self.lease_refusal()})
            if not self.idle():
                return J(409, {'error': 'machine is not idle'})
            if self.job_takes_button():
                return J(409, {'error': self.job_takes_button()})
            refused = self.consent_take('factory', form)
            if refused and refused[0] == 403:
                return J(403, {'error': "press the machine's button to go back to the factory firmware, when the "
                                        'control panel asks for it', 'button': 'not pressed'})
            if refused:
                return J(refused[0], {'error': refused[1]})
            return self._job_start('factory-return',
                                   {'slot': 'b', 'archive': {'version': '2.6.0'}}, J)
        return J(404, {'error': 'mock: no such endpoint'})

    def release_reply(self):
        """GET /update/release and the replies of /update/check and
        /update/dismiss: the daemon's shape."""
        new = self.version != MOCK_RELEASE
        return {'available': True, 'version': MOCK_RELEASE,
                'current': self.version, 'new': new,
                'published': '2026-09-11T20:30:15Z',
                'bytes': MOCK_RELEASE_BYTES, 'notes': MOCK_RELEASE_NOTES,
                'detail': '', 'checked': self.rel_checked,
                'dismissed': self.dismissed == MOCK_RELEASE}

    def handle(self, method, path, q, headers, body):
        with self.lock:
            now = time.time()
            if now < self.down_until:
                return (503, {'Content-Type': 'text/plain'},
                        b'mock: the machine is restarting')
            if self.down_until:
                self.down_until = 0.0
                for k, s in self.slots['slots'].items():
                    if s.get('next'):
                        s['booted'] = True
                        self.version = s.get('version') or self.version
                    else:
                        s['booted'] = False
                self.slots['booted'] = self.slots['env'].get('mmcroot', '')
                self._log('mock: back after the restart, version %s'
                          % self.version)
            self._tick()
            return self._handle(method, path, q, headers, body)

    def _handle(self, method, path, q, headers, body):
        J = lambda code, obj: (code, {'Content-Type': 'application/json'},
                               json.dumps(obj).encode())
        T = lambda code, msg: (code, {'Content-Type': 'text/plain'},
                               msg.encode())
        cap = self.ROUTE_CAPS.get((method, path))
        tok, in_url = self.scoped_presented(cap, q, headers)
        self.scoped_pass = False
        if tok is not None:
            refusal = self.scoped_refusal(tok, cap, q, in_url)
            if refusal:
                return J(403, {'error': refusal})
            self.scoped_pass = True
        if method == 'GET':
            if path == '/extensions':
                return J(200, self.extensions_reply())
            if path == '/tokens':
                if not self._authorized(headers, q):
                    return J(403, {'error': 'authentication required'})
                return J(200, self.tokens_reply())
            if path == '/ext/status':
                if not self._authorized(headers, q):
                    return J(403, {'error': 'authentication required'})
                return J(200, self.ext_status_reply())
            if path == '/ext/catalog':
                if not self._authorized(headers, q):
                    return J(403, {'error': 'authentication required'})
                return J(200, self.ext_catalog_reply())
            if path == '/ext/settings':
                if not self._authorized(headers, q):
                    return J(403, {'error': 'authentication required'})
                p = self.ext_find(q.get('id') or '')
                if p is None or not p.get('_settings'):
                    return J(400, {'error': 'this package declares no settings'})
                return J(200, self.ext_settings_reply(p))
            if path == '/ext/ui':
                if not self._authorized(headers, q):
                    return J(403, {'error': 'authentication required'})
                pid = q.get('id') or ''
                p = self.ext_find(pid)
                if p is None:
                    return J(404, {'error': 'that package is not installed'})
                if not p['enabled']:
                    return J(404, {'error': 'this package is disabled: its interface is not served'})
                page = self.ext_page(p)
                if page is None:
                    return J(404, {'error': 'this package has no interface'})
                return J(200, {'ok': True, 'id': pid, 'bytes': len(page.encode('utf-8')), 'html': page})
            if path == '/settings':
                return J(200, self.settings_reply())
            if path == '/status':
                if time.time() < self.status_down_until:
                    return T(503, 'mock: no answer')
                return J(200, self.status_reply())
            if path == '/mode':
                return J(200, self.mode_reply())
            if path == '/events':
                # The greeting, then the end of the response: the mock has no
                # edges to report, and a client's EventSource comes back
                # after the retry interval, as it would after any drop.
                return 200, {'Content-Type': 'text/event-stream',
                             'Cache-Control': 'no-store'}, (
                    b'retry: 5000\nevent: hello\ndata: {"max_streams":3}\n\n')
            if path == '/motion/sender':
                return J(200, self.sender_out_reply())
            if path == '/motion/state':
                if self.mode != 'grbl' or self.controller != 'running':
                    return T(409, 'the GRBL controller is not running')
                st = self.status
                return J(200, {
                    'state': self.motion_state or ('Alarm' if st['motors_released'] else 'Idle'),
                    'sender': False, 'port_jog': False,
                    'released': st['motors_released'],
                    'mpos': [st['pos']['x'], st['pos']['y'], st['pos']['z']],
                    'homed': st['homed_axes'], 'tray': st['lens']['tray']})
            if path == '/cam/status':
                return J(200, self.cam_reply())
            if path in ('/cam/snapshot', '/cam/stream') or (
                    path == '/' and q.get('action') in ('snapshot',
                                                        'stream')):
                # background=1 is a capture nobody is waiting for. The
                # machine refuses one while a job is armed: a capture
                # costs kernel-side work beside the step stream.
                if path == '/cam/snapshot':
                    bad = self.snapshot_bad(q)
                    if bad:
                        return T(400, bad)
                if path == '/cam/snapshot' and q.get('background') == '1' \
                        and self.rep_armed:
                    return T(409, 'a job is armed: a background capture '
                                  'waits until the window closes')
                if path == '/cam/snapshot' and q.get('cam') == 'head':
                    return 200, {'Content-Type': 'image/png'}, mock_head_png(
                        self.status['pos'], q.get('res', 'full') == 'full',
                        int(q['lamp']) if (q.get('lamp') or '').isdigit() else -1, self.burn_marks)
                svg = MOCK_SVG % time.strftime('%H:%M:%S')
                return 200, {'Content-Type': 'image/svg+xml'}, svg.encode()
            if path == '/cam/h264':
                return T(503, 'H.264 stream unavailable (the MJPEG stream '
                              'still works)')
            if path == '/grbl/settings':
                if not (self.mode == 'grbl' and self.controller == 'running'):
                    return T(404, 'no grbl controller')
                return T(200, '$0=10\n$1=255\n$32=1\n$35=10\n')
            if path == '/curve/status':
                return J(200, self.curve)
            if path == '/job':
                return J(200, self.prog)
            if path == '/curve/ladder.gcode':
                return 200, {'Content-Type': 'text/plain',
                             'Content-Disposition':
                             'attachment; filename="dose-ladder.gcode"'
                             }, b'; mock ladder\nG21\nM3\nS1000\nM5\n'
            if path == '/diag/status':
                return J(200, self.diag)
            if path == '/cool/status':
                return J(200, self.cool_reply())
            if path == '/cool/flow':
                on = self.settings.get('cool_flow_watch') == '1'
                return J(200, {'watch': 'hold' if on else 'off', 'halted': False, 'why': '',
                               'duty': 3.31 if on else None,
                               'duty_10s': 3.30 if on else None, 'ref': 3.32 if on else None,
                               'fall': 0.004 if on else None, 'rest_c': 0.012 if on else None,
                               'hold_c': float(self.settings.get('cool_flow_hold_c') or 1.0),
                               'duty_min': float(self.settings.get('cool_flow_duty_min') or 0.0),
                               'duty_max': float(self.settings.get('cool_flow_duty_max') or 15.0)})
            if path == '/slots':
                return J(200, self.slots)
            if path == '/update/status':
                return J(200, self.update)
            if path == '/update/release':
                return J(200, self.release_reply())
            # Token-gated reads: log content and the fuse identity.
            if path in ('/logs', '/logs/tail', '/fuse-identity'):
                if not self._authorized(headers, q):
                    return J(403, {'error': 'authentication required'})
            if path == '/logs':
                return J(200, self._logs_json())
            if path == '/logs/tail':
                if 'name' not in q:
                    return T(400, 'name required')
                tail = self._tail_json(q)
                if tail is None:
                    return T(404, 'unknown logger')
                return J(200, tail)
            if path == '/fuse-identity':
                if self.job_takes_button():
                    return T(409, self.job_takes_button())
                if q.get('consent') is None:
                    return T(403, "press the machine's button to reveal the fuse identity, when the panel asks for it")
                refused = self.consent_take('fuse', q)
                if refused:
                    return T(*refused)
                return J(200, {'serial': '123456789', 'hostname': 'ABC-123',
                               'password': '0123456789abcdef' * 4})
            if path == '/wiz':
                return J(200, self.wiz_reply())
            if path == '/wiz/dark':
                return J(200, self.dark_reply())
            if path == '/wiz/sheet.svg':
                card = q.get('card', '')
                if card not in LIVE:
                    return J(404, {'error': 'no such card'})
                return 200, {'Content-Type': 'image/svg+xml', 'Cache-Control': 'no-store'}, \
                    sheet_svg(card).encode()
            if path == '/wiz/sheet.gcode':
                card = q.get('card', '')
                if card not in LIVE:
                    return J(404, {'error': 'no such card'})
                body = ('; ForgeFIRM setup: %s (mock)\nM3 S400\nG0 X10 Y10\nG1 X190 Y10 F3000\n'
                        'G1 X190 Y140 F3000\nG1 X10 Y140 F3000\nG1 X10 Y10 F3000\nM5\n' % card)
                return 200, {'Content-Type': 'text/plain; charset=utf-8', 'Cache-Control': 'no-store'}, \
                    body.encode()
            if path == '/wiz/shot':
                if self.dark['id'] != 'cameras':
                    return J(404, {'error': 'no snapshot yet'})
                svg = MOCK_SVG % ('%s camera' % q.get('cam', 'lid'))
                return 200, {'Content-Type': 'image/svg+xml', 'Cache-Control': 'no-store'}, svg.encode()
            if path == '/wiz/record':
                # The daemon takes a login session or the token; the mock
                # is always logged in.
                hdrs = {'Content-Type': 'application/json', 'Cache-Control': 'no-store'}
                if 'download' in q:
                    hdrs['Content-Disposition'] = \
                        'attachment; filename="forgefirm-setup-%s.json"' % MOCK_SHEET_ID
                return 200, hdrs, json.dumps(self.wiz_record(), indent=2).encode()
            if path == '/wiz/record.html':
                return 200, {'Content-Type': 'text/html; charset=utf-8',
                             'Cache-Control': 'no-store'}, self.wiz_record_html().encode()
            if path == '/wiz/advisories/press':
                r = self.wiz_reply()
                return J(200, {'button': r['button'], 'accepted': self.wiz['pressed'],
                               'ready': self.press_ready(), 'asked_by_other': False})
            if path.startswith('/advisories/'):
                d = path[len('/advisories/'):]
                if d not in self.docs:
                    return J(404, {'error': 'no such document'})
                return 200, {'Content-Type': 'text/markdown; charset=utf-8',
                             'ETag': self.docs[d][1]}, self.docs[d][0]
            if path == '/system/ssh':
                if not self._authorized(headers, q):
                    return J(403, {'error': 'authentication required'})
                return J(200, {'enabled': self.wiz['ssh'], 'running': self.wiz['ssh'],
                               'dev_image': True})
            if path == '/system/camera-key':
                if not self._authorized(headers, q):
                    return J(403, {'error': 'authentication required'})
                return J(200, self._camkey_reply(headers))
            if path == '/system/licenses':
                return 200, {'Content-Type': 'application/gzip',
                             'Content-Disposition':
                             'attachment; filename="forgefirm-licenses-mock.tar.gz"'
                             }, self._license_bundle()
            if path == '/cert':
                return 200, {'Content-Type': 'text/html; charset=utf-8'}, (
                    '<!doctype html><title>ForgeFIRM certificate</title>'
                    '<h1>This machine\'s certificate</h1><dl><dt>SHA-256</dt><dd><code>'
                    + MOCK_FINGERPRINT + '</code></dd><dt>Names</dt><dd>'
                    + MOCK_HOSTNAME + '</dd></dl>'
                    '<p><a href="/cert.pem">Download the certificate (PEM)</a></p>').encode()
            if path == '/cert.pem':
                return 200, {'Content-Type': 'application/x-pem-file'}, (
                    '-----BEGIN CERTIFICATE-----\nbW9jaw==\n-----END CERTIFICATE-----\n'
                    ).encode()
            if path == '/licenses':
                return 200, {'Content-Type': 'text/html; charset=utf-8'}, (
                    '<!doctype html><title>ForgeFIRM licenses</title><h1>Licenses</h1>'
                    '<p><a href="/system/licenses">download the license bundle (.tar.gz)</a></p>'
                    '<pre>' + MOCK_MANIFEST + '</pre>').encode()
            if path == '/system/licenses/manifest':
                return 200, {'Content-Type': 'text/plain; charset=utf-8'}, MOCK_MANIFEST.encode()
            if path in ('/setup', '/login'):
                return T(200, 'mock: the dev server serves this page from src/ui/')
            return J(404, {'error': 'mock: no such endpoint'})

        if method != 'POST':
            return J(405, {'error': 'method not allowed'})

        form = dict(q)
        ctype = headers.get('Content-Type', '')
        if body and ctype.startswith('application/x-www-form-urlencoded'):
            form.update(parse_qsl(body.decode('utf-8', 'replace'),
                                  keep_blank_values=True))
        form.pop('token', None)

        # The controller's job-state report: loopback-only on the
        # machine, no token, and the running controller's alone: the
        # supervisor's per-spawn secret (src/super.c), which the mock's
        # "controller" is handed as MOCK_REPORT_SECRET.
        if path == '/cool/state':
            if headers.get('X-ForgeFIRM-Report') != MOCK_REPORT_SECRET:
                return T(403, "the report channel is the running controller's alone")
            mode = form.get('mode')
            if mode is None:
                return T(400, 'mode is required')
            if mode not in ('idle', 'run', 'cooldown'):
                return T(400, 'mode must be idle, run or cooldown')
            self.report_at = time.time()
            self.rep_armed = form.get('armed', '0') not in ('', '0')
            self.rep_mode = mode
            return J(200, {'ok': True})

        # The panel's consent (main.c, cb_button_reserve): one hold dialog
        # registers what its press is for (for=<kind> and the parameters its
        # action carries) under the caller's own name (id), each renewal good
        # for 10 s; ready once it has stood 1 s with no job taking the press,
        # pressed once the mock's button is held then. One consent at a time:
        # this browser's next dialog replaces its own. An ended one's name
        # registers nothing again. A package's page reserves nothing.
        if path == '/button/reserve':
            on, nonce = form.get('on'), form.get('id') or ''
            if on not in ('0', '1'):
                return T(400, 'on must be 0 or 1')
            if form.get('pkg') is not None:
                return T(409, "a package's page reserves nothing: reload the control panel")
            if not re.fullmatch(r'[A-Za-z0-9_-]{1,32}', nonce):
                return T(400, "id names the prompt: 1 to 32 of letters, digits, '-' and '_'")
            now = time.monotonic()
            table = self.panel_res
            if on == '1':
                kind = form.get('for')
                subject, why = self.consent_subject(kind, form)
                if why:
                    return T(400, why)
                if nonce in self.consent_ended:
                    return T(409, self.consent_ended[nonce])
                if nonce in table and table[nonce][1] > now and nonce in self.consents:
                    if self.consents[nonce] != (kind, subject):
                        self.consent_end(nonce, 'the press was asked for something else: start it again from the '
                                                'control panel')
                        return T(409, self.consent_ended[nonce])
                    table[nonce][1] = now + 10.0
                else:
                    for other in [n for n in self.consents if n != nonce]:
                        self.consent_end(other, 'another dialog of this session asked for the press: start it again '
                                                'from the control panel')
                    table[nonce] = [now, now + 10.0]
                    self.consents[nonce] = (kind, subject)
            elif nonce in self.consents:
                self.consent_end(nonce, 'the dialog was closed: start it again from the control panel')
            else:
                table.pop(nonce, None)
            reserved, in_force, pressed = self.consent_state(nonce)
            waits = self.job_takes_button() if reserved else None
            return J(200, {'reserved': reserved, 'ready': bool(in_force and not pressed), 'pressed': pressed,
                           'waits': waits or ''})

        if path == '/login':
            w = self.wiz
            if w['account'] and form.get('name') == w['account'] and \
                    form.get('password') == 'correct horse':
                return 200, {'Content-Type': 'application/json',
                             'Set-Cookie': 'ffsid=' + '0' * 64 + '; Path=/; HttpOnly'
                             }, b'{"ok":true}'
            return J(401, {'error': 'wrong name or password'})
        if path == '/logout':
            return J(200, {'ok': True})

        if not self._authorized(headers, q):
            return J(403, {'error': 'authentication required'})

        if path == '/cool/attention/ack':
            if self.cool_demo == 'live':
                return T(409, 'the failure still stands')
            if self.cool_demo == 'ack':
                self.cool_demo = ''
            return J(200, {'acknowledged': True})
        if path == '/cool/notices/dismiss':
            upto = form.get('upto')
            n = (1 << 32) if upto is None else int(upto) if upto.isdigit() else 0
            self.notices_seen = max(self.notices_seen, n)
            return J(200, {'dismissed': True})
        # The quiet hold for a listening (the bench tools): every fan off,
        # with pump=1 the pump and the TEC too; idle machine only.
        if path == '/cool/quiet':
            on = form.get('on')
            pump = form.get('pump')
            if on not in ('0', '1'):
                return T(400, 'on must be 0 or 1')
            if pump is not None and pump not in ('0', '1'):
                return T(400, 'pump must be 0 or 1')
            self.quiet_hold = on == '1'
            return J(200, {'quiet_hold': self.quiet_hold})

        if path.startswith('/wiz/') or path in ('/system/ssh', '/system/camera-key') or \
                path == '/restore/factory-return':
            return self._wiz_post(path, form, J)

        if path == '/settings':
            print('mock: POST /settings %s' % json.dumps(form), flush=True)
            if self.lease_refusal(locks=True):
                return T(409, self.lease_refusal(locks=True) + ' - settings are locked')
            if not self.idle():
                return T(409, 'machine is not idle - settings are locked')
            known = [k for k in SETTINGS_KEYS if k in form]
            if not known:
                return T(400, 'no known setting in request')
            for k in known:
                if form[k] and not self.setting_valid(k, form[k]):
                    return T(400, 'invalid value for %s' % k)
            # The tray offset changes only while the tray is in (src/tray.c).
            if 'tray_offset_mm' in form and self.status['lens']['tray'] == 'out' and \
                    form['tray_offset_mm'] != self.settings.get('tray_offset_mm', ''):
                return T(409, 'set the tray in first: the tray offset changes only while the tray is in')
            # cloud_enabled is the cloud step's decision: on takes the
            # typed phrase here too, off sweeps the cloud choices
            if form.get('cloud_enabled') == '1' and self.settings.get('cloud_enabled') != '1' \
                    and form.get('phrase') != 'I UNDERSTAND':
                return T(400, 'type I UNDERSTAND to turn cloud mode on')
            # ext_enabled is turned on over its own advisory: the hash of
            # the text as it stands, and the typed phrase
            if form.get('ext_enabled') == '1' and self.settings.get('ext_enabled') != '1':
                if form.get('advisory') != self.docs['extensions'][1]:
                    return T(409, 'read the Extensions advisory first: turning extensions on agrees to it')
                if form.get('phrase') != 'I UNDERSTAND':
                    return T(400, 'type I UNDERSTAND to turn extensions on')
            # A provider whose extension is off does not exist, and an
            # extension that goes off takes down what pointed at it
            # (src/builtin.c: the request's own enable counts).
            for e in self.BUILTIN_EXT:
                now = form.get(e['enable_key']) or self.settings.get(e['enable_key'])
                for r in e['roles']:
                    if now != '1' and form.get(r['select_key']) == r['provider']:
                        return T(409, r['refusal'])
            if form.get('ext_enabled') == '1' and self.settings.get('ext_enabled') != '1':
                self.wiz['on_demand']['extensions'] = self.docs['extensions'][1]
                self._log('settings: the Extensions advisory was accepted (typed)')
            for k in known:
                self.settings[k] = form[k]
                self._log('%s %s' % (k, 'cleared' if not form[k] else
                                     'set' if k in SECRET_KEYS else form[k]))
            for e in self.BUILTIN_EXT:
                if form.get(e['enable_key']) != '0':
                    continue
                for r in e['roles']:
                    if r['select_key'] not in form and self.settings.get(r['select_key']) == r['provider']:
                        self.settings[r['select_key']] = r['fallback']
                        self._log('%s %s (its extension was turned off)' % (r['select_key'], r['fallback']))
            return J(200, self.settings_reply())
        if path == '/mode':
            m = form.get('controller')
            if m is None:
                return T(400, 'controller is required')
            if m not in ('grbl', 'cloud'):
                return T(400, 'mode must be grbl or cloud')
            if self.lease_refusal():
                return T(409, self.lease_refusal())
            # the kernel in a stepper fault is not idle
            if not self.idle() or self.stepper_fault:
                self.retried = '/mode'
                return T(409, 'machine is not idle')
            self.retried = '/mode'
            self.mode = m
            self.settings['controller_mode'] = m
            self.controller = 'running'
            self.pid += 1
            self.motion = 'unverified'
            self._log('super: mode -> %s' % m)
            return J(200, self.mode_reply())
        if path == '/motion/sender':
            return self.sender_post(form, J, T)
        if path.startswith('/motion/'):
            return self.motion_post(path[8:], form, J, T)
        if path == '/controller/stop':
            self.controller = 'standby'
            self.pid = 0
            self.report_at = None
            self._log('super: controller stopped')
            return J(200, {'stopped': True})
        if path == '/controller/start':
            if self.lease_refusal(locks=True):
                return T(409, self.lease_refusal(locks=True))
            # the retry: the probe's enable clears a stepper fault whose
            # lines have cleared, and the controller starts behind it
            self.retried = '/controller/start'
            self.stepper_fault = False
            if self.motion == 'fault':
                self.motion = 'verified'
            self.controller_start()
            return J(200, {'started': True})
        if path.startswith('/diag/') and path != '/diag/abort':
            tool = path[6:]
            if tool not in DIAG_TOOLS:
                return T(400, 'unknown diagnostic')
            if self.diag['running']:
                return T(409, 'a diagnostic is already running')
            if not self.idle():
                return T(409, 'machine is not idle')
            if self.lease_refusal():
                return T(409, self.lease_refusal())
            if self.diag_engine_busy:
                self.diag_engine_busy -= 1
                return T(409, 'machine is not idle')
            self.diag.update({'running': True, 'tool': tool, 'phase': '',
                              'elapsed_s': 0, 'log': [], 'result': None})
            self.diag_t0 = time.time()
            self.controller = 'standby'
            self.pid = 0
            self._log('diag: %s started' % tool)
            return J(202, {'started': True})
        if path == '/diag/abort':
            if self.diag['running']:
                self._diag_end(self.diag['elapsed_s'],
                               {'error': 'aborted by operator'})
            return J(200, {'aborting': True})
        if path == '/curve/record':
            if self.curve['state'] in ('waiting', 'recording'):
                return T(409, 'a recording is already running')
            if self.lease_refusal():
                return T(409, self.lease_refusal())
            if self.grbl_report['sender']['connected']:
                return T(409, 'a sender is connected to the machine - close it first')
            self.curve.update({'state': 'waiting', 'reason': '',
                               'elapsed_s': 0, 'samples': 0, 'curve': '',
                               'points': []})
            self.curve_t0 = time.time()
            return J(200, self.curve)
        if path in ('/tokens', '/tokens/revoke'):
            return self.tokens_post(path, form, J, T)
        if path == '/ext/settings':
            p = self.ext_find(form.get('id') or '')
            if p is None or not p.get('_settings'):
                return J(400, {'error': 'this package declares no settings'})
            if 'set' in form:
                bad = self.ext_settings_patch(p, form.get('set'))
                if bad:
                    return J(400, {'error': bad})
            return J(200, self.ext_settings_reply(p))
        if path == '/ext/package':
            return self.ext_package_post(form, J, T)
        if path == '/ext/call':
            return self.ext_call_post(form, J)
        if path == '/ext/dest':
            return self.ext_dest_post(form, J)
        if path == '/ext/upload':
            return self.ext_upload_post(body, J, T)
        if path == '/ext/upload/discard':
            self.ext_staged = False
            return J(200, {'discarded': True})
        if path == '/ext/install':
            return self.ext_install_post(form, J, T)
        if path in ('/ext/catalog/refresh', '/ext/catalog/get'):
            return self.ext_catalog_post(path, form, J, T)
        if path in ('/ext/key', '/ext/key/remove'):
            return self.ext_key_post(path, form, J, T)
        if path == '/job':
            return self.job_post(headers, body, J, T)
        if path == '/job/abort':
            if self.prog['state'] != 'running':
                return T(409, 'no job is running')
            self.prog.update({'state': 'failed', 'reason': 'aborted',
                              'elapsed_s': int(time.time() - self.prog_t0)})
            return J(200, self.prog)
        if path == '/curve/stop':
            if self.curve['state'] == 'waiting':
                self.curve.update({'state': 'failed', 'elapsed_s': 0,
                                   'reason': 'stopped before the ladder '
                                             'fired'})
            elif self.curve['state'] == 'recording':
                self.curve_t0 -= CURVE_RECORD_S
                self._tick()
            return J(200, self.curve)
        if path == '/boot':
            if self.lease_refusal():
                return J(409, {'error': self.lease_refusal()})
            if not self.idle():
                return J(409, {'error': 'machine is not idle'})
            if self.job_takes_button():
                return J(409, {'error': self.job_takes_button()})
            t = form.get('target', '')
            if t not in SLOT_TARGETS:
                return J(400, {'error': 'target must be sd, a, b, or legacy'})
            if t not in self.slots['slots']:
                return J(409, {'error': 'boot selection failed',
                               'detail': '%s is not present' % t})
            for k, s in self.slots['slots'].items():
                s['next'] = (k == t)
            self.slots['env']['mmcroot'] = SLOT_TARGETS[t]
            return J(200, {'ok': True, 'target': t,
                           'detail': 'next boot: %s' % SLOT_TARGETS[t]})
        if path == '/system/reboot':
            if self.lease_refusal():
                return J(409, {'error': self.lease_refusal()})
            if self.reboot_refuse:
                return J(409, {'error': 'a Grbl sender is connected to the machine: finish its job and close '
                                        'the sender first'})
            if not self.idle():
                return J(409, {'error': 'machine is not idle'})
            if self.job_takes_button():
                return J(409, {'error': self.job_takes_button()})
            if form.get('confirm') != '1':
                return J(400, {'error': 'confirm=1 required'})
            self._log('system: reboot requested (mock: down for %d s)'
                      % MOCK_REBOOT_S)
            self.down_until = time.time() + 1.5 + MOCK_REBOOT_S
            return J(200, {'rebooting': True})
        if path == '/system/reset':
            # update.c's order: confirm, the lease, an idle machine, a job
            # that would take the button hold, an update job, the next
            # boot (slotcalc.c: it must come back to the booted slot), and
            # the button last (its refusal names it). The mock keeps its
            # settings.
            if form.get('confirm') != '1':
                return J(400, {'error': 'confirm=1 required'})
            if self.lease_refusal():
                return J(409, {'error': self.lease_refusal()})
            if not self.idle():
                return J(409, {'error': 'machine is not idle'})
            if self.job_takes_button():
                return J(409, {'error': self.job_takes_button()})
            if self.update['running']:
                return J(409, {'error': 'an update job is running'})
            booted = [k for k, s in self.slots['slots'].items() if s.get('booted')]
            if not booted:
                return J(409, {'error': 'the next boot cannot be read'})
            if [k for k, s in self.slots['slots'].items() if s.get('next')][:1] != booted[:1]:
                return J(409, {'error': 'the next boot is set to the other slot: set it back to this one first'})
            refused = self.consent_take('reset', form)
            if refused and refused[0] == 403:
                return J(403, {'error': "press the machine's button to reset every setting, when the control panel "
                                        'asks for it', 'button': 'not pressed'})
            if refused:
                return J(refused[0], {'error': refused[1]})
            self._log('system: every setting is reset at the next boot '
                      '(mock: down for %d s, nothing reset)' % MOCK_REBOOT_S)
            self.down_until = time.time() + 1.5 + MOCK_REBOOT_S
            return J(200, {'rebooting': True, 'reset': True})
        if path == '/update/check':
            self.rel_checked = int(time.time())
            return J(200, self.release_reply())
        if path == '/update/dismiss':
            v = form.get('version')
            if v is None:
                return J(400, {'error': 'version required (empty to undo)'})
            if v and not re.match(r'^[A-Za-z0-9._+-]+$', v):
                return J(400, {'error': 'version is not a release tag'})
            self.dismissed = v
            return J(200, self.release_reply())
        if path == '/update/download':
            probe = form.get('probe', '')
            if probe not in ('', '0', '1'):
                return J(400, {'error': 'probe is 1 or 0'})
            return self._job_start('download', {'probe': probe == '1'}, J)
        if path == '/update/apply':
            # update.c's order: the slot's name, the file, the staged
            # archive, the consent for an unsigned one (a job that would
            # take the button hold, then the button), the slot's guards.
            if form.get('slot', '') not in ('a', 'b') or form.get('slot') not in self.slots['slots']:
                return J(400, {'error': 'slot must be a or b'})
            f = form.get('file', '')
            if f not in ('download', 'upload'):
                return J(400, {'error': 'file must be download or upload'})
            if not self.slots['staged'][f]['present']:
                return J(404, {'error': 'staged archive not found'})
            unsigned = form.get('confirm_unsigned') == '1'
            downgrade = form.get('downgrade') == '1'
            if unsigned or downgrade:
                if self.job_takes_button():
                    return J(409, {'error': self.job_takes_button()})
                refused = self.consent_take('firmware', form)
                if refused and refused[0] == 403:
                    return J(403, {'error': "press the machine's button to install unsigned firmware, when the "
                                            'control panel asks for it' if unsigned else
                                            "press the machine's button to install an older version, when the "
                                            'control panel asks for it', 'button': 'not pressed'})
                if refused:
                    return J(refused[0], {'error': refused[1]})
            slot, err = self._slot_target(form, J)
            if err:
                return err
            return self._job_start('apply', {'slot': slot, 'file': f, 'unsigned': unsigned,
                                             'downgrade': downgrade, 'sha256': form.get('sha256', '')}, J)
        if path == '/update/upload':
            if self.lease_refusal():
                return J(400, {'error': self.lease_refusal()})
            self.slots['staged']['upload'] = {
                'present': True, 'bytes': len(body), 'version': MOCK_RELEASE}
            self.upload_unsigned = os.environ.get('GF_MOCK_UNSIGNED') == '1'
            return J(200, {'ok': True, 'file': 'upload', 'bytes': len(body),
                           'version': MOCK_RELEASE,
                           'signature': 'unsigned' if self.upload_unsigned else 'forgefirm'})
        if path == '/restore/factory':
            slot, err = self._slot_target(form, J)
            if err:
                return err
            f = form.get('file', '')
            if not f.startswith('factory-rootfs-'):
                return J(400, {'error': 'file must be a factory-rootfs '
                                        'archive name'})
            arch = [a for a in self.slots['archives'] if a['file'] == f]
            if not arch:
                return J(404, {'error': 'archive not found'})
            return self._job_start('restore',
                                   {'slot': slot, 'archive': arch[0]}, J)
        if path == '/logs/export':
            if not self.idle():
                return T(409, 'the machine is busy; export logs when it is '
                              'idle')
            full = form.get('sanitize', '1') in ('0', 'false', 'no')
            name = 'forgefirm-logs-%s%s.tar.gz' % (
                time.strftime('%Y%m%d-%H%M%S'), '-full' if full else '')
            return 200, {'Content-Type': 'application/gzip',
                         'Content-Disposition':
                         'attachment; filename="%s"' % name,
                         }, self._export_targz()
        return J(404, {'error': 'mock: no such endpoint'})


# ------------------------------------------------------------ server
class BoundedReader:
    """read(n) over a socket file, capped at Content-Length bytes so
    http.client can stream a request body upstream without waiting for
    a socket EOF that keep-alive never delivers."""

    def __init__(self, f, remaining):
        self.f = f
        self.remaining = remaining

    def read(self, n=-1):
        if self.remaining <= 0:
            return b''
        if n is None or n < 0 or n > self.remaining:
            n = self.remaining
        data = self.f.read(n)
        self.remaining -= len(data)
        return data


class Handler(BaseHTTPRequestHandler):
    server_version = 'forgectrl-devserver'
    protocol_version = 'HTTP/1.0'      # one request per connection

    # shared state, set by main()
    cfg = None
    panel = None
    mock = None
    verbose = False
    bundled = False

    # -- entry points
    def do_GET(self):
        self._route()

    def do_POST(self):
        self._route()

    def do_HEAD(self):
        self._route()

    def do_PUT(self):
        self._route()

    def do_DELETE(self):
        self._route()

    def log_message(self, fmt, *args):     # quiet the default access log
        pass

    def _say(self, msg):
        print('%s %s' % (time.strftime('%H:%M:%S'), msg), flush=True)

    # -- routing
    def _route(self):
        u = urlsplit(self.path)
        q = dict(parse_qsl(u.query, keep_blank_values=True))
        try:
            if u.path == '/__dev/watch':
                return self._watch(q)
            if u.path == '/' and 'action' not in q and \
                    self.command in ('GET', 'HEAD'):
                return self._panel()
            if u.path in ('/setup', '/login') and self.command in ('GET', 'HEAD'):
                return self._page('wizard.html' if u.path == '/setup' else 'login.html')
            if self.command in ('GET', 'HEAD') and not self.bundled and \
                    os.path.splitext(u.path)[1] in CONTENT_TYPES and \
                    self.panel.path(u.path[1:]):
                return self._file(u.path[1:])
            if self.cfg.mock:
                return self._mock(u.path, q)
            return self._proxy(u)
        except ConnectionError:
            pass                       # browser went away; nothing to do

    def _send(self, code, headers, body):
        self.send_response(code)
        for k, v in headers.items():
            self.send_header(k, v)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        if self.command != 'HEAD':
            self.wfile.write(body)

    def _json(self, code, obj):
        self._send(code, {'Content-Type': 'application/json'},
                   json.dumps(obj).encode())

    def _watch(self, q):
        seen = q.get('v', '')
        v = self.panel.wait_change(seen, WATCH_HOLD_S)
        self._json(200, {'v': v})

    def _token_label(self):
        if self.cfg.mock:
            return self.mock.token, 'mock backend'
        token = self.cfg.token
        label = self.cfg.upstream()[2]
        if not token:
            label += ' (no GF_TOKEN: writes will be refused)'
        return token, label

    def _page(self, name):
        """The setup and login pages as the daemon serves them, with the
        token spliced; their CSS and JS come as files (dev default). """
        token, label = self._token_label()
        try:
            page = self.panel.text(name).replace(TOKEN_MARK, token or '', 1)
        except OSError as e:
            return self._send(500, {'Content-Type': 'text/plain'},
                              ('devserver: %s\n' % e).encode())
        badge = BADGE_HTML % {'bg': '#c7760a' if self.cfg.mock else '#3d854d',
                              'label': html_escape(label)}
        k = page.rfind('</body>')
        page = page + badge if k < 0 else page[:k] + badge + page[k:]
        self._send(200, dict(PAGE_HEADERS), page.encode('utf-8'))

    def _panel(self):
        token, label = self._token_label()
        try:
            page = self.panel.render(token, label, self.cfg.mock,
                                     self.bundled)
        except (OSError, ValueError) as e:
            self._say('panel: %s' % e)
            return self._send(500, {'Content-Type': 'text/plain'},
                              ('devserver: %s\n' % e).encode())
        if self.verbose:
            self._say('panel: served %d bytes%s'
                      % (len(page), ' (bundled)' if self.bundled else ''))
        self._send(200, dict(PAGE_HEADERS), page.encode('utf-8'))

    def _file(self, name):
        """A file from src/ui/, with the token substituted in text."""
        ext = os.path.splitext(name)[1]
        data = self.panel.read(name)
        if ext in ('.html', '.css', '.js'):
            token = self._token_label()[0]
            data = data.decode('utf-8').replace(TOKEN_MARK, token or '',
                                                1).encode('utf-8')
        if self.verbose:
            self._say('panel: %s (%d B)' % (name, len(data)))
        self._send(200, {'Content-Type': CONTENT_TYPES[ext]}, data)

    def _read_body(self):
        n = int(self.headers.get('Content-Length') or 0)
        return self.rfile.read(n) if n > 0 else b''

    def _mock(self, path, q):
        body = self._read_body() if self.command in ('POST', 'PUT') \
            else b''
        code, hdrs, out = self.mock.handle(self.command, path, q,
                                           self.headers, body)
        if self.verbose or self.command != 'GET' or code >= 400:
            self._say('mock  %s %s -> %d' % (self.command, self.path, code))
        self._send(code, hdrs, out)

    # -- proxy
    def _proxy(self, u):
        ip, port, disp = self.cfg.upstream()
        streaming = u.path in STREAM_PATHS or (
            u.path == '/' and 'action=stream' in u.query)
        timeout = None if streaming else PROXY_TIMEOUT_S

        hdrs = {}
        for k, v in self.headers.items():
            if k.lower() not in DROP_REQ_HEADERS:
                hdrs[k] = v
        hdrs['Host'] = '%s:%d' % (ip, port) if port != 80 else ip
        hdrs['Connection'] = 'close'

        body = None
        n = int(self.headers.get('Content-Length') or 0)
        if n > 0:
            body = BoundedReader(self.rfile, n)
            hdrs['Content-Length'] = str(n)
        elif self.command in ('POST', 'PUT'):
            hdrs['Content-Length'] = '0'

        t0 = time.time()
        if port == 80:
            conn = http.client.HTTPConnection(ip, port, timeout=timeout)
        else:
            # The machine signs its own certificate: no verification here,
            # the dev server talks to the address the operator typed.
            ctx = ssl._create_unverified_context()
            conn = http.client.HTTPSConnection(ip, port, timeout=timeout,
                                               context=ctx)
        try:
            conn.request(self.command, self.path, body=body, headers=hdrs)
            resp = conn.getresponse()
        except (OSError, http.client.HTTPException) as e:
            conn.close()
            self._say('proxy %s %s -> unreachable (%s: %s)'
                      % (self.command, self.path, disp, e))
            return self._json(502, {'error': 'devserver: cannot reach %s '
                                             '(%s)' % (disp, e)})

        self.send_response(resp.status, resp.reason)
        for k, v in resp.getheaders():
            if k.lower() not in DROP_RESP_HEADERS:
                self.send_header(k, v)
        clen = resp.getheader('Content-Length')
        if clen is not None and not resp.chunked:
            self.send_header('Content-Length', clen)
        self.send_header('Connection', 'close')
        self.end_headers()

        sent = 0
        closed = ''
        try:
            if self.command != 'HEAD':
                while True:
                    chunk = resp.read1(65536)
                    if not chunk:
                        break
                    self.wfile.write(chunk)
                    sent += len(chunk)
                    if streaming:
                        self.wfile.flush()
        except ConnectionError:
            closed = ', client closed'    # a stream ended by the browser
        except (OSError, http.client.HTTPException) as e:
            closed = ', upstream error: %s' % e
        finally:
            conn.close()

        if self.verbose or self.command != 'GET' or resp.status >= 400 \
                or streaming:
            self._say('proxy %s %s -> %d %s (%d B, %d ms%s)'
                      % (self.command, self.path, resp.status, resp.reason,
                         sent, int((time.time() - t0) * 1000), closed))


# -------------------------------------------------------------- main
def main():
    ap = argparse.ArgumentParser(
        description='forgectrl panel development server (live reload; '
                    'API proxied to a machine or served by a mock).')
    ap.add_argument('--port', type=int, default=DEFAULT_PORT,
                    help='listen port (default %d)' % DEFAULT_PORT)
    ap.add_argument('--bind', default='127.0.0.1',
                    help='listen address (default 127.0.0.1; use 0.0.0.0 '
                         'to reach it from outside a container)')
    ap.add_argument('--host', help='machine address[:port] (GF_HOST)')
    ap.add_argument('--token', help='panel token (GF_TOKEN)')
    ap.add_argument('--env', help='.env file (default: <repo>/.env)')
    ap.add_argument('--mock', action='store_true',
                    help='answer the API from the built-in mock even if '
                         'GF_HOST is set')
    ap.add_argument('--bundle', action='store_true',
                    help='serve the page bundled (CSS/JS inlined) as the '
                         'daemon does, instead of as three files')
    ap.add_argument('--dump', action='store_true',
                    help='print the bundled page and exit')
    ap.add_argument('-v', '--verbose', action='store_true',
                    help='log every request, including the polls')
    ap.add_argument('--package', action='append', default=[], metavar='DIR',
                    help='install the package in DIR (manifest.json at its top) in the mock: its page is read '
                         'from DIR/ui/index.html each time the Extensions tab opens, its settings follow its manifest, and every '
                         'capability that takes the operator\'s grant is granted (implies --mock)')
    ap.add_argument('--tier', default='unverified', choices=('official', 'community', 'unverified'),
                    help='the tier --package installs at (default unverified)')
    ap.add_argument('--call-port', type=int, default=0, metavar='PORT',
                    help='carry a --package page\'s calls to its own service to 127.0.0.1:PORT, where the author '
                         'runs that service (without it, a call answers that the mock runs no service)')
    args = ap.parse_args()

    panel = Panel(UI_DIR)
    if args.dump:
        try:
            sys.stdout.buffer.write(panel.page(True).encode('utf-8'))
        except (OSError, ValueError) as e:
            sys.exit('devserver: %s' % e)
        return

    if args.package:
        args.mock = True
    cfg = Config(args)
    Handler.cfg = cfg
    Handler.panel = panel
    Handler.mock = Mock(MOCK_TOKEN)
    Handler.mock.call_port = args.call_port
    for d in args.package:
        try:
            Handler.mock.ext_install_dir(d, args.tier)
        except (OSError, ValueError, KeyError) as e:
            sys.exit('devserver: --package %s: %s' % (d, e))
    Handler.verbose = args.verbose
    Handler.bundled = args.bundle

    try:
        size = len(panel.page(True))
        state = '%d bytes bundled, served %s' % (
            size, 'bundled' if args.bundle else 'as files')
    except (OSError, ValueError) as e:
        state = 'ERROR: %s' % e
    print('forgectrl panel dev server')
    print('  panel   %s/ (%s)' % (os.path.relpath(UI_DIR, ROOT)
                                   .replace(os.sep, '/'), state))
    print('  env     %s%s' % (cfg.env_path,
                              '' if os.path.exists(cfg.env_path)
                              else ' (absent)'))
    if cfg.mock:
        print('  backend mock%s' % (' (--mock)' if args.mock else
                                     ' (no GF_HOST configured)'))
    else:
        print('  backend %s%s' % (cfg.upstream()[2],
                                  '' if cfg.token else
                                  '  ** no GF_TOKEN: state-changing calls '
                                  'will be refused **'))
    print('  serve   http://%s:%d/' % (args.bind, args.port), flush=True)

    srv = ThreadingHTTPServer((args.bind, args.port), Handler)
    srv.daemon_threads = True
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == '__main__':
    main()
