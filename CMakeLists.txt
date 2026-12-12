cmake_minimum_required(VERSION 3.10)
project(forgectrl C)

set(CMAKE_C_STANDARD 11)

# The pages are normal static files under src/ui/: the control panel
# (index.html with theme.css, md.js, help.js, forms.js, ext.js, panel.js), the
# setup wizard (wizard.html with wizard.css, md.js, wizard.js),
# and the login page (login.html with login.js), all on Bootstrap in
# vendor/. embed.cmake bundles each into one self-contained page, gzips
# it, and emits the compressed bytes as `<page>_html_gz[]` (see
# src/ui.h); the bundled pages land in build/ui/ for inspection.
set(UI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/src/ui)
set(UI_OUT ${CMAKE_CURRENT_BINARY_DIR}/ui)
set(UI_COMMON ${UI_DIR}/theme.css ${UI_DIR}/vendor/bootstrap.min.css
    ${UI_DIR}/vendor/bootstrap.bundle.min.js ${UI_DIR}/embed.cmake)
add_custom_command(
  OUTPUT ${UI_OUT}/ui_blob.c ${UI_OUT}/index.html
  COMMAND ${CMAKE_COMMAND} -E make_directory ${UI_OUT}
  COMMAND ${CMAKE_COMMAND} -DUI_DIR=${UI_DIR} -DPAGE=index
          -DOUT_HTML=${UI_OUT}/index.html
          -DOUT_C=${UI_OUT}/ui_blob.c -P ${UI_DIR}/embed.cmake
  DEPENDS ${UI_DIR}/index.html ${UI_DIR}/md.js ${UI_DIR}/help.js
          ${UI_DIR}/forms.js ${UI_DIR}/ext.js ${UI_DIR}/panel.js ${UI_DIR}/regions.js
          ${UI_COMMON}
  COMMENT "Bundling the control panel (src/ui -> index_html_gz[])"
  VERBATIM)
add_custom_command(
  OUTPUT ${UI_OUT}/wizard_blob.c ${UI_OUT}/wizard.html
  COMMAND ${CMAKE_COMMAND} -E make_directory ${UI_OUT}
  COMMAND ${CMAKE_COMMAND} -DUI_DIR=${UI_DIR} -DPAGE=wizard
          -DOUT_HTML=${UI_OUT}/wizard.html
          -DOUT_C=${UI_OUT}/wizard_blob.c -P ${UI_DIR}/embed.cmake
  DEPENDS ${UI_DIR}/wizard.html ${UI_DIR}/wizard.css ${UI_DIR}/md.js
          ${UI_DIR}/regions.js
          ${UI_DIR}/wizard.js ${UI_COMMON}
  COMMENT "Bundling the setup wizard (src/ui -> wizard_html_gz[])"
  VERBATIM)
add_custom_command(
  OUTPUT ${UI_OUT}/login_blob.c ${UI_OUT}/login.html
  COMMAND ${CMAKE_COMMAND} -E make_directory ${UI_OUT}
  COMMAND ${CMAKE_COMMAND} -DUI_DIR=${UI_DIR} -DPAGE=login
          -DOUT_HTML=${UI_OUT}/login.html
          -DOUT_C=${UI_OUT}/login_blob.c -P ${UI_DIR}/embed.cmake
  DEPENDS ${UI_DIR}/login.html ${UI_DIR}/wizard.css ${UI_DIR}/login.js
          ${UI_COMMON}
  COMMENT "Bundling the login page (src/ui -> login_html_gz[])"
  VERBATIM)

# The advisory documents (docs/advisories/*.md) ride in the binary the
# same way, uncompressed: the wizard serves them raw and hashes them.
set(DOCS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/docs/advisories)
add_custom_command(
  OUTPUT ${UI_OUT}/advisories_blob.c
  COMMAND ${CMAKE_COMMAND} -E make_directory ${UI_OUT}
  COMMAND ${CMAKE_COMMAND} -DDOCS_DIR=${DOCS_DIR}
          -DOUT_C=${UI_OUT}/advisories_blob.c -P ${UI_DIR}/embed_docs.cmake
  DEPENDS ${DOCS_DIR}/safety-and-risk.md ${DOCS_DIR}/licenses.md
          ${DOCS_DIR}/privacy.md ${DOCS_DIR}/cloud-service.md
          ${DOCS_DIR}/extensions.md
          ${UI_DIR}/embed_docs.cmake
  COMMENT "Embedding the advisory documents (docs/advisories -> advisories_blob.c)"
  VERBATIM)

