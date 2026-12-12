/*
 * panel.js - forgectrl: the control panel
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * Single-page machine control panel, hash-routed tabs, built on Bootstrap
 * (vendor/) with the OpenGlow theme on top (theme.css):
 *
 *   #status   landing page - live operational status (motion state and
 *             position, cooling and fans, safety switches, system
 *             summary) plus a scaled lid snapshot that switches to the
 *             live MJPEG stream on demand
 *   #machine  shared machine settings (display units, homing method +
 *             calibration, cooling tunables)
 *   #gfcloud  Glowforge cloud overrides (identity, homing session)
 *             plus the fuse-identity viewer (modal, on demand)
 *   #grbl     GRBL-mode settings (controller info; tunables land here
 *             as the driver exposes them)
 *   #ext      one card for each extension package that is turned on and
 *             has a page of its own (ext.js); shown while extensions are on
 *   #diag     setup - the checks the setup ran and what the
 *             machine asks for again, and the cooling tools that take
 *             the hardware over (the motion controller is stopped for
 *             the duration): verification and calibration
 *   #logs     logging - per-logger disk and remote levels (applied at
 *             reboot), remote syslog target, live log viewer, and the
 *             sanitized tar.gz export for issue reports
 *   #system   firmware slots (A/B boot selection), ForgeFIRM updates,
 *             image install/restore, wireless regulatory region, reboot,
 *             and the reset of every setting
 *
 * State flows through GET/POST /settings, GET /status (machine
 * telemetry), GET /cam/status and GET /logs. The design intent: every
 * machine tunable - shared, cloud-override, and GRBL-mode - gets a home
 * in one of these tabs as it appears. Every settings field on every tab
 * feeds one dirty set and one Save (forms.js): the save bar shows while
 * anything is unsaved, posts every dirty key in one request, and leaving
 * a tab or the page with unsaved changes asks first. Help is a "?"
 * popover per card or field (help.js), each linking into the
 * documentation site; the light and dark themes are picked in the
 * header. Refills from the daemon (after a save, a mode switch, a
 * diagnostic's Apply) never overwrite a field the operator is editing:
 * setF keeps a dirty value and only moves its baseline.
 *
 * The header identifies the machine by its fuse identity (the factory
 * hostname derived from the burned-in serial) regardless of any cloud
 * identity override. Units are a display-only preference (ui_units):
 * the backend stores metric, conversion happens at the UI edge, and
 * saves post only fields whose display string actually changed.
 *
 * TOK is the panel bearer token: the daemon replaces the placeholder in
 * its initializer (the only occurrence in the page) when it serves the
 * page, and every state-changing request carries it in X-ForgeFIRM-Token
 * (fx below). A cross-origin page cannot read it, so it cannot forge one.
 */
var S = {},
  CS = {},
  M = {},
  D = {},
  liveOn = false,
  retries = 0,
  locked = false;
var TOK = '__FFTOKEN__';
var CK = [
  'cool_temp_max',
  'cool_temp_resume',
  'cool_temp_critical_c',
  'cool_temp_min',
  'cool_temp_start',
  'cool_flow_watch',
  'cool_flow_hold_c',
  'cool_flow_duty_min',
  'cool_flow_duty_max',
  'cool_tec_present',
  'cool_tec_on_c',
  'cool_tec_off_c',
  'cool_fire_q1_alert',
  'cool_fire_q1_critical',
  'cool_fire_q2_alert',
  'cool_fire_q2_critical',
  'cool_accel_x_alert',
  'cool_accel_y_alert',
  'cool_accel_abort',
  'cool_cooldown_s',
  'cool_cooldown_max_s',
  'cool_tach_exhaust_min_rpm',
  'cool_tach_intake_min_rpm',
  'cool_intake_fans',
  'cool_tach_air_assist_min_rpm',
  'cool_purge_min_current',
  'cool_fan_grace_s'
];
function fx(u, o) {
  o = o || {};
  o.headers = o.headers || {};
  o.headers['X-ForgeFIRM-Token'] = TOK;
  return fetch(u, o);
}
function isImp() {
  return (S.ui_units || 'metric') === 'imperial';
}
function uL() {
  return isImp() ? 'in' : 'mm';
}
function uT() {
  return isImp() ? '\u00b0F' : '\u00b0C';
}
function fnum(x, dp) {
  return String(parseFloat(x.toFixed(dp)));
}
function dLen(v) {
  return isImp() ? v / 25.4 : v;
}
function dTa(v) {
  return isImp() ? v * 1.8 + 32 : v;
}
function dTd(v) {
  return isImp() ? v * 1.8 : v;
}
function pLen(v) {
  return isImp() ? v * 25.4 : v;
}
function pTa(v) {
  return isImp() ? (v - 32) / 1.8 : v;
}
function pTd(v) {
  return isImp() ? v / 1.8 : v;
}
var FT = {
  gfcloud_home_x: 'len',
  gfcloud_home_y: 'len',
  manual_home_x: 'len',
  manual_home_y: 'len',
  envelope_x_mm: 'len',
  envelope_y_mm: 'len',
  lens_park_z_mm: 'len',
  lens_hall_edge_z_mm: 'len',
  tray_offset_mm: 'len',
  cool_temp_max: 'ta',
  cool_temp_resume: 'ta',
  cool_temp_critical_c: 'ta',
  cool_temp_min: 'ta',
  cool_temp_start: 'ta',
  cool_tec_on_c: 'ta',
  cool_tec_off_c: 'ta'
};
var PH = {
  cool_temp_max: [33, 'ta'],
  cool_temp_resume: [31, 'ta'],
  cool_temp_critical_c: [38, 'ta'],
  cool_temp_min: [5, 'ta'],
  cool_temp_start: [16, 'ta'],
  cool_tec_on_c: [20, 'ta'],
  cool_tec_off_c: [18, 'ta']
};
var orig = {};
/* The gate settings (S.gates, from /settings): each carries its legal
 * range, recommended band, off end and the state of the stored value.
 * The notes under the cooling card re-classify the typed value live, in
 * the panel's units; the Status banner reports any gate that is off. */
var GN = {
  cool_temp_max: 'Coolant ceiling',
  cool_temp_resume: 'Resume gate',
  cool_temp_critical_c: 'Coolant critical',
  cool_temp_min: 'Coolant floor',
  cool_temp_start: 'Warm-up gate',
  cool_tec_on_c: 'TEC on above',
  cool_tec_off_c: 'TEC off below',
  cool_fire_q1_alert: 'Flame q1 alert',
  cool_fire_q1_critical: 'Flame q1 critical',
  cool_fire_q2_alert: 'Flame q2 alert',
  cool_fire_q2_critical: 'Flame q2 critical',
  cool_accel_x_alert: 'Crash X alert',
  cool_accel_y_alert: 'Crash Y alert',
  cool_accel_abort: 'Crash abort',
  cool_tach_exhaust_min_rpm: 'Exhaust floor',
  cool_tach_intake_min_rpm: 'Intake floor',
  cool_tach_air_assist_min_rpm: 'Air assist floor',
  cool_purge_min_current: 'Purge current floor',
  cool_fan_grace_s: 'Spin-up grace'
};
var GG = {
  coolant_max: 'the coolant ceiling',
  coolant_min: 'the coolant floor',
  warm_up: 'the warm-up hold',
  flame_q1_alert: 'the flame alert (1st quartile)',
  flame_q1_critical: 'the flame critical (1st quartile)',
  flame_q2_alert: 'the flame alert (2nd quartile)',
  flame_q2_critical: 'the flame critical (2nd quartile)',
  crash_x_alert: 'the crash alert (X axis)',
  crash_y_alert: 'the crash alert (Y axis)',
  crash_abort: 'the crash abort',
  exhaust: 'the exhaust fan',
  intake: 'the intake fans',
  air_assist: 'the air assist',
  purge: 'the purge fan'
};
var GU = {
  cool_fire_q1_alert: 'raw',
  cool_fire_q1_critical: 'raw',
  cool_fire_q2_alert: 'raw',
  cool_fire_q2_critical: 'raw',
  cool_accel_x_alert: 'reg',
  cool_accel_y_alert: 'reg',
  cool_accel_abort: 'reg',
  cool_tach_exhaust_min_rpm: 'rpm',
  cool_tach_intake_min_rpm: 'rpm',
  cool_tach_air_assist_min_rpm: 'rpm',
  cool_purge_min_current: 'raw'
};
function gUnit(k) {
  return FT[k] ? uT() : GU[k] || 's';
}
function gDsp(k, v) {
  return FT[k] ? fnum(FT[k] === 'ta' ? dTa(v) : dTd(v), 1) : String(v);
}
function gState(g, v) {
  if (g.off === 'low' && v <= g.lo) return 'off';
  if (g.off === 'high' && v >= g.hi) return 'off';
  if (v < g.band[0] || v > g.band[1]) return 'warn';
  return 'ok';
}
function gValue(k, g) {
  var t = $(k) ? $(k).value.trim() : '';
  var v = t === '' ? g.def : parseFloat(backVal(k, t));
  return isNaN(v) ? g.def : v;
}
function renderGateNotes() {
  var el = $('gnotes'),
    g = S.gates,
    k,
    h = '';
  if (!el || !g) return;
  for (k in GN) {
    if (!g[k]) continue;
    var v = gValue(k, g[k]),
      st = gState(g[k], v),
      band = gDsp(k, g[k].band[0]) + ' to ' + gDsp(k, g[k].band[1]) + ' ' + gUnit(k);
    if (st === 'off')
      h +=
        "<div class='gn-off'>\u26A0 " +
        GN[k] +
        ' ' +
        gDsp(k, v) +
        ' ' +
        gUnit(k) +
        ': this gate is OFF (recommended ' +
        band +
        ')</div>';
    else if (st === 'warn')
      h +=
        "<div class='gn-warn'>\u26A0 " +
        GN[k] +
        ' ' +
        gDsp(k, v) +
        ' ' +
        gUnit(k) +
        ' is outside the recommended ' +
        band +
        '</div>';
  }
  el.innerHTML = h;
}
function renderGatesBanner() {
  var b = $('gates-banner'),
    g = S.gates,
    k,
    off = [];
  if (!b) return;
  if (g)
    for (k in g) if (g[k].gate && g[k].state === 'off') off.push(g[k].gate);
  if (!off.length) {
    b.style.display = 'none';
    return;
  }
  var names = [];
  for (k = 0; k < off.length; k++) names.push(GG[off[k]] || off[k]);
  b.innerHTML =
    '\u26A0 Cooling gate off: ' +
    esc(names.join(', ')) +
    '. The laser will fire without this protection' +
    (off.indexOf('coolant_max') >= 0
      ? ', so an overheating loop will not hold a job'
      : '') +
    (off.indexOf('exhaust') >= 0 || off.indexOf('intake') >= 0 ||
    off.indexOf('air_assist') >= 0 || off.indexOf('purge') >= 0
      ? ', so a stalled fan will not hold a job'
      : '') +
    ". Set the value back inside its band on the <a href='#machine'>Machine tab</a>.";
  b.style.display = '';
}
function dspVal(k, raw) {
  var f = parseFloat(raw);
  if (raw === '' || isNaN(f) || !FT[k]) return raw;
  return FT[k] === 'len' ? fnum(dLen(f), 3) : fnum(FT[k] === 'ta' ? dTa(f) : dTd(f), 1);
}
function backVal(k, s) {
  var f = parseFloat(s);
  if (s === '' || isNaN(f) || !FT[k]) return s;
  return FT[k] === 'len' ? fnum(pLen(f), 3) : fnum(FT[k] === 'ta' ? pTa(f) : pTd(f), 2);
}
/* A refill only replaces a field that is clean (showing its baseline);
 * a value the operator has typed stays, with the baseline moved under
 * it. fill(true) after a save resets everything to what the daemon
 * reports. */
var fillForce = false;
function setF(k, raw) {
  var v = dspVal(k, raw || ''),
    e = $(k),
    clean = typeof orig[k] === 'undefined' || e.value.trim() === orig[k];
  if (fillForce || clean) e.value = v;
  orig[k] = v;
}
function dirty(k) {
  return typeof orig[k] !== 'undefined' && $(k).value.trim() !== orig[k];
}
function lockApply() {
  var els = document.querySelectorAll('main input,main select,main button');
  for (var i = 0; i < els.length; i++) {
    var e = els[i];
    if (e.getAttribute('data-nolock')) continue;
    e.disabled = locked || e.getAttribute('data-off') === '1';
  }
  $('locknote').style.display = locked ? 'block' : 'none';
  if (locked) {
    var h = leaseHolder();
    $('locknote').textContent = h
      ? (h.owner.indexOf('ext:') === 0
          ? extName(h.owner.slice(4)) + ' is using the machine'
          : h.words.charAt(0).toUpperCase() + h.words.slice(1) + ' holds the machine') +
        ': controls are locked until it is done.'
      : D.running
        ? 'A diagnostic is running: controls are locked until it completes.'
        : 'Settings are locked while the machine is busy (state: ' + (M.state || 'unknown') + ').';
  }
  updateSaveBar();
}
/* Who has the machine, when it is somebody who locks the controls: every
 * holder but a log export, which only reads. */
function leaseHolder() {
  var h = M.lease && M.lease.holder;
  return h && h.kind !== 'export' ? h : null;
}
function setMode(m) {
  var el = $('msg-mode');
  el.textContent = 'switching\u2026';
  fx('/mode?controller=' + m, { method: 'POST' })
    .then(function (r) {
      return r.text().then(function (t) {
        if (r.ok) {
          el.textContent = 'running ' + m;
          setTimeout(function () {
            el.textContent = '';
          }, 4000);
          return fetch('/settings')
            .then(function (r2) {
              return r2.json();
            })
            .then(function (s) {
              S = s;
              fill();
            });
        }
        el.textContent = t;
      });
    })
    .catch(function () {
      el.textContent = 'no response';
    });
}
var TABS = ['status', 'machine', 'gfcloud', 'grbl', 'ext', 'diag', 'logs', 'system'],
  curTab = null,
  hashRevert = false;
function tabOf(hash) {
  var h = hash.replace('#', '');
  return TABS.indexOf(h) < 0 ? 'status' : h;
}
/* The hash router. Leaving a tab with unsaved changes puts the hash
 * back and asks (navGuard, forms.js); the answer re-issues the move. */
function onHash() {
  if (hashRevert) {
    hashRevert = false;
    return;
  }
  var h = tabOf(location.hash);
  if (curTab && h !== curTab && dirtyCount()) {
    hashRevert = true;
    location.hash = '#' + curTab;
    navGuard(function () {
      location.hash = '#' + h;
    });
    return;
  }
  tab();
}
function tab() {
  var h = tabOf(location.hash);
  curTab = h;
  for (var i = 0; i < TABS.length; i++) {
    var t = TABS[i];
    $('s-' + t).className = t === h ? 'on' : '';
    $('t-' + t).className = t === h ? 'on' : '';
  }
  extTabShown(h === 'ext');
  if (h === 'system') {
    loadSsh();
    loadExtensions();
    loadExt();
    loadTokens();
    loadSetup();
  }
  if (h === 'logs') {
    loadLogs();
    loadTail(false);
  }
}
window.onhashchange = onHash;
function snapUrl() {
  return '/cam/snapshot?cam=lid&res=half&t=' + Date.now();
}
function refreshSnap() {
  if (!liveOn) $('cam').src = snapUrl();
}
// Live view: H.264 over MSE when the browser and the machine both offer
// it (a fraction of MJPEG's bytes, which matters on the machine's WiFi),
// MJPEG otherwise. Any H.264 setup or mid-stream failure falls back to
// MJPEG for the rest of the session.
var h264Abort = null;
var h264Failed = false;
var h264Url = null; // the MediaSource's object URL, revoked with the view

