/*
 * wizard.js - forgectrl: the setup wizard
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * The first run of the panel, and the same steps on demand later. The
 * state comes from GET /wiz (the record's view: which documents are
 * accepted, whether the press happened, whether an account exists,
 * which wizards completed at which version); the page shows the first
 * step that is not done and moves on as each completes. Every write
 * goes through the wizard routes with the token (TOK, spliced by the
 * daemon) and, once an account exists, the session cookie the account
 * step set.
 *
 * Steps: welcome, advisories (the four documents, then the press),
 * account, preferences, machine, cloud, the intake fans (counted), the
 * choice (continue the setup, or start using the machine), the checks
 * (the dark wizards), the burns (Focus, and the optional Laser floor:
 * one press each, on a scrap of their own), done. Every step up to the
 * intake fans holds the machine (REQUIRED); every one after them is
 * recommended, and the footer's Finish later ends the guided run from
 * any of them. The footer's exit runs the factory return and shows its
 * progress.
 */
var TOK = '__FFTOKEN__';
var W = null,
  IMPERIAL = false,
  DOCS = {},
  curDoc = null,
  pressTimer = null,
  returnTimer = null;
var DARK_IDS = ['airflow.intakes', 'switches', 'sensors', 'airflow', 'motion', 'cameras',
  'cooling.aa-offset', 'cloud.header', 'lens.travel', 'motion.envelope'];
/* The steps the setup never asks for: they are listed and run from the
 * rail, and never opened as the next step. */
var OPTIONAL = ['laser.floor', 'motion.envelope'];
/* The burns: one press each, on a scrap of their own, run on the same
 * check section with a preview of the burn. */
var LIVE_IDS = ['laser.focus', 'laser.floor'];
var CHECK_IDS = DARK_IDS.concat(LIVE_IDS);
/* The steps that hold the machine: the guided run cannot end before
 * every one of them is done. */
var REQUIRED = ['advisories', 'account', 'preferences', 'machine', 'cloud', 'airflow.intakes'];
/* The checks a machine may not need: the cloud header with cloud mode
 * off. They show only while required or done. */
var CONDITIONAL = ['cloud.header'];
var ORDER = ['welcome', 'advisories', 'account', 'preferences', 'machine', 'cloud',
  'airflow.intakes', 'choice',
  'switches', 'sensors', 'airflow', 'motion', 'cameras', 'cooling.aa-offset',
  'cloud.header', 'lens.travel', 'laser.focus', 'laser.floor', 'motion.envelope', 'done'];
var TITLES = {
  welcome: 'Welcome',
  advisories: 'Advisories',
  account: 'Your account',
  'airflow.intakes': 'Intake fans',
  choice: 'Continue or start',
  preferences: 'Preferences',
  machine: 'Your machine',
  cloud: 'Cloud mode',
  switches: 'Switches',
  sensors: 'Sensors',
  airflow: 'Airflow',
  motion: 'Motion',
  cameras: 'Cameras',
  'motion.envelope': 'Bed size',
  'cooling.aa-offset': 'Coolant offset',
  'cloud.header': 'Cloud header',
  'lens.travel': 'Lens travel',
  'laser.focus': 'Focus',
  'laser.floor': 'Laser floor',
  done: 'Ready'
};
/* What each dark check does, in a sentence or two. The machine stays
 * dark: the laser latch is locked throughout. */
var DARK_TEXT = {
  switches: 'Open and close the lid, press the button, and on a Pro open and close the ' +
    'interlock loop. The machine watches each switch change. Nothing moves and the laser ' +
    'stays locked. About three minutes.',
  sensors: 'Ten seconds of readings at rest: both coolant temperatures, the chassis and the ' +
    'processor, the lid infrared sensors, the accelerometer, the laser supply, and the fans ' +
    'at idle. About one minute.',
  airflow: 'The fans run at the cut profile for 35 seconds. Each fan speed and its spin-up ' +
    'time set the floor the airflow gate watches. The purge fan current is measured on and ' +
    'off. The motion controller stops for the run. About one minute.',
  motion: 'The rail comes up and the liveness probe runs, the lens finds its reference on the ' +
    'hall sensor, then the head jogs 50 mm each way on X and on Y with the accelerometer as ' +
    'the witness and the crash watch armed. Keep the bed clear. About three minutes.',
  'motion.envelope': 'Optional. Run it only with the gantry stops installed. It measures how far the head can go ' +
    'from X0 Y0. Home first, then jog the head to the right end and to the front end while you watch it. Keep ' +
    'your Grbl sender quiet while it runs.',
  cameras: 'With the lid closed, one snapshot from the lid camera and one from the head ' +
    'camera. You confirm each view. About one minute.',
  'cooling.aa-offset': 'The loop settles, then the air-assist fan is switched while the coolant ' +
    'sensors are read: the ground shift it causes becomes the offset. About six minutes; ' +
    'the pump runs with the heater off, the motion controller stops.',
  'cloud.header': 'The machine starts in cloud mode. You place any small design in the ' +
    'Glowforge app and press Print there. The wizard takes the numbers the service sends ' +
    'for this machine, cancels the print before it arms, and returns to GRBL mode. Nothing ' +
    'is written to the settings. About five minutes.',
  'airflow.intakes': 'The fans run as they do in a cut, for twenty seconds, while the machine counts its ' +
    'intake fans: some machines are built with one, some with two, and without the count a ' +
    'machine with one stops every cut on an airflow fault. If the count cannot be read, you ' +
    'give it. Nothing moves and the laser stays locked. The machine waits for this step. ' +
    'About half a minute.',
  'lens.travel': 'The lens finds its reference on the edge of its hall sensor, then its two ' +
    'stops by the head accelerometer, one half-step at a time and without a slip, with every ' +
    'fan off and no laser. Its free travel each way is written; when the stops cannot be ' +
    'found, a reduced travel that clears them on any head is kept and the page says so. ' +
    'About three minutes.',
  'laser.focus': 'On a scrap of its own: the gantry stops installed, the head at its home ' +
    'against them (or the motors released so you can push it there), a flat scrap at least ' +
    '78 x 68 mm (3.1 x 2.7 in) in the back-left corner, and its thickness. Then twelve lines ' +
    'burn heavy, the lens stepped over its travel, numbered 1 to 12. Every line marks; you ' +
    'pick the narrowest dark one by its number (every adjacent line that looks the same, and ' +
    'the middle of the run is taken); the focus height with the lens on its reference is ' +
    'written. One press. About four minutes.',
  'laser.floor': 'On a scrap of its own, as Focus asks (at least 86 x 68 mm, 3.4 x 2.7 in): ' +
    'twelve rungs from 2 to 24 percent pulse density with the floor and the dose curve off ' +
    'for this one job. You pick the faintest rung that shows a continuous line; the floor is ' +
    'written two percent above it. Optional. One press. About three minutes.'
};