add_executable(forgectrl
  src/main.c
  src/accel.c
  src/airflow.c
  src/auth.c
  src/builtin.c
  src/cam.c
  src/peer.c
  src/camhealth.c
  src/camlamp.c
  src/btnres.c
  src/cool.c
  src/coolfmt.c
  src/flowcalc.c
  src/flowrun.c
  src/flowwatch.c
  src/debayer.c
  src/diag.c
  src/fflog.c
  src/fwproduct.c
  src/extpkg.c
  src/mcode.c
  src/senderout.c
  src/wizpkg.c
  src/gates.c
  src/gpu_debayer.c
  src/ipu_copy.c
  src/lens.c
  src/lenshome.c
  src/liveness.c
  src/logs.c
  src/mp4mux.c
  src/sanitize.c
  src/senslog.c
  src/senslogfmt.c
  src/settings.c
  src/status.c
  src/curverec.c
  src/font_hershey.c
  src/holds.c
  src/indication.c
  src/jobpost.c
  src/jobrun.c
  src/jobstream.c
  src/grblport.c
  src/events.c
  src/lease.c
  src/sheet.c
  src/lensfind.c
  src/wizlive.c
  src/super.c
  src/relcheck.c
  src/update.c
  src/slotcalc.c
  src/vpu_h264.c
  src/vpu_jpeg.c
  src/advisories.c
  src/button.c
  src/camkey.c
  src/setup.c
  src/recordhtml.c
  src/led.c
  src/session.c
  src/sha256.c
  src/sheetid.c
  src/sound.c
  src/stopsig.c
  src/tls.c
  src/tokens.c
  src/tray.c
  src/users.c
  src/wiz.c
  src/wizcalc.c
  src/wizdark.c
  ${UI_OUT}/ui_blob.c
  ${UI_OUT}/wizard_blob.c
  ${UI_OUT}/login_blob.c
  ${UI_OUT}/advisories_blob.c
)
target_include_directories(forgectrl PRIVATE src)
target_compile_options(forgectrl PRIVATE -Wall -Wextra -O2)
# dl: the GPU demosaic loads libEGL/libGLESv2 at runtime, so the build
# has no GL dependency and images without Mesa fall back to NEON.
# jansson: the setup record. gnutls: the panel's self-signed
# certificate (the HTTPS listener itself is libmicrohttpd's). crypt: the
# account's sha512-crypt hash, shared with the system's shadow file.
# microhttpd: the listeners' connection callback reads a connection's peer
# and descriptor itself.
target_link_libraries(forgectrl ulfius microhttpd jansson gnutls crypt jpeg z pthread m
                      ${CMAKE_DL_LIBS})

install(TARGETS forgectrl RUNTIME DESTINATION bin)

# Host unit test for the machine status reader: the camera privacy
# gate's lid read and machine_is_idle() fail closed (a missing device, a
# wrong one, fd exhaustion under a connection flood), the /status sys
# block's CPU and memory figures inside the handler's buffer, and the
# grbl and lens blocks. Built everywhere, installed nowhere; CI runs it
# after the build.
add_executable(status_test tests/status_test.c src/status.c src/lens.c src/lease.c src/tray.c)
target_compile_options(status_test PRIVATE -Wall -Wextra)
target_link_libraries(status_test m pthread)

# Host unit test for the dose-curve fitter. CI runs it after the build.
add_executable(curverec_fit_test tests/curverec_fit_test.c src/curverec.c src/jobrun.c src/jobstream.c
               src/settings.c src/fflog.c src/lease.c)
target_compile_options(curverec_fit_test PRIVATE -Wall -Wextra)
target_link_libraries(curverec_fit_test m pthread)

# The recorder's run on the job runner, against a mock controller on a
# local port and the test's own settings store: the lease and the job
# record while it waits, the floor and the curve overridden, the abort
# route and a posted job refused in its name, the stop before the ladder
# fired, and the keys restored; a restore write that fails, a marker that
# cannot be written, the elapsed time against a clock set ahead, and the
# reason served escaped. fopen and unlink are wrapped so the override's
# marker lands in the test's tree, not under /data; time is wrapped so
# the wall clock can jump.
add_executable(curverec_test tests/curverec_test.c src/curverec.c src/jobrun.c src/jobstream.c
               src/lease.c src/fflog.c)
target_compile_options(curverec_test PRIVATE -Wall -Wextra)
target_link_libraries(curverec_test -Wl,--wrap=fopen -Wl,--wrap=unlink -Wl,--wrap=time m pthread)