function stopH264() {
  if (h264Abort) {
    h264Abort.abort();
    h264Abort = null;
  }
  var v = $('camvid');
  v.style.display = 'none';
  v.removeAttribute('src');
  if (h264Url) {
    URL.revokeObjectURL(h264Url);
    h264Url = null;
  }
  $('cam').style.display = '';
}

function startMjpeg() {
  stopH264();
  $('cam').src = '/cam/stream?cam=lid&t=' + Date.now();
}

function startH264() {
  if (h264Failed || !window.MediaSource) {
    startMjpeg();
    return;
  }
  h264Abort = new AbortController();
  var signal = h264Abort.signal;
  fetch('/cam/h264?cam=lid', { signal: signal })
    .then(function (resp) {
      if (!resp.ok) throw new Error('h264 ' + resp.status);
      var codec = resp.headers.get('X-H264-Codec') || 'avc1.42e01e';
      var mime = 'video/mp4; codecs="' + codec + '"';
      if (!MediaSource.isTypeSupported(mime)) throw new Error(mime);
      var ms = new MediaSource();
      var v = $('camvid');
      h264Url = URL.createObjectURL(ms);
      v.src = h264Url;
      var reader = resp.body.getReader();
      ms.addEventListener('sourceopen', function () {
        var sb = ms.addSourceBuffer(mime);
        var queue = [];
        function pumpQueue() {
          if (queue.length && !sb.updating) sb.appendBuffer(queue.shift());
        }
        sb.addEventListener('updateend', function () {
          // Stay at the live edge, clamped inside the newest buffered
          // range: early on only a frame or two is buffered, and a
          // fixed back-off would land in a gap and stall.
          if (v.buffered.length) {
            var last = v.buffered.length - 1;
            var start = v.buffered.start(last);
            var end = v.buffered.end(last);
            if (v.currentTime < start || end - v.currentTime > 1.5)
              v.currentTime = Math.max(start, end - 0.3);
            if (end - v.buffered.start(0) > 30 && !sb.updating)
              sb.remove(v.buffered.start(0), end - 10);
          }
          // A seek near the live edge can leave the element paused.
          if (v.paused) v.play().catch(function () {});
          pumpQueue();
        });
        (function read() {
          reader
            .read()
            .then(function (r) {
              if (r.done) {
                // Ended upstream: the lid opened or another viewer took
                // the camera. The same status check the MJPEG path runs
                // says which, retries, or resets the toggle.
                if (liveOn && !signal.aborted) $('cam').onerror();
                return;
              }
              if (!liveOn) return;
              queue.push(r.value);
              pumpQueue();
              read();
            })
            .catch(function () {
              if (liveOn && !signal.aborted) {
                h264Failed = true;
                startMjpeg();
              }
            });
        })();
      });
      v.style.display = '';
      $('cam').style.display = 'none';
      v.play().catch(function () {});
    })
    .catch(function () {
      if (liveOn && !signal.aborted) {
        h264Failed = true;
        startMjpeg();
      }
    });
}

function toggleLive() {
  liveOn = !liveOn;
  retries = 0;
  $('cammsg').textContent = '';
  $('live').textContent = liveOn ? 'Stop' : 'Live';
  $('live').classList.toggle('on', liveOn);
  $('snapbtn').disabled = liveOn;
  if (liveOn) {
    startH264();
  } else {
    stopH264();
    $('cam').src = snapUrl();
  }
}
$('cam').onerror = function () {
  if (!liveOn) return;
  fetch('/cam/status')
    .then(function (r) {
      return r.json();
    })
    .then(function (s) {
      // An open lid is the privacy gate, not a fault: say so and stop
      // retrying, because retrying cannot succeed until the lid closes.
      if (s.capture_allowed === false) {
        $('cammsg').textContent = 'lid open: the lid camera is off';
        toggleLive();
        return;
      }
      if (s.cam === 'lid' && retries++ < 5) {
        $('cammsg').textContent = 'stream retrying\u2026';
        // startMjpeg, not the <img> alone: an H.264 view that ended is
        // taken down, so the retry is what shows.
        setTimeout(function () {
          if (liveOn) startMjpeg();
        }, 700);
      } else {
        $('cammsg').textContent =
          s.cam !== 'lid' ? 'stream taken by another viewer (' + s.cam + ')' : 'stream error';
        toggleLive();
      }
    })
    .catch(function () {
      $('cammsg').textContent = 'service unreachable';
    });
};
function kv(k, v, cls) {
  return (
    "<div class='kv'><span>" +
    esc(k) +
    '</span><span' +
    (cls ? " class='" + cls + "'" : '') +
    '>' +
    v +
    '</span></div>'
  );
}
function txt(k, v, cls) {
  return kv(k, esc(v), cls);
}
function modeName(m) {
  return m === 'gfcloud'
    ? 'Glowforge web service'
    : m === 'switches'
      ? 'Limit switches'
      : 'Disabled';
}
function stateBadge(st) {
  var c =
    st === 'idle' ? 'b-ok' : st === 'running' ? 'b-run' : st === 'disabled' ? 'b-dim' : 'b-bad';
  return txt('State', st, c);
}
function posN(v) {
  return dLen(v).toFixed(isImp() ? 3 : 2);
}
// Which axes hold a reference: the letters when any do, so a partial
// reference reads as what it is rather than as a plain no.
function homedAxesText(ax) {
  if (!ax) return 'no';
  var n = [];
  if (ax & 1) n.push('X');
  if (ax & 2) n.push('Y');
  if (ax & 4) n.push('Z');
  return n.join('') + (ax === 7 ? '' : ' only');
}
// A home set by hand is only as true as the placement, and says so
// wherever the position is shown.
function homedText(ax, source) {
  return homedAxesText(ax) + ((ax & 3) && source === 'manual' ? ' (manual)' : '');
}

function renderMotion() {
  var g = '';
  g += stateBadge(M.state || 'unknown');
  // Axes carry their reference one at a time: the lens takes its own on
  // the hall edge at every start, while X and Y wait for a home. An axis
  // reads its value once it is referenced and a dash until then.
  var ax = M.homed_axes === undefined ? (M.homed ? 7 : 0) : M.homed_axes;
  // X and Y still count while unreferenced, so they keep reading out,
  // relative to wherever counting started and painted as unreferenced.
  // The lens is not in the counters at all, so Z has nothing to show
  // until it holds a reference.
  var axis = function (name, val, bit, counts) {
    var on = (ax & bit) !== 0;
    return (
      "<span class='mono" + (on ? '' : ' b-bad') + "'>" + name + ' ' +
      (on || counts ? posN(val) : '\u2014') + '</span>'
    );
  };
  if (M.pos)
    g += kv(
      'Position',
      axis('X', M.pos.x, 1, true) +
        ' &nbsp;' +
        axis('Y', M.pos.y, 2, true) +
        ' &nbsp;' +
        axis('Z', M.pos.z, 4, false) +
        "<span class='mono'> " + uL() + '</span>'
    );
  g += txt('Homed', homedText(ax, M.home_source), ax === 7 ? 'b-ok' : 'b-dim');
  if (M.motors_released)
    g += txt('X and Y motors', 'RELEASED: close the lid or press the button', 'b-bad');
  if (M.lens) {
    var reach =
      'Z ' + posN(M.lens.reach_min) + ' to ' + posN(M.lens.reach_max) + ' ' + uL() +
      (M.lens.stops_found ? '' : ' (fallback window)');
    g += kv('Lens reach', reach);
    if (M.grbl) g += txt('Crumb tray', M.lens.tray === 'out' ? 'out' : 'in', 'b-dim');
    var lr = $('lens_reach');
    if (lr)
      lr.textContent =
        'Reach: ' + reach + '. Focus at the hall reference Z ' + posN(M.lens.edge_z) + ' ' + uL() +
        '; free travel ' + M.lens.below + ' half-steps below it and ' + M.lens.above + ' above.';
  }
  if (typeof M.laser_locked !== 'undefined')
    g += txt(
      'Laser latch (commanded)',
      M.laser_locked ? 'locked' : 'UNLOCKED',
      M.laser_locked ? 'b-ok' : 'b-bad'
    );
  if (M.laser) {
    g += txt(
      'Laser emission (sensed)',
      M.laser.emission_samples > 0 ? 'EMITTING' : 'dark',
      M.laser.emission_samples > 0 ? 'b-run' : 'b-ok'
    );
  }
  if (typeof M.faults !== 'undefined' && M.faults > 0)
    g += txt('Stepper faults', 'mask ' + M.faults, 'b-bad');
  if (M.lid_ir) g += kv('Lid IR', "<span class='mono'>" + esc(M.lid_ir.join(' / ')) + '</span>');
  if (typeof M.hv_current_raw !== 'undefined')
    g += kv('HV current', "<span class='mono'>" + esc(M.hv_current_raw) + ' raw</span>');
  $('motion').innerHTML = g;
  renderPort();
}
/* What goes through the controller port exists while the GRBL controller
 * runs: the jog card, the motor release, and the manual home. */
var JOG = {
  // Round numbers in the unit on display, never a conversion of the other
  // unit's. The daemon takes millimeters.
  steps: { mm: [0.1, 1, 10, 50], inch: [0.005, 0.05, 0.5, 2] },
  speeds: [['Slow', 600], ['Normal', 3000], ['Fast', 6000]],
  stepIx: 1,
  speedIx: 1,
  zMaxMm: 5,
  active: false, // a jog of this panel's is in flight, or was a moment ago
  unit: null,
  msgTimers: {}
};
function jogStepMm() {
  return isImp() ? JOG.steps.inch[JOG.stepIx] * 25.4 : JOG.steps.mm[JOG.stepIx];
}
function jogGroup(id, labels, ix, pick) {
  var h = '';
  for (var i = 0; i < labels.length; i++)
    h +=
      "<button type='button' data-nolock='1' class='btn btn-outline-secondary" +
      (i === ix ? ' active' : '') + "' onclick='" + pick + '(' + i + ")'>" + labels[i] + '</button>';
  $(id).innerHTML = h;
}
function jogControls() {
  var list = isImp() ? JOG.steps.inch : JOG.steps.mm,
    steps = [],
    speeds = [];
  for (var i = 0; i < list.length; i++) steps.push(list[i] + ' ' + uL());
  for (var k = 0; k < JOG.speeds.length; k++) speeds.push(JOG.speeds[k][0]);
  jogGroup('jog-steps', steps, JOG.stepIx, 'jogPickStep');
  jogGroup('jog-speeds', speeds, JOG.speedIx, 'jogPickSpeed');
  // The lens travels a few millimeters in all: the long steps are not its.
  var big = jogStepMm() > JOG.zMaxMm;
  $('jog-zp').disabled = big;
  $('jog-zm').disabled = big;
}
function jogPickStep(i) {
  JOG.stepIx = i;
  jogControls();
}
function jogPickSpeed(i) {
  JOG.speedIx = i;
  jogControls();
}
function jogShowPos(mpos) {
  if (!mpos) return;
  $('jog-pos').textContent =
    'X ' + posN(mpos[0]) + '  Y ' + posN(mpos[1]) + '  Z ' + posN(mpos[2]) + ' ' + uL();
}
function renderPort() {
  var up = !!M.grbl;
  $('jogcard').style.display = up ? '' : 'none';
  $('motors').style.display = up ? '' : 'none';
  $('mhome').style.display = up ? '' : 'none';
  $('mrel').textContent = M.motors_released ? 'Energize motors' : 'Release motors';
  $('mhome').textContent = homeDeclares() ? 'Set home here' : 'Home';
  var trayOut = !!(M.lens && M.lens.tray === 'out');
  $('traybox').style.display = up && M.lens ? '' : 'none';
  $('traybtn').textContent = trayOut ? 'Tray in' : 'Tray out';
  $('traystate').textContent = trayOut
    ? 'The tray is out: Z is the height above the floor.'
    : 'The tray is in: Z is the height above the tray.';
  if (JOG.unit !== uL()) {
    JOG.unit = uL();
    jogControls();
  }
  if (up && !JOG.active && M.pos) jogShowPos([M.pos.x, M.pos.y, M.pos.z]);
}
/* What the daemon said, beside the control that asked, for a few seconds:
 * a refusal that stays on the screen reads as a fault that is still there. */
function portSay(msgId, text) {
  var el = $(msgId);
  el.textContent = text;
  if (JOG.msgTimers[msgId]) clearTimeout(JOG.msgTimers[msgId]);
  if (text)
    JOG.msgTimers[msgId] = setTimeout(function () {
      el.textContent = '';
    }, 4000);
}
function portPost(url, msgId, done) {
  fx(url, { method: 'POST' })
    .then(function (r) {
      return r.text().then(function (t) {
        portSay(msgId, r.ok ? '' : t);
        if (done) done(r.ok);
        else loadMach();
      });
    })
    .catch(function () {
      portSay(msgId, 'no response');
      if (done) done(false);
    });
}
/* A port action whose button stays off from the click until the answer:
 * a second click is no second request. lockApply leaves it off meanwhile
 * (data-off). */
function portOnce(btnId, url, msgId) {
  var b = $(btnId);
  if (b.getAttribute('data-off') === '1') return;
  b.setAttribute('data-off', '1');
  b.disabled = true;
  portPost(url, msgId, function () {
    b.removeAttribute('data-off');
    b.disabled = locked;
    loadMach();
  });
}
/* While this panel's own jog runs the machine is busy, and that is no
 * reason to lock the page or to put the busy banner up: it would move
 * the pad under the pointer. The port says when the jog is over, and its
 * position reads out live until then. */
function jogWatch(capS) {
  if (JOG.active) return;
  JOG.active = true;
  /* The watch is the jog's alone: a state that is neither Jog nor Idle (a
   * sender's job, a hold, an alarm) ends it at once, and so does the
   * jog's own time (its distance at its feed) and 5 s past it. */
  var idleSince = 0,
    until = Date.now() + ((capS || 0) + 5) * 1000,
    tick = function () {
      fetch('/motion/state', { cache: 'no-store' })
        .then(function (r) {
          return r.ok ? r.json() : null;
        })
        .then(function (st) {
          var now = Date.now();
          if (st) jogShowPos(st.mpos);
          if (!st || (st.state === 'Idle' && !st.port_jog)) idleSince = idleSince || now;
          else idleSince = 0;
          var other = st && st.state !== 'Idle' && st.state !== 'Jog';
          // The kernel plays the move's tail after the controller reads idle.
          if (other || now > until || (idleSince && now - idleSince > 700)) {
            JOG.active = false;
            loadMach();
          } else setTimeout(tick, 200);
        })
        .catch(function () {
          JOG.active = false;
          loadMach();
        });
    };
  tick();
}
/* One bounded step per press. It is a jog through the port, so a Grbl
 * client stays connected, and goes first whenever it sends a line. */