function $(id) {
  return document.getElementById(id);
}
function esc(s) {
  return String(s == null ? '' : s)
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;')
    .replace(/'/g, '&#39;');
}
function fx(u, o) {
  o = o || {};
  o.headers = o.headers || {};
  o.headers['X-ForgeFIRM-Token'] = TOK;
  return fetch(u, o);
}
function post(u, params) {
  var body = new URLSearchParams();
  Object.keys(params || {}).forEach(function (k) {
    if (params[k] !== undefined && params[k] !== null) body.set(k, params[k]);
  });
  return fx(u, {
    method: 'POST',
    headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
    body: body.toString()
  }).then(function (r) {
    return r
      .json()
      .catch(function () {
        return {};
      })
      .then(function (j) {
        if (r.status === 403 && j && /login/.test(j.error || '')) {
          location.replace(loginUrl());
          throw 'login required';
        }
        if (!r.ok) throw (j && j.error) || 'request failed (' + r.status + ')';
        return j;
      });
  });
}
/* The log bundle, from inside the setup. The panel's Logs tab is not
 * reachable until the guided run ends, so an operator whose setup stops
 * on something the page cannot explain has no way to get the logs off
 * the machine without a serial console. This is that way: sanitized by
 * default, the same bundle the Logs tab builds. */
function exportSetupLogs() {
  var m = $('msg-setup-logs'),
    btn = $('logsbtn');
  if (m) m.textContent = 'building the bundle…';
  if (btn) btn.disabled = true;
  fx('/logs/export?sanitize=1', { method: 'POST' })
    .then(function (r) {
      if (!r.ok)
        return r.text().then(function (t) {
          throw t;
        });
      var cd = r.headers.get('Content-Disposition') || '',
        f = /filename="([^"]+)"/.exec(cd);
      return r.blob().then(function (b) {
        return { b: b, n: f ? f[1] : 'forgefirm-logs.tar.gz' };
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
      if (m) m.textContent = o.n;
      if (btn) btn.disabled = false;
    })
    .catch(function (e) {
      /* The machine refuses an export mid-cut (409): say so plainly
       * rather than leaving a dead button. */
      if (m) m.textContent = String(e || 'the export failed');
      if (btn) btn.disabled = false;
    });
}

/* stay: the toast stands until it is closed (a warning the owner must act on). */
function toast(title, body, ok, stay) {
  var el = document.createElement('div');
  el.className = 'toast ' + (ok ? 't-ok' : 't-bad');
  el.setAttribute('role', 'status');
  el.innerHTML = "<div class='toast-body'><b>" + esc(title) + '</b>' + (body ? '<br>' + esc(body) : '') + '</div>';
  $('toasts').appendChild(el);
  el.addEventListener('hidden.bs.toast', function () {
    el.remove();
  });
  if (stay) el.addEventListener('click', function () { el.remove(); });
  new bootstrap.Toast(el, stay ? { autohide: false } : { delay: ok ? 3500 : 8000 }).show();
}
function setMsg(id, text, cls) {
  var el = $(id);
  el.textContent = text || '';
  el.className = 'msg' + (cls ? ' ' + cls : '');
}

/* ---- Theme (the same resolution as the panel) ------------------------ */
var THEMES = ['auto', 'light', 'dark'];
function themeChoice() {
  try {
    var s = localStorage.getItem('ff_theme');
    return s === 'light' || s === 'dark' ? s : 'auto';
  } catch (e) {
    return 'auto';
  }
}
function applyTheme() {
  var c = themeChoice(),
    t = c;
  if (c === 'auto')
    t = window.matchMedia && matchMedia('(prefers-color-scheme: dark)').matches ? 'dark' : 'light';
  document.documentElement.setAttribute('data-bs-theme', t);
  $('themebtn').textContent = c === 'auto' ? '◐ Auto' : c === 'dark' ? '☾ Dark' : '☀ Light';
}
function cycleTheme() {
  var next = THEMES[(THEMES.indexOf(themeChoice()) + 1) % THEMES.length];
  try {
    if (next === 'auto') localStorage.removeItem('ff_theme');
    else localStorage.setItem('ff_theme', next);
  } catch (e) {}
  applyTheme();
}
applyTheme();

/* ---- State and navigation ------------------------------------------- */
/* The steps the machine recommends now (a step not run, one a release
 * wants again, a flag), by id. */
function recIds() {
  return ((W && W.recommended) || []).map(function (e) { return e.id; });
}
/* The operator chose to continue the setup after the account. */
var CHOSE = false;
/* A dark check that this machine does not need (the cloud header with
 * cloud mode off) is neither recommended nor listed. */
function darkApplicable(id) {
  if (CONDITIONAL.indexOf(id) < 0 || !W) return true;
  return recIds().indexOf(id) >= 0 || !!(W.versions && W.versions[id]);
}
function stepDone(id) {
  if (!W) return false;
  if (id === 'welcome') return true;
  if (isPackageCheck(id)) {
    var e = (W.extensions || []).filter(function (x) { return x.id === id; })[0];
    return !!(e && e.done);
  }
  /* Done only while every document is accepted at its current hash AND
   * the press stands: a document changed by an update leaves the press
   * recorded but the step open, and the page must show it. */
  if (id === 'advisories') return !!(W.advisories_complete && W.acceptance_done && W.versions && W.versions.advisories);
  if (id === 'account') return !!(W.users && W.users.exists && !W.users.reset_pending);
  if (id === 'done') return !!W.completed;
  /* The intake fan count holds the machine like the account does: done
   * while the count is known (the setting, which this step, the airflow
   * check, or the operator writes), whatever the record says. */
  if (id === 'airflow.intakes') return !!W.fans_counted;
  /* The choice is made once: by continuing, or by ending the run. */
  if (id === 'choice') return !!(W.completed || CHOSE);
  /* A required step the gate waits for is open whatever the record says:
   * a release that asks for it again holds the machine, and the page
   * sends the operator back to it. */
  if ((W.missing || []).indexOf(id) >= 0) return false;
  /* Otherwise a required step that ran is done: a flag on it (a part
   * change, a fault) only recommends it again, as the daemon has it, and
   * never holds the guided run. */
  if (REQUIRED.indexOf(id) >= 0) return !!(W.versions && W.versions[id]);
  if (CHECK_IDS.indexOf(id) >= 0 && !darkApplicable(id)) return true;
  if (W.versions && W.versions[id] && recIds().indexOf(id) >= 0) return false;
  return !!(W.versions && W.versions[id]);
}
/* A check a package adds is never the next open step: nothing of the
 * machine's setup waits for it, and the operator runs it from the rail. */
function firstOpen() {
  for (var i = 0; i < ORDER.length; i++)
    if (!isPackageCheck(ORDER[i]) && OPTIONAL.indexOf(ORDER[i]) < 0 && !stepDone(ORDER[i])) return ORDER[i];
  return 'done';
}
/* The checks packages add (GET /wiz extensions): after the machine's own
 * and before the end, each run like a check of the machine's, with its
 * result the package's own. */
function isPackageCheck(id) {
  return typeof id === 'string' && id.indexOf('pkg:') === 0;
}
function mergeExtensions() {
  var own = function (a) { return a.filter(function (id) { return !isPackageCheck(id); }); };
  ORDER = own(ORDER);
  CHECK_IDS = own(CHECK_IDS);
  RERUN = own(RERUN);
  var at = ORDER.indexOf('done');
  ((W && W.extensions) || []).forEach(function (e) {
    ORDER.splice(at++, 0, e.id);
    CHECK_IDS.push(e.id);
    RERUN.push(e.id);
    TITLES[e.id] = e.title || e.id;
    DARK_TEXT[e.id] = e.unanswered
      ? 'The package that adds this check did not answer: ' + e.unanswered
      : "A check an extension package adds. Its result is the package's own: nothing of the machine's setup waits for it.";
  });
}
function railResult(id) {
  if (!W) return '';
  if (id === 'account' && W.users && W.users.exists) return W.users.name;
  if (id === 'machine' && W.machine && W.machine.model_label) return W.machine.model_label;
  return '';
}
/* After the first run, the form steps and the checks run again on demand
 * from the rail. */
var RERUN = ['preferences', 'machine', 'cloud'].concat(CHECK_IDS);
function renderRail(active) {
  var h = '';
  var done = !!(W && W.completed);
  ORDER.forEach(function (id) {
    if (id === 'choice' || (CHECK_IDS.indexOf(id) >= 0 && !darkApplicable(id))) return;
    var cls = stepDone(id) ? 'done' : '';
    if (id === active || (active === 'press' && id === 'advisories')) cls += ' on';
    /* On a completed setup the rail is the navigation: a re-runnable
     * step, and any step the record has opened again (the advisories
     * after a document changed, the account after a reset), is a link.
     * The last step is always a link there, because it carries the way
     * out to the control panel. */
    var again = done && (RERUN.indexOf(id) >= 0 || !stepDone(id) || id === 'done');
    if (again) cls += ' link';
    h += '<li class="' + cls + '"' + (again ? ' onclick="go(\'' + id + '\')"' : '') + '>' + esc(TITLES[id]);
    var r = railResult(id);
    if (r) h += '<span class="wz-result">' + esc(r) + '</span>';
    h += '</li>';
  });
  $('rail').innerHTML = h;
  $('estimate').textContent = done ? 'Choose a step to run it again.' : 'About forty-five minutes.';
}
function show(id) {
  if (id !== 'press') endPress();
  var steps = document.querySelectorAll('.wz-step');
  for (var i = 0; i < steps.length; i++) steps[i].className = 'wz-step';
  var dark = CHECK_IDS.indexOf(id) >= 0;
  $(dark ? 'st-dark' : 'st-' + id).className = 'wz-step on';
  renderRail(id);
  window.scrollTo(0, 0);
  if (dark) initDark(id);
  if (id === 'account') initAccount();
  if (id === 'advisories') initDocs();
  if (id === 'press') startPress();
  if (id === 'preferences') initPreferences();
  if (id === 'machine') initMachine();
  if (id === 'cloud') initCloud();
  if (id === 'done') initDone();
  $('exitlink').style.display = W && W.completed ? 'none' : '';
  /* Once every required step is done, the guided run can end from any
   * later step: every one of them is recommended, none is required. */
  var later = W && !W.completed && REQUIRED.every(stepDone) &&
    ['welcome', 'advisories', 'press', 'choice', 'done', 'return'].indexOf(id) < 0 &&
    REQUIRED.indexOf(id) < 0;
  $('laterlink').style.display = later ? '' : 'none';
  /* The address follows the step, so a reload comes back to it (and to
   * nothing else): ?step= names a re-runnable step of a completed setup. */
  var rerun = W && W.completed && RERUN.indexOf(id) >= 0;
  var want = location.pathname + (rerun ? '?step=' + encodeURIComponent(id) : '');
  if (history.replaceState && location.pathname + location.search !== want)
    history.replaceState(null, '', want);
}
/* The user's units: lengths in a check's result show in them. */
function loadUnits() {
  fx('/settings')
    .then(function (r) { return r.json(); })
    .then(function (s) { IMPERIAL = s.ui_units === 'imperial'; })
    .catch(function () {});
}
/* The login, told where to come back to. */
function loginUrl() {
  return '/login?next=' + encodeURIComponent(location.pathname + location.search + location.hash);
}
function go(id) {
  if (id === 'advisories' && stepDone('advisories')) id = firstOpen();
  show(id);
}
function load(then) {
  return fx('/wiz')
    .then(function (r) {
      if (r.status === 403) {
        location.replace(loginUrl());
        throw 'login';
      }
      return r.json();
    })
    .then(function (w) {
      W = w;
      mergeExtensions();
      $('host').textContent = (w.machine && w.machine.firmware) || '';
      loadUnits();
      if (then) then();
    })
    .catch(function () {
      if (!W) $('rail').innerHTML = '<li class="on">Waiting for the machine…</li>';
    });
}

/* ---- Welcome ---------------------------------------------------------- */
function initWelcome() {
  fx('/settings')
    .then(function (r) {
      return r.json();
    })
    .then(function (s) {
      $('w-host').textContent = s.machine_id || '?';
      $('host').textContent = s.machine_id || '';
      $('w-fw').textContent = s.version || '?';
    })
    .catch(function () {});
}

/* ---- Advisories ------------------------------------------------------- */
function docState(id) {
  var d = null;
  (W.documents || []).forEach(function (x) {
    if (x.id === id) d = x;
  });
  return d;
}
function initDocs() {
  var tabs = '';
  (W.documents || []).forEach(function (d, i) {
    tabs += '<button type="button" id="dt-' + d.id + '" class="' + (d.accepted ? 'done' : '') + '" onclick="openDoc(\'' + d.id + '\')">' + esc(d.title) + '</button>';
  });
  $('doctabs').innerHTML = tabs;
  var first = null;
  (W.documents || []).forEach(function (d) {
    if (!first && !d.accepted) first = d.id;
  });
  openDoc(first || (W.documents && W.documents[0] && W.documents[0].id));
  refreshDocsNext();
}
function refreshDocsNext() {
  var all = (W.documents || []).every(function (d) {
    return d.accepted;
  });
  $('docs-next').disabled = !all;
  (W.documents || []).forEach(function (d) {
    var t = $('dt-' + d.id);
    if (t) t.className = (d.accepted ? 'done' : '') + (curDoc === d.id ? ' on' : '');
  });
}
function openDoc(id) {
  curDoc = id;
  var view = $('docview');
  view.innerHTML = '<p>Loading…</p>';
  refreshDocsNext();
  function render(text, hash) {
    DOCS[id] = { text: text, hash: hash, read: false };
    view.innerHTML = mdRender(text);
    view.scrollTop = 0;
    renderConsent(id);
    checkRead();
  }
  if (DOCS[id]) {
    render(DOCS[id].text, DOCS[id].hash);
    return;
  }
  fx('/advisories/' + id)
    .then(function (r) {
      var hash = (r.headers.get('ETag') || '').replace(/"/g, '');
      return r.text().then(function (t) {
        render(t, hash);
      });
    })
    .catch(function () {
      view.innerHTML = '<p>The document could not be loaded.</p>';
    });
}
function checkRead() {
  var v = $('docview'),
    d = DOCS[curDoc];
  if (!d) return;
  if (v.scrollTop + v.clientHeight >= v.scrollHeight - 12) {
    if (!d.read) {
      d.read = true;
      renderConsent(curDoc);
    }
  }
}
$('docview').addEventListener('scroll', checkRead);
function renderConsent(id) {
  var d = docState(id),
    c = $('consent'),
    st = DOCS[id] || {};
  if (!d) return;
  if (d.accepted) {
    c.className = 'wz-consent done';
    c.innerHTML = '✓ Confirmed.';
    return;
  }
  c.className = 'wz-consent';
  if (!st.read) {
    c.innerHTML = 'Read to the end of the document to confirm it.';
    return;
  }
  if (d.consent === 'typed') {
    c.innerHTML =
      'Type <b>' + esc(d.phrase) + '</b> to confirm you read and accept this document: ' +
      '<input type="text" class="form-control form-control-sm" id="phrase" autocapitalize="characters" autocomplete="off" spellcheck="false" /> ' +
      '<button type="button" class="btn btn-sm btn-primary" id="phrase-go" disabled onclick="acceptDoc(\'' + id + '\')">Confirm</button>';
    $('phrase').addEventListener('input', function () {
      $('phrase-go').disabled = $('phrase').value !== d.phrase;
    });
    $('phrase').focus();
  } else {
    c.innerHTML =
      '<label class="wz-check"><input type="checkbox" id="chk" onchange="if(this.checked)acceptDoc(\'' + id + '\')" /> ' +
      '<span>I have read this document.</span></label>';
  }
}
function acceptDoc(id) {
  var d = docState(id),
    st = DOCS[id];
  var params = { doc: id, hash: st.hash };
  if (d.consent === 'typed') params.phrase = $('phrase').value;
  post('/wiz/advisories/accept', params)
    .then(function (w) {
      W = w;
      renderConsent(id);
      refreshDocsNext();
      var next = null;
      (W.documents || []).forEach(function (x) {
        if (!next && !x.accepted) next = x.id;
      });
      if (next) openDoc(next);
      renderRail('advisories');
    })
    .catch(function (e) {
      setMsg('docs-msg', String(e), 'bad');
    });
}
function showPress() {
  show('press');
}
/* The machine reserves its button for this press first: the page asks
 * for the press once the reservation is ready (the button breathes then). */
function pressReady(ready) {
  $('pressled').className = ready ? 'wz-button' : 'wz-button off';
  $('pressmsg').textContent = ready ? 'Waiting for your press…' : 'Getting the button ready. Do not press yet.';
}
/* Whether this page has a wait standing that it polls: a step left while
 * it does withdraws it (endPress), so no hidden page keeps the button. */
var pressWaiting = false;
function endPress() {
  if (pressTimer) clearTimeout(pressTimer);
  pressTimer = null;
  if (!pressWaiting) return;
  pressWaiting = false;
  post('/wiz/advisories/press/cancel', {}).catch(function () {});
}
function startPress() {
  pressReady(false);
  $('press-retry').style.display = 'none';
  pressWaiting = true;
  post('/wiz/advisories/press', {})
    .then(function (j) {
      /* The step was left before the answer: the cancel endPress sent can
       * have reached the machine first, so this wait is withdrawn now. */
      if (!pressWaiting) return post('/wiz/advisories/press/cancel', {}).catch(function () {});
      pressReady(!!(j && j.ready));
      pollPress();
    })
    .catch(function (e) {
      pressWaiting = false;
      $('pressled').className = 'wz-button off';
      $('pressmsg').textContent = String(e);
      $('press-retry').style.display = '';
    });
}
/* The poll is this browser's take: the machine hands the press to the
 * browser that asked for it and to no other, and says when this one's
 * was taken (pressed). Another browser's request refuses the poll. */
function pollPress() {
  if (pressTimer) clearTimeout(pressTimer);
  pressTimer = null;
  post('/wiz/advisories/press/take', {})
    .then(function (j) {
      if (!pressWaiting) return;
      if (j.pressed || j.button === 'timeout' || j.button === 'cancelled') pressWaiting = false;
      if (j.pressed) {
        $('pressled').className = 'wz-button pressed';
        $('pressmsg').textContent = 'Thank you. Accepted.';
        setTimeout(function () {
          load(function () {
            show(firstOpen());
          });
        }, 1200);
        return;
      }
      if (j.button === 'timeout' || j.button === 'cancelled') {
        $('pressled').className = 'wz-button off';
        $('pressmsg').textContent =
          j.button === 'timeout' ? 'No press within ten minutes.' : j.why ? 'The wait ended: ' + j.why + '.' : 'The wait was canceled.';
        $('press-retry').style.display = '';
        return;
      }
      pressReady(!!j.ready);
      pressTimer = setTimeout(pollPress, 800);
    })
    .catch(function (e) {
      if (!pressWaiting) return;
      if (/another browser|has not asked|request for the press ended/.test(String(e))) {
        pressWaiting = false;
        $('pressled').className = 'wz-button off';
        $('pressmsg').textContent = String(e);
        $('press-retry').style.display = '';
        return;
      }
      pressTimer = setTimeout(pollPress, 2000);
    });
}
function cancelPress() {
  endPress();
  show('advisories');
}

/* ---- Account ---------------------------------------------------------- */

/* A change of owner is offered the extension packages the last one left:
 * a package can hold their tokens and credentials. That offer is made
 * only when a package is installed, and it is ticked by default. The
 * signing keys the last owner added are offered on their own, whether or
 * not a package is installed: a key of theirs would go on making a package
 * signed with it install with the typed phrase instead of the machine's
 * button. That offer is made whenever such a key is there (or the machine
 * cannot say), and it is ticked by default too. Removing the packages
 * takes the keys with them, so the key choice follows it while it is
 * ticked. */
function initAccount() {
  var u = W && W.users,
    reset = !!(u && u.reset_pending),
    n = u ? u.extension_packages : undefined,
    k = u ? u.extension_keys : undefined,
    field = $('a-wipe-field'),
    kfield = $('a-keys-field');
  if (!field || !kfield) return;
  if (!reset || !n) {
    field.style.display = 'none';
  } else {
    field.style.display = '';
    $('a-wipe').checked = true;
    $('a-wipe-help').textContent =
      n === 1
        ? 'One package is installed. It and its data go, with any signing key the last owner added: a package can hold their credentials.'
        : n + ' packages are installed. They and their data go, with any signing key the last owner added: a package can hold their credentials.';
  }
  if (!reset || k === 0 || k === undefined) {
    kfield.style.display = 'none';
  } else {
    kfield.style.display = '';
    $('a-keys').checked = true;
    $('a-keys-help').textContent =
      'A package signed with a key the last owner added installs with the typed phrase instead of the button. The OpenGlow key stays.';
  }
  keysFollow();
}
function keysFollow() {
  var all = $('a-wipe-field').style.display !== 'none' && $('a-wipe').checked;
  $('a-keys').disabled = all;
  if (all) $('a-keys').checked = true;
}
$('a-wipe').addEventListener('change', keysFollow);
/* What the removal of the last owner's keys did, as far as it is known:
 * a failure may come before the keys could be read, so it says neither
 * that a key stays nor that none does. */
function keysSaid(kr) {
  return kr.ok === false
    ? "the last owner's keys could not all be checked or removed (see the Keys you trust card): " + kr.error
    : kr.keys + ' key(s) removed';
}

/* An account made from none revokes every API token and changes the camera
 * key: what of that failed, for a warning that stands until the owner
 * closes it ('' when nothing did). */
function accountWarning(j) {
  if (!j) return '';
  var w =
    (j.tokens_revoked === false ? 'The old API tokens could not be revoked: revoke them there. ' : '') +
    (j.camera_key_rotated === false ? 'The camera key could not be changed: change it there. ' : '');
  return w ? w + 'Click to close.' : '';
}

$('acct').addEventListener('submit', function (e) {
  e.preventDefault();
  var name = $('a-name').value.trim(),
    pw = $('a-pw').value,
    pw2 = $('a-pw2').value,
    body = { name: name, password: pw };
  if (pw !== pw2) {
    setMsg('a-msg', 'the two passwords differ', 'bad');
    return;
  }
  if ($('a-wipe-field').style.display !== 'none' && $('a-wipe').checked) body.wipe_extensions = '1';
  else if ($('a-keys-field').style.display !== 'none' && $('a-keys').checked) body.wipe_keys = '1';
  $('a-go').disabled = true;
  setMsg('a-msg', 'creating…');
  post('/wiz/account', body)
    .then(function (j) {
      var w = j && j.wiped,
        kr = j && j.keys_removed;
      var warn = accountWarning(j);
      if (warn) toast('Account made: finish on the System card', warn, false, true);
      if (w && w.ok === false)
        setMsg('a-msg', 'account made; the packages were not removed: ' + w.error + (kr ? '; ' + keysSaid(kr) : ''), 'bad');
      else if (w) setMsg('a-msg', 'done; ' + w.packages + ' package(s) and ' + w.keys + ' key(s) removed', 'ok');
      else if (kr && kr.ok === false) setMsg('a-msg', 'account made; ' + keysSaid(kr), 'bad');
      else if (kr) setMsg('a-msg', 'done; ' + keysSaid(kr), 'ok');
      else setMsg('a-msg', 'done', 'ok');
      load(function () {
        show(firstOpen());
      });
    })
    .catch(function (e) {
      /* With no account, the account step takes the browser whose press
       * of the machine's button was taken: the press first, then back
       * here, the form as it was. */
      if (/press the machine's button/.test(String(e))) {
        setMsg('a-msg', '');
        show('press');
        return;
      }
      setMsg('a-msg', String(e), 'bad');
    })
    .then(function () {
      $('a-go').disabled = false;
    });
});

/* ---- Preferences ------------------------------------------------------ */
var prefsInit = false;
function initPreferences() {
  if (!prefsInit) {
    fillRegions($('p-region'));
    prefsInit = true;
  }
  fx('/settings')
    .then(function (r) {
      return r.json();
    })
    .then(function (s) {
      $('p-units').value = s.ui_units || 'metric';
      $('p-region').value = s.wifi_country || '00';
    })
    .catch(function () {});
  renderClock();
}
function renderClock() {
  var c = W && W.clock;
  if (!c) return;
  if (c.set) {
    $('p-clock').textContent = 'The machine clock reads ' + c.utc + ' (UTC), from the network.';
    $('p-clockbtn').style.display = 'none';
  } else {
    $('p-clock').textContent =
      'The machine clock is not set: it reads ' + c.utc + '. The machine sets it from the network when it can. You can set it from this device now.';
    $('p-clockbtn').style.display = '';
  }
}
function setClock() {
  var now = Math.floor(Date.now() / 1000);
  post('/wiz/preferences', {
    ui_units: $('p-units').value,
    wifi_country: $('p-region').value,
    clock: String(now)
  })
    .then(function (w) {
      W = w;
      renderClock();
      toast('Clock set', W.clock.utc, true);
    })
    .catch(function (e) {
      setMsg('p-msg', String(e), 'bad');
    });
}
function checkUpdate() {
  $('p-updbtn').disabled = true;
  $('p-upd').textContent = 'Checking…';
  fx('/update/check', { method: 'POST' })
    .then(function (r) {
      return r.json();
    })
    .then(function (j) {
      if (j.error) {
        $('p-upd').textContent = 'The check did not complete: ' + j.error;
        return;
      }
      if (j.available && j.version && j.version !== j.current)
        $('p-upd').textContent =
          'A newer release exists: ' + j.version + ' (this machine runs ' + (j.current || '?') + '). You can install it from the panel’s System tab after setup; the setup state survives an update.';
      else $('p-upd').textContent = 'This machine runs the latest release' + (j.current ? ' (' + j.current + ')' : '') + '.';
    })
    .catch(function () {
      $('p-upd').textContent = 'The check did not complete.';
    })
    .then(function () {
      $('p-updbtn').disabled = false;
    });
}
function savePreferences() {
  setMsg('p-msg', 'saving…');
  post('/wiz/preferences', { ui_units: $('p-units').value, wifi_country: $('p-region').value })
    .then(function (w) {
      W = w;
      IMPERIAL = $('p-units').value === 'imperial';
      show(firstOpen());
    })
    .catch(function (e) {
      setMsg('p-msg', String(e), 'bad');
    });
}

/* ---- Machine ---------------------------------------------------------- */
function initMachine() {
  var m = (W && W.machine) || {};
  var head = m.head || {};
  var g = '';
  g += '<span>Firmware</span><span>' + esc(m.firmware || '?') + (m.build === 'dev' ? ' (development build)' : '') + '</span>';
  g += '<span>Camera</span><span>' + esc(m.camera || 'unknown') + '</span>';
  g += '<span>Head</span><span>' + (head.present ? 'present, hardware ' + esc(head.hw_id) + ', firmware ' + esc(head.version) : 'not detected') + '</span>';
  $('m-facts').innerHTML = g;
  $('m-sheet').textContent = W.sheet_id || 'not available';
  var radios = document.querySelectorAll('#m-models input');
  for (var i = 0; i < radios.length; i++)
    radios[i].onchange = function () {
      var labels = document.querySelectorAll('#m-models .wz-choice');
      for (var k = 0; k < labels.length; k++) labels[k].className = 'wz-choice';
      this.parentNode.className = 'wz-choice on';
      $('m-tecrow').style.display = this.value === 'pro' ? '' : 'none';
      if (this.value === 'pro') $('m-tec').checked = true;
    };
}
function saveMachine() {
  var sel = document.querySelector('#m-models input:checked');
  if (!sel) {
    setMsg('m-msg', 'choose the model', 'bad');
    return;
  }
  setMsg('m-msg', 'saving…');
  post('/wiz/machine', { model: sel.value, tec: sel.value === 'pro' && $('m-tec').checked ? '1' : '0' })
    .then(function (w) {
      W = w;
      show(firstOpen());
    })
    .catch(function (e) {
      setMsg('m-msg', String(e), 'bad');
    });
}

/* ---- Cloud ------------------------------------------------------------ */
function showCloudChoice(on) {
  $('c-off').className = 'wz-choice' + (on ? '' : ' on');
  $('c-on').className = 'wz-choice' + (on ? ' on' : '');
  $('c-onbox').style.display = on ? '' : 'none';
}
function initCloud() {
  var radios = document.querySelectorAll('#st-cloud input[name=cloud]');
  for (var i = 0; i < radios.length; i++)
    radios[i].onchange = function () {
      showCloudChoice(this.value === '1');
    };
  /* The current choice, so a re-run starts from what is set. */
  fx('/settings')
    .then(function (r) { return r.json(); })
    .then(function (s) {
      var on = s.cloud_enabled === '1';
      for (var i = 0; i < radios.length; i++) radios[i].checked = radios[i].value === (on ? '1' : '0');
      showCloudChoice(on);
      /* A home by hand stands whether cloud mode is on or off; turning
       * cloud mode off sweeps the camera home to none. */
      if (s.homing_mode === 'manual' || (on && (s.homing_mode === 'gfcloud' || s.homing_mode === 'none')))
        $('c-homing').value = s.homing_mode;
    })
    .catch(function () {});
}
function saveCloud() {
  var on = document.querySelector('#st-cloud input[name=cloud]:checked').value === '1';
  var params = { enabled: on ? '1' : '0' };
  if (on) {
    params.phrase = $('c-phrase').value.trim();
    params.homing_mode = $('c-homing').value;
    if ($('c-serial').value.trim()) params.gf_serial = $('c-serial').value.trim();
    if ($('c-pw').value) params.gf_password = $('c-pw').value;
  }
  setMsg('c-msg', 'saving…');
  post('/wiz/cloud', params)
    .then(function (w) {
      W = w;
      show(firstOpen());
    })
    .catch(function (e) {
      setMsg('c-msg', String(e), 'bad');
    });
}

/* ---- Done ------------------------------------------------------------- */
function initDone() {
  fx('/settings')
    .then(function (r) {
      return r.json();
    })
    .then(function (s) {
      var g = '';
      g += '<span>Account</span><span>' + esc((W.users && W.users.name) || '?') + '</span>';
      g += '<span>Cloud mode</span><span>' + (s.cloud_enabled === '1' ? 'on' : 'off') + '</span>';
      g += '<span>Sheet id</span><span class="mono">' + esc(W.sheet_id || '') + '</span>';
      $('d-facts').innerHTML = g;
    })
    .catch(function () {});
  if (W.completed) {
    $('d-go').textContent = 'Open the control panel';
  }
}
/* The choice after the account: the rest of the setup, step by step. */
function choiceContinue() {
  CHOSE = true;
  show(firstOpen());
}
/* The guided run ends here: finished from the last step, or set aside
 * from the choice or a step's Finish later. The control panel opens, and
 * lists what the setup still recommends. */
function finish() {
  if (W.completed) {
    location.replace('/');
    return;
  }
  setMsg('d-msg', 'finishing…');
  post('/wiz/complete', {})
    .then(function () {
      location.replace('/');
    })
    .catch(function (e) {
      setMsg('d-msg', String(e), 'bad');
      toast('The setup could not end here', String(e), false);
    });
}

/* ---- The exit: back to the factory firmware ---------------------------
 * The return takes the machine's button pressed for its own dialog, as
 * every change does that needs an operator at the machine. While the
 * dialog stands it registers that consent and renews it (POST
 * /button/reserve, for=factory, under a name of its own, every second), so
 * no job can take the press as its own; the page asks for the press only
 * once the machine says the consent is ready, says so once the machine has
 * read it, and Go back then sends it. A ready older than RET_FRESH_MS asks
 * for nothing. A refusal other than "not pressed" used the press or ended
 * the consent: the dialog starts a new one, so the next Go back needs a
 * new press. */
var RET_FRESH_MS = 2500;
var ret = { nonce: '', timer: null, ready: false, pressed: false, at: 0, pending: false };
function retNonce() {
  return Math.random().toString(36).slice(2, 10) + Date.now().toString(36);
}
function retReserve(on, nonce) {
  return fx('/button/reserve?on=' + (on ? '1&for=factory' : '0') + '&id=' + encodeURIComponent(nonce || ret.nonce), {
    method: 'POST'
  }).then(function (r) {
    return r.json().catch(function () {
      return {};
    });
  });
}
function retShowReady(ready, why, pressed) {
  ret.ready = !!(ready || pressed);
  ret.pressed = !!pressed;
  $('ret-go').disabled = !ret.ready;
  if (!ret.ready) $('ret-msg').textContent = why || 'Making sure no job can take the press…';
  else
    $('ret-msg').textContent = pressed
      ? 'The machine read the press. Press Go back now.'
      : "Press the machine's button once now.";
}
function retTick() {
  if (!ret.nonce || ret.pending) return;
  ret.pending = true;
  var sent = Date.now();
  retReserve(true)
    .then(function (j) {
      if (!ret.nonce) return;
      ret.at = sent;
      var fresh = Date.now() - sent <= RET_FRESH_MS;
      retShowReady(!!j.ready && fresh, j.waits || j.error || '', !!j.pressed && fresh);
    })
    .catch(function () {
      if (ret.nonce) retShowReady(false, 'no answer from the machine');
    })
    .then(function () {
      ret.pending = false;
    });
}
function askReturn() {
  $('ret-msg').textContent = '';
  ret.nonce = retNonce();
  retShowReady(false, '');
  var m = $('retmodal');
  if (!m.dataset.wired) {
    m.dataset.wired = '1';
    m.addEventListener('hidden.bs.modal', function () {
      if (ret.timer) clearInterval(ret.timer);
      ret.timer = null;
      if (ret.nonce) retReserve(false).catch(function () {});
      ret.nonce = '';
    });
  }
  bootstrap.Modal.getOrCreateInstance(m).show();
  if (ret.timer) clearInterval(ret.timer);
  ret.timer = setInterval(retTick, 1000);
  retTick();
}
function doReturn() {
  if (!ret.ready || Date.now() - ret.at > RET_FRESH_MS) {
    retShowReady(false, '');
    return;
  }
  $('ret-go').disabled = true;
  $('ret-msg').textContent = 'starting…';
  fx('/restore/factory-return?confirm=1&consent=' + encodeURIComponent(ret.nonce), { method: 'POST' })
    .then(function (r) {
      return r
        .json()
        .catch(function () {
          return {};
        })
        .then(function (j) {
          if (r.ok) {
            bootstrap.Modal.getInstance($('retmodal')).hide();
            show('return');
            $('r-lead').textContent = 'The machine is putting the Glowforge firmware back.';
            $('exitlink').style.display = 'none';
            pollReturn();
            return;
          }
          /* Not pressed yet (403): the consent stands, and a press then
           * Go back takes it. Anything else used the press or ended the
           * consent: a new one, under a new name. */
          if (r.status !== 403) {
            retReserve(false, ret.nonce).catch(function () {});
            ret.nonce = retNonce();
            retShowReady(false, '');
          }
          $('ret-msg').textContent =
            j.button === 'not pressed'
              ? "The machine's button was not pressed for this. Press it once, then press Go back again."
              : j.error || 'the machine refused it (HTTP ' + r.status + ')';
          $('ret-go').disabled = !ret.ready;
        });
    })
    .catch(function () {
      $('ret-msg').textContent = 'no answer from the machine';
      $('ret-go').disabled = !ret.ready;
    });
}
function pollReturn() {
  if (returnTimer) clearTimeout(returnTimer);
  fx('/update/status')
    .then(function (r) {
      return r.json();
    })
    .then(function (j) {
      if (j.running) {
        $('r-phase').textContent = j.phase || 'working…';
        returnTimer = setTimeout(pollReturn, 1500);
        return;
      }
      var res = j.result || {};
      if (res.ok) {
        $('r-lead').textContent = 'The machine is restarting as a Glowforge. This page will stop responding.';
        $('r-phase').textContent = res.restored
          ? 'The factory firmware ' + (res.factory_version || '') + ' was restored and selected for the next boot.'
          : 'The factory firmware was still on the machine and is selected for the next boot.';
      } else {
        $('r-lead').textContent = 'The return did not complete. Let go of the button if you still hold it.';
        $('r-phase').textContent = (res.error || 'unknown error') + (res.detail ? ': ' + res.detail : '');
        $('exitlink').style.display = '';
      }
    })
    .catch(function () {
      $('r-lead').textContent = 'The machine is restarting as a Glowforge. This page will stop responding.';
    });
}

/* ---- Boot ------------------------------------------------------------- */
/* ---- The dark checks --------------------------------------------------
 * One section serves every check: the page starts the wizard, polls
 * GET /wiz/dark once a second, shows the phase with the time so far,
 * the log, and the open prompt (with how long it waits for an answer),
 * answers the prompt with what the operator chose, and at the end
 * shows the result in plain words with the facts and the settings
 * written under a fold. */
var K = { id: null, timer: null, running: false, promptSeq: 0, mirror: false };
/* Seconds as m:ss. */
function mmss(s) {
  s = Math.max(0, Math.floor(s || 0));
  var m = Math.floor(s / 60);
  return m + ':' + (s % 60 < 10 ? '0' : '') + (s % 60);
}
function initDark(id) {
  K.id = id;
  if (K.timer) clearTimeout(K.timer);
  K.timer = null;
  $('k-title').textContent = TITLES[id] || id;
  $('k-lead').textContent = DARK_TEXT[id] || '';
  /* A burn shows what it burns: its card on the scrap, the same drawing
   * the daemon streams, and the program. */
  var live = LIVE_IDS.indexOf(id) >= 0;
  $('k-preview').style.display = live ? '' : 'none';
  if (live) $('k-preview').src = '/wiz/sheet.svg?card=' + encodeURIComponent(id) + '&t=' + Date.now();
  $('k-gcode').style.display = live ? '' : 'none';
  if (live) $('k-gcode').href = '/wiz/sheet.gcode?card=' + encodeURIComponent(id);
  $('k-fill').style.width = '0';
  $('k-phase').textContent = 'Ready to start.';
  $('k-phase').className = 'wz-phase';
  $('k-elapsed').textContent = '';
  $('k-log').textContent = '';
  $('k-prompt').style.display = 'none';
  $('k-result').style.display = 'none';
  $('k-result').innerHTML = '';
  $('k-start').style.display = '';
  $('k-start').textContent = stepDone(id) ? 'Run again' : 'Start';
  $('k-abort').style.display = 'none';
  $('k-next').style.display = stepDone(id) ? '' : 'none';
  setMsg('k-msg', '');
  /* A run of this check already in flight (a reload mid-check) resumes
   * through the poll, which shows its question; a finished one shows its
   * outcome. */
  fx('/wiz/dark')
    .then(function (r) { return r.json(); })
    .then(function (d) {
      if (d && d.id === id && !d.running && (d.result || d.error)) darkRender(d);
      if (d && d.running && d.id === id) darkPoll();
    })
    .catch(function () {});
}
function darkStart() {
  setMsg('k-msg', 'starting…');
  $('k-result').style.display = 'none';
  $('k-log').textContent = '';
  post('/wiz/' + K.id + '/start', {})
    .then(function () {
      setMsg('k-msg', '');
      darkPoll();
    })
    .catch(function (e) {
      setMsg('k-msg', String(e), 'bad');
    });
}
function darkAbort() {
  post('/wiz/' + K.id + '/abort', {}).catch(function (e) { setMsg('k-msg', String(e), 'bad'); });
}
/* A second browser follows a running step and can take it over: its
 * login becomes the run's owner, and the first browser follows. */
function darkTakeOver() {
  post('/wiz/' + K.id + '/takeover', {})
    .then(function () { darkPoll(); })
    .catch(function (e) { setMsg('k-msg', String(e), 'bad'); });
}
function darkNext() {
  if (K.timer) clearTimeout(K.timer);
  K.timer = null;
  load(function () {
    go(firstOpen());
  });
}
/* A check's question may ask for the machine's button, which the daemon
 * reserves while its prompt stands and for 5 s after (wizpkg.c). So the
 * question is shown only while a poll has answered lately: it goes at a
 * failed poll, at an answer that arrives older than DARK_FRESH_MS, and
 * once the request of the last poll that answered is older than that by
 * either clock (the monotonic clock can stand still while the device
 * sleeps). That is checked on every frame the browser paints while the
 * question is shown, so no frame shows it past that age, the first frame
 * after a sleep of the device included, and when the tab comes back into
 * view, the window gains the focus, or the page is shown again. */
var DARK_FRESH_MS = 2500;
function darkPromptHide() {
  K.promptSeq = 0;
  $('k-prompt').style.display = 'none';
}
function darkAge(sent, sentWall) {
  var age = Math.max(performance.now() - sent, Date.now() - sentWall);
  return isNaN(age) ? Infinity : age;
}
function darkPromptCheck() {
  if ($('k-prompt').style.display !== 'none' && darkAge(K.polledAt, K.polledWall) > DARK_FRESH_MS) darkPromptHide();
}
function darkWatch() {
  darkPromptCheck();
  K.frame = $('k-prompt').style.display !== 'none' ? requestAnimationFrame(darkWatch) : 0;
}
document.addEventListener('visibilitychange', darkPromptCheck);
window.addEventListener('focus', darkPromptCheck);
window.addEventListener('pageshow', darkPromptCheck);
function darkPoll() {
  if (K.timer) clearTimeout(K.timer);
  K.timer = null;
  var sent = performance.now(),
    sentWall = Date.now();
  fx('/wiz/dark')
    .then(function (r) { return r.json(); })
    .then(function (d) {
      if (!d || d.id !== K.id) return;
      var age = darkAge(sent, sentWall);
      if (age > DARK_FRESH_MS) {
        darkPromptHide();
        K.timer = setTimeout(darkPoll, 1000);
        return;
      }
      K.polledAt = sent;
      K.polledWall = sentWall;
      darkRender(d);
      if (!K.frame && $('k-prompt').style.display !== 'none') K.frame = requestAnimationFrame(darkWatch);
      if (d.running) K.timer = setTimeout(darkPoll, 1000);
    })
    .catch(function () {
      darkPromptHide();
      K.timer = setTimeout(darkPoll, 2000);
    });
}
function darkAnswer(seq, value) {
  var jog = /^[XY][-+][\d.]+$/.test(value);
  if (!jog) $('k-pbtns').innerHTML = '';
  post('/wiz/' + K.id + '/answer', { seq: seq, value: value })
    .then(function () {
      if (jog) setTimeout(jogRefresh, 1500);
      darkPoll();
    })
    .catch(function (e) { setMsg('k-msg', String(e), 'bad'); });
}
/* A key that names a length in mm (not a per-mm ratio). */
function isLenKey(k) {
  return /_mm$/.test(k || '') && !/per_mm$/.test(k);
}
function lenFact(mm) {
  return IMPERIAL ? String(parseFloat((mm / 25.4).toFixed(3))) + ' in' : String(parseFloat(mm.toFixed(2))) + ' mm';
}
function darkFact(v, key) {
  if (v === null || v === undefined) return '';
  var len = isLenKey(key);
  if (typeof v === 'object') {
    var parts = [];
    Object.keys(v).forEach(function (k) {
      var x = v[k];
      var t = typeof x === 'object' && x !== null ? JSON.stringify(x)
        : typeof x === 'number' && (len || isLenKey(k)) ? lenFact(x) : String(x);
      parts.push(k.replace(/_mm$/, '').replace(/_/g, ' ') + ' ' + t);
    });
    return parts.join('; ');
  }
  if (typeof v === 'boolean') return v ? 'yes' : 'no';
  if (typeof v === 'number' && len) return lenFact(v);
  return String(v);
}
function darkRender(d) {
  var running = !!d.running;
  /* Another browser's run: this page mirrors it, with nothing to press
   * but the takeover. The prompt is redrawn when the ownership changes. */
  var mirror = running && !!d.owned && !d.mine;
  if (K.mirror !== mirror) {
    K.mirror = mirror;
    K.promptSeq = 0;
  }
  $('k-mirror').style.display = mirror ? '' : 'none';
  K.running = running;
  $('k-fill').style.width = (d.progress || 0) + '%';
  $('k-log').textContent = (d.log || []).join('\n');
  $('k-start').style.display = running ? 'none' : '';
  $('k-abort').style.display = running && !mirror ? '' : 'none';
  if (running) $('k-next').style.display = 'none';
  var p = d.prompt;
  if (running && p) {
    /* The prompt is drawn once per prompt: a redraw on every poll would
     * reload the snapshot and move the buttons under the pointer. */
    if (K.promptSeq !== p.seq) {
      K.promptSeq = p.seq;
      $('k-prompt').style.display = '';
      $('k-ptext').textContent = p.text || '';
      var shot = p.id === 'lid-view' ? 'lid' : p.id === 'head-view' ? 'head' : null;
      var jog = p.kind === 'jog';
      $('k-shot').style.display = shot || jog ? '' : 'none';
      if (shot) $('k-shot').src = '/wiz/shot?cam=' + shot + '&t=' + Date.now();
      if (jog) $('k-shot').src = '/cam/snapshot?cam=lid&res=half&t=' + Date.now();
      var number = p.kind === 'number';
      $('k-pinput').style.display = number ? '' : 'none';
      if (number) $('k-pvalue').value = '';
      var b = '';
      var multi = p.kind === 'multichoice';
      if (p.kind === 'wait') {
        b = '<span class="msg">' + (p.id === 'press' ? 'Waiting for your press…' : 'Waiting for the machine…') + '</span>';
      } else if (mirror) {
        b = '<span class="msg">The other browser answers this.</span>';
      } else if (jog) {
        b = jogButtons(p);
      } else {
        (p.options || ['Continue']).forEach(function (o, i) {
          var val = number && i === 0 ? '__value__' : o;
          var primary = i === 0 && p.kind !== 'choice' && !multi;
          b += '<button class="btn btn-sm ' + (primary ? 'btn-primary' : 'btn-outline-secondary') +
            '" data-v="' + esc(val) + '">' + esc(o) + '</button>';
        });
        if (multi) b += '<button class="btn btn-sm btn-primary" data-done="1">Done</button>';
      }
      $('k-pbtns').innerHTML = b;
      bindPrompt(p.seq, multi);
    }
    /* A wait prompt is the machine's own: the phase counts it. An
     * answer prompt waits for the operator, and says how long. */
    if (p.kind === 'wait') $('k-phase').textContent = d.phase || 'Waiting for the machine.';
    else {
      var left = p.timeout_s ? p.timeout_s - (p.since_s || 0) : 0;
      $('k-phase').textContent = 'Waiting for you.' + (p.timeout_s ? ' This step waits ' + mmss(left) + ' more for your answer.' : '');
    }
  } else {
    K.promptSeq = 0;
    $('k-prompt').style.display = 'none';
    $('k-phase').textContent = running ? d.phase || 'working…' : d.error ? d.error : d.result ? 'Complete.' : '';
  }
  $('k-phase').className = 'wz-phase' + (!running && d.error ? ' bad' : '');
  $('k-elapsed').textContent = d.elapsed_s ? mmss(d.elapsed_s) + (running ? '' : ' in all') : '';
  if (!running) {
    if (d.error) {
      $('k-start').textContent = 'Try again';
      $('k-next').style.display = 'none';
      $('k-result').style.display = 'none';
    } else if (d.result) {
      $('k-result').innerHTML = darkResult(d.result, d.applied);
      $('k-result').style.display = '';
      $('k-start').textContent = 'Run again';
      $('k-next').style.display = '';
      if (LIVE_IDS.indexOf(K.id) >= 0)
        $('k-preview').src = '/wiz/sheet.svg?card=' + encodeURIComponent(K.id) + '&t=' + Date.now();
      load(function () { renderRail(K.id); });
    }
  }
}
/* The result: the wizard's own sentence first, when it wrote one; the
 * settings it wrote, each with the value before; and the facts of the
 * result under a fold, lengths in the user's units. */
function darkResult(result, applied) {
  var g = '';
  if (result.summary) g += '<p class="wz-summary">' + esc(result.summary) + '</p>';
  var keys = Object.keys(applied || {});
  if (keys.length) {
    g += '<div class="wz-written"><b>Written to the settings</b>';
    keys.forEach(function (k) {
      var a = applied[k] || {};
      g += '<div><span class="mono">' + esc(k) + '</span> = ' + esc(a.to) +
        (a.from !== undefined && a.from !== '' && a.from !== a.to ? ' <span class="wz-was">(was ' + esc(a.from) + ')</span>' : '') + '</div>';
    });
    g += '</div>';
  }
  var facts = '';
  Object.keys(result).forEach(function (k) {
    if (k === 'summary') return;
    facts += '<span>' + esc(k.replace(/_mm$/, '').replace(/_/g, ' ')) + '</span><span>' + esc(darkFact(result[k], k)) + '</span>';
  });
  if (facts) {
    if (result.summary) g += '<details class="wz-details"><summary>The numbers</summary><div class="wz-facts">' + facts + '</div></details>';
    else g += '<div class="wz-facts">' + facts + '</div>';
  }
  return g;
}
/* The bed check's jog row: one axis, from the home outward, the fine
 * steps in the middle, and the lid view refreshed after each move. +Y
 * runs toward the front, down the page. The head moves only with the
 * lid closed; the wizard says so in its log. */
function jogButtons(p) {
  var opts = p.options || [];
  function btn(label, val, cls) {
    if (opts.indexOf(val) < 0) return '';
    return '<button class="btn btn-sm ' + (cls || 'btn-outline-secondary') + '" data-v="' + esc(val) + '">' +
      label + '</button>';
  }
  var jogs = opts.filter(function (o) { return /^[XY][-+][\d.]+$/.test(o); });
  var g = '';
  var arrow = { 'X-': '◀', 'X+': '▶', 'Y-': '▲', 'Y+': '▼' };
  jogs.slice().sort(function (a, b) {
    return parseFloat(a.slice(1)) - parseFloat(b.slice(1));
  }).forEach(function (o) {
    g += btn(arrow[o.slice(0, 2)] + ' ' + o.slice(2), o);
  });
  /* Every other option is the step's own way on (This is the end). */
  opts.forEach(function (o) {
    if (!/^[XY][-+][\d.]+$/.test(o)) g += btn(esc(o), o, 'btn-primary');
  });
  g += '<button class="btn btn-sm btn-outline-secondary" data-refresh="1">Refresh the view</button>';
  return g;
}
function jogRefresh() {
  $('k-shot').src = '/cam/snapshot?cam=lid&res=half&t=' + Date.now();
}
/* The prompt's buttons are bound here, each to the value it carries in
 * data-v, never through inline script: an option is text from the step
 * (a package's check writes its own), and text is never code. */
function bindPrompt(seq, multi) {
  var box = $('k-pbtns');
  [].forEach.call(box.querySelectorAll('button[data-v]'), function (bt) {
    bt.addEventListener('click', function () {
      if (multi) darkToggle(bt);
      else darkChoose(seq, bt.getAttribute('data-v'));
    });
  });
  var done = box.querySelector('button[data-done]');
  if (done) done.addEventListener('click', function () { darkChooseMulti(seq); });
  var fresh = box.querySelector('button[data-refresh]');
  if (fresh) fresh.addEventListener('click', jogRefresh);
}
/* A multichoice: the options toggle, Done posts the chosen ones joined
 * by commas. */
function darkToggle(el) {
  el.classList.toggle('active');
}
function darkChooseMulti(seq) {
  var on = [];
  var bs = $('k-pbtns').querySelectorAll('button.active');
  for (var i = 0; i < bs.length; i++) on.push(bs[i].getAttribute('data-v'));
  if (!on.length) {
    setMsg('k-msg', 'choose at least one', 'bad');
    return;
  }
  setMsg('k-msg', '');
  darkAnswer(seq, on.join(','));
}
function darkChoose(seq, val) {
  if (val === '__value__') {
    var v = $('k-pvalue').value.trim();
    if (!v) {
      setMsg('k-msg', 'enter a value, or skip', 'bad');
      return;
    }
    val = v;
  }
  setMsg('k-msg', '');
  darkAnswer(seq, val);
}

initWelcome();
load(function () {
  var first = firstOpen();
  /* /setup?step=<id> opens one step on a completed setup (the panel's
   * Setup tab links there). */
  var want = new URLSearchParams(location.search).get('step');
  if (want && W.completed && ((RERUN.indexOf(want) >= 0 && darkApplicable(want)) ||
      (ORDER.indexOf(want) >= 0 && !stepDone(want)))) {
    show(want);
    return;
  }
  show(first === 'advisories' && !W.acceptance_done && !stepDone('advisories') ? 'welcome' : first);
});
