/*
 * help.js - forgectrl: the panel's help text
 * Copyright 2026 514 LLC d/b/a OpenGlow
 * Written by Scott Wiederhold
 * SPDX-License-Identifier: MIT
 *
 * Every explanation the panel offers lives here, keyed by the data-help
 * attribute of the "?" button that opens it (index.html). Each entry is
 * a title, its paragraphs, and the page of the documentation site it
 * deep-links to (DOC_BASE + d). The buttons open Bootstrap popovers, one
 * at a time; a click anywhere else, Escape, or a tab change closes the
 * open one. What must be read without asking (the safety banner, the
 * gate warnings, the diagnostics takeover notice) stays in the page and
 * never moves here.
 */
function $(i) {
  return document.getElementById(i);
}
function esc(t) {
  return String(t)
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;')
    .replace(/'/g, '&#39;');
}
var DOC_BASE = 'https://docs.forgefirm.org/';
var HELP = {
  mode: {
    t: 'Controller mode',
    d: 'usage/control-panel/#status',
    p: [
      'GRBL serves standard Grbl senders on port 23. Factory cloud runs the machine against the Glowforge web service the way stock firmware does, with its software named as ForgeFIRM.',
      'The two are mutually exclusive: switching stops one controller and starts the other (the machine must be idle) and persists across reboots.'
    ]
  },
  motion: {
    t: 'Motion',
    d: 'usage/control-panel/#status',
    p: [
      'The controller state and the head position from the homing-anchored step counters. Position counters are not proof of physical motion; the head accelerometer is what the motion-liveness gate watches.',
      'The laser latch is the commanded state of the kernel lock; the emission line is whether the laser output was on in the last second (the LASER_ON samples the kernel counts).'
    ]
  },
  switches: {
    t: 'Switches',
    d: 'usage/control-panel/#status',
    p: [
      'The safety-chain readbacks. HV enable is the readback of the chain\'s HV_ENABLE output: on only while a run feeds the charge-pump watchdog with the lid closed.',
      'An open lid or an open remote interlock cuts the beam in hardware, whatever the software is doing.'
    ]
  },
  camera: {
    t: 'Lid camera',
    d: 'usage/control-panel/#status',
    p: [
      'A scaled snapshot, refreshed on demand; Live switches to the stream (H.264 when the browser supports it, MJPEG otherwise) and Stop returns to the snapshot.',
      'The lid camera is off while the lid is open; that is the privacy gate, not a fault. The panel shows only the lid camera; the head camera looks down at the bed and still works with the lid open for an extension package\'s page. Several viewers can watch the same camera; a request for the other camera takes the stream over.'
    ]
  },
  camkey: {
    t: 'Camera URL',
    d: 'usage/cameras/#watching-it',
    p: [
      'Another program reads the cameras with a key in the URL instead of a login: a Grbl sender\'s camera view, a stream viewer, a script. The key authorizes the read-only routes (the cameras, the status) and nothing else, over plain HTTP or HTTPS.',
      'New key makes a fresh one; every URL that carried the old key stops working. Treat the URL like a password for the camera image.'
    ]
  },
  units: {
    t: 'Display units',
    d: 'usage/settings/',
    p: ['Display only: values are stored and exchanged in metric, and conversion happens at the edge of the panel.']
  },
  homing: {
    t: 'Homing',
    d: 'usage/homing/',
    p: [
      'How the machine finds its origin. Glowforge web-service homing uses the cameras and the service, like stock firmware. By hand, Home (or $H) releases the motors and the button blinks magenta: push the head against the gantry stops, then close the lid or press the button. That sets X0 Y0 there, or at the offset you set. Limit-switch homing is not available yet.'
    ]
  },
  home_pos: {
    t: 'Camera home position',
    d: 'usage/homing/',
    p: [
      'Machine coordinates the head is at after a completed camera homing cycle: the factory home corner (back left), with the lens at the hall reference. Leave blank until a measurement says otherwise. A value may be negative, when the origin you calibrated lies inside the factory home.',
      'Used by camera homing alone. To calibrate: home, jog to a known reference, and enter the measured offsets.'
    ]
  },
  manual_home_pos: {
    t: 'Manual home position',
    d: 'usage/homing/',
    p: [
      'How far from the gantry stops X0 Y0 is. Blank: the gantry stops are X0 Y0. With 1 and 1, a home moves the head 1 mm off the stops in X and Y and makes that X0 Y0. After changing these, run the Bed size check again.',
      'Home releases the motors: with Yes, Home (or $H) releases the motors so you can push the head to the stops, and closing the lid or pressing the button sets home. With No, Home sets home at once, where the head stands.'
    ]
  },
  envelope: {
    t: 'Work area',
    d: 'usage/setup/#bed-size',
    p: [
      'How far the head can go in X and Y from X0 Y0. Blank: the axis travel. The Setup page\'s Bed size check measures it.'
    ]
  },
  motor_release: {
    t: 'X and Y motors',
    d: 'usage/homing/',
    p: [
      'Release motors takes the holding current off X and Y so the head and the gantry can be pushed by hand, with the machine on. The position is gone the moment they are released: X and Y lose their home, and the controller raises an alarm and refuses every move, from the Grbl sender and from this panel alike, so nothing can start the motors under your hands.',
      'While the motors are released the button blinks magenta. Closing the lid, pressing the button, Energize motors here, or a manual home brings them back. After an energize the machine needs a home again. The lens is not released and keeps its reference.'
    ]
  },
  jog: {
    t: 'Jog',
    d: 'usage/control-panel/#status',
    p: [
      'Each press moves the head one step of the size you picked, at the speed you picked. The arrows are as you stand at the front of the machine: up is toward the back (Y-), down is toward the front (Y+). Z moves the lens, and the long steps are not offered to it. The square stops a jog in progress. A jog never fires the laser, whatever the Grbl sender last commanded.',
      'The jog goes through the controller beside the Grbl sender, so the sender stays connected and goes first: a line from it stops a jog in progress, and right after one a jog is refused. Its status polling does neither. A jog is also refused during a program, in an alarm, while the motors are released, and past the soft limits once the machine is homed; the reason shows beside the pad for a few seconds.'
    ]
  },
  lens: {
    t: 'Lens',
    d: 'usage/setup/',
    p: [
      "Z is the focal point's height above the tray: a job on 3 mm material runs at Z 3, and a job's Z moves the lens. The setup focus card measures the focus height with the lens on its hall reference and finds the free travel each way from it by the head accelerometer; a home puts the lens on the reference and parks the focus at the park height.",
      "The lens never moves without a reference: before a home, a Z move is refused (a jog with an error, a program with the soft-limit alarm), and after one, a Z beyond the free travel is refused the same way. Blank fields use the built-in values, the bench reference machine's; the free travel counts are half-steps of the lens screw, about 0.34 mm each, and hold the fallback window when the focus card could not find the stops.",
      'Floor below the tray: how far Z moves up when the crumb tray is out. Blank: 1.35 in. Change it with the tray in.'
    ]
  },
  tray: {
    t: 'Crumb tray',
    d: 'usage/control-panel/#machine',
    p: [
      'Take the crumb tray out to fit taller work. Tray out: Z is the height above the floor of the machine. Tray in: Z is the height above the tray. Switching moves nothing.',
      'Setup needs the tray in.'
    ]
  },
  microsteps: {
    t: 'Stepper drive',
    d: 'usage/settings/#settings-that-affect-motion',
    p: [
      'How finely the X and Y stepper drivers divide a full step. The factory runs at 8. A finer mode moves the motors more smoothly and quietly at the same speeds; the GRBL controller derives its steps per millimeter, its step clock and its stop ramp from the one number, so nothing else needs typing, and a $100 or $101 sent by a program is overwritten.',
      'Saving restarts an idle GRBL controller, which drops a connected program for a moment. Cloud mode runs at the service\'s own 8 whatever is chosen here. 32 depends on the machine: it asks four times the step rate of 8, and only a test on the machine shows whether it holds speed.'
    ]
  },
  cooling: {
    t: 'Cooling protection',
    d: 'usage/cooling-and-fans/',
    p: [
      'Blank fields use the built-in values (the placeholders), measured on a factory machine; changes apply from the next job. The bands are per-machine: a machine whose fans or loop read differently sets its own numbers. The Cooling system tool on the Setup tab calibrates the coolant offset, not these bands.',
      'Every gate accepts a wide range on purpose: each has a recommended band, a value outside it is flagged under the fields, and the far end of the range (a ceiling at its maximum, a check window or a floor of 0) turns that gate off. A machine with a gate off says so on the Status tab and in its log at every job start.'
    ]
  },
  coolant: {
    t: 'Coolant loop',
    d: 'usage/cooling-and-fans/',
    p: [
      'The coolant ceiling pauses a job until the loop is back under the resume gate. The critical line above it is a fault that holds the job with no resume, like a stopped fan.',
      'The coolant floor blocks fire under it and clears a degree above it. A job that starts under the warm-up gate holds with the loop heater on and the fans idle until the coolant reaches the gate, then runs; a loop that stops warming keeps holding and says so. A floor or a warm-up gate of 0 is off.',
      'A Pro has a thermoelectric cooler; set TEC to fitted and the engine drives it on its own hysteresis (on above, off below), only while the fans run (its heat sink needs their airflow) and never at the coolant floor. The line has no readback, so leave it not fitted on a Basic or a Plus.',
      'The flame watch judges the four lid IR channels sorted low to high (the quartiles, as the factory does) through a job and its cooldown. A first or second quartile over its alert holds the job and blocks fire until the signal clears; over its critical it stops motion, locks the laser and holds the smoke airflow with no resume that job. The defaults are the factory thresholds and sit far above the lid lamp; 0 turns a tier off.',
      'The crash watch arms the head accelerometer\'s own interrupt generators while the laser is armed, as the factory does. A knock past an X or Y alert holds the job and blocks fire until the head sits quiet; past the abort it stops motion and locks the laser for the rest of the job. The values are the sensor\'s register units (about 64 per g); the defaults are the factory\'s own, about 2 g, far above normal motion. 0 turns a tier off.',
      'Smoke clear is how long the fans keep running after a job; the cooldown limit caps that run.'
    ]
  },
  gates: {
    t: 'Airflow gates',
    d: 'usage/cooling-and-fans/',
    p: [
      'While a job runs, each fan is held to its floor (the exhaust, the intakes and the air assist by tachometer, the purge fan by its current) once the spin-up grace has passed; three seconds under a floor is a fault that holds the job with no resume.',
      'The floors were measured at the cut fan profile, so a fan is judged while the laser is armed or whenever it is commanded at that profile; a cloud hunt, which runs with its extraction fans off, is measured but not judged.',
      'Some machines are built with one intake fan. The setup finds it and sets Intake fans to One; the second intake is then not checked.'
    ]
  },
  identity: {
    t: 'Machine identity',
    d: 'usage/cloud-mode/',
    p: [
      'Credentials the machine signs in to the Glowforge web service with. Blank fields use the identity burned into the factory fuses; override only to stand in for another machine (64 hex digit password; the service hostname derives from the serial).',
      'Keep credentials secret; they cannot be changed once leaked. A blank password field keeps the current override.'
    ]
  },
  session: {
    t: 'Homing session',
    d: 'usage/cloud-mode/',
    p: [
      'Overall budget for one web-service homing run (sign-in, camera uploads, hunt and corner moves). The controller aborts and alarms past this; 30 to 3600 seconds.'
    ]
  },
  pause: {
    t: 'Print pause',
    d: 'usage/cloud-mode/',
    p: [
      'Pressing the button during a cloud print pauses it: the head stops and retraces this many pulse ticks with the laser off; the next press resumes, moving forward with the laser off for the resume lead before it re-enables.',
      'The factory values are 2000 and 1950 (about 0.2 s at 10 kHz); 500 to 30000. The laser comes back on once the head is back up to speed, with a small margin: a shorter lead is lengthened, and a print paused too early for that is canceled.',
      'The cooling engine pauses a print the same way (a warm-up, coolant over the ceiling) and resumes it when the verdict clears. The cooling hold limit is how long such a hold may stand before the print is canceled instead: 60 to 7200 s, 1800 by default.'
    ]
  },
  jobsize: {
    t: 'Job size',
    d: 'usage/cloud-mode/',
    p: [
      'A cloud print arrives as one compressed file, held in memory and fed to the machine as it plays, so these bound memory rather than how long a job may be.',
      'The service compresses tens to one, which puts an hours-long print at a few megabytes: the defaults warn at 32 MiB and refuse past 128 MiB. 0 lifts either; 0 to 1073741824.'
    ]
  },
  grbl: {
    t: 'Controller',
    d: 'usage/grbl-mode/',
    p: [
      'The motion controller speaks standard Grbl 1.1 (grblHAL): point your sender at the connection shown and use its device settings ($$) for the numbered GRBL parameters.',
      'The machine-level tunables on this tab are read by the controller from the shared machine settings.'
    ]
  },
  arming: {
    t: 'Laser arming',
    d: 'usage/grbl-mode/',
    p: [
      'A job that fires the laser waits for the physical button before its first fire: the button breathes green while it waits for your press, and is solid green from your press to the end of the job. A paused job blinks green while one press resumes it, and breathes green once it needs a press to arm the laser again. If nobody presses within the button wait the job is refused.',
      'The button is solid white while the machine moves with the laser not armed, and sky blue while the fans clear the smoke after a job. Slow flashing red means firing is blocked: this page says why, and a fault that ended a job has to be acknowledged here before the next job can fire.',
      'Once armed, the window closes after the disarm grace with the laser off, and the next job asks again. While a job runs the button pauses it, and pressing again resumes.'
    ]
  },
  power_model: {
    t: 'Laser dose',
    d: 'usage/grbl-mode/',
    p: [
      'Every pulse fires at full power, and the commanded power sets how many ticks of each period fire - the way the factory drives this tube. Every power level marks, low levels included, because no pulse is ever too weak to strike.',
      'The floor is the bottom of the power range as a percent of full: the lowest pulse density that still marks (10 on the bench machine). The controller loads it into $35 at every start and every job, so $35 is not a setting to type.',
      'The pulse period and shortest pulse shape the dither: one tick is 35.5 us at the 28160 Hz stream rate, the default period of 20 ticks is the factory\'s 1.43 kHz, and a pulse shorter than 3 ticks does not strike this supply. Corner rolloff shapes how power falls where the head slows: 1 keeps the dose per millimeter constant into corners, higher values starve the slow spots where heat builds up (default 2). Changes apply at the next job.'
    ]
  },
  curve_rec: {
    t: 'Dose-curve recorder',
    d: 'usage/diagnostics/',
    p: [
      'Measures this tube\'s own dose curve in one press: Record runs the ladder job itself - starting at X0 Y0, one 100 mm line per power rung, 7 rungs a millimeter apart - and you press the physical button to start the fire, as for any job. Put scrap under that area first. Close your sender before recording: the recorder takes the machine\'s one Grbl connection for the run.',
      'Record temporarily clears the power floor and the curve so the ladder measures the raw response, and puts them back when it ends. When the fit is shown, Apply writes it into the Dose curve field - Save makes it this machine\'s curve. Re-recording over time shows the tube aging.'
    ]
  },
  lid_policy: {
    t: 'Lid and interlock',
    d: 'usage/grbl-mode/',
    p: [
      'The beam is cut by the hardware the instant the lid or the interlock loop opens, whatever is chosen here; this decides what the job does.',
      'Cancel is what the factory firmware does: the head stops, the job ends for the sender, and the head goes back to where the job started, lid open or not; the next job asks for the button again. Hold keeps the stock Grbl door behavior; the button still has to be pressed before the beam can return.'
    ]
  },
  rail: {
    t: 'Motor rail',
    d: 'usage/settings/',
    p: [
      'Used only when the GRBL controller runs on its own, outside forgectrl (a bench setup): the off period before it turns the 40 V motor rail back on. forgectrl does not read it. 0 disables.'
    ]
  },
  lamp: {
    t: 'Lid lamp',
    d: 'usage/settings/',
    p: [
      'Brightness of the lid lamp while the machine is idle; applied immediately, at every start, and after a mode switch. Cloud mode drives the lamp itself while it runs. 0 is dark.'
    ]
  },
  lidcam: {
    t: 'Lid camera',
    d: 'usage/settings/',
    p: [
      'Turns the lid camera picture when it shows reversed. Applied immediately. Only the 8 MP lid camera follows these; the 5 MP camera always shows its picture the normal way.'
    ]
  },
  sound: {
    t: 'Speaker',
    d: 'usage/settings/',
    p: [
      'How loud the machine’s sounds are: a job held for you, a job waiting on cooling, a fault. Applied immediately. 0 turns them off, except the siren for a fire, a crash or another serious fault, which always plays at full volume until the fault is acknowledged. A press of the button silences a fault’s sound; the button keeps flashing red.'
    ]
  },
  wizards: {
    t: 'The setup checks',
    d: 'usage/setup/',
    p: [
      'The setup runs the checks once: switches, sensors, airflow, motion, cameras, the coolant loop, and the lens, then the focus burn. Each writes its result to the setup record, and the ones that measure write the settings they found. Every one is recommended; none holds the machine.',
      'A check runs again from the setup, from its entry in the rail. The machine itself recommends one again when something changed: a fan near its floor recommends the airflow check, a different head recommends the machine facts, the lens travel, and the focus.',
      'What changed: name a part you replaced (the tube, a fan, the head, the tray) or a service with a cover off. The checks that measured the old part, or prove the new one, are recommended again.'
    ]
  },
  diag: {
    t: 'Cooling system diagnostics',
    d: 'usage/diagnostics/',
    p: [
      'Calibrate coolant offset (about 6 minutes): the air assist fan steps between idle and run three times, the tube dark and the heater off, and the tool measures how far it shifts both coolant readings. Apply writes the result as the coolant offset, which the engine takes off the readings while the fan runs.'
    ]
  },
  log_levels: {
    t: 'Log levels',
    d: 'usage/logging/',
    p: [
      'Every ForgeFIRM logger keeps its own directory under /data/log/forgefirm (size-capped, rotated). Levels are cumulative: warning keeps warnings and errors, debug keeps everything, off writes nothing; the two columns are independent.',
      'kernel is the glowforge driver and the rest of the kernel (its levels only filter what the kernel emits); system is everything else (SSH, WiFi, time sync). Changes apply at the next reboot.'
    ]
  },
  syslog: {
    t: 'Remote syslog server',
    d: 'usage/logging/',
    p: [
      'Forwards each logger at its remote level as RFC 5424 syslog. Nothing is sent unless a server is set and at least one logger\'s remote level is on.',
      'An unreachable server never holds up the machine: undeliverable messages are dropped. Applied at the next reboot.'
    ]
  },
  log_viewer: {
    t: 'Log viewer',
    d: 'usage/logging/',
    p: ['The tail of one logger. Follow keeps it moving; Refresh fetches once. The viewer keeps the last few hundred kilobytes.']
  },
  log_export: {
    t: 'Export',
    d: 'usage/logging/',
    p: [
      'A .tar.gz of every logger\'s files plus a system snapshot (firmware version, kernel ring buffer, uptime, memory, disk, processes, effective log levels, settings with secrets masked).',
      'The sanitized bundle is meant for attaching to a public issue report; placeholders keep the same number for the same value, so hosts can still be told apart. The sanitizer removes what it knows and what it can recognize: skim the bundle before posting it. Untick to keep everything for your own use.'
    ]
  },
  slots: {
    t: 'Firmware slots',
    d: 'install/updating/',
    p: [
      'The eMMC carries two firmware slots (the factory A/B scheme); the SD card is the development boot medium. Targets are probed first and unbootable ones are refused.',
      'Returning to ForgeFIRM from factory firmware: sh /data/ffboot -e<slot> at the factory console.'
    ]
  },
  update: {
    t: 'ForgeFIRM update',
    d: 'install/updating/',
    p: [
      'The machine asks the release host once a day which release is published, and on Check now. A release newer than the installed version raises an alert on every tab; a development build counts as older than every release. Dismiss hides the alert for that release only.',
      'Install and restart runs the whole update from the release dialog: the download is verified against the ForgeFIRM release signing key before anything is written, the release goes to the slot not running, that slot is selected for the next boot, and the machine restarts. The page reloads when the machine is back. The firmware that was running stays in its slot for the boot selector.'
    ]
  },
  install: {
    t: 'Install or restore firmware',
    d: 'install/updating/',
    p: [
      'A release-signed archive installs without a prompt. Anything else (a development image from release.sh --dev, an unsigned archive) needs the machine button pressed once when the dialog asks.',
      'After writing, use Set next boot above and reboot to switch.'
    ]
  },
  restore: {
    t: 'Restore factory firmware',
    d: 'install/factory-restore/',
    p: ['Restores an archived factory image (md5-verified against the archive manifest first). The Glowforge cloud is never required.']
  },
  wifi: {
    t: 'Wireless',
    d: 'usage/control-panel/#system',
    p: [
      'Region rules set the WiFi radio\'s allowed channels and transmit power. Automatic follows the country the access point advertises (802.11d), falling back to the most-restrictive world rules; selecting a country pins it regardless of the AP (2.4 GHz channels 12 and 13 and the 5 GHz bands vary by region).',
      'Applied immediately and at every boot. WiFi power save stays off: on a mains-powered machine it only adds latency.'
    ]
  },
  extensions: {
    t: 'Extensions',
    d: 'usage/control-panel/#extensions',
    p: [
      'An extension is a part of the machine you turn on: it has settings of its own, a place in this panel, and things it provides, such as a way to home or a controller mode. The ones listed here are part of the image.',
      'Glowforge cloud mode is one. It is turned on and off in the cloud step of the setup. While it is off, nothing it provides can be selected, and turning it off takes the homing and the controller mode back to the machine\'s own.'
    ]
  },
  extpkg: {
    t: 'Extension packages',
    d: 'usage/extensions/',
    p: [
      'An extension package is software that is not part of ForgeFIRM. Somebody else writes it; you install it here, and it runs on the machine in a sandbox with only what you grant it. A package with a page of its own shows it on the Extensions tab while it is turned on. The page runs only while that tab is open, unless you let it keep running.',
      'The machine tells you who signed a package before you install it: official (the OpenGlow extension key), community (a key you added, or its author\'s key that the catalog names for it; you type I UNDERSTAND), or unverified (nobody the machine trusts; you press the button on the machine for it, as for unsigned firmware). A signature says who made a package, not that it is safe.',
      'While a job is armed every package is frozen, unless you let one keep running. A package you gave a hold can hold a job; turning that package off, turning extensions off, or entering safe mode ends the hold at once.'
    ]
  },
  extcatalog: {
    t: 'The catalog',
    d: 'usage/extensions/#the-catalog',
    p: [
      'The catalog is OpenGlow\'s list of packages, signed with the OpenGlow extension key. The machine fetches it only when you press Fetch the catalog, and a package from it only when you press Get. Nothing is fetched, installed, or updated on its own.',
      'A package OpenGlow makes reads as official. Every other listed package is signed by its author\'s key, which the catalog names for that one package, and it reads as community: you install it with the typed phrase. OpenGlow read it before listing it, under the listing policy; that is not a test, and nobody vouches for it.',
      'The catalog can list several versions of a package. The machine offers the newest one this firmware runs, and says why a newer one does not run here. A firmware update shows what it now runs without fetching the catalog again.',
      'Get fetches that version from the address the catalog names and checks that it is the very archive the catalog lists. Then it shows you what the package is and what it asks for, as an upload does, and you install it or discard it.',
      'When OpenGlow withdraws a package or one version of it, a copy you installed stays installed and the card says so. The machine removes nothing on its own. A withdrawn version does not install again.'
    ]
  },
  extkeys: {
    t: 'Keys you trust',
    d: 'usage/extensions/#keys-you-trust',
    p: [
      'A package is signed, and the machine judges it by who signed it. OpenGlow\'s extension key makes a package official. A key you add here makes a package signed with it community: you install it with the typed phrase instead of holding the button. Everything else is unverified.',
      'Adding a key takes the button on the machine, held, because a key you add is what the machine will trust from then on. Removing a key does not remove a package that was installed with it; the package stays as it is until you remove it.'
    ]
  },
  tokens: {
    t: 'API tokens',
    d: 'usage/control-panel/#api-tokens',
    p: [
      'A token is a password for one program that is not a browser, such as a script that tells you when a job ends. It reaches only what you tick when you make it, and never the settings, the mode, an update, or another token. A job it runs still waits for the button on the machine.',
      'The token is shown once, when it is made; the machine keeps only a fingerprint of it. The program sends it as the header Authorization: Bearer, over HTTPS. Revoke stops a token at once. Give each program its own, so one can be revoked without the others. A token that holds cameras and nothing else may also be put in a camera URL (key=), for a viewer that cannot send a header; a token that holds more is refused there.'
    ]
  },
  ssh: {
    t: 'Remote access',
    d: 'usage/control-panel/#system',
    p: [
      'SSH is off at every boot. Turn it on here when you need a shell; it stays on until the next reboot and then is off again. Your panel name and password open it. Root has no password and cannot log in over SSH, but su from your account gives root without one, and root can change anything in the machine’s software, so share your account’s password only with people you would trust with the machine. The laser still fires only after someone presses the machine’s button with the lid closed.',
      'A development image keeps SSH on at every boot, with root login, for the bench.'
    ]
  },
  reset: {
    t: 'Reset all settings',
    d: 'usage/control-panel/#system',
    p: [
      'Puts ForgeFIRM back as it was just after the install. The machine restarts, and early in the next boot, before anything reads them, your account, the settings, the setup record, the API tokens, the camera key and every extension package are removed. The setup then runs again, as after an install.',
      'The factory firmware archive stays, so a factory restore still works. So do the logs, the SSH host keys and the certificate, so your browser and your SSH client still know the machine. The machine must be idle, and the machine button must be pressed once when the dialog asks.',
      'Booted from an SD card that carries its own data partition, the reset clears the card\'s settings and leaves the eMMC\'s alone.'
    ]
  },
  setup: {
    t: 'Setup',
    d: 'usage/setup/',
    p: [
      'The setup that ran when ForgeFIRM was first opened: the advisories, your account, and then the steps it recommends. Open the setup to finish it, to run a step again, or when a ForgeFIRM release recommends one.',
      'The sheet id identifies this machine in its setup record without revealing the serial number. The certificate fingerprint is what your browser sees; compare it when the browser warns.',
      'The record is what the setup found and wrote: the acknowledgment with the document hashes, the machine facts, and every check with its numbers and the settings it set, each with the value before. The printable summary is a page to print or save; the saved record is the JSON file itself. The sanitized log export carries the record too. Nothing in it names the serial number, the network, or a credential.'
    ]
  }
};

var helpOpen = null;
function helpContent(h) {
  var d = document.createElement('div'),
    i,
    p,
    a;
  for (i = 0; i < h.p.length; i++) {
    p = document.createElement('p');
    p.textContent = h.p[i];
    d.appendChild(p);
  }
  a = document.createElement('a');
  a.className = 'doclink';
  a.href = DOC_BASE + h.d;
  a.target = '_blank';
  a.rel = 'noopener';
  a.textContent = 'Documentation \u2192';
  d.appendChild(a);
  return d;
}
function closeHelp() {
  if (helpOpen) {
    helpOpen.hide();
    helpOpen = null;
  }
}
function initHelp() {
  var els = document.querySelectorAll('[data-help]'),
    i;
  for (i = 0; i < els.length; i++) {
    (function (el) {
      var h = HELP[el.getAttribute('data-help')];
      if (!h) {
        el.style.display = 'none';
        return;
      }
      var pop = new bootstrap.Popover(el, {
        trigger: 'manual',
        html: true,
        placement: 'auto',
        title: h.t,
        content: helpContent(h),
        container: 'body'
      });
      el.addEventListener('click', function (e) {
        e.preventDefault();
        e.stopPropagation();
        if (helpOpen === pop) {
          closeHelp();
          return;
        }
        closeHelp();
        pop.show();
        helpOpen = pop;
      });
      el.addEventListener('hidden.bs.popover', function () {
        if (helpOpen === pop) helpOpen = null;
      });
    })(els[i]);
  }
  document.addEventListener('click', function (e) {
    var tip = document.querySelector('.popover.show');
    if (helpOpen && !(tip && tip.contains(e.target))) closeHelp();
  });
  document.addEventListener('keydown', function (e) {
    if (e.key === 'Escape') closeHelp();
  });
  window.addEventListener('hashchange', closeHelp);
}