function jog(ax, dir) {
  var mm = Math.round(jogStepMm() * dir * 1000) / 1000,
    feed = JOG.speeds[JOG.speedIx][1];
  portPost('/motion/jog?' + ax + '=' + mm + '&feed=' + feed, 'msg-jog', function (ok) {
    if (ok) jogWatch((Math.abs(mm) / feed) * 60);
  });
}
function jogCancel() {
  portPost('/motion/cancel', 'msg-jog', function () {});
}
function motorsToggle() {
  portOnce('mrel', M.motors_released ? '/motion/energize' : '/motion/release', 'msg-mrel');
}
/* A manual home that finds the motors energized releases them, and the
 * release's end at the machine (the lid closed, the button) sets home.
 * With the motors released, or with that release turned off, it declares
 * the head at the gantry stops (less the manual offset) wherever it
 * stands: asked first. Sent once either way. */
function homeDeclares() {
  return !!M.motors_released || S.manual_home_release === '0';
}
function manualHome() {
  if (homeDeclares() && !confirm('Is the head against the gantry stops?')) return;
  portOnce('mhome', '/motion/home', 'msg-mhome');
}
/* The crumb tray: Z from the tray, or from the floor with the tray out.
 * The controller switches the numbers; nothing moves. */
function trayToggle() {
  portOnce('traybtn', '/motion/tray?tray=' + (M.lens && M.lens.tray === 'out' ? 'in' : 'out'), 'msg-tray');
}
function rpm(v) {
  return v > 0 ? v + ' rpm' : 'stopped';
}
function degc(v) {
  return typeof v === 'number' && v > -100 ? dTa(v).toFixed(1) + ' ' + uT() : '\u2014';
}
var CL = null;          /* GET /cool/status: the engine's verdict */
var FL = null;          /* GET /cool/flow: the coolant flow watch */
var MD = null;          /* GET /mode: the supervisor's state */
function loadCool() {
  fetch('/cool/status')
    .then(function (r) {
      return r.json();
    })
    .then(function (c) {
      CL = c;
      renderCooling();
    })
    .catch(function () {});
  fetch('/cool/flow')
    .then(function (r) {
      return r.ok ? r.json() : null;
    })
    .then(function (f) {
      FL = f;
      renderCooling();
    })
    .catch(function () {});
}
/* The coolant flow watch's rows: whether it runs, and its numbers. It only
   logs, so nothing here is a verdict. */
var FW_STATE = {
  hold: 'running (log only)',
  rest: 'resting, heater off',
  wait: 'starting',
  suspended: 'paused',
  off: 'off'
};
function fwPct(v) {
  return v == null ? '—' : v.toFixed(2) + '%';
}
function flowRows() {
  if (!FL || !FL.watch) return '';
  var st = FL.halted ? 'stopped' : FW_STATE[FL.watch] || FL.watch;
  var cls = FL.watch === 'hold' ? 'b-run' : FL.halted ? 'b-warn' : 'b-dim';
  var g = txt('Flow watch', st + (FL.why ? ': ' + FL.why : ''), cls);
  if (FL.watch === 'off' && !FL.halted) return g;
  if (FL.watch === 'hold') {
    g += txt('Flow heater', fwPct(FL.duty) + ' (10 s ' + fwPct(FL.duty_10s) + ')');
    g += txt('Flow fall', FL.fall == null ? 'not yet' : (FL.fall * 100).toFixed(0) + '%',
             FL.fall != null && FL.fall >= 0.15 ? 'b-warn' : 'b-dim');
  }
  g += txt('Flow idle ref', FL.ref == null ? 'not yet' : fwPct(FL.ref), 'b-dim');
  if (FL.hold_c != null)
    g += txt('Flow settings', 'step ' + fnum(dTd(FL.hold_c), 2) + ' ' + uT() + ', heater ' +
             fnum(FL.duty_min, 1) + ' to ' + fnum(FL.duty_max, 1) + '%', 'b-dim');
  return g;
}
function loadMode() {
  fetch('/mode')
    .then(function (r) {
      return r.json();
    })
    .then(function (m) {
      MD = m;
      renderMode();
    })
    .catch(function () {});
}
function renderMode() {
  var el = $('ctl-state');
  if (!el || !MD) return;
  var st = MD.controller || '';
  var fault = st === 'motion-fault';
  /* why: what is open while the motion check waits, or the probe's own
   * words behind an unverified or faulted verdict (the gate's reason
   * goes to the banner instead). */
  var note = !MD.gated && MD.why ? ' - ' + MD.why : '';
  el.textContent = st ? 'controller ' + st + (MD.pid ? ' (pid ' + MD.pid + ')' : '') + note : '';
  el.className = 'msg ' + (fault ? 'b-bad' : st === 'running' ? 'b-ok' : 'b-warn');
  /* The mode buttons say the mode that runs (GET /mode), which a setup
   * check's cloud excursion changes without storing it. */
  if (MD.mode) {
    $('mode-grbl').className = 'segbtn' + (MD.mode === 'grbl' ? ' segon' : '');
    $('mode-cloud').className = 'segbtn' + (MD.mode === 'cloud' ? ' segon' : '');
  }
  $('ctl-retry').style.display = fault ? '' : 'none';
  renderGate();
}
/* The banner under the mode selector: the setup gate (the advisories
 * or the account missing: no controller for a sender, and where to go),
 * or the motion check waiting for the lid or the interlock to close. */
function renderGate() {
  var b = $('gate-banner');
  if (MD && MD.gated) {
    b.className = 'banner banner-bad';
    b.innerHTML =
      '⚠ The machine is waiting for setup: ' +
      esc(MD.why || 'a required step of the setup') +
      '. Controllers stay off until it is done. ' +
      "<a href='/setup'>Continue the setup</a>";
    b.style.display = '';
    return;
  }
  if (MD && MD.controller === 'waiting') {
    var why = MD.why || 'the lid or the interlock is open';
    b.className = 'banner';
    b.innerHTML =
      '⚠ ' + esc(why.charAt(0).toUpperCase() + why.slice(1)) +
      '. The machine checks its motion before the controller starts, and that check moves the ' +
      'head, so no controller runs until the enclosure is closed. Close the lid; the button ' +
      'blinks amber until you do.';
    b.style.display = '';
    return;
  }
  b.style.display = 'none';
}
/* Cloud mode exists on the panel only once the owner turned it on. */
function applyCloudSurface() {
  var on = S.cloud_enabled === '1';
  $('t-gfcloud').style.display = on ? '' : 'none';
  $('mode-cloud').style.display = on ? '' : 'none';
  var opt = $('homing_mode').querySelector('option[value=gfcloud]');
  if (opt) opt.disabled = !on;
  if (!on && tabOf(location.hash) === 'gfcloud') location.hash = '#status';
}
/* The Extensions tab exists on the panel only while extensions are on. */
function applyExtSurface(on) {
  $('t-ext').style.display = on ? '' : 'none';
  if (!on && tabOf(location.hash) === 'ext') location.hash = '#status';
}
/* Each homing method has its own home position, and the other's means
 * nothing to it: only the selected method's pair is shown. */
function applyHomingSurface() {
  var m = $('homing_mode').value;
  $('home-gfcloud').style.display = m === 'gfcloud' ? '' : 'none';
  $('home-manual').style.display = m === 'manual' ? '' : 'none';
}
function logout() {
  fetch('/logout', { method: 'POST' })
    .catch(function () {})
    .then(function () {
      location.replace('/login');
    });
}
function renderSsh(j) {
  var g = '';
  g += txt('SSH', j.enabled ? (j.running ? 'on until the next reboot' : 'enabled, not running') : 'off');
  if (j.dev_image) g += txt('Build', 'development image: SSH is on at every boot');
  $('sshinfo').innerHTML = g;
  $('sshbtn').textContent = j.enabled ? 'Turn SSH off' : 'Turn SSH on until reboot';
  $('sshbtn').setAttribute('data-ssh', j.enabled ? '1' : '0');
}
function loadSsh() {
  fx('/system/ssh')
    .then(function (r) {
      return r.json();
    })
    .then(renderSsh)
    .catch(function () {});
}
function toggleSsh() {
  var want = $('sshbtn').getAttribute('data-ssh') === '1' ? '0' : '1';
  $('msg-ssh').textContent = '…';
  fx('/system/ssh?enable=' + want, { method: 'POST' })
    .then(function (r) {
      return r.json();
    })
    .then(function (j) {
      $('msg-ssh').textContent = j.error || '';
      if (!j.error) renderSsh(j);
    })
    .catch(function () {
      $('msg-ssh').textContent = 'no answer';
    });
}
/* The built-in extensions: what the image itself contributes and the
 * operator turns on, with what each provides and which of it is selected. */
function renderExtensions(j) {
  var g = '';
  var list = j.extensions || [];
  for (var i = 0; i < list.length; i++) {
    var e = list[i];
    var roles = [];
    for (var r = 0; r < (e.roles || []).length; r++) {
      var ro = e.roles[r];
      roles.push(esc(ro.role) + ": <span class='mono'>" + esc(ro.provider) + '</span>' + (ro.active ? ' (selected)' : ''));
    }
    g += kv(
      e.name,
      (e.enabled ? "<span class='b-ok'>on</span>" : 'off') +
        (e.builtin ? ', part of the image' : '') +
        '<br>' +
        esc(e.summary) +
        (roles.length ? '<br>Provides ' + roles.join(', ') : '') +
        (e.tab && e.enabled
          ? "<br>Its tab: <a href='#" + esc(e.tab) + "' data-nolock='1'>" + esc(($('t-' + e.tab) || {}).textContent || e.tab) + '</a>'
          : '') +
        "<br><a href='/setup?step=" +
        esc(e.setup_step) +
        "' data-nolock='1'>Turn it on or off</a>: " +
        esc(e.consent)
    );
  }
  $('extlist').innerHTML = g || "<p class='hint'>None.</p>";
}
function loadExtensions() {
  fetch('/extensions')
    .then(function (r) {
      return r.json();
    })
    .then(renderExtensions)
    .catch(function () {});
}
/* Scoped API tokens: a named credential for one program, holding the
 * capabilities ticked here and nothing else. The daemon keeps a hash, so
 * the token is on this page once, in the answer to its creation. */
var TOKEN_CAPS = {
  'machine.read': 'Read the status',
  events: 'Follow the event stream',
  'camera.lid': 'See the lid camera',
  'camera.head': 'See the head camera',
  'motion.jog': 'Jog the head, laser off',
  'motion.job': 'Run jobs (each still waits for the button on the machine)'
};
function tokenWhen(t) {
  return t ? new Date(t * 1000).toLocaleString() : 'never';
}
function renderTokens(j) {
  var g = '';
  var list = j.tokens || [];
  if (!list.length) g += "<p class='hint'>No tokens.</p>";
  for (var i = 0; i < list.length; i++) {
    var t = list[i];
    var caps = [];
    for (var c = 0; c < t.caps.length; c++) caps.push(esc(t.caps[c]));
    g += kv(
      t.name,
      "<span class='mono'>" +
        caps.join(', ') +
        '</span><br>made ' +
        esc(tokenWhen(t.created)) +
        ', last used ' +
        esc(tokenWhen(t.last_used)) +
        " <button class='btn btn-sm btn-outline-danger' onclick='revokeToken(\"" +
        esc(t.id) +
        '\", \"' +
        esc(t.name) +
        "\")'>Revoke</button>"
    );
  }
  $('tokenlist').innerHTML = g;
  if (!$('tokencaps').innerHTML) {
    var b = '';
    for (var k = 0; k < (j.caps || []).length; k++) {
      var cap = j.caps[k];
      b +=
        "<label style='display: block'><input type='checkbox' class='form-check-input tokencap' value='" +
        esc(cap) +
        "'> " +
        esc(TOKEN_CAPS[cap] || cap) +
        " <span class='mono hint'>" +
        esc(cap) +
        '</span></label>';
    }
    $('tokencaps').innerHTML = b;
  }
  $('tokenbtn').disabled = list.length >= (j.max || 16);
}
function loadTokens() {
  fx('/tokens')
    .then(function (r) {
      return r.json();
    })
    .then(function (j) {
      if (j.error) $('msg-token').textContent = j.error;
      else renderTokens(j);
    })
    .catch(function () {});
}
function createToken() {
  var caps = [];
  var boxes = document.querySelectorAll('.tokencap');
  for (var i = 0; i < boxes.length; i++) if (boxes[i].checked) caps.push(boxes[i].value);
  $('msg-token').textContent = '…';
  fx('/tokens', {
    method: 'POST',
    body: new URLSearchParams({ name: $('tokenname').value.trim(), caps: caps.join(',') })
  })
    .then(function (r) {
      return r.text().then(function (t) {
        return { ok: r.ok, text: t };
      });
    })
    .then(function (a) {
      var j = null;
      try {
        j = JSON.parse(a.text);
      } catch (e) {
        j = null;
      }
      if (!a.ok || !j || !j.token) {
        $('msg-token').textContent = (j && j.error) || a.text || 'no answer';
        return;
      }
      $('msg-token').textContent = '';
      $('tokenname').value = '';
      for (var i = 0; i < boxes.length; i++) boxes[i].checked = false;
      $('tokennew').innerHTML =
        "<div class='alert alert-warning' style='margin: 0.5rem 0'>Copy this token now. It is not shown again." +
        "<div class='mono brk' style='user-select: all; margin-top: 0.3rem'>" +
        esc(j.token) +
        '</div>' +
        "<div class='hint'>Send it as the header <span class='mono'>Authorization: Bearer …</span> over HTTPS." +
        (caps.length &&
        caps.every(function (c) {
          return c.indexOf('camera.') === 0;
        })
          ? " A camera-only token also works in a camera URL, as <span class='mono'>…/cam/stream?cam=lid&amp;key=…</span>"
          : '') +
        '</div>' +
        "<button class='btn btn-sm btn-outline-secondary' onclick='hideNewToken()'>I have it</button></div>";
      $('tokennew').style.display = '';
      loadTokens();
    })
    .catch(function () {
      $('msg-token').textContent = 'no answer';
    });
}
function hideNewToken() {
  $('tokennew').innerHTML = '';
  $('tokennew').style.display = 'none';
}
function revokeToken(id, name) {
  if (!confirm('Revoke the token "' + name + '"? Whatever uses it stops working at once.')) return;
  fx('/tokens/revoke', { method: 'POST', body: new URLSearchParams({ id: id }) })
    .then(function (r) {
      return r.text();
    })
    .then(function () {
      loadTokens();
    })
    .catch(function () {});
}
/* The camera key: the URL another program (a Grbl sender, a viewer) uses to
 * read the camera without a login, shown on request and rotated here. */
