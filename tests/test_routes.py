#!/usr/bin/env python3
# Copyright 2026 514 LLC d/b/a OpenGlow
# Written by Scott Wiederhold
# SPDX-License-Identifier: MIT
"""Host test: the daemon's route table, read from its sources.

Every API path the panel's scripts call is a route main.c registers;
every row of main.c's routes[] carries its capability column, NULL or
a capability the closed list in tokens.c resolves; serve_page sends
PAGE_POLICY, the header that lets no frame navigate anywhere; and the
dev-server mock serves the daemon's page, its policy and its panel's
files, because the frame-isolation harness renders the mock's page;
main.c's two lists of environment variables, the overrides and the
test hooks, the ones the daemon's start notice names, are held to
every read in the sources (a test hook is read only through the gate,
ff_test_hook in testhook.h, and no getenv reads one); the 409
body the panel sends a refused diagnostic start once more on is the
body cb_diag_start sends for the cooling engine's refusal, in the mock
the walk plays the panel against too; and every child the daemon makes
is forked by stopsig_fork (stopsig.c), which holds the stop signals
across the fork: no other file in src/ calls fork.

Run: python3 -B -m unittest -v tests/test_routes.py
"""
import importlib.util
import os
import re
import unittest

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
ROW = re.compile(r'\{\s*"(GET|POST)",\s*"([^"]+)",\s*\w+,\s*[^,{}]+,\s*[01],\s*(NULL|"[^"]*")\s*\}')
ENV_NAME = r'"((?:GF|GFCOOL|FORGECTRL|FFLOG)_[A-Z0-9_]+)"'
# a read is getenv or secure_getenv, with or without a space before the
# parenthesis: every spelling the compiler takes is one the scan takes
ENV_READ = re.compile(r'\b(?:(?:secure_)?getenv|env_or|url_from_env)\s*\(\s*' + ENV_NAME)
ENV_TABLE_ROW = re.compile(r'\{\s*' + ENV_NAME)
ENV_INDIRECT = re.compile(r'\b(?:secure_)?getenv\s*\(\s*(?!")([^)]+)\)')
HOOK_READ = re.compile(r'\bff_test_hook\s*\(\s*' + ENV_NAME)
HOOK_INDIRECT = re.compile(r'\bff_test_hook\s*\(\s*(?!")([^)]+)\)')
# a comment, or a string or character literal: what is not code
NOT_CODE = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', re.S)
# a call of fork or vfork, with or without a space before the parenthesis
FORK_CALL = re.compile(r'(?<![A-Za-z0-9_])v?fork\s*\(')


def read(rel):
    with open(os.path.join(ROOT, rel), encoding='utf-8') as f:
        return f.read()


def routes():
    """The routes[] rows of main.c as (method, path, cap or None), and how
    many rows the table opens, parsed or not."""
    table = re.search(r'struct route routes\[\] = \{(.*?)\n    \};', read('src/main.c'), re.S).group(1)
    rows = [(m, p, None if c == 'NULL' else c.strip('"')) for m, p, c in ROW.findall(table)]
    return rows, len(re.findall(r'\{\s*"(?:GET|POST)"', table))


def closed_caps():
    """The capabilities a scoped token can hold (CAPS in tokens.c)."""
    return set(re.findall(r'"([^"]+)"', re.search(r'CAPS\[\] = \{(.*?)\};', read('src/tokens.c'), re.S).group(1)))


def host_only():
    """The capability of a route the extension host alone reaches
    (TOKENS_HOST_ONLY in tokens.h): in no closed list."""
    return re.search(r'#define TOKENS_HOST_ONLY "([^"]+)"', read('src/tokens.h')).group(1)


def resolves(cap, closed):
    """Whether the guards can judge a route's capability (auth.c): one of
    the list, "camera" for the camera the request names, a prefix.any, or
    the host's own, which no operator's token holds."""
    if cap == host_only():
        return cap not in closed
    if cap == 'camera':
        return {'camera.lid', 'camera.head'} <= closed
    if cap.endswith('.any'):
        return any(c.startswith(cap[:-3]) for c in closed)
    return cap in closed


def devserver():
    """tools/devserver.py, loaded: the page the dev server and the
    frame-isolation harness serve."""
    spec = importlib.util.spec_from_file_location('devserver', os.path.join(ROOT, 'tools', 'devserver.py'))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def panel_routes():
    """The API paths the panel's scripts call (a quoted literal starting
    with a slash, at a fetch/fx/startJob call or as a stream source)."""
    paths = set()
    for name in os.listdir(os.path.join(ROOT, 'src', 'ui')):
        if name.endswith('.js'):
            js = read(os.path.join('src', 'ui', name))
            paths.update(re.findall(r"(?:fetch|fx|startJob)\('(/[^'?]*)", js))
            paths.update(re.findall(r"src = '(/[^'?]*)", js))
    return sorted(p for p in paths if p != '/' and not p.endswith('/'))