# Host unit test for the log-export sanitizer: every identifying class
# redacted, ordinary log text untouched, stable placeholders, idempotent.
# A sanitized bundle is what gets attached to public issue reports.
add_executable(sanitize_test tests/sanitize_test.c src/sanitize.c)
target_compile_options(sanitize_test PRIVATE -Wall -Wextra)
target_compile_definitions(sanitize_test PRIVATE TESTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests")

# Host unit test for the motion gate's enclosure read and the probe: the
# EV_SW word maps to the verdict and the operator's words, every way the
# read can fail lands on "open" (the gate then waits rather than move the
# gantry blind), and the probe's own checks and faults run over a stand-in
# accelerometer and sysfs tree on a fake clock. Includes liveness.c
# directly. CI runs it after the build.
add_executable(enclosure_wait_test tests/enclosure_wait_test.c)
target_compile_options(enclosure_wait_test PRIVATE -Wall -Wextra)

# Host unit test for the controller-mode supervisor: one lifecycle pass
# at a time against a fake sysfs tree, a fake clock and fakes of the
# process calls. Controller death as a signal, the homing runner ended
# before a respawn, the respawn's wait for the kernel, the enclosure
# check before every spawn, the probe's waits and skips, the stop lever
# reaching a probe, the safing write's retries, the broker failing
# closed, the engine's fail-tier restart. Includes super.c directly, and
# stopsig.c, whose fork is then the test's own.
add_executable(super_test tests/super_test.c src/lease.c)
target_compile_options(super_test PRIVATE -Wall -Wextra)
target_link_libraries(super_test pthread)

# Host unit test for the raw-frame front end: the 10-bit -> 8-bit
# narrowing the 8 MP (OV8856) capture path depends on, and the Bayer
# phase surviving it. CI runs it after the build.
add_executable(debayer_test tests/debayer_test.c src/debayer.c)
target_compile_options(debayer_test PRIVATE -Wall -Wextra)

# Host unit test for the capture frame-health ladder: a frame the queue
# flagged errored must never be demosaiced, a run of them must escalate to
# a stream restart and then stop being retried, and one usable frame must
# put the ladder back at the bottom. CI runs it after the build.
add_executable(camhealth_test tests/camhealth_test.c src/camhealth.c)
target_compile_options(camhealth_test PRIVATE -Wall -Wextra)

# Host unit test for a camera lamp write and its result: a write refused at
# the flush comes back as its error, a missing attribute as ENOENT. CI runs
# it after the build.
add_executable(camlamp_test tests/camlamp_test.c src/camlamp.c)
target_compile_options(camlamp_test PRIVATE -Wall -Wextra)

# Host unit test for the gate-settings table the cooling gates, their
# validators, the settings reply and the panel all read: the legal
# range, the recommended band, the off end, and the two JSON shapes.
# CI runs it after the build.
add_executable(cool_gate_test tests/cool_gate_test.c src/gates.c)
target_compile_options(cool_gate_test PRIVATE -Wall -Wextra)
target_link_libraries(cool_gate_test m)

# Host unit test for the PIC sampler's snapshot as every PIC reader takes
# it (src/picsnap.h): served only while current, else the attributes.
add_executable(picsnap_test tests/picsnap_test.c)
target_compile_options(picsnap_test PRIVATE -Wall -Wextra)

# Host unit test for the cooling engine, tick by tick: the air-assist
# offset, SENSOR, COLD, warm-up, the fan acknowledgment, the hang
# dead-man, the fail and pause tiers, extension holds, the verified fan
# writes, the intakes fitted, the gates moved past the loop and at their
# off ends, the phases' duties, and the TEC. Includes the
# engine source against a fake sysfs tree whose writes can be dropped or
# refused, and a fake clock; CI runs it after the build.
add_executable(cool_engine_test tests/cool_engine_test.c src/gates.c src/airflow.c src/accel.c src/coolfmt.c src/holds.c)
target_compile_options(cool_engine_test PRIVATE -Wall -Wextra)
target_link_libraries(cool_engine_test m pthread jansson)

# An extension package's holds as the engine reads them: what stands, what
# is dropped, what an unreadable file means, what of a package's words
# reaches the verdict.
add_executable(holds_test tests/holds_test.c src/holds.c)
target_compile_options(holds_test PRIVATE -Wall -Wextra)
target_link_libraries(holds_test jansson)

# The extension host's real hold files, read by the engine's real reader:
# the file names, the fields and their types, the monotonic stamp, the
# write period inside the reader's window, the holds directory literal, a
# silent host's files going stale, and the required-holds markers: their
# directory literal, install.h's against holds.h's, and a marker with no
# hold file holding alone. The claims on the Grbl sender share the wire:
# run.h's directory for them is the run directory's sender-out, and a
# claim the host's holdkeep writes there is taken up by senderout.c's own
# reader. clock_gettime is wrapped so that
# every clock but CLOCK_MONOTONIC reads far from it, and a stamp from
# another clock reads stale. Built from the host's own holdkeep.c
# when FORGEEXT_SRC names forgeext's src directory (build.yml checks that
# repository out beside this one); a FORGEEXT_SRC without it is a mistake
# and stops the configure, and a configure without FORGEEXT_SRC says that
# it leaves the test out.
if(FORGEEXT_SRC)
  get_filename_component(FORGEEXT_SRC "${FORGEEXT_SRC}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
  if(NOT EXISTS "${FORGEEXT_SRC}/holdkeep.c")
    message(FATAL_ERROR "FORGEEXT_SRC=${FORGEEXT_SRC} holds no holdkeep.c")
  endif()
  add_executable(holds_wire_test tests/holds_wire_test.c src/holds.c src/senderout.c src/lease.c src/fflog.c
                 "${FORGEEXT_SRC}/holdkeep.c")
  target_include_directories(holds_wire_test PRIVATE "${FORGEEXT_SRC}")
  target_compile_options(holds_wire_test PRIVATE -Wall -Wextra)
  target_compile_definitions(holds_wire_test PRIVATE SENDEROUT_NO_THREAD=1)
  target_link_libraries(holds_wire_test -Wl,--wrap=clock_gettime jansson pthread)
else()
  message(STATUS "holds_wire_test is left out: -DFORGEEXT_SRC=<forgeext checkout>/src builds it, as build.yml does")
endif()

# Host unit test for the per-fan airflow gate: grace, the three-tick
# debounce, the latch, off by value, and the tach conversions. CI runs
# it after the build.
add_executable(airflow_test tests/airflow_test.c src/airflow.c)
target_compile_options(airflow_test PRIVATE -Wall -Wextra)
target_link_libraries(airflow_test m)

# Host unit test for the crash watch: the tier logic (the alert raised
# once and released by the quiet count, the abort latched for the
# session, axis bits without IA as noise, the session reset, the axis
# names), and the head accelerometer's bus handle between the engine and
# the setup checks. Includes accel.c over a fake bus that carries a model
# of the part. CI runs it after the build.
add_executable(accel_test tests/accel_test.c)
target_compile_options(accel_test PRIVATE -Wall -Wextra)
target_link_libraries(accel_test pthread)

# Host unit test for the lens hall-edge reference: the failures that
# gate a controller spawn (no head, a sensor stuck either way) cannot be
# staged on working hardware, so the head's sysfs is a scratch tree here
# and each fault is a file layout. CI runs it after the build.
add_executable(lenshome_test tests/lenshome_test.c src/lenshome.c src/fflog.c)
target_compile_options(lenshome_test PRIVATE -Wall -Wextra)

# Host unit test for the /cool/status document: the widest legal
# rendering of every fragment fits the buffer the engine uses, the
# widest document fits COOL_STATUS_JSON_MAX and parses, and an oversize
# value set is refused rather than served cut off.
add_executable(coolfmt_test tests/coolfmt_test.c src/coolfmt.c)
target_compile_options(coolfmt_test PRIVATE -Wall -Wextra)
target_link_libraries(coolfmt_test m jansson)

# Host unit test for the coolant flow watch: its arithmetic, and the watch on
# a model of the flow board (the hold, the falls, the yields, the setting).
add_executable(flowwatch_test tests/flowwatch_test.c src/flowwatch.c src/flowcalc.c)
target_compile_options(flowwatch_test PRIVATE -Wall -Wextra)
target_link_libraries(flowwatch_test m)
add_executable(slotcalc_test tests/slotcalc_test.c src/slotcalc.c)
target_compile_options(slotcalc_test PRIVATE -Wall -Wextra)

# Host unit test for the button's light (led.c against plain files under the
# test hook GF_LED_ROOT): the light for the inputs, each light as written,
# and a light written on a change alone.
add_executable(led_test tests/led_test.c src/led.c)
target_compile_options(led_test PRIVATE -Wall -Wextra)
target_link_libraries(led_test pthread)
# The running controller's indication (indication.c with the real state-file
# reader over a run directory of the test's own): the vocabulary, the GRBL
# controller's member, a file without it or past its age, the cloud
# client's report, no controller.
add_executable(indication_test tests/indication_test.c src/indication.c src/jobstream.c src/fflog.c)
target_compile_options(indication_test PRIVATE -Wall -Wextra)
target_link_libraries(indication_test pthread m)
# The sound player: its decision tick by tick on the test's clock (each
# rule, their priority, the repeats, the busy retry, the volume, the
# button's silence), the sounds against the reference, and the device a
# regular file.
add_executable(sound_test tests/sound_test.c src/sound.c src/settings.c src/fflog.c)
target_compile_options(sound_test PRIVATE -Wall -Wextra)
target_link_libraries(sound_test pthread m)
# The player's writes to the stand-in device go through the test's model of
# the kernel device's answers.
target_link_options(sound_test PRIVATE -Wl,--wrap=write)
# The button's ten-second hold on the clock, and its wait thread joined by
# one caller alone (a fake clock, a fake switch device).
add_executable(button_test tests/button_test.c)
target_compile_options(button_test PRIVATE -Wall -Wextra)
target_link_libraries(button_test pthread)
# The log emitter's send: on the socket it holds, under the lock a reconnect
# closes that socket under.
add_executable(fflog_test tests/fflog_test.c)
target_compile_options(fflog_test PRIVATE -Wall -Wextra)
target_link_libraries(fflog_test pthread)
# The daemon's termination wait: a SIGTERM handled on another thread ends it.
add_executable(stopsig_test tests/stopsig_test.c src/stopsig.c)
target_compile_options(stopsig_test PRIVATE -Wall -Wextra)
target_link_libraries(stopsig_test pthread)
add_executable(flowrun_test tests/flowrun_test.c src/flowwatch.c src/flowcalc.c)
target_compile_options(flowrun_test PRIVATE -Wall -Wextra)
target_link_libraries(flowrun_test m pthread)

# Host unit test for the sensors logger's records: the formatters write
# exactly tests/senslog_records.txt, the file the bundle reader's own test
# parses (tools/senslog_read.py); the widest records fit one log datagram;
# the job summary, the flight recorder's window, the beat's cadence and
# the clock step. The logger itself (senslog.c by inclusion): the dump a
# stop writes, and a switch device that could not be read.
add_executable(senslog_test tests/senslog_test.c src/senslogfmt.c)
target_compile_options(senslog_test PRIVATE -Wall -Wextra)
target_compile_definitions(senslog_test PRIVATE TESTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests")
target_link_libraries(senslog_test m pthread)


# Host unit test for the fragmented-MP4 muxer behind /cam/h264: the init
# segment's box tree and avcC must match the fed SPS/PPS, fragments must
# carry the right sizes, offsets and sample flags, and the Annex B
# reframing must drop parameter sets and length-prefix the rest. CI runs
# it after the build.
add_executable(mp4mux_test tests/mp4mux_test.c src/mp4mux.c)
target_compile_options(mp4mux_test PRIVATE -Wall -Wextra)

# Host unit test for the digest primitives behind the sheet id, the
# advisory hashes, and the session comparison: FIPS 180-4 and RFC 4231
# vectors, and the constant-time compare. CI runs it after the build.
add_executable(sha256_test tests/sha256_test.c src/sha256.c)
target_compile_options(sha256_test PRIVATE -Wall -Wextra)

# Host unit tests for the logging tree, in a scratch tree: logs_test the
# paths (the machine's while their variables are unset), the validators,
# configured against effective levels with the reboot that applies them,
# and the tail; logs_export_test the sanitized export, the panel token,
# the camera key and the addresses gone from it. CI runs both after the
# build.
set(LOGS_TEST_SRC src/logs.c src/auth.c src/camkey.c src/extpkg.c src/lease.c
    src/sanitize.c src/settings.c src/tokens.c src/sha256.c src/peer.c src/fflog.c src/stopsig.c)
add_executable(logs_test tests/logs_test.c ${LOGS_TEST_SRC})
target_compile_options(logs_test PRIVATE -Wall -Wextra)
target_link_libraries(logs_test ulfius jansson z pthread)
add_executable(logs_export_test tests/logs_export_test.c ${LOGS_TEST_SRC})
target_compile_options(logs_export_test PRIVATE -Wall -Wextra)
target_link_libraries(logs_export_test ulfius jansson z pthread)

# Host unit test for the sheet id: a fixed salt yields the ids an
# independent HMAC/base32 implementation yields, and the id never
# carries the serial. CI runs it after the build.
add_executable(sheetid_test tests/sheetid_test.c src/sheetid.c src/sha256.c
               src/fflog.c)
target_compile_options(sheetid_test PRIVATE -Wall -Wextra)
target_link_libraries(sheetid_test pthread)

# Host unit test for the setup record and the gate: consent,
# the account, the required table and its versions, engine flags, the
# override file, a damaged record, and the status document. CI runs it
# after the build.
add_executable(setup_test tests/setup_test.c src/setup.c
               src/advisories.c src/sha256.c src/sheetid.c src/fflog.c
               ${UI_OUT}/advisories_blob.c)
target_compile_options(setup_test PRIVATE -Wall -Wextra)
target_link_libraries(setup_test jansson pthread)

# The record as a printable page: every value escaped, the steps in
# catalog order with the sentence, the settings written, and the
# numbers, the flags, and nothing the record does not hold. CI runs it
# after the build.
add_executable(recordhtml_test tests/recordhtml_test.c src/recordhtml.c)
target_compile_options(recordhtml_test PRIVATE -Wall -Wextra)
target_link_libraries(recordhtml_test jansson)

# Host unit test for the account and the sessions: the name and
# password rules, create and verify with a real sha512-crypt hash, the
# reset marker, the session store, cookie parsing, and the per-address
# login throttle. CI runs it after the build.
add_executable(users_test tests/users_test.c src/users.c src/session.c
               src/sha256.c src/fflog.c)
# The account record in fault, the names the image's own accounts and
# groups hold, the replay one run at a time and run by the reset, a
# password over the longest refused before its hash; the sessions'
# monotonic stamps and their login address; the global login budget.
target_compile_options(users_test PRIVATE -Wall -Wextra)
target_link_libraries(users_test crypt pthread)

# Host unit test for the camera key: made once, loaded back, constant-time
# checked, rotated. CI runs it after the build.
add_executable(camkey_test tests/camkey_test.c src/camkey.c src/sha256.c
               src/fflog.c)
target_compile_options(camkey_test PRIVATE -Wall -Wextra)
target_link_libraries(camkey_test pthread)

# The cooling diagnostic's calibration window (diag.c, included whole): a count
# that is no temperature is no sample.
add_executable(diag_test tests/diag_test.c)
target_compile_options(diag_test PRIVATE -Wall -Wextra)
target_link_libraries(diag_test m pthread)

add_executable(wizcalc_test tests/wizcalc_test.c src/wizcalc.c)
target_compile_options(wizcalc_test PRIVATE -Wall -Wextra)
target_link_libraries(wizcalc_test m)

# The live session's exit (wizlive.c by inclusion): the engine settled, the
# G92 cleared, the controller stopped, the lens rehomed only with no
# controller and the engine idle, else the marker cleared; the posture and
# the controller handed back.
add_executable(wizlive_test tests/wizlive_test.c src/lens.c src/sheet.c src/font_hershey.c)
target_compile_options(wizlive_test PRIVATE -Wall -Wextra)
target_link_libraries(wizlive_test m jansson)

# The setup sheet: the text, every card inside its box, the programs,
# the SVG.
add_executable(sheet_test tests/sheet_test.c src/sheet.c src/font_hershey.c)
target_compile_options(sheet_test PRIVATE -Wall -Wextra)
target_link_libraries(sheet_test m)

# The lens frame: the window read as the controller reads it, the reach
# inside the controller's Z envelope, the ladder inside the reach.
add_executable(lens_test tests/lens_test.c src/lens.c)
target_compile_options(lens_test PRIVATE -Wall -Wextra)
target_link_libraries(lens_test m)

# The crumb tray's mode as the daemon reads it: the controller's marker,
# the offset on the controller's grid, a change of it refused while the
# tray is out, and the setup cards refused while it is out.
add_executable(tray_test tests/tray_test.c src/tray.c)
target_compile_options(tray_test PRIVATE -Wall -Wextra)
target_link_libraries(tray_test m)

# The daemon's client of the controller port against a mock port on a
# Unix socket: the two operation sets, one kept connection, a controller
# restart, a port that never answers (hence the short wait).
add_executable(grblport_test tests/grblport_test.c src/grblport.c)
target_compile_options(grblport_test PRIVATE -Wall -Wextra)
target_compile_definitions(grblport_test PRIVATE GRBLPORT_REPLY_TIMEOUT_MS=300)
target_link_libraries(grblport_test pthread m)

# The job runner and the daemon's own sender under it, against a mock
# controller on a local port: the lease as a sender on every way in and
# out, a posted program's check, its M2, and its abort; the sender's
# errors, witnesses, pacing and abort, and its check of the state file.
# The read of the runner's stop is held to 0.3 s (the product's 1.0 s):
# the cases that publish the stop late publish it 0.1 s after the reset.
add_executable(jobrun_test tests/jobrun_test.c src/jobrun.c src/jobstream.c src/lease.c src/fflog.c)
target_compile_options(jobrun_test PRIVATE -Wall -Wextra)
target_compile_definitions(jobrun_test PRIVATE JOBRUN_STOP_SEEN_S=0.3)
target_link_libraries(jobrun_test -Wl,--wrap=write -Wl,--wrap=pthread_mutex_unlock pthread m)

# POST /job's multipart reader on a ulfius instance of its own, fed raw
# bodies: the form parts reach the runner's start byte for byte, and a
# missing name, a $ line and a malformed boundary are refused with
# nothing started or staged. The guards are stubs; the start is wrapped.
add_executable(jobpost_test tests/jobpost_test.c src/jobpost.c src/jobrun.c src/jobstream.c
               src/lease.c src/fflog.c)
target_compile_options(jobpost_test PRIVATE -Wall -Wextra)
target_link_libraries(jobpost_test -Wl,--wrap=jobrun_program_start_as -Wl,--wrap=jobrun_program_abort
                      -Wl,--wrap=jobrun_program_abort_of -Wl,--wrap=clock_gettime ulfius pthread m)

# The scoped-token store: the closed capability list, the judgment, the
# hash-only file, the deferred last-used write, revoke, and a damaged store.
add_executable(tokens_test tests/tokens_test.c src/tokens.c src/sha256.c src/fflog.c)
target_compile_options(tokens_test PRIVATE -Wall -Wextra)
target_link_libraries(tokens_test pthread)

# The guards' judgment of a scoped token: auth.c with the real token store
# and real ulfius requests; the account, the sessions, the camera key, and
# the settings are the test's stubs. With it, the loopback peer check:
# 127/8, ::1 and the v4-mapped 127 a dual-stack listener reports pass; a
# LAN address in either family, a link-local, ffff and 127 without the
# mapped prefix, another family and a truncated sockaddr fail closed.
add_executable(auth_scoped_test tests/auth_scoped_test.c src/auth.c src/tokens.c src/sha256.c
               src/peer.c src/fflog.c)
target_compile_options(auth_scoped_test PRIVATE -Wall -Wextra)
target_link_libraries(auth_scoped_test ulfius pthread)

# The table of built-in extensions over a real settings file: the cloud
# entry, its refusals while it is off, the sweep when it goes off, and the
# list.
add_executable(builtin_test tests/builtin_test.c src/builtin.c src/settings.c src/fflog.c)
target_compile_options(builtin_test PRIVATE -Wall -Wextra)
target_link_libraries(builtin_test pthread)

# The data directory opened for search when extensions are turned on: the
# search bit added, nothing taken away, nothing made.
add_executable(settings_dir_test tests/settings_dir_test.c src/settings.c src/fflog.c)
target_compile_options(settings_dir_test PRIVATE -Wall -Wextra)
target_link_libraries(settings_dir_test pthread)

# The product gate on the firmware paths: firmware only, by signature class.
add_executable(fwproduct_test tests/fwproduct_test.c src/fwproduct.c)
target_compile_options(fwproduct_test PRIVATE -Wall -Wextra)

# The operator's door to extension packages: the extension host's command
# line run as an argument vector, a closed list of actions, a package id in
# the form of one, the host's refusal passed on in its words; the install
# bound to the archive shown, and two sessions' install over the panel's
# consent (btnres.c).
add_executable(extpkg_test tests/extpkg_test.c src/extpkg.c src/sha256.c src/stopsig.c src/btnres.c)

# The M-code relay's answer line: what the GRBL controller is told, from
# the host's answer or its refusal, held to the port's form.
add_executable(mcode_test tests/mcode_test.c src/mcode.c src/extpkg.c src/grblport.c src/sha256.c src/fflog.c
               src/stopsig.c)
target_compile_options(mcode_test PRIVATE -Wall -Wextra)
target_link_libraries(mcode_test -Wl,--wrap=grblport_request -Wl,--wrap=extpkg_mcode_table
                      -Wl,--wrap=extpkg_mcode_json jansson pthread)

# An extension that keeps the Grbl sender out: the claim, its refusals,
# its ends (the package's, the operator's, a stale keeper's), and the
# controller brought back in line, and the job runner's keep for a run,
# over a scripted port and the real lease.
add_executable(senderout_test tests/senderout_test.c src/senderout.c src/lease.c src/fflog.c)
target_compile_options(senderout_test PRIVATE -Wall -Wextra)
target_compile_definitions(senderout_test PRIVATE SENDEROUT_NO_THREAD=1 SENDEROUT_GRACE_S=0.3
                           SENDEROUT_FRESH_S=0.3 SENDEROUT_REPUSH_S=0.3
                           SENDEROUT_RUNNER_WAIT_S=0.3 SENDEROUT_RUNNER_STEP_S=0.05)
target_link_libraries(senderout_test jansson pthread)

# A package's check on the Setup page: each step held to its form, and a
# check run end to end on stand-ins for the runner and the host.
add_executable(wizpkg_test tests/wizpkg_test.c src/wizpkg.c src/extpkg.c src/sha256.c src/fflog.c
               src/stopsig.c src/btnres.c)
target_compile_options(wizpkg_test PRIVATE -Wall -Wextra)
target_compile_definitions(wizpkg_test PRIVATE WIZPKG_READY_WAIT_S=1.0)
target_link_libraries(wizpkg_test jansson pthread)
target_compile_options(extpkg_test PRIVATE -Wall -Wextra)
target_link_libraries(extpkg_test jansson pthread)

# The machine lease: one holder and its refusal, one owner under a holder,
# the sender kind beside a connected client, the /status document, and
# sixteen threads asking at once.
add_executable(lease_test tests/lease_test.c src/lease.c)
target_compile_options(lease_test PRIVATE -Wall -Wextra)
target_link_libraries(lease_test pthread)

# The event stream: the cap, the edge detector's table, and the stream
# end to end over a scripted state (a slow reader, the idle sampler, the
# shutdown). clock_gettime is wrapped so a case can put the wall clock an
# hour behind under a stream's keep-alive wait.
add_executable(events_test tests/events_test.c src/events.c src/fflog.c)
target_compile_options(events_test PRIVATE -Wall -Wextra)
target_link_libraries(events_test -Wl,--wrap=clock_gettime pthread jansson m)

# Host unit test for the certificate: made once, loaded back, the
# fingerprint stable across a reload, the names on it. CI runs it after
# the build.
add_executable(tls_test tests/tls_test.c src/tls.c src/fflog.c)
target_compile_options(tls_test PRIVATE -Wall -Wextra)
target_link_libraries(tls_test gnutls pthread)

# The published-release check against a scripted releases API: the
# release, its notes and its file are read from the API's answer, and the
# file's own URL (the one GitHub counts as a download) is never requested;
# with the version order the alert is raised by.
add_executable(relcheck_test tests/relcheck_test.c src/relcheck.c)
target_compile_options(relcheck_test PRIVATE -Wall -Wextra)
target_link_libraries(relcheck_test jansson)

# Emitter half of the host end-to-end logging check (tests/fflog_e2e.sh
# drives it against a private rsyslogd; build.yml runs it).
add_executable(fflog_e2e_test tests/fflog_e2e_test.c src/fflog.c)
target_compile_options(fflog_e2e_test PRIVATE -Wall -Wextra)
target_link_libraries(fflog_e2e_test pthread)

# Every *_test target is a ctest case, so `ctest --test-dir build` runs
# the set locally, from the repository root as build.yml runs each one.
# CI keeps one step per test, because the forgefirm coverage lint reads
# those steps to see which host tests CI runs, and the configure reads
# them as the lint counts a step: a comment is not read, and a step under
# an if: other than true, or with a continue-on-error: other than false,
# on the step or on its job, runs nothing. A *_test target stops the
# configure here unless a step that counts has ./build/<name> as its whole
# run: line, with nothing after the name (no || true, | tee or &).
# fflog_e2e_test is the emitter half of tests/fflog_e2e.sh, which is the
# test and the step: its run: line starts with the script, after sudo and
# sh when given, and holds no | or &. The lint counts a test only on a
# line of run text whose failure ends the step (forgefirm's
# workflow_runs); the configure counts these two forms alone. The
# loop sees only the targets declared above it, so this block stays last:
# an add_executable() after it stops the configure.
enable_testing()

# The run: lines of the steps in a workflow that run on every run and fail
# it when they fail, read by indentation as forgefirm's
# forgetest/manifest.py reads a workflow: a step is a list item whose first
# key is a step key, its keys are the lines at that key's column, and a
# job's own keys are the lines at the first column under the job's name.
function(ci_counted_runs file out)
  file(READ "${file}" text)
  # What a CMake list reads as a separator or a bracket is replaced before
  # the text is split into its lines; no run: line the loop matches has one.
  string(REPLACE "\\" "/" text "${text}")
  string(REPLACE "[" "(" text "${text}")
  string(REPLACE "]" ")" text "${text}")
  string(REPLACE ";" "," text "${text}")
  string(REPLACE "\r" "" text "${text}")
  string(REPLACE "\n" ";" lines "${text}")
  set(in_jobs FALSE)
  set(job -1)
  set(job_at "")
  set(key_at "")
  set(dash "")
  set(key_col 0)
  set(run "")
  set(cond FALSE)
  set(step_job -1)
  set(cond_jobs "")
  set(step_runs "")
  set(step_jobs "")
  foreach(line IN LISTS lines)
    if(line MATCHES "^[ \t]*#")
      continue()
    endif()
    string(REGEX REPLACE "[ \t]+#.*$" "" line "${line}")
    if(NOT line MATCHES "[^ \t]")
      continue()
    endif()
    string(REGEX MATCH "^ +" lead "${line}")
    string(LENGTH "${lead}" ind)
    set(in_step FALSE)
    if(NOT dash STREQUAL "" AND ind GREATER dash)
      set(in_step TRUE)
    else()
      # The line ends the step before it.
      if(NOT dash STREQUAL "" AND NOT cond AND NOT run STREQUAL "")
        list(APPEND step_runs "${run}")
        list(APPEND step_jobs ${step_job})
      endif()
      set(dash "")
      if(line MATCHES "^( *)-( +)(name|uses|run|id|if|with|env|working-directory|shell|continue-on-error|timeout-minutes)[ \t]*:")
        # A step begins. Its dash reads as a space, so its first key is at
        # the column of the others.
        string(LENGTH "${CMAKE_MATCH_1}" dash)
        string(LENGTH "${CMAKE_MATCH_2}" gap)
        math(EXPR key_col "${dash} + 1 + ${gap}")
        string(REGEX REPLACE "^( *)-" "\\1 " line "${line}")
        set(ind ${key_col})
        set(run "")
        set(cond FALSE)
        set(step_job ${job})
        set(in_step TRUE)
      endif()
    endif()
    if(NOT line MATCHES "^ *[\"']?([A-Za-z0-9_-]+)[\"']?[ \t]*:(.*)$")
      continue()
    endif()
    set(key "${CMAKE_MATCH_1}")
    string(STRIP "${CMAKE_MATCH_2}" val)
    if(val MATCHES "^\"(.*)\"$")
      set(val "${CMAKE_MATCH_1}")
    elseif(val MATCHES "^'(.*)'$")
      set(val "${CMAKE_MATCH_1}")
    endif()
    string(TOLOWER "${val}" low)
    set(condition FALSE)
    if((key STREQUAL "if" AND NOT low STREQUAL "true") OR
       (key STREQUAL "continue-on-error" AND NOT low STREQUAL "false"))
      set(condition TRUE)
    endif()
    if(in_step)
      if(ind EQUAL key_col)
        if(key STREQUAL "run")
          set(run "${val}")
        elseif(condition)
          set(cond TRUE)
        endif()
      endif()
    elseif(ind EQUAL 0)
      set(in_jobs FALSE)
      if(key STREQUAL "jobs")
        set(in_jobs TRUE)
      endif()
      set(job_at "")
      set(key_at "")
    elseif(in_jobs AND (job_at STREQUAL "" OR ind EQUAL job_at))
      # A job begins.
      set(job_at ${ind})
      set(key_at "")
      math(EXPR job "${job} + 1")
    elseif(in_jobs AND ind GREATER job_at AND (key_at STREQUAL "" OR ind EQUAL key_at))
      # A key of the job itself, before its steps or after them.
      set(key_at ${ind})
      if(condition)
        list(APPEND cond_jobs ${job})
      endif()
    endif()
  endforeach()
  if(NOT dash STREQUAL "" AND NOT cond AND NOT run STREQUAL "")
    list(APPEND step_runs "${run}")
    list(APPEND step_jobs ${step_job})
  endif()
  set(runs "")
  list(LENGTH step_runs n)
  if(n GREATER 0)
    math(EXPR last "${n} - 1")
    foreach(i RANGE ${last})
      list(GET step_jobs ${i} j)
      list(FIND cond_jobs "${j}" at)
      if(at EQUAL -1)
        list(GET step_runs ${i} r)
        list(APPEND runs "${r}")
      endif()
    endforeach()
  endif()
  set(${out} "${runs}" PARENT_SCOPE)
endfunction()

ci_counted_runs(${CMAKE_CURRENT_SOURCE_DIR}/.github/workflows/build.yml CI_RUNS)
get_directory_property(ALL_TARGETS BUILDSYSTEM_TARGETS)
foreach(t ${ALL_TARGETS})
  if(NOT t MATCHES "_test$")
    continue()
  endif()
  if(t STREQUAL "fflog_e2e_test")
    set(want "a run: line that starts with tests/fflog_e2e.sh, after sudo and sh when given, and holds no | or &")
    set(step "^(sudo[ \t]+)?(sh[ \t]+)?tests/fflog_e2e\\.sh([ \t]|$)")
  else()
    # In the build directory: what a test writes stays out of the source
    # tree; the two that read the golden records take its path (TESTS_DIR).
    add_test(NAME ${t} COMMAND ${t} WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
    set(want "./build/${t} as its whole run: line")
    set(step "^\\./build/${t}$")
  endif()
  set(ran FALSE)
  foreach(r IN LISTS CI_RUNS)
    # A | or an & can hide the test's exit status: || true, | tee, a job in
    # the background.
    if(r MATCHES "${step}" AND NOT r MATCHES "[|&]")
      set(ran TRUE)
    endif()
  endforeach()
  if(NOT ran)
    message(FATAL_ERROR "${t} has no step that runs it in .github/workflows/build.yml: "
                        "no step has ${want}, with no if: other than true and no "
                        "continue-on-error: other than false on the step or its job")
  endif()
endforeach()

# A target declared below this point would be built and never checked.
function(add_executable name)
  message(FATAL_ERROR "add_executable(${name}) comes after the ctest block, the last in CMakeLists.txt: "
                      "declare it above that block")
endfunction()