function renderCamUrl(j) {
  var g = '';
  g += kv('Stream', "<span class='mono brk'>" + esc(j.stream) + '</span>');
  g += kv('Snapshot', "<span class='mono brk'>" + esc(j.snapshot) + '</span>');
  g +=
    "<div class='btns'><button class='btn btn-sm btn-outline-danger' data-nolock='1' onclick='rotateCamKey()'>New key</button>" +
    "<span class='msg' id='msg-camkey'></span></div>" +
    "<p class='hint'>The key lets a program read the cameras and the status without a login. " +
    'Paste the stream URL into your Grbl sender or a stream viewer. A new key stops every URL that carried the old one.</p>';
  $('camurl').innerHTML = g;
}
function toggleCamUrl() {
  var el = $('camurl');
  if (el.style.display !== 'none') {
    el.style.display = 'none';
    return;
  }
  fx('/system/camera-key')
    .then(function (r) {
      return r.json();
    })
    .then(function (j) {
      if (j.error) {
        $('cammsg').textContent = j.error;
        return;
      }
      renderCamUrl(j);
      el.style.display = '';
    })
    .catch(function () {
      $('cammsg').textContent = 'no answer';
    });
}
function rotateCamKey() {
  if (!confirm('Make a new camera key? Every URL that carries the old key stops working.')) return;
  fx('/system/camera-key?rotate=1', { method: 'POST' })
    .then(function (r) {
      return r.json();
    })
    .then(function (j) {
      if (j.error) {
        $('msg-camkey').textContent = j.error;
        return;
      }
      renderCamUrl(j);
    })
    .catch(function () {});
}
function loadSetup() {
  fetch('/wiz')
    .then(function (r) {
      return r.json();
    })
    .then(function (w) {
      var g = '';
      var left = (w.recommended || []).length;
      g += txt('State', w.completed ? (left ? 'set aside, ' + left + ' recommended' : 'complete') : 'in progress');
      g += kv('Sheet id', "<span class='mono'>" + esc(w.sheet_id || '') + '</span>');
      g += kv('Certificate', "<span class='mono brk'>" + esc(w.tls_fingerprint || '') + '</span>');
      $('setupinfo').innerHTML = g;
    })
    .catch(function () {});
}
/* The Setup tab's list: every step the setup knows, the version it
 * completed at, and what the machine recommends (with the reason). */
function loadWizards() {
  fetch('/wiz')
    .then(function (r) {
      return r.json();
    })
    .then(function (w) {
      var flags = {};
      (w.recommended || []).forEach(function (x) {
        flags[x.id] = 'recommended' + (x.reason ? ': ' + x.reason : '');
      });
      var g = '';
      (w.wizards || []).forEach(function (z) {
        W_TITLES[z.id] = z.title;
        var state = z.done ? 'done (v' + z.done + ')' : 'not run';
        var f = flags[z.id];
        var cls = f ? 'b-warn' : z.done ? 'b-ok' : '';
        var run = w.completed && z.id !== 'advisories' && z.id !== 'account'
          ? " <a href='/setup?step=" + esc(z.id) + "' data-nolock='1'>" + (z.done ? 'run again' : 'run') + '</a>'
          : '';
        g += kv(esc(z.title), "<span class='" + cls + "'>" + esc(f ? state + ', ' + f : state) + '</span>' + run);
      });
      $('wizlist').innerHTML = g;
      renderChanges(w.changes || []);
      renderSetupBanner(w);
    })
    .catch(function () {});
}
/* Above every tab once the guided run has ended: the steps the setup
 * still recommends, and the way back to it. A dismissal is kept in this
 * browser as the recommendations it covered, each a step with its reason;
 * one that is no longer recommended drops out of it. So the banner comes
 * back for a step recommended anew, or for a new reason (a part change, a
 * fault the machine saw, a release that wants a step again), even when
 * the same step was dismissed before. */
var SETUP_DISMISS_KEY = 'ff_setup_banner_dismissed';
var SETUP_REC = [];             /* the recommended step ids */
var SETUP_REC_KEYS = [];        /* the same, each with its reason */
function setupDismissed() {
  try {
    var v = JSON.parse(localStorage.getItem(SETUP_DISMISS_KEY) || '[]');
    return Array.isArray(v) ? v : [];
  } catch (e) {
    return [];
  }
}
function setupDismissSave(keys) {
  try {
    localStorage.setItem(SETUP_DISMISS_KEY, JSON.stringify(keys));
  } catch (e) {}
}
function renderSetupBanner(w) {
  var rec = w.completed ? w.recommended || [] : [];
  SETUP_REC = rec.map(function (x) { return x.id; });
  SETUP_REC_KEYS = rec.map(function (x) { return x.id + '\n' + (x.reason || ''); });
  var stored = setupDismissed();
  var gone = stored.filter(function (k) { return SETUP_REC_KEYS.indexOf(k) >= 0; });
  if (gone.length !== stored.length) setupDismissSave(gone);
  var fresh = SETUP_REC_KEYS.filter(function (k) { return gone.indexOf(k) < 0; });
  $('setup-banner-list').textContent = SETUP_REC.map(function (id) { return W_TITLES[id] || id; }).join(', ');
  $('setup-banner').style.display = fresh.length ? '' : 'none';
}
function dismissSetupBanner() {
  setupDismissSave(SETUP_REC_KEYS);
  $('setup-banner').style.display = 'none';
}
/* The what-changed menu: the daemon's table of changes, each mapped to
 * the steps it recommends again. Drawn once; a redraw would reset the
 * choice. */
var CHANGES = [];
function renderChanges(list) {
  var sel = $('changed-what');
  if (CHANGES.length === list.length && sel.options.length === list.length + 1) return;
  CHANGES = list;
  var h = '<option value="">Choose…</option>';
  list.forEach(function (c) {
    h += '<option value="' + esc(c.id) + '">' + esc(c.title) + '</option>';
  });
  sel.innerHTML = h;
}
function changedMsg(text, cls) {
  var el = $('msg-changed');
  el.textContent = text;
  el.className = 'msg' + (cls ? ' ' + cls : '');
}
function applyChanged() {
  var what = $('changed-what').value;
  if (!what) {
    changedMsg('choose what changed first', 'b-bad');
    return;
  }
  var c = null;
  CHANGES.forEach(function (x) {
    if (x.id === what) c = x;
  });
  changedMsg('marking…');
  fx('/wiz/changed', { method: 'POST', body: new URLSearchParams({ what: what }) })
    .then(function (r) {
      if (!r.ok)
        return r.json().then(function (j) {
          throw j.error || r.status;
        });
      return r.json();
    })
    .then(function () {
      var names = (c ? c.wizards : []).map(function (x) {
        return W_TITLES[x.id] || x.id;
      });
      changedMsg('recommended again: ' + names.join(', '), 'b-ok');
      $('changed-what').value = '';
      loadWizards();
      loadMode();
    })
    .catch(function (e) {
      changedMsg(String(e), 'b-bad');
    });
}
/* The wizard titles by id, from the last GET /wiz. */
var W_TITLES = {};
/* Retry after a motion fault. A stepper fault the kernel holds is not idle,
 * so POST /mode refuses it: the controller start retries instead, and its
 * probe gives the fault the enable that clears it once its lines have
 * cleared. */
function retryMode() {
  if (MD && MD.stepper_fault) {
    var el = $('msg-mode');
    el.textContent = 'retrying…';
    fx('/controller/start', { method: 'POST' })
      .then(function (r) {
        return r.text().then(function (t) {
          el.textContent = r.ok ? '' : t;
          loadMode();
        });
      })
      .catch(function () {
        el.textContent = 'the retry did not reach the machine';
      });
    return;
  }
  setMode(MD && MD.mode ? MD.mode : 'grbl');
}
/* What the button's red flash is about. A failure that ended a job blocks the
 * next one until it is acknowledged here. */
function setBanner(b, html) {
  if (b.dataset.shown !== html) {
    b.dataset.shown = html;
    b.innerHTML = html;
  }
  b.style.display = html ? '' : 'none';
}
function faultTime(t) {
  return t ? new Date(t * 1000).toLocaleString() : '';
}
/* A refused Acknowledge's words, shown in the banner that holds the
 * button, on whatever tab is open; gone with the attention. */
var attnAckErr = '';
function renderAttention() {
  var b = $('attn-banner'),
    a = CL && CL.attention;
  if (!b) return;
  if (!a || !a.standing) {
    attnAckErr = '';
    setBanner(b, '');
    return;
  }
  var what = esc(a.reason || a.verdict);
  setBanner(
    b,
    (a.live
      ? '\u26A0 Firing is blocked: ' + what + '. Started ' + esc(faultTime(a.at)) +
          '. The button flashes red until this is fixed.'
      : '\u26A0 ' + what + '. Started ' + esc(faultTime(a.at)) +
          (a.cleared_at ? ', ended ' + esc(faultTime(a.cleared_at)) : '') +
          '. Firing stays blocked until you acknowledge this. ' +
          '<button type="button" data-nolock="1" onclick="attentionAck()">Acknowledge</button>') +
      (attnAckErr ? " <span class='b-bad'>" + esc(attnAckErr) + '</span>' : '')
  );
}
function attentionAck() {
  attnAckErr = '';
  fx('/cool/attention/ack', { method: 'POST' })
    .then(function (r) {
      if (!r.ok)
        return r.text().then(function (t) {
          attnAckErr = 'Acknowledge: ' + (r.status === 409 ? 'the failure still stands' : t || r.status);
        });
    })
    .catch(function (e) {
      attnAckErr = 'Acknowledge: ' + String(e);
    })
    .then(loadCool);
}
/* What the running controller's light says, when it holds a job for the
 * operator, waits on the cooling, or stands in an alarm (/status
 * indication); gone with that state. */
var IND_TEXT = {
  'act:sender':
    'The job is held because the sender disconnected. Reconnect the sender and resume, or stop the job. ' +
    'The button blinks amber.',
  'act:mcode':
    'The job is held because a package’s command failed or did not answer. Resume or stop it from the sender. ' +
    'The button blinks amber.',
  'act:service':
    'The job is held because the cooling service stopped answering. It can be resumed once the service ' +
    'answers again. The button blinks amber.',
  'act:lid':
    'The job is held with the lid open. Close the lid, then resume from the sender or press the button. ' +
    'The button blinks amber.',
  wait:
    'The job is waiting for the machine’s cooling. It goes on by itself, or asks for a press, when it can. ' +
    'The button is solid amber.',
  'wait:feed':
    'The print is paused while its motion data catches up. It goes on by itself. The button is solid amber.',
  alarm: 'The controller is in an alarm. Clear it from the sender. The button is solid red.'
};
function renderIndication() {
  var b = $('ind-banner'),
    ind = M.indication || {},
    a = CL && CL.attention,
    key = ind.lamp === 'act' || (ind.lamp === 'wait' && ind.why === 'feed') ? ind.lamp + ':' + ind.why : ind.lamp,
    t = IND_TEXT[key] || '';
  if (!b) return;
  /* Under a fault that stands, the fault's own banner says what a job the
   * cooling engine holds is waiting for, and the button shows the fault's
   * red flash: no banner here names another light. */
  if (a && a.standing)
    t = key === 'wait' || key === 'act:service' ? '' : t.replace(/ The button [^.]*\.$/, '');
  setBanner(b, t ? '⚠ ' + esc(t) : '');
}
/* The faults that cleared on their own, and the warnings that block nothing
 * (the crash watch off, the supply's power-good dropped): nothing is
 * blocked, and they stand here until they are dismissed. */
function renderNotices() {
  var b = $('notice-banner'),
    n = CL && CL.notices,
    html = '',
    upto = 0;
  if (!b) return;
  if (n && n.length) {
    n.forEach(function (x) {
      upto = Math.max(upto, x.seq);
      if (x.kind === 'warning')
        html +=
          '<div>\u26A0 ' + esc(x.reason) + '. At ' + esc(faultTime(x.at)) +
          (x.times > 1 ? ' (the first of ' + x.times + ' times)' : '') + '.</div>';
      else
        html +=
          '<div>\u26A0 ' + esc(x.reason || x.verdict) + '. Started ' + esc(faultTime(x.at)) +
          ', cleared on its own ' + esc(faultTime(x.cleared_at)) +
          (x.times > 1 ? ' (' + x.times + ' times, this is the last)' : '') + '.</div>';
    });
    html += '<a href="#" data-nolock="1" onclick="noticesDismiss(' + upto + '); return false;">Dismiss</a>';
  }
  setBanner(b, html);
}
function noticesDismiss(upto) {
  fx('/cool/notices/dismiss', { method: 'POST', body: new URLSearchParams({ upto: upto }) }).then(loadCool);
}