def panel_retry_text():
    """The 409 body the panel's startDiag (src/ui/panel.js) sends the
    start once more on, a second later."""
    body = re.search(r'function startDiag\(.*?\n\}', read(os.path.join('src', 'ui', 'panel.js')), re.S).group(0)
    return re.search(r"r\.status === 409 && x === '([^']*)'", body).group(1)


def daemon_refusal_text():
    """The body cb_diag_start (src/main.c) sends for diag_start's -2, the
    cooling engine's refusal."""
    body = re.search(r'static int cb_diag_start\(.*?\n\}', read('src/main.c'), re.S).group(0)
    return re.search(r'case -2:\s*return reply_error\(res, 409, "([^"]*)"\)', body).group(1)


def mock_refusal_text():
    """The body the dev server's mock (tools/devserver.py) sends for the
    engine's refusal it is told to play (diag_engine_busy), which the
    walk's diagnostic cases use."""
    src = read(os.path.join('tools', 'devserver.py'))
    block = src[src.index("if path.startswith('/diag/') and path != '/diag/abort':"):]
    return re.search(r"if self\.diag_engine_busy:\s*self\.diag_engine_busy -= 1\s*return T\(409, '([^']*)'\)",
                     block).group(1)


def env_reads():
    """Every environment variable src/ reads: getenv("X") or
    secure_getenv("X"), the env_or and url_from_env wrappers, and the
    GFCOOL_* rows of cool.c's tunables;
    every test hook read through the gate, ff_test_hook("X"); and every
    getenv or gate call that does not name its variable, which must be
    one of those wrappers, that table's loop, the gate's own code, or
    the start notice's own loops."""
    names, hooks, indirect, gate_indirect = set(), set(), set(), set()
    for name in sorted(os.listdir(os.path.join(ROOT, 'src'))):
        if name.endswith(('.c', '.h')):
            src = read(os.path.join('src', name))
            names.update(ENV_READ.findall(src))
            hooks.update(HOOK_READ.findall(src))
            if name == 'cool.c':
                names.update(ENV_TABLE_ROW.findall(src))
            indirect.update('%s:%s' % (name, m.strip()) for m in ENV_INDIRECT.findall(src))
            gate_indirect.update('%s:%s' % (name, m.strip()) for m in HOOK_INDIRECT.findall(src))
    return names, hooks, indirect, gate_indirect


def fork_calls():
    """How many times each file of src/ calls fork or vfork, its comments
    and literals left out."""
    calls = {}
    for name in sorted(os.listdir(os.path.join(ROOT, 'src'))):
        if name.endswith(('.c', '.h')):
            n = len(FORK_CALL.findall(NOT_CODE.sub(' ', read(os.path.join('src', name)))))
            if n:
                calls[name] = n
    return calls


def inherited_closes():
    """Each function of src/ that closes a child's inherited descriptors
    with the shared helper (stopsig.c), as file:function, with whether its
    ceiling is read by stopsig_fd_ceiling() before its fork and the close
    comes after the fork and before the child's exec."""
    found = {}
    for name in sorted(os.listdir(os.path.join(ROOT, 'src'))):
        if not name.endswith('.c') or name == 'stopsig.c':
            continue
        src = NOT_CODE.sub(' ', read(os.path.join('src', name)))
        for m in re.finditer(r'^(?:static\s+)?[\w\s\*]+?\b(\w+)\([^;{]*\)\s*\{(.*?)^\}', src, re.S | re.M):
            body = m.group(2)
            close = re.search(r'\bstopsig_close_inherited\((\w+)\)', body)
            if not close:
                continue
            fork = body.find('stopsig_fork()')
            ceil = re.search(r'\b' + close.group(1) + r'\s*=\s*stopsig_fd_ceiling\(\)', body)
            ex = re.search(r'\bexec\w*\(', body[close.end():])
            found['%s:%s' % (name, m.group(1))] = bool(
                ceil and 0 <= ceil.start() < fork < close.start() and ex)
    return found