function renderCooling() {
  renderAttention();
  renderNotices();
  if (!M.coolant) return;
  var g = '';
  if (CL && CL.verdict) {
    var ok = CL.verdict === 'OK';
    g += txt('Verdict', CL.verdict + (CL.hold ? ', hold' : '') + (CL.fire_ok === false ? ', fire blocked' : ''),
             ok ? 'b-ok' : 'b-bad');
    if (CL.reason) g += txt('Reason', CL.reason, 'b-warn');
    if (CL.phase) g += txt('Phase', CL.phase, 'b-dim');
  }
  g += txt('Coolant out', degc(M.coolant.down_c));
  g += txt('Coolant in', degc(M.coolant.up_c));
  g += txt('Pump', M.coolant.pump ? 'on' : 'off', M.coolant.pump ? 'b-ok' : 'b-warn');
  g += txt('TEC', M.coolant.tec ? 'on' : 'off', 'b-dim');
  g += flowRows();
  if (M.temps) {
    g += txt('Chassis', M.temps.chassis_c == null ? '\u2014' : degc(M.temps.chassis_c));
    g += txt('SoC die', M.temps.soc_c == null ? '\u2014' : degc(M.temps.soc_c),
             M.temps.soc_c != null && M.temps.soc_c >= 80 ? 'b-warn' : '');
    var thr = M.temps.soc_throttle;
    g += txt('SoC throttle', thr == null ? '\u2014' : (thr > 0 ? 'state ' + thr : 'none'),
             thr > 0 ? 'b-warn' : 'b-dim');
    g += txt('Supply (raw)', M.temps.supply_raw == null ? '\u2014' : String(M.temps.supply_raw), 'b-dim');
  }
  if (M.sys) {
    g += txt('CPU', M.sys.cpu_pct == null ? '\u2014' : M.sys.cpu_pct.toFixed(0) + '%',
             M.sys.cpu_pct != null && M.sys.cpu_pct >= 90 ? 'b-warn' : '');
    g += txt('Memory', M.sys.mem_pct == null ? '\u2014' : M.sys.mem_pct.toFixed(0) + '%',
             M.sys.mem_pct != null && M.sys.mem_pct >= 90 ? 'b-warn' : '');
  }
  if (M.fans) {
    g += txt('Air assist', rpm(M.fans.air_assist));
    g += txt('Exhaust', rpm(M.fans.exhaust));
    g += txt('Intake 1', rpm(M.fans.intake_1));
    g += S.cool_intake_fans === '1'
      ? txt('Intake 2', 'not fitted', 'b-dim')
      : txt('Intake 2', rpm(M.fans.intake_2));
  }
  $('cooling').innerHTML = g;
}
function sw(k, name, on, off, onCls, offCls) {
  var v = M.switches[k];
  return txt(name, v ? on : off, v ? onCls : offCls);
}
function renderSwitches() {
  if (!M.switches) return;
  var g = '';
  g += sw('lid', 'Lid', 'closed', 'OPEN', 'b-ok', 'b-warn');
  g += sw('button', 'Button', 'pressed', 'released', 'b-run', 'b-dim');
  g += sw('interlock_ok', 'Remote interlock', 'satisfied', 'OPEN (lockout)', 'b-ok', 'b-warn');
  g += sw('head', 'Head sense', 'detected', 'not detected', 'b-ok', 'b-dim');
  g += sw('hv_enable', 'HV enable', 'on', 'off', 'b-run', 'b-dim');
  $('switches').innerHTML = g;
}
function renderStat() {
  var g = '';
  g += txt('Firmware', S.version || '\u2014');
  g += txt('Homing', modeName(S.homing_mode));
  g += txt('Identity', S.gf_serial ? 'Override (S' + S.gf_serial + ')' : 'Factory fuses');
  g += kv(
    'Controller',
    "<span class='mono'>" + esc(location.hostname) + ':23</span> (Grbl 1.1)'
  );
  var sensor = CS.sensor && CS.sensor !== 'unknown' ? CS.sensor + ', ' : '';
  if (CS.capture_allowed === false && !CS.running)
    g += txt('Camera engine', sensor + 'off (lid open: privacy)');
  else if (CS.running)
    g += txt(
      'Camera engine',
      sensor +
        CS.cam +
        ' camera, ' +
        (CS.fps || 0).toFixed(1) +
        ' fps, ' +
        CS.encoder +
        ', ' +
        CS.clients +
        ' viewer' +
        (CS.clients === 1 ? '' : 's')
    );
  else g += txt('Camera engine', sensor ? sensor + 'idle' : 'idle');
  $('statgrid').innerHTML = g;
}
function renderGrbl() {
  var g = '';
  g += txt('Protocol', 'Grbl 1.1 (grblHAL)');
  g += kv('Connection', "<span class='mono'>" + esc(location.hostname) + ':23</span>');
  g += kv(
    'Camera stream',
    "<span class='mono'>http://" + esc(location.host) + '/?action=stream</span>'
  );
  var G = M.grbl;
  if (G && G.report) {
    var r = G.report,
      sn = r.sender || {},
      lz = r.laser || {},
      stale = G.age_s > 30;
    g += txt('Controller', r.state + (r.alarm ? ' (alarm ' + r.alarm + ')' : ''),
      stale ? 'b-warn' : r.state === 'Alarm' ? 'b-warn' : '');
    if (sn.connected)
      g += kv('Sender', "<span class='mono'>" + esc(sn.peer || '?') + '</span> for ' + fmtDur(sn.for_s));
    else g += txt('Sender', 'not connected');
    g += txt('Laser', (lz.armed ? 'armed' : lz.arming ? 'waiting for the button' : 'disarmed') +
      ' (' + lz.model + ', floor ' + lz.floor_pct + ' %)', lz.armed ? 'b-warn' : '');
    if (r.modals) g += kv('Modals', "<span class='mono'>" + esc(r.modals) + '</span>');
    if (stale) g += txt('Report age', G.age_s.toFixed(0) + ' s', 'b-warn');
  } else if ((S.controller_mode || 'grbl') === 'grbl')
    g += txt('Controller', 'no report');
  $('grblinfo').innerHTML = g;
}
var CRPoll = null;
function curverecRender(st) {
  var el = $('curverec-status');
  var live = st.state === 'waiting' || st.state === 'recording';
  $('curverec-start').hidden = live;
  $('curverec-stop').hidden = !live;
  $('curverec-apply').hidden = !(st.state === 'done' && st.curve);
  var t = st.state;
  if (st.state === 'waiting') t = 'waiting for the ladder to fire (' + st.elapsed_s + ' s)';
  if (st.state === 'recording') t = 'recording (' + st.elapsed_s + ' s, ' + st.samples + ' samples)';
  if (st.state === 'failed') t = 'failed: ' + (st.reason || '');
  if (st.state === 'done') {
    t = 'fit: ' + st.curve;
    var pts = st.points || [];
    if (pts.length) {
      t += ' | ';
      for (var i = 0; i < pts.length; i++)
        t += (i ? ', ' : '') + pts[i].density + '%\u2192' + pts[i].light.toFixed(1) + '%';
    }
  }
  el.textContent = t;
  if (live && !CRPoll) CRPoll = setInterval(curverecPoll, 2000);
  if (!live && CRPoll) { clearInterval(CRPoll); CRPoll = null; }
}
function curverecPoll() {
  fetch('/curve/status').then(function (r) { return r.json(); }).then(curverecRender).catch(function () {});
}
function fmtDur(s) {
  s = Math.max(0, Math.round(s || 0));
  if (s < 90) return s + ' s';
  if (s < 5400) return Math.round(s / 60) + ' min';
  return (s / 3600).toFixed(1) + ' h';
}
function fill(force) {
  fillForce = !!force;
  $('mode-grbl').className =
    'segbtn' + ((S.controller_mode || 'grbl') === 'grbl' ? ' segon' : '');
  $('mode-cloud').className = 'segbtn' + (S.controller_mode === 'cloud' ? ' segon' : '');
  setF('ui_units', S.ui_units || 'metric');
  setF('homing_mode', S.homing_mode || 'none');
  setF('gfcloud_home_x', S.gfcloud_home_x);
  setF('gfcloud_home_y', S.gfcloud_home_y);
  setF('manual_home_x', S.manual_home_x);
  setF('manual_home_y', S.manual_home_y);
  setF('manual_home_release', S.manual_home_release || '1');
  setF('envelope_x_mm', S.envelope_x_mm);
  setF('envelope_y_mm', S.envelope_y_mm);
  applyHomingSurface();
  $('homing_mode').onchange = applyHomingSurface;
  setF('gfcloud_home_timeout_s', S.gfcloud_home_timeout_s);
  setF('cloud_pause_backtrack_ticks', S.cloud_pause_backtrack_ticks);
  setF('cloud_resume_lead_ticks', S.cloud_resume_lead_ticks);
  setF('cloud_hold_max_s', S.cloud_hold_max_s);
  setF('pulse_warn_threshold_bytes', S.pulse_warn_threshold_bytes);
  setF('pulse_reject_threshold_bytes', S.pulse_reject_threshold_bytes);
  for (var ci = 0; ci < CK.length; ci++) setF(CK[ci], S[CK[ci]]);
  setF('laser_button_timeout_s', S.laser_button_timeout_s);
  setF('laser_disarm_s', S.laser_disarm_s);
  setF('laser_floor_density', S.laser_floor_density);
  setF('lens_park_z_mm', S.lens_park_z_mm);
  setF('lens_hall_edge_z_mm', S.lens_hall_edge_z_mm);
  setF('lens_stop_below_steps', S.lens_stop_below_steps);
  setF('lens_stop_above_steps', S.lens_stop_above_steps);
  setF('tray_offset_mm', S.tray_offset_mm);
  setF('laser_dose_curve', S.laser_dose_curve);
  setF('laser_corner_gamma', S.laser_corner_gamma);
  setF('laser_pulse_ticks', S.laser_pulse_ticks);
  setF('laser_pulse_min_ticks', S.laser_pulse_min_ticks);
  setF('cool_flow_watch', S.cool_flow_watch || '0');
  setF('cool_flow_hold_c', S.cool_flow_hold_c);
  setF('cool_flow_duty_min', S.cool_flow_duty_min);
  setF('cool_flow_duty_max', S.cool_flow_duty_max);
  setF('cool_tec_present', S.cool_tec_present || '0');
  /* Unset reads as Not counted, so choosing either count is a change
   * to save: the setup's gate waits for it. */
  setF('cool_intake_fans', S.cool_intake_fans || '');
  setF('lid_policy', S.lid_policy || 'cancel');
  setF('xy_microsteps', S.xy_microsteps || '32');
  setF('rail_settle_s', S.rail_settle_s);
  setF('lid_lamp_idle', S.lid_lamp_idle);
  setF('lid_cam_mirror', S.lid_cam_mirror || '0');
  setF('lid_cam_flip', S.lid_cam_flip || '0');
  setF('sound_volume', S.sound_volume);
  setF('wifi_country', S.wifi_country || '00');
  setF('gf_serial', S.gf_serial);
  if (fillForce) $('gf_password').value = '';
  $('gf_password').placeholder = S.gf_password_set
    ? '(override set: blank keeps it)'
    : '(factory fuses)';
  var uu = document.querySelectorAll('.ulen'),
    ui;
  for (ui = 0; ui < uu.length; ui++) uu[ui].textContent = uL();
  uu = document.querySelectorAll('.utemp');
  for (ui = 0; ui < uu.length; ui++) uu[ui].textContent = uT();
  for (var pk in PH)
    $(pk).placeholder = fnum(PH[pk][1] === 'ta' ? dTa(PH[pk][0]) : dTd(PH[pk][0]), 1);
  $('lens_park_z_mm').placeholder = fnum(dLen(3), 3);
  $('lens_hall_edge_z_mm').placeholder = fnum(dLen(3.35), 3);
  $('tray_offset_mm').placeholder = fnum(dLen(34.29), 3);
  $('host').textContent = (S.machine_id || '') + (S.version ? ' \u00b7 ' + S.version : '');
  fillForce = false;
  renderGateNotes();
  renderGatesBanner();
  renderStat();
  updateSaveBar();
}
(function () {
  for (var k in GN) if ($(k)) $(k).addEventListener('input', renderGateNotes);
})();
/* An immediate settings write outside the save bar (an action button):
 * the reply refills the page, keeping any edit in progress. */
function postNow(pairs, msgId) {
  $(msgId).textContent = 'saving\u2026';
  postSettings(pairs)
    .then(function (s) {
      S = s;
      fill();
      $(msgId).textContent = 'saved';
      setTimeout(function () {
        $(msgId).textContent = '';
      }, 2500);
    })
    .catch(function (e) {
      $(msgId).textContent = String(e || 'save failed');
    });
}
function clearIdentity() {
  $('gf_serial').value = orig.gf_serial || '';
  $('gf_password').value = '';
  postNow({ gf_serial: '', gf_password: '' }, 'msg-i');
}
(function () {
  fillRegions($('wifi_country'));
})();
/* The fuse identity takes the machine's button pressed for it, so it is
 * asked for in the hold dialog: the button is reserved before the press is
 * asked for, and a job waiting for its press is named instead. */
function showFuse() {
  $('msg-i').textContent = '';
  holdConfirm({
    title: 'Show the fuse identity?',
    body: ["The serial, hostname and password burned into this machine's fuses. They never change."],
    consent: { 'for': 'fuse' },
    send: function (c) {
      return fx('/fuse-identity?consent=' + encodeURIComponent(c));
    },
    done: function (f) {
      var g = '';
      g += kv('Serial', "<span class='mono'>" + esc(f.serial || '?') + '</span>');
      g += kv('Hostname', "<span class='mono'>" + esc(f.hostname || '?') + '</span>');
      g += kv('Password', "<span class='mono brk'>" + esc(f.password || '?') + '</span>');
      $('fusekv').innerHTML = g;
      $('fusewrap').className = 'on';
    }
  });
}
function hideFuse() {
  $('fusewrap').className = '';
  $('fusekv').innerHTML = '';
}
$('fusewrap').onclick = function (e) {
  if (e.target === this) hideFuse();
};
/* At its next tick, once a second, the cooling engine takes the thermal
 * hardware back from a diagnostic that ended. Until then the daemon
 * refuses a start as it refuses one on a busy machine: 409, "machine is
 * not idle". The panel sends that start once more after one second, and
 * shows the refusal only when the second start is refused too. Each press
 * of a start and each Abort counts in diagPress, and the second start goes
 * only while the count is still the one its press took: a later press or
 * an Abort cancels it. A later press writes its own text over the
 * canceled press's "starting"; the Abort clears it. */
var diagPress = 0;
function startDiag(t, again) {
  if (!again) diagPress++;
  var press = diagPress;
  $('msg-d').textContent = 'starting\u2026';
  fx('/diag/' + t, { method: 'POST' })
    .then(function (r) {
      if (!r.ok)
        return r.text().then(function (x) {
          if (!again && r.status === 409 && x === 'machine is not idle') {
            setTimeout(function () {
              if (press === diagPress) startDiag(t, true);
            }, 1000);
            return;
          }
          throw x;
        });
      $('msg-d').textContent = '';
      loadDiag();
    })
    .catch(function (e) {
      $('msg-d').textContent = String(e || 'failed');
    });
}
function abortDiag() {
  diagPress++;
  $('msg-d').textContent = '';
  fx('/diag/abort', { method: 'POST' });
}
function applyAa(v) {
  postNow({ cool_aa_offset_counts: String(v) }, 'msg-d');
}
function fmtEl(s) {
  return Math.floor(s / 60) + ':' + ('0' + (s % 60)).slice(-2);
}
function renderDiag() {
  var p = '',
    r = D.result,
    g = '';
  if (D.running) {
    $('diagabort').style.display = '';
    p += kv('Phase', esc(D.phase || ''));
    p += kv('Elapsed', fmtEl(D.elapsed_s || 0));
    p += kv(
      'Coolant',
      "<span class='mono'>down " +
        dTa(D.down_c || 0).toFixed(1) +
        ' / up ' +
        dTa(D.up_c || 0).toFixed(1) +
        ' ' +
        uT() +
        '</span>'
    );
  } else $('diagabort').style.display = 'none';
  $('diagpanel').innerHTML = p;
  var lg = $('diaglog');
  if (D.log && D.log.length) {
    lg.style.display = 'block';
    lg.textContent = D.log.join('\n');
    lg.scrollTop = lg.scrollHeight;
  } else lg.style.display = 'none';
  if (r && !D.running) {
    if (typeof r.offset_counts !== 'undefined') {
      g += txt(
        'Air-assist offset',
        r.offset_counts.toFixed(1) +
          ' counts (spread ' +
          r.spread_counts.toFixed(1) +
          ')  edges: ' +
          (r.steps || [])
            .map(function (s) {
              return s[0].toFixed(0) + '/' + s[1].toFixed(0);
            })
            .join(', '),
        r.error ? 'b-warn' : 'b-ok'
      );
      if (typeof r.recommend !== 'undefined')
        g += kv(
          'Recommended cool_aa_offset_counts',
          "<span class='mono'>" +
            r.recommend.toFixed(1) +
            '</span> ' +
            "<button class='btn btn-sm btn-primary' onclick='applyAa(" +
            r.recommend.toFixed(1) +
            ")'>Apply</button>"
        );
    }
    if (r.error) g += txt('Result', r.error, 'bigfail');
  }
  $('diagresult').innerHTML = g;
}
function loadDiag() {
  fetch('/diag/status')
    .then(function (r) {
      return r.json();
    })
    .then(function (d) {
      var was = !!D.running;
      D = d;
      renderDiag();
      if (was !== !!D.running) {
        locked = locked || D.running;
        lockApply();
      }
    })
    .catch(function () {});
}
var SL = {},
  jobTimer = null,
  lastApply = null;
var SLNAME = { sd: 'SD card', a: 'eMMC slot 1', b: 'eMMC slot 2', legacy: 'Legacy partition' };
function slotRow(n, s) {
  var b = '';
  if (s.booted) b += " <span class='b-ok'>booted</span>";
  if (s.next) b += " <span class='b-run'>next boot</span>";
  var lbl =
    s.present === 'yes'
      ? s.type
        ? esc(s.type) + ' ' + esc(s.version)
        : '(empty)'
      : '(not present)';
  /* A slot an update left half-written is never offered as a boot. */
  if (s.incomplete) b += " <span class='b-bad'>incomplete update: write it again</span>";
  var act =
    s.present === 'yes' && !s.next && !s.incomplete
      ? " <button class='btn btn-sm btn-outline-secondary' data-boot='" +
        n +
        "'>Set next boot</button>"
      : '';
  return (
    "<div class='kv'><span>" + SLNAME[n] + '</span><span>' + lbl + b + act + '</span></div>'
  );
}
function tgt() {
  var n = $('applyslot').value;
  if (!n) return null;
  var s = (SL.slots || {})[n] || {};
  return {
    slot: n,
    name: SLNAME[n] || n,
    cur: s.type ? esc(s.type) + ' ' + esc(s.version || '') : 'empty'
  };
}
function archName(a) {
  return a.version
    ? 'Factory v' + esc(a.version)
    : a.date
      ? 'Factory build ' + esc(a.date)
      : esc(a.file);
}
function renderSlots() {
  var g = '',
    n,
    sl = SL.slots || {};
  for (n in sl) g += slotRow(n, sl[n]);
  $('slottbl').innerHTML = g;
  var prev = $('applyslot').value,
    opts = [],
    t = ['a', 'b'],
    i;
  for (i = 0; i < t.length; i++) {
    var s = sl[t[i]] || {};
    if (s.booted || s.present !== 'yes') continue;
    opts.push({
      v: t[i],
      f: s.type === 'factory',
      label: SLNAME[t[i]] + ' \u2014 ' + esc(s.type || 'empty') + ' ' + esc(s.version || '')
    });
  }
  opts.sort(function (x, y) {
    return (x.f ? 1 : 0) - (y.f ? 1 : 0);
  });
  var sel = '';
  for (i = 0; i < opts.length; i++)
    sel += "<option value='" + opts[i].v + "'>" + opts[i].label + '</option>';
  $('applyslot').innerHTML = sel || "<option value=''>(none writable)</option>";
  if (prev) $('applyslot').value = prev;
  renderLists();
}
function renderLists() {
  var tg = tgt(),
    to = tg ? tg.name : 'the target slot',
    n,
    i;
  var st = SL.staged || {},
    g2 = '';
  var lb = { download: 'Downloaded release', upload: 'Uploaded archive' };
  for (n in lb) {
    var e = st[n] || {};
    if (!e.present) continue;
    g2 +=
      "<div class='kv'><span>" +
      lb[n] +
      "</span><span class='mono'>" +
      esc(e.version || '?') +
      (e.newer === false ? " <span class='b-warn'>not newer than the installed version</span>" : '') +
      (e.signature && e.signature !== 'forgefirm' ? " <span class='b-warn'>" + esc(e.signature) + '</span>' : '') +
      ' \u00b7 ' +
      Math.round(e.bytes / 1048576) +
      ' MB' +
      " <button class='btn btn-sm btn-primary' data-apply='" +
      n +
      "' data-ver='" +
      esc(e.version || 'this image') +
      "'>Install to " +
      esc(to) +
      '</button></span></div>';
  }
  $('stagedlist').innerHTML = g2 || "<p class='hint'>Nothing staged yet.</p>";
  var ar = SL.archives || [],
    g3 = '';
  for (i = 0; i < ar.length; i++) {
    var a = ar[i];
    g3 +=
      "<div class='kv'><span>" +
      archName(a) +
      "</span><span class='mono'>" +
      Math.round(a.bytes / 1048576) +
      ' MB' +
      " <button class='btn btn-sm btn-outline-secondary' data-restore='" +
      esc(a.file) +
      "' data-ver='" +
      esc(a.version ? 'v' + a.version : a.date || a.file) +
      "'>Restore to " +
      esc(to) +
      '</button></span></div>';
  }
  $('archlist').innerHTML =
    g3 || "<p class='hint'>No factory archives on /data (the installer creates them).</p>";
}
function loadSlots() {
  fetch('/slots')
    .then(function (r) {
      return r.json();
    })
    .then(function (s) {
      SL = s;
      renderSlots();
    })
    .catch(function () {});
}
function bootTo(t) {
  fx('/boot?target=' + t, { method: 'POST' })
    .then(function (r) {
      return r.json();
    })
    .then(function (j) {
      if (j.ok) {
        $('msg-slot').textContent = 'next boot set; reboot to switch';
        loadSlots();
      } else $('msg-slot').textContent = (j.error || '?') + (j.detail ? ': ' + j.detail : '');
    });
}
function doReboot() {
  if (!confirm('Reboot the machine now?')) return;
  fx('/system/reboot?confirm=1', { method: 'POST' })
    .then(function (r) {
      return r.json();
    })
    .then(function (j) {
      $('msg-slot').textContent = j.rebooting ? 'rebooting\u2026' : j.error || '?';
    });
}
/* ---- A change that needs an operator at the machine -----------------
 * The dialog asks; OK sends the request, which the daemon takes only on
 * a press of the machine button made for this dialog. The dialog closes
 * when the daemon takes it, or on Cancel, and on nothing else: a refusal
 * stays in the dialog, and one for the button (403, "not pressed") says
 * the button was not pressed, so OK can go again once it is. While a
 * request is out, neither button answers.
 *
 * The dialog's press is a consent of its own (POST /button/reserve, under
 * a name of its own, for=<what OK does> and what exactly, renewed every
 * second from the moment it is shown until it is hidden): bound to this
 * session and to what the dialog shows, taken once by the request OK
 * sends (consent=<its name>), and refused, with the other one, when
 * another session's dialog asks at the same time. A press used, or a
 * consent ended, is no consent any more: a refusal other than "not
 * pressed" starts the dialog's consent again under a new name, so the
 * next OK needs a new press. A job waiting for the button press would take
 * the press as its own, so the consent reserves the button: the cooling
 * engine then blocks fire and withholds every armed window's
 * acknowledgment, and the controllers' arm and resume refuse. The dialog
 * asks for the press only once the daemon says the consent is ready (on
 * file long enough for both controllers to have read it, and no job
 * waiting for the press); until then OK is off, and a job that waits is
 * named. Once the daemon has read the press, the dialog says so. A ready is as old
 * as the request it answered, by the larger of its monotonic and its
 * wall-clock age (a wall-clock step back leaves the monotonic age; the
 * monotonic clock can stand still while the device sleeps, the wall clock
 * does not): past HOLD_FRESH_MS it asks for nothing, and an answer that
 * arrives older than that asks for nothing either. A dialog asked for
 * while the last one fades out is shown once that one is hidden. */
var HOLD_NOT_PRESSED = "The machine's button was not pressed for this. Press it once, then press OK again.";
var HOLD_JOB_WAITS = 'A job is waiting for the button press: cancel it first.';
var HOLD_FRESH_MS = 2500;
var holdModal = null,
  holdReq = null,
  holdPending = null,
  holdClosing = false,
  holdTimer = null,
  holdReady = false,
  holdAt = 0,
  holdWall = 0;
/* ready: the consent asks for the press; pressed: the daemon read it. */
function holdShowReady(ready, waits, pressed) {
  holdReady = !!(ready || pressed);
  $('hold-press').style.display = holdReady && !pressed ? '' : 'none';
  $('hold-pressed').style.display = holdReady && pressed ? '' : 'none';
  $('hold-wait').style.display = holdReady ? 'none' : '';
  $('hold-wait').textContent = waits || 'Making sure no job can take the press…';
  if (!$('hold-cancel').disabled) $('hold-ok').disabled = !holdReady;
}
/* A name for one prompt's reservation: no other tab's or dialog's. */
function resNonce() {
  return Math.random().toString(36).slice(2, 10) + Date.now().toString(36);
}
/* An answer's document: JSON, or main.c's refusal in plain text as
 * {error: <the text>}. */
function holdAnswer(r) {
  return r.text().then(function (t) {
    try {
      return JSON.parse(t) || {};
    } catch (e) {
      return { error: t };
    }
  });
}
/* The dialog's consent registered or renewed (on), or ended: what it is
 * for and what exactly go with every renewal, so that a renewal can only
 * be the same consent's. */
function holdReserve(o, on) {
  var q = 'on=' + (on ? '1' : '0') + '&id=' + encodeURIComponent(o.nonce),
    k;
  if (on) for (k in o.consent) q += '&' + encodeURIComponent(k) + '=' + encodeURIComponent(o.consent[k]);
  return fx('/button/reserve?' + q, { method: 'POST' }).then(holdAnswer);
}
/* The press was used or the consent ended: the dialog's next press is a
 * new consent's, under a new name. */
function holdRenew(o) {
  holdReserve(o, false).catch(function () {});
  o.nonce = resNonce();
  holdShowReady(false, '', false);
}
/* The age of the request a ready answered: the larger of its two clocks'. */
function holdAge(sent, sentWall) {
  return Math.max(performance.now() - sent, Date.now() - sentWall);
}
/* A ready no answer has confirmed for HOLD_FRESH_MS, counted from the
 * request it answered, asks for nothing. Checked on every frame the
 * browser paints while the dialog is shown, so no frame shows a ready
 * older than that, the first frame after a sleep of the device included;
 * and when the tab comes back into view, the window gains the focus, or
 * the page is shown again, whose frames and timers the browser may have
 * held. */
var holdFrame = 0;
function holdFresh() {
  if (holdReady && holdAge(holdAt, holdWall) > HOLD_FRESH_MS) holdShowReady(false, '');
}
function holdWatch() {
  holdFresh();
  holdFrame = requestAnimationFrame(holdWatch);
}
document.addEventListener('visibilitychange', holdFresh);
window.addEventListener('focus', holdFresh);
window.addEventListener('pageshow', holdFresh);
function holdTick() {
  var o = holdReq;
  if (!o) return;
  if (o.pending) return;                /* one renewal at a time: a stalled one is not piled on */
  o.pending = true;
  var sent = performance.now(),
    sentWall = Date.now();
  holdReserve(o, true)
    .then(function (j) {
      if (holdReq !== o) return;
      /* An answer older than the bound when it arrives asks for nothing:
       * the reservation it confirmed may have lapsed since. */
      if (holdAge(sent, sentWall) > HOLD_FRESH_MS) {
        holdShowReady(false, '');
        return;
      }
      holdAt = sent;
      holdWall = sentWall;
      holdShowReady(!!j.ready, j.waits || (j.error ? String(j.error) : ''), !!j.pressed);
    })
    .catch(function () {
      if (holdReq === o) holdShowReady(false, 'no answer from the machine');
    })
    .then(function () {
      o.pending = false;
    });
}
function holdConfirm(o) {
  if (!holdModal) {
    holdModal = new bootstrap.Modal($('holdmodal'), { backdrop: 'static', keyboard: false });
    /* The request that goes with a closing dialog is the one it had when
     * the close began. Its reservation is renewed only while it is shown,
     * and ended once it is hidden; a dialog asked for meanwhile waits for
     * that. */
    var closing = null;
    $('holdmodal').addEventListener('shown.bs.modal', function () {
      if (holdTimer) clearInterval(holdTimer);
      holdTimer = setInterval(holdTick, 1000);
      if (!holdFrame) holdFrame = requestAnimationFrame(holdWatch);
      holdTick();
    });
    $('holdmodal').addEventListener('hide.bs.modal', function () {
      holdClosing = true;
      closing = holdReq;
    });
    $('holdmodal').addEventListener('hidden.bs.modal', function () {
      holdClosing = false;
      if (holdTimer) clearInterval(holdTimer);
      holdTimer = null;
      if (holdFrame) cancelAnimationFrame(holdFrame);
      holdFrame = 0;
      if (closing) holdReserve(closing, false).catch(function () {});
      if (holdReq === closing) holdReq = null;
      closing = null;
      if (holdPending) {
        var p = holdPending;
        holdPending = null;
        holdConfirm(p);
      }
    });
  }
  if (holdClosing) {
    holdPending = o;
    return;
  }
  o.nonce = resNonce();
  holdReq = o;
  $('hold-title').textContent = o.title;
  $('hold-body').innerHTML = o.body
    .map(function (p) {
      return '<p>' + esc(p) + '</p>';
    })
    .join('');
  $('hold-err').style.display = 'none';
  $('hold-err').textContent = '';
  $('hold-cancel').disabled = false;
  holdShowReady(false, '');
  holdModal.show();
}
function holdGo() {
  var o = holdReq;
  if (!o || !holdReady) return;
  if (holdAge(holdAt, holdWall) > HOLD_FRESH_MS) {
    holdShowReady(false, '');
    return;
  }
  var refuse = function (why) {
    $('hold-err').textContent = why;
    $('hold-err').style.display = '';
    $('hold-cancel').disabled = false;
    $('hold-ok').disabled = !holdReady;
  };
  if (CL && CL.armed) {
    refuse(HOLD_JOB_WAITS);
    return;
  }
  $('hold-ok').disabled = true;
  $('hold-cancel').disabled = true;
  $('hold-err').style.display = 'none';
  o.send(o.nonce)
    .then(function (r) {
      return holdAnswer(r).then(function (j) {
        if (holdReq !== o) return;
        if (r.ok) {
          holdModal.hide();
          o.done(j);
          return;
        }
        /* Not pressed yet (403): the consent stands, and a press then OK
         * takes it. Anything else used the press or ended the consent. */
        if (r.status !== 403) holdRenew(o);
        refuse(j.button === 'not pressed' ? HOLD_NOT_PRESSED : j.error || 'the machine refused it (HTTP ' + r.status + ')');
      });
    })
    .catch(function () {
      if (holdReq === o) refuse('no answer from the machine');
    });
}
/* Every setting back to a fresh install: the daemon leaves the request
 * and restarts the machine, and the boot carries it out. It takes the
 * machine button pressed for its dialog. */
function doReset() {
  /* A job waiting for the press would take the hold as its own. */
  if (CL && CL.armed) {
    $('msg-reset').textContent = HOLD_JOB_WAITS;
    return;
  }
  $('msg-reset').textContent = '';
  holdConfirm({
    title: 'Reset all settings and restart?',
    body: [
      'Your account, every setting, the setup record, the API tokens and every extension package are removed, and the setup runs again.'
    ],
    consent: { 'for': 'reset' },
    send: function (c) {
      return fx('/system/reset?confirm=1&consent=' + encodeURIComponent(c), { method: 'POST' });
    },
    done: function () {
      /* The machine restarts a few seconds after the answer; a button still
       * held when it starts asks for the factory recovery. */
      $('msg-reset').textContent =
        'Let go of the button now. Restarting\u2026 the setup opens when the machine is back';
      waitBack($('msg-reset'));
    }
  });
}
/* The machine goes down, then comes back: then the browser opens "/",
 * which serves what the machine now wants (after a reset, the setup).
 * A restart faster than the polling is caught by opening "/" after
 * three minutes regardless. */
function waitBack(el) {
  var t0 = Date.now(),
    down = false;
  var open = function (why) {
    el.textContent = why;
    setTimeout(function () {
      location.replace('/');
    }, 1500);
  };
  var tick = function () {
    var age = Date.now() - t0;
    var ctl = typeof AbortController !== 'undefined' ? new AbortController() : null;
    var timer = ctl
      ? setTimeout(function () {
          ctl.abort();
        }, 2500)
      : null;
    fetch('/status', { cache: 'no-store', signal: ctl ? ctl.signal : undefined })
      .then(function (r) {
        if (timer) clearTimeout(timer);
        if (!r.ok) throw new Error('down');
        if (down) open('the machine is back; opening the page');
        else if (age > 3 * 60000) open('opening the page');
        else setTimeout(tick, 2000);
      })
      .catch(function () {
        if (timer) clearTimeout(timer);
        down = true;
        if (age > 8 * 60000) {
          el.textContent =
            'the machine has not come back after eight minutes; check the machine, then reload this page';
          return;
        }
        setTimeout(tick, 3000);
      });
  };
  setTimeout(tick, 2000);
}
/* ---- The ForgeFIRM release ------------------------------------------
 * The daemon checks the published release once a day, and on the Check
 * now button, and keeps the answer. The page reads it at load and every
 * half hour, raises the alert on every tab for a release newer than the
 * installed version until that release is dismissed, and runs the whole
 * install from one dialog: download, verify, write the other slot,
 * select it for the next boot, restart, and reload this page when the
 * machine is back, so the browser takes the new panel. */