class RouteTest(unittest.TestCase):
    def test_every_panel_route_is_registered(self):
        registered = {p for _, p, _ in routes()[0]}
        called = panel_routes()
        self.assertGreater(len(called), 10, 'panel routes parsed')
        self.assertEqual([p for p in called if p not in registered], [])

    def test_every_route_has_its_capability(self):
        rows, opened = routes()
        self.assertGreater(len(rows), 50, 'routes parsed')
        self.assertEqual(len(rows), opened, 'a routes[] row without its capability column')
        closed = closed_caps()
        self.assertEqual(['%s %s: %s' % r for r in rows if r[2] is not None and not resolves(r[2], closed)], [])

    def test_every_page_sends_the_page_policy(self):
        src = read('src/main.c')
        self.assertRegex(src, r'#define PAGE_POLICY "[^"]+"')
        body = re.search(r'static int serve_page\(.*?\n\}', src, re.S).group(0)
        self.assertIn('"Content-Security-Policy", PAGE_POLICY', body)

    def test_the_mock_serves_the_daemons_page(self):
        ds = devserver()
        policy = re.search(r'#define PAGE_POLICY "([^"]*)"', read('src/main.c')).group(1)
        index = re.search(r'PAGE STREQUAL "index"\)\s*set\(CSS_FILES ([^)]*)\)\s*set\(JS_FILES ([^)]*)\)',
                          read('src/ui/embed.cmake'))
        self.assertEqual(ds.PAGE_HEADERS['Content-Security-Policy'], policy)
        self.assertEqual((ds.CSS_FILES, ds.JS_FILES), (tuple(index.group(1).split()), tuple(index.group(2).split())))

    def test_a_read_only_route_reads(self):
        """A row the table serves to the LAN over plain HTTP (read_only 1)
        is guarded as a read, and nothing in its callback is a write's
        guard; every other row's callback has a guard of its own."""
        table = re.search(r'struct route routes\[\] = \{(.*?)\n    \};', read('src/main.c'), re.S).group(1)
        rows = re.findall(r'\{\s*"(GET|POST)",\s*"([^"]+)",\s*(\w+),\s*[^,{}]+,\s*([01]),', table)
        src = ''.join(read(os.path.join('src', n)) for n in sorted(os.listdir(os.path.join(ROOT, 'src')))
                      if n.endswith('.c'))
        bad = []
        for method, path, cb, ro in rows:
            m = re.search(r'\nint %s\(const struct _u_request[^{]*\{(.*?)\n\}|\nstatic int %s\(const struct '
                          r'_u_request[^{]*\{(.*?)\n\}' % (cb, cb), src, re.S)
            if not m:
                continue
            body = m.group(1) or m.group(2)
            writes = re.search(r'\bauth_write_(ok|permitted)\(', body)
            guarded = re.search(r'\b\w+_ok\(req, res\)|\bredirect_login\(', body)
            # The certificate is public: a browser reads it before it can
            # trust the machine (its origin is still checked).
            public = path in ('/cert', '/cert.pem')
            if ro == '1' and (writes or not (public or re.search(r'\bauth_read_ok\(', body))):
                bad.append('%s %s (%s): read_only, %s' % (method, path, cb,
                                                          'a write guard' if writes else 'no read guard'))
            if not guarded:
                bad.append('%s %s (%s): no guard' % (method, path, cb))
        self.assertEqual(bad, [])

    def test_the_mocks_settings_are_the_daemons(self):
        defs = re.search(r'\} setting_defs\[\] = \{(.*?)\n\};', read('src/main.c'), re.S).group(1)
        keys = re.findall(r'\{ "([a-z0-9_]+)",', defs)
        self.assertTrue(keys)
        self.assertEqual(sorted(devserver().SETTINGS_KEYS), sorted(keys))

    def test_the_mocks_route_capabilities_are_the_daemons(self):
        rows, _ = routes()
        caps = {(m, p): c for m, p, c in rows if c}
        self.assertEqual(devserver().Mock.ROUTE_CAPS, caps)

    def test_the_panels_retry_text_is_the_daemons_refusal_text(self):
        text = daemon_refusal_text()
        self.assertEqual(panel_retry_text(), text)
        self.assertEqual(mock_refusal_text(), text)

    def test_every_environment_override_is_named_at_start(self):
        src = read('src/main.c')
        listed = re.findall(ENV_NAME, re.search(r'ENV_OVERRIDES\[\] = \{(.*?)\};', src, re.S).group(1))
        hooks = re.findall(ENV_NAME, re.search(r'TEST_HOOKS\[\] = \{(.*?)\};', src, re.S).group(1))
        names, gated, indirect, gate_indirect = env_reads()
        self.assertGreater(len(names), 50, 'environment reads parsed')
        self.assertEqual(sorted(listed), sorted(names))
        self.assertEqual(len(listed), len(set(listed)), 'a name listed twice')
        # the test hooks: each read through the gate alone, each listed once
        self.assertEqual(sorted(hooks), sorted(gated))
        self.assertEqual(len(hooks), len(set(hooks)), 'a hook listed twice')
        self.assertEqual(sorted(set(hooks) & set(names)), [], 'a test hook read past the gate')
        self.assertEqual(indirect, {'logs.c:name', 'relcheck.c:name', 'super.c:name',
                                    'cool.c:tunables[i].env', 'main.c:ENV_OVERRIDES[i]',
                                    'main.c:TEST_HOOKS[i]', 'testhook.h:hook'})
        self.assertEqual(gate_indirect, {'main.c:TEST_HOOKS[i]', 'testhook.h:const char *hook'})

    def test_every_fork_is_the_stop_signal_helpers(self):
        self.assertEqual(fork_calls(), {'stopsig.c': 1})

    def test_both_program_children_close_what_they_inherit(self):
        # The package routes' spawn (extpkg_test drives the helper through
        # it) and sshd's init: each child closes the daemon's descriptors
        # with the shared helper before its exec, up to the ceiling read
        # before its fork.
        self.assertEqual(inherited_closes(), {'extpkg.c:spawn': True, 'main.c:ssh_init': True})


if __name__ == '__main__':
    unittest.main()