var REL = null,
  relModal = null,
  relJob = null;
function relDate(iso) {
  var d = new Date(iso);
  return isNaN(d.getTime()) ? iso || '?' : d.toLocaleDateString();
}
function relSize(b) {
  return b > 0 ? (b / 1048576).toFixed(1) + ' MB' : '?';
}
function renderRelease() {
  var j = REL || {};
  var alert = !!(j.available && j['new'] && !j.dismissed);
  $('rel-banner').style.display = alert && !relJob ? '' : 'none';
  $('rel-banner-ver').textContent = j.version || '';
  var g =
    "<div class='kv'><span>Installed</span><span class='mono'>" +
    esc(j.current || S.version || '?') +
    '</span></div>';
  if (j.available)
    g +=
      "<div class='kv'><span>Latest release</span><span class='mono'>" +
      esc(j.version) +
      (j['new']
        ? " <span class='b-run'>update available</span>" +
          (j.dismissed ? ' (alert dismissed)' : '')
        : " <span class='b-ok'>up to date</span>") +
      '</span></div>';
  else
    g +=
      "<div class='kv'><span>Latest release</span><span>" +
      esc(j.detail || 'not checked yet') +
      '</span></div>';
  if (j.checked)
    g +=
      "<div class='kv'><span>Last check</span><span>" +
      esc(new Date(j.checked * 1000).toLocaleString()) +
      '</span></div>';
  $('updinfo').innerHTML = g;
  var b = $('relbtn');
  b.style.display = j.available ? '' : 'none';
  b.textContent = j['new'] ? 'Install ' + j.version : 'Release notes';
  b.className = 'btn btn-sm ' + (j['new'] ? 'btn-primary' : 'btn-outline-secondary');
  $('relundo').style.display = j.available && j['new'] && j.dismissed ? '' : 'none';
}
function loadRelease() {
  fx('/update/release')
    .then(function (r) {
      return r.json();
    })
    .then(function (j) {
      if (j.error) return;
      REL = j;
      renderRelease();
    })
    .catch(function () {});
}
function checkUpd() {
  $('msg-u').textContent = 'checking\u2026';
  fx('/update/check', { method: 'POST' })
    .then(function (r) {
      return r.json();
    })
    .then(function (j) {
      if (j.error) {
        $('msg-u').textContent = j.error;
        return;
      }
      $('msg-u').textContent = '';
      REL = j;
      renderRelease();
    })
    .catch(function () {
      $('msg-u').textContent = 'check failed';
    });
}
function setDismissed(v) {
  fx('/update/dismiss?version=' + encodeURIComponent(v), { method: 'POST' })
    .then(function (r) {
      return r.json();
    })
    .then(function (j) {
      if (j.error) {
        toast('Release', j.error, false);
        return;
      }
      REL = j;
      renderRelease();
    })
    .catch(function () {});
}
function dismissRelease() {
  if (!REL || !REL.version) return;
  setDismissed(REL.version);
  if (relModal && !relJob) relModal.hide();
}
function undismissRelease() {
  setDismissed('');
}
/* The slot the install writes: the a/b slot that is present and not the
 * booted one. `next` when the saved boot selection already points at
 * it, which the daemon refuses to overwrite. */
function relTargetSlot() {
  var sl = SL.slots || {},
    t = ['a', 'b'],
    booted = null,
    target = null;
  for (var i = 0; i < t.length; i++) {
    var s = sl[t[i]] || {};
    if (s.booted) booted = t[i];
    else if (s.present === 'yes') target = t[i];
  }
  return { target: target, booted: booted, next: !!(target && sl[target].next) };
}
function openRelease() {
  if (!REL || !REL.available) return;
  if (!relModal)
    relModal = new bootstrap.Modal($('relmodal'), { backdrop: 'static', keyboard: false });
  if (!relJob) relShowView();
  relModal.show();
}
function relShowView() {
  var j = REL,
    t = relTargetSlot();
  $('rel-title').textContent = 'ForgeFIRM ' + j.version;
  $('rel-cur').textContent = j.current || S.version || '?';
  $('rel-ver').textContent = j.version;
  $('rel-pub').textContent = relDate(j.published);
  $('rel-size').textContent = relSize(j.bytes);
  $('rel-notes').innerHTML = j.notes
    ? mdRender(j.notes)
    : "<p class='hint'>This release has no notes.</p>";
  $('rel-notes').scrollTop = 0;
  var plan = '';
  if (j['new'])
    plan = t.target
      ? 'Install and restart downloads the release, verifies its signature, writes it to ' +
        SLNAME[t.target] +
        ' (the slot not running), selects that slot for the next boot, and restarts the ' +
        'machine. The running firmware stays in ' +
        (SLNAME[t.booted] || 'its slot') +
        ', where the boot selector can go back to it.'
      : 'No firmware slot is free to write: the inventory shows no present slot other than ' +
        'the running one.';
  $('rel-plan').textContent = plan;
  $('rel-view').hidden = false;
  $('rel-run').hidden = true;
  $('rel-close').style.display = '';
  $('rel-later').style.display = '';
  $('rel-later').textContent = 'Not now';
  $('rel-dismiss').style.display = j['new'] && !j.dismissed ? '' : 'none';
  $('rel-install').style.display = j['new'] && t.target ? '' : 'none';
  $('rel-reload').style.display = 'none';
}
function relStep(step, pct, phase) {
  relJob.step = step;
  var li = $('rel-steps').children,
    past = true;
  for (var i = 0; i < li.length; i++) {
    var s = li[i].getAttribute('data-step');
    if (s === step) {
      li[i].className = 'cur';
      past = false;
    } else li[i].className = past ? 'done' : '';
  }
  var bar = $('rel-bar');
  bar.style.width = pct + '%';
  bar.parentNode.setAttribute('aria-valuenow', pct);
  bar.className =
    'progress-bar' + (relJob.striped ? ' progress-bar-striped progress-bar-animated' : '');
  if (phase !== undefined) $('rel-phase').textContent = phase;
}
function relFail(msg) {
  relJob = null;
  $('rel-err').textContent = msg;
  $('rel-err').style.display = '';
  $('rel-phase').textContent = '';
  $('rel-bar').className = 'progress-bar bg-danger';
  $('rel-close').style.display = '';
  $('rel-later').style.display = '';
  $('rel-later').textContent = 'Close';
  renderRelease();
  loadSlots();
  jobPoll();
}
function relInstall() {
  var t = relTargetSlot();
  if (!t.target) return;
  relJob = {
    slot: t.target,
    booted: t.booted,
    next: t.next,
    step: '',
    striped: false,
    oldVersion: S.version || ''
  };
  $('rel-view').hidden = true;
  $('rel-run').hidden = false;
  $('rel-err').style.display = 'none';
  $('rel-close').style.display = 'none';
  $('rel-later').style.display = 'none';
  $('rel-dismiss').style.display = 'none';
  $('rel-install').style.display = 'none';
  $('rel-banner').style.display = 'none';
  relStep('download', 2, 'starting the download');
  relPost('/update/download', function () {
    relWatchJob('download');
  });
}
/* A write on the flow's behalf: a started, ok, or rebooting reply
 * continues it; anything else ends it with the daemon's reason. */
function relPost(url, next) {
  fx(url, { method: 'POST' })
    .then(function (r) {
      return r.json();
    })
    .then(function (j) {
      if (!relJob) return;
      if (j.started || j.ok || j.rebooting) next(j);
      else relFail((j.error || 'the machine refused ' + url) + (j.detail ? ': ' + j.detail : ''));
    })
    .catch(function () {
      if (relJob) relFail('the machine did not answer (' + url + ')');
    });
}
/* Follow the daemon's job to its end: the download, then the apply. */
function relWatchJob(kind) {
  var poll = function () {
    if (!relJob) return;
    fetch('/update/status')
      .then(function (r) {
        return r.json();
      })
      .then(function (j) {
        if (!relJob) return;
        if (j.running || j.kind !== kind || !j.result) {
          if (j.running) relJobProgress(kind, j);
          setTimeout(poll, 1000);
          return;
        }
        if (j.result.ok === false) {
          relFail(
            (j.result.error || kind + ' failed') + (j.result.detail ? ': ' + j.result.detail : '')
          );
          return;
        }
        /* What was downloaded, and what the slot now holds, is the release
         * this dialog shows, or the install stops before the next boot moves. */
        if (relVer(j.result.version) !== relVer(REL.version)) {
          relFail(
            'The ' +
              (kind === 'download' ? 'downloaded archive' : 'written slot') +
              ' is ' +
              (j.result.version || 'of no version') +
              ', not the release ' +
              REL.version +
              '. Nothing was selected for the next boot.'
          );
          return;
        }
        if (kind === 'download') relApply();
        else relSelect();
      })
      .catch(function () {
        setTimeout(poll, 2000);
      });
  };
  poll();
}
var APPLY_PCT = {
  'taking update lock': 52,
  'verifying archive': 55,
  'unmounting target': 58,
  'writing slot': 60,
  'verifying written slot': 88
};
function relJobProgress(kind, j) {
  var ph = j.phase || '',
    pct;
  relJob.striped = false;
  if (kind === 'download') {
    if (ph === 'verifying signature') {
      relStep('verify', 47, 'verifying the signature');
      return;
    }
    if (ph === 'downloading') {
      var mb = j.progress_bytes > 0 ? Math.round(j.progress_bytes / 1048576) : 0;
      if (REL.bytes > 0 && j.progress_bytes >= 0)
        pct = 5 + Math.min(40, Math.round((40 * j.progress_bytes) / REL.bytes));
      else {
        pct = 20;
        relJob.striped = true;
      }
      relStep('download', pct, 'downloading: ' + mb + ' MB of ' + relSize(REL.bytes));
      return;
    }
    relStep('download', 3, ph);
    return;
  }
  pct = APPLY_PCT[ph];
  if (ph === 'writing slot') {
    pct = Math.min(84, 60 + Math.floor((j.elapsed || 0) / 4));
    relJob.striped = true;
  }
  relStep('apply', pct || 52, ph);
}
function relApply() {
  var go = function () {
    relStep('apply', 50, 'starting the install');
    relPost('/update/apply?file=download&slot=' + relJob.slot, function () {
      relWatchJob('apply');
    });
  };
  /* A slot already selected for the next boot is refused for writing:
   * point the next boot back at the running slot first. */
  if (relJob.next && relJob.booted) relPost('/boot?target=' + relJob.booted, go);
  else go();
}
/* A version as written, without its leading v. */
function relVer(v) {
  return String(v || '').replace(/^v/, '');
}
function relSelect() {
  relStep('select', 92, 'selecting ' + SLNAME[relJob.slot] + ' for the next boot');
  relPost('/boot?target=' + relJob.slot, function () {
    relStep('reboot', 96, 'restarting the machine');
    /* A restart refused for a job (or a sender) leaves the next boot set:
     * the new firmware starts at the next restart. */
    fx('/system/reboot?confirm=1', { method: 'POST' })
      .then(function (r) {
        return r.json();
      })
      .then(function (j) {
        if (!relJob) return;
        if (j.rebooting) relWait();
        else
          relFail(
            'The new firmware is installed and selected for the next boot, but the machine did not restart: ' +
              (j.error || 'refused') +
              '. Finish the job, then restart from the System card.'
          );
      })
      .catch(function () {
        if (relJob) relFail('the machine did not answer the restart');
      });
  });
}
/* The machine goes down, then comes back: then the page reloads, so the
 * browser takes the panel the new firmware serves. A machine that never
 * seems to go down (a restart faster than the polling) is caught by its
 * version changing, or reloaded after three minutes regardless. */
function relWait() {
  relJob.striped = true;
  relJob.down = false;
  relJob.waitT0 = Date.now();
  relStep('wait', 100, 'the machine is restarting');
  var reload = function (why) {
    $('rel-phase').textContent = why;
    relJob = null;
    setTimeout(function () {
      location.reload();
    }, 1500);
  };
  var tick = function () {
    if (!relJob) return;
    var age = Date.now() - relJob.waitT0;
    var ctl = typeof AbortController !== 'undefined' ? new AbortController() : null;
    var timer = ctl
      ? setTimeout(function () {
          ctl.abort();
        }, 2500)
      : null;
    fetch('/status', { cache: 'no-store', signal: ctl ? ctl.signal : undefined })
      .then(function (r) {
        if (!r.ok) throw new Error('down');
        return r.json();
      })
      .then(function (s) {
        if (timer) clearTimeout(timer);
        if (!relJob) return;
        if (relJob.down) reload('the machine is back; reloading the page');
        else if (s.version && s.version !== relJob.oldVersion)
          reload('the machine reports ' + s.version + '; reloading the page');
        else if (age > 3 * 60000) reload('reloading the page');
        else setTimeout(tick, 2000);
      })
      .catch(function () {
        if (timer) clearTimeout(timer);
        if (!relJob) return;
        if (!relJob.down) {
          relJob.down = true;
          $('rel-phase').textContent = 'the machine is restarting; waiting for it to come back';
        }
        if (age > 8 * 60000) {
          relFail(
            'The machine has not come back after eight minutes. Check the machine, then ' +
              'reload this page.'
          );
          $('rel-reload').style.display = '';
          return;
        }
        setTimeout(tick, 3000);
      });
  };
  setTimeout(tick, 3000);
}
function jobPoll() {
  fetch('/update/status')
    .then(function (r) {
      return r.json();
    })
    .then(function (j) {
      var g;
      if (j.running) {
        g =
          esc(j.kind) +
          ': ' +
          esc(j.phase || '\u2026') +
          ' (' +
          j.elapsed +
          's' +
          (j.progress_bytes > 0 ? ', ' + Math.round(j.progress_bytes / 1048576) + ' MB' : '') +
          ')';
        if (!jobTimer) jobTimer = setInterval(jobPoll, 2000);
      } else {
        if (jobTimer) {
          clearInterval(jobTimer);
          jobTimer = null;
          loadSlots();
        }
        /* The unsigned dialog only for the apply this tab started (its job
         * number), once: never for another tab's job or an older result. */
        if (
          j.result &&
          j.result.ok === false &&
          String(j.result.error || '').indexOf('confirm_unsigned') >= 0 &&
          lastApply &&
          lastApply.job === j.job
        ) {
          var la = lastApply;
          lastApply = null;
          applyConsent(la.f, la.s, la.e, ['unsigned']);
        }
        g = j.result
          ? j.result.ok
            ? "<span class='b-ok'>" +
              esc(j.kind) +
              ' ok' +
              (j.result.version ? ' \u2014 ' + esc(j.result.version) : '') +
              '</span>'
            : "<span class='b-bad'>" + esc(j.result.error || 'failed') + '</span>'
          : 'no job running';
      }
      $('jobpanel').innerHTML = g;
    })
    .catch(function () {});
}
/* Start a job; done(j) gets the answer (started or refused). */
function startJob(url, q, msgid, done) {
  $(msgid).textContent = '';
  fx(url + (q ? '?' + q : ''), { method: 'POST' })
    .then(function (r) {
      return r.json();
    })
    .then(function (j) {
      if (done) done(j);
      if (j.started) jobPoll();
      else $(msgid).textContent = j.error || '?';
    });
}
/* An install the daemon takes only with the machine's button held: an
 * archive not signed with the release key, or one not newer than the
 * installed version. The dialog names the archive (its version and the
 * start of its SHA-256), and the request carries the whole SHA-256, so
 * the press consents to that archive and the daemon refuses any other. */
function applyConsent(f, slot, e, needs) {
  var q = 'file=' + f + '&slot=' + slot + '&sha256=' + encodeURIComponent(e.sha256 || '');
  /* The consent names the same file, slot, archive and what the install
   * skips as the apply does (main.c, consent_subject). */
  var consent = { 'for': 'firmware', file: f, slot: slot, sha256: e.sha256 || '' };
  var body = [];
  if (needs.indexOf('unsigned') >= 0) {
    q += '&confirm_unsigned=1';
    consent.confirm_unsigned = '1';
    body.push('The archive is not signed with the release key.');
  }
  if (needs.indexOf('downgrade') >= 0) {
    q += '&downgrade=1';
    consent.downgrade = '1';
    body.push(
      'It is ' +
        (e.version || 'an archive with no version') +
        ', not newer than the installed ' +
        ((REL && REL.current) || S.version || 'version') +
        '.'
    );
  }
  body.push('Archive SHA-256 ' + String(e.sha256 || '?').slice(0, 16) + '…');
  holdConfirm({
    title: needs.length > 1 ? 'Install this archive anyway?' : needs[0] === 'unsigned' ? 'Install unsigned firmware?' : 'Install an older version?',
    body: body,
    consent: consent,
    send: function (c) {
      return fx('/update/apply?' + q + '&consent=' + encodeURIComponent(c), { method: 'POST' });
    },
    done: function (r) {
      if (r.started) jobPoll();
      else $('msg-up').textContent = r.error || '?';
    }
  });
}
function applyStaged(f, ver) {
  var t = tgt();
  if (!t) {
    $('msg-up').textContent = 'no writable target slot';
    return;
  }
  var e = (SL.staged || {})[f] || {};
  var needs = [];
  if (e.signature && e.signature !== 'forgefirm') needs.push('unsigned');
  if (e.newer === false) needs.push('downgrade');
  if (
    !confirm(
      'Install ' +
        ver +
        ' to ' +
        t.name +
        '?\nThis ERASES its current contents (' +
        t.cur +
        ').'
    )
  )
    return;
  if (needs.length) {
    applyConsent(f, t.slot, e, needs);
    return;
  }
  lastApply = { f: f, s: t.slot, e: e, job: null };
  var mine = lastApply;
  startJob('/update/apply', 'file=' + f + '&slot=' + t.slot + '&sha256=' + encodeURIComponent(e.sha256 || ''), 'msg-up', function (j) {
    /* Only a started apply's result is this tab's to act on. */
    if (lastApply !== mine) return;
    if (j.started) mine.job = j.job;
    else lastApply = null;
  });
}
function restoreArch(f, ver) {
  var t = tgt();
  if (!t) {
    $('msg-r').textContent = 'no writable target slot';
    return;
  }
  if (
    !confirm(
      'Restore factory ' +
        ver +
        ' to ' +
        t.name +
        '?\nThis ERASES its current contents (' +
        t.cur +
        ').'
    )
  )
    return;
  startJob('/restore/factory', 'file=' + encodeURIComponent(f) + '&slot=' + t.slot, 'msg-r');
}
function uploadFw() {
  var fi = $('fwfile');
  if (!fi.files || !fi.files.length) {
    $('msg-up').textContent = 'choose a .fw file';
    return;
  }
  var fd = new FormData();
  fd.append('file', fi.files[0]);
  $('msg-up').textContent = 'uploading\u2026';
  fx('/update/upload', { method: 'POST', body: fd })
    .then(function (r) {
      return r.json();
    })
    .then(function (j) {
      if (j.ok) {
        $('msg-up').textContent = 'uploaded ' + (j.version || '') + ' (' + j.signature + ')';
        loadSlots();
      } else $('msg-up').textContent = j.error || 'upload failed';
    })
    .catch(function () {
      $('msg-up').textContent = 'upload failed';
    });
}
var LG = {},
  logName = 'forgectrl',
  logOff = -1,
  logTimer = null;
function fmtBytes(b) {
  return b < 1024
    ? b + ' B'
    : b < 1048576
      ? Math.round(b / 1024) + ' KB'
      : (b / 1048576).toFixed(1) + ' MB';
}
function lvlSel(id, cur) {
  var L = LG.levels || [],
    o = '',
    i;
  for (i = 0; i < L.length; i++)
    o +=
      "<option value='" +
      L[i] +
      "'" +
      (L[i] === cur ? ' selected' : '') +
      '>' +
      L[i] +
      '</option>';
  return "<select class='form-select form-select-sm' id='" + id + "'>" + o + '</select>';
}
function renderLogs() {
  if (!LG.loggers) return;
  var g = '',
    i,
    l,
    pd;
  for (i = 0; i < LG.loggers.length; i++) {
    l = LG.loggers[i];
    pd = LG.effective_known && (l.disk !== l.effective_disk || l.remote !== l.effective_remote);
    g +=
      '<tr><td>' +
      esc(l.name) +
      (pd ? " <span class='b-warn' title='reboot to apply'>*</span>" : '') +
      '</td><td>' +
      lvlSel('ld-' + l.name, l.disk) +
      '</td><td>' +
      lvlSel('lr-' + l.name, l.remote) +
      "</td><td class='mono'>" +
      fmtBytes(l.bytes) +
      '</td></tr>';
  }
  $('logrows').innerHTML = g;
  $('syslog_server').value = LG.syslog_server || '';
  $('syslog_port').value = LG.syslog_port || '';
  $('syslog_proto').value = LG.syslog_proto || 'udp';
  $('logpending').style.display = LG.pending_reboot ? '' : 'none';
  if (!$('logsel').options.length) {
    var o = '';
    for (i = 0; i < LG.loggers.length; i++)
      o += "<option value='" + LG.loggers[i].name + "'>" + LG.loggers[i].name + '</option>';
    $('logsel').innerHTML = o;
    $('logsel').value = logName;
  }
  lockApply();
}
function loadLogs() {
  fx('/logs')
    .then(function (r) {
      return r.json();
    })
    .then(function (j) {
      LG = j;
      renderLogs();
    })
    .catch(function () {});
}
function loadTail(reset) {
  var n = $('logsel').value || logName,
    ln = $('loglines').value,
    v = $('logview');
  if (n !== logName || reset) {
    logName = n;
    logOff = -1;
    v.textContent = '';
  }
  fx('/logs/tail?name=' + n + '&lines=' + ln + (logOff >= 0 ? '&from=' + logOff : ''))
    .then(function (r) {
      return r.json();
    })
    .then(function (j) {
      if (!j.exists) {
        v.textContent = '(no log yet)';
        logOff = -1;
        return;
      }
      if (logOff >= 0 && j.offset >= logOff && !j.truncated) {
        if (j.text) v.textContent += j.text;
      } else v.textContent = j.text;
      if (v.textContent.length > 300000) {
        var t = v.textContent,
          c = t.indexOf('\n', t.length - 200000);
        v.textContent = c > 0 ? t.slice(c + 1) : t;
      }
      logOff = j.offset;
      v.scrollTop = v.scrollHeight;
      $('msg-lv').textContent = '';
    })
    .catch(function () {
      $('msg-lv').textContent = 'no response';
    });
}
function toggleFollow() {
  if (logTimer) {
    clearInterval(logTimer);
    logTimer = null;
    $('logfollow').classList.remove('on');
  } else {
    logTimer = setInterval(function () {
      loadTail(false);
    }, 2000);
    $('logfollow').classList.add('on');
    loadTail(false);
  }
}
function exportLogs() {
  var san = $('logsan').checked;
  $('msg-lx').textContent = 'building the bundle\u2026';
  fx('/logs/export?sanitize=' + (san ? '1' : '0'), { method: 'POST' })
    .then(function (r) {
      if (!r.ok)
        return r.text().then(function (t) {
          throw t;
        });
      var cd = r.headers.get('Content-Disposition') || '',
        m = /filename="([^"]+)"/.exec(cd);
      return r.blob().then(function (b) {
        return { b: b, n: m ? m[1] : 'forgefirm-logs.tar.gz' };
      });
    })
    .then(function (o) {
      var u = URL.createObjectURL(o.b),
        a = document.createElement('a');
      a.href = u;
      a.download = o.n;
      document.body.appendChild(a);
      a.click();
      document.body.removeChild(a);
      setTimeout(function () {
        URL.revokeObjectURL(u);
      }, 10000);
      $('msg-lx').textContent = o.n + ' (' + fmtBytes(o.b.size) + ')';
    })
    .catch(function (e) {
      $('msg-lx').textContent = String(e || 'export failed');
    });
}
document.addEventListener('click', function (e) {
  var t = e.target,
    v;
  if (!t || !t.getAttribute) return;
  if ((v = t.getAttribute('data-boot'))) bootTo(v);
  else if ((v = t.getAttribute('data-apply'))) applyStaged(v, t.getAttribute('data-ver'));
  else if ((v = t.getAttribute('data-restore'))) restoreArch(v, t.getAttribute('data-ver'));
});
function renderGfSvc() {
  var b = $('gfsvc-banner'),
    g = M.gfsvc;
  if (g && g.latest && g.tested && g.latest !== g.tested) {
    b.innerHTML =
      '\u26A0 Cloud mode: Glowforge firmware is now ' +
      esc(g.latest) +
      '; this ForgeFIRM release was tested against ' +
      esc(g.tested) +
      '. Cloud mode may not work correctly. ' +
      "<a href='#system'>Check for a ForgeFIRM update</a>";
    b.style.display = '';
  } else {
    b.style.display = 'none';
  }
}
/* Contact with the machine: the time of the last good /status. Past
 * STALE_MS with none (a dropped network, a restart, a refused read), every
 * tab says what it shows is old and the cards gray, until one answers. A
 * hidden tab's polls stop, so its time on return is judged from the
 * moment it shows again. */
var lastGood = 0,
  shownAt = Date.now(),
  STALE_MS = 8000;
function staleCheck() {
  if (document.hidden) return;
  var now = Date.now(),
    stale = now - Math.max(lastGood, shownAt) > STALE_MS,
    b = $('stale-banner');
  if (!b) {
    b = document.createElement('div');
    b.id = 'stale-banner';
    b.className = 'banner banner-bad';
    b.style.display = 'none';
    var at = $('attn-banner');
    if (at && at.parentNode) at.parentNode.insertBefore(b, at);
    else document.body.insertBefore(b, document.body.firstChild);
    var st = document.createElement('style');
    st.textContent = '.ff-stale .card{opacity:.45}';
    document.head.appendChild(st);
  }
  setBanner(
    b,
    stale
      ? '⚠ No answer from the machine' +
          (lastGood ? ' since ' + esc(new Date(lastGood).toLocaleTimeString()) : '') +
          ': what you see is old.'
      : ''
  );
  document.body.classList.toggle('ff-stale', stale);
}
/* A poll that runs only while the tab shows; a tab that shows again polls
 * at once. */
var polls = [];
function every(fn, ms) {
  polls.push(fn);
  setInterval(function () {
    if (!document.hidden) fn();
  }, ms);
}
document.addEventListener('visibilitychange', function () {
  if (document.hidden) return;
  shownAt = Date.now();
  for (var i = 0; i < polls.length; i++) polls[i]();
});
function loadMach() {
  fetch('/status')
    .then(function (r) {
      if (!r.ok) throw new Error('status ' + r.status);
      return r.json();
    })
    .then(function (m) {
      lastGood = Date.now();
      M = m;
      locked = (!!(M.state && M.state !== 'idle') && !JOG.active) || !!M.diag || !!leaseHolder();
      lockApply();
      renderMotion();
      renderCooling();
      renderIndication();
      renderSwitches();
      renderGfSvc();
      renderGrbl();
      renderSenderOut();
    })
    .catch(function () {});
}

/* An extension package that keeps the Grbl sender out, and the operator's
 * way to let it back in; or one that stopped while it did. */
function renderSenderOut() {
  var so = M.sender_out || {},
    b = $('sout-banner');
  if (so.holder && (EXT_LAST.packages || []).length === 0) extStatusPoll();
  if (so.holder) {
    b.className = 'banner';
    b.innerHTML =
      '<b>' + esc(extName(so.holder.id)) + '</b> is using the machine: the Grbl sender is ' +
      "disconnected until it is done. <a href='#' data-nolock='1' onclick='senderIn(); return false;'>" +
      'Let the sender back in</a>';
    b.style.display = '';
  } else if (so.notice) {
    b.className = 'banner banner-bad';
    b.innerHTML =
      '<b>' + esc(extName(so.notice.id)) + '</b> stopped while the Grbl sender was disconnected. ' +
      'The head may not be where a job expects it: check it before you start one. ' +
      "<a href='#' data-nolock='1' onclick='senderNoticeClear(); return false;'>Dismiss</a>";
    b.style.display = '';
  } else b.style.display = 'none';
}
function senderIn() {
  fx('/motion/sender', { method: 'POST', body: new URLSearchParams({ out: '0' }) }).then(loadMach, loadMach);
}
function senderNoticeClear() {
  fx('/motion/sender', { method: 'POST', body: new URLSearchParams({ notice: 'clear' }) }).then(loadMach, loadMach);
}
function loadCam() {
  fetch('/cam/status')
    .then(function (r) {
      return r.json();
    })
    .then(function (s) {
      CS = s;
      renderStat();
    })
    .catch(function () {});
}
fetch('/settings')
  .then(function (r) {
    return r.json();
  })
  .then(function (s) {
    S = s;
    fill(true);
    applyCloudSurface();
    applyExtSurface(S.ext_enabled === '1');
    /* A page granted ui.background runs from the panel's first moment. */
    if (S.ext_enabled === '1' && !extTabOn) extStatusPoll();
  })
  .catch(function () {});
initHelp();
loadMach();
every(loadMach, 2500);
loadCool();
every(loadCool, 2500);
loadMode();
every(loadMode, 2500);
loadCam();
every(loadCam, 5000);
loadDiag();
every(loadDiag, 2500);
loadWizards();
every(loadWizards, 10000);
setInterval(staleCheck, 1000);
loadSlots();
jobPoll();
loadRelease();
setInterval(loadRelease, 1800000);
renderGrbl();
$('curverec-start').onclick = function () {
  fx('/curve/record', { method: 'POST' }).then(function (r) { return r.json(); }).then(curverecRender).catch(function () {});
};
$('curverec-stop').onclick = function () {
  fx('/curve/stop', { method: 'POST' }).then(function (r) { return r.json(); }).then(curverecRender).catch(function () {});
};
$('curverec-apply').onclick = function () {
  fetch('/curve/status').then(function (r) { return r.json(); }).then(function (st) {
    if (st.curve) {
      $('laser_dose_curve').value = st.curve;
      markDirty();
    }
  }).catch(function () {});
};
curverecPoll();
tab();
refreshSnap();
