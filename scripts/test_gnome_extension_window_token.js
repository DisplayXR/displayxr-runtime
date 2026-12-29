// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
//
// Unit test for telling an app's windows apart, the GNOME Shell extension's
// per-window "token" and the requests that name a window by it (WindowToken
// and OwnWindow.choose in
// contrib/gnome-shell/window-geometry@displayxr.org/lib.js, extension version
// 21).
//
// Hermetic: plain gjs, no GNOME Shell. Both live outside lib.js's
// GI-dependent build(), so this drives the shipped code with stand-in surface
// lists and window lists.
//
//   gjs scripts/test_gnome_extension_window_token.js
//
// What it checks:
//   1. The encoding: a token 1..65535 is the token surface's offset from the
//      main surface, (token mod 256, token div 256); 0 and anything else is
//      no token; encode and decode are inverses over the whole range.
//   2. Reading a window: the token surface is the 1 x 2 one (the move-sync
//      tag is 1 x 1 and must stay readable next to it, by this version and by
//      versions 9-20), the offset is taken from the MAIN surface (found by
//      its texture, as for the tag), a hidden surface is not read, two that
//      disagree read as none, mutter's physical layout (stage px = device
//      px) scales the surface and the offset.
//   3. Remembering: the last token read stays when the surface is unmapped
//      (a fullscreen window), a new one replaces it. The xdg_toplevel_tag_v1
//      tag as an entry field, only where the shell and the client have one.
//   4. Which window a request acts on: without a token the focused one, else
//      the largest (WindowPlacement1, unchanged); with a token only the one
//      window that carries it, never another.
//   5. The shipped wiring: the entry's "token" key, RefreshTokens, the
//      second interface and its signals, the capability bit.
'use strict';

const GLib = imports.gi.GLib;

const here = GLib.path_get_dirname(imports.system.programPath ?? imports.system.programInvocationName);
imports.searchPath.unshift(GLib.build_filenamev([here, '..', 'contrib', 'gnome-shell',
    'window-geometry@displayxr.org']));
imports.lib; // side effect: globalThis.displayxrWindowGeometry
const {WindowToken: W, MoveSyncChoice: M, OwnWindow: O} = globalThis.displayxrWindowGeometry;

let failed = 0;
function check(cond, what) {
    if (cond) {
        print(`  ok   ${what}`);
    } else {
        print(`  FAIL ${what}`);
        failed++;
    }
}

function same(a, b) {
    return JSON.stringify(a) === JSON.stringify(b);
}

print('1. the encoding');
check(W.MOD === M.TAG_MOD, 'the token uses the move-sync tag\'s modulus');
check(W.WIDTH === 1 && W.HEIGHT === 2, 'the token surface is 1 x 2 (never 1 x 1, the tag)');
check(same(W.encode(1), [1, 0]) && same(W.encode(255), [255, 0]) && same(W.encode(256), [0, 1]) &&
    same(W.encode(65535), [255, 255]), 'encode: (token mod 256, token div 256)');
check(W.encode(0) === null && W.encode(65536) === null && W.encode(-1) === null && W.encode(1.5) === null &&
    W.encode('3') === null, 'encode: 0, out of range, not an integer: none');
check(W.decode(0, 0) === 0, 'decode: (0, 0) is no token');
check(W.decode(256, 0) === 0 && W.decode(0, 256) === 0 && W.decode(-1, 0) === 0 && W.decode(0.5, 0) === 0,
    'decode: an offset outside 0..255, or not whole, is no token');
let inverse = true;
for (let t = 1; t <= W.MAX; t++) {
    const [x, y] = W.encode(t);
    if (W.decode(x, y) !== t)
        inverse = false;
}
check(inverse, 'decode(encode(t)) === t for every token 1..65535');

print('2. reading a window');
const TEX = {name: 'main texture'};
//! A window actor's surfaces: the main one (with a CSD shadow margin, so its
//! origin is not the window actor's), then whatever else.
const main = (x = 0, y = 0) => ({w: 1228, h: 829, x, y, content: TEX, visible: true});
const tok = (token, mx = 0, my = 0, more = {}) => {
    const [dx, dy] = W.encode(token);
    return {w: 1, h: 2, x: mx + dx, y: my + dy, content: null, visible: true, ...more};
};
const tag = (x, y) => ({w: 1, h: 1, x, y, content: null, visible: true});
check(W.read([main()], TEX) === 0, 'no token surface: 0');
check(W.read([main(), tok(7)], TEX) === 7, 'a token surface: its token');
check(W.read([tok(7), main()], TEX) === 7, 'placed below the main surface (first in tree order): the same');
check(W.read([main(-14, -12), tok(300, -14, -12)], TEX) === 300,
    'the offset is taken from the main surface, wherever that sits in the window actor');
check(W.read([main(), tok(65535)], TEX) === 65535, 'the largest token');
check(W.read([main(), tok(7, 0, 0, {visible: false})], TEX) === 0, 'a hidden token surface is not read');
check(W.read([main(), {w: 1, h: 2, x: 0, y: 0, content: null, visible: true}], TEX) === 0,
    'a 1 x 2 surface at the origin: no token');
check(W.read([main(), {w: 2, h: 1, x: 7, y: 0, content: null, visible: true}], TEX) === 0,
    'a 2 x 1 surface is not a token');
check(W.read([main(), {w: 1, h: 2, x: 300, y: 0, content: null, visible: true}], TEX) === 0,
    'a 1 x 2 surface outside the 256 x 256 corner: no token');
check(W.read([main(), tok(7), tok(7)], TEX) === 7, 'two that agree: that token');
check(W.read([main(), tok(7), tok(8)], TEX) === 0, 'two that disagree: none');
check(W.read([], TEX) === 0, 'no surfaces at all: 0');
// The move-sync tag next to it: each is read as itself.
const both = [tok(7), tag(41, 200), main()];
check(W.read(both, TEX) === 7, 'with a move-sync tag mapped: the token is still read');
const picked = M.pick(both, TEX);
check(picked.tag === 1 && picked.main === 2 && picked.byTexture,
    'with a token mapped: the move-sync tag and the main surface are still found (versions 9-21)');
check(same(M.decode(both[picked.tag].x, both[picked.tag].y, both[picked.main].x, both[picked.main].y),
    [41, 200]), '... and the tag decodes as before');
// Without a texture the main surface is the largest: a 1 x 2 never is.
check(W.read([tok(7), main()], null) === 7 && M.pick([tok(7), main()], null).main === 1,
    'no texture handed out: the largest surface is main, never the token');
// A libdecor-like tree: a shadow larger than the content.
const shadow = {w: 1300, h: 900, x: -36, y: -36, content: {name: 'shadow'}, visible: true};
check(W.read([shadow, main(), tok(9)], TEX) === 9, 'a larger decoration surface: still the main surface\'s offset');
// mutter's PHYSICAL layout at 200 %: the stage is device px, so the surface
// is 2 x 4 and the offset doubled.
const [dx, dy] = W.encode(300);
const phys = [main(), {w: 2, h: 4, x: 2 * dx, y: 2 * dy, content: null, visible: true}];
check(W.read(phys, TEX, 2) === 300, 'physical layout, scale 2: read with unit 2');
check(W.read(phys, TEX, 1) === 0, '... and not mistaken for a token at unit 1');
check(W.read([main(), tok(7)], TEX, 2) === 0, 'a 1 x 2 surface is not a token at unit 2');
check(W.read([main(), {w: 2, h: 4, x: 3, y: 0, content: null, visible: true}], TEX, 2) === 0,
    'an offset that is not whole logical px: no token');
check(W.read([main(), tok(7)], TEX, 0) === 0, 'a unit that cannot be: 0');

print('3. remembering');
const cache = new Map();
const a = {name: 'a'}, b = {name: 'b'};
check(W.remember(cache, a, 0) === 0, 'never read: 0');
check(W.remember(cache, a, 7) === 7, 'read: reported');
check(W.remember(cache, a, 0) === 7, 'unmapped afterwards (fullscreen): still reported');
check(W.remember(cache, a, 9) === 9 && W.remember(cache, a, 0) === 9, 'a different one replaces it');
check(W.remember(cache, b, 0) === 0, 'another window has its own');
cache.delete(a);
check(W.remember(cache, a, 0) === 0, 'forgotten with the window');

check(same(W.tagField({get_tag: () => 'main'}), {tag: 'main'}), 'a toplevel tag: reported');
check(same(W.tagField({get_tag: () => ''}), {}) && same(W.tagField({get_tag: () => null}), {}),
    'no tag set: no key');
check(same(W.tagField({}), {}), 'a shell without Meta.Window.get_tag (before mutter 49): no key');
check(same(W.tagField({get_tag: () => { throw new Error('gone'); }}), {}), 'a window mid-teardown: no key');
check(W.tagField({get_tag: () => 'x'.repeat(500)}).tag.length === W.TAG_MAX, 'a long tag is cut');

print('4. which window a request acts on');
const w1 = {name: 'small'}, w2 = {name: 'large'}, w3 = {name: 'third'};
const cands = (focused = null) => [
    {win: w1, focused: focused === w1, area: 100, token: 1},
    {win: w2, focused: focused === w2, area: 900, token: 2},
    {win: w3, focused: focused === w3, area: 900, token: 0},
];
check(O.choose([]) === null && O.choose([], 3) === null, 'no window: null');
check(O.choose(cands()) === w2, 'no token, none focused: the largest, the lowest of equals');
check(O.choose(cands(w1)) === w1, 'no token: the focused one, however small');
check(O.choose(cands(w3)) === w3, 'no token: the focused one, also when it is last');
check(O.choose(cands(w2), 1) === w1, 'a token: the window that carries it, not the focused one');
check(O.choose(cands(w1), 2) === w2, 'a token: the other window');
check(O.choose(cands(w1), 5) === null, 'a token no window carries: null, never another window');
const dup = cands();
dup[2].token = 2;
check(O.choose(dup, 2) === null, 'a token two windows carry: null');
check(O.choose(cands(w1), 0) === w1, 'token 0 is "no token"');

print('5. the shipped wiring');
const [, bytes] = GLib.file_get_contents(GLib.build_filenamev([here, '..', 'contrib', 'gnome-shell',
    'window-geometry@displayxr.org', 'lib.js']));
const src = new TextDecoder().decode(bytes);
const entry = src.slice(src.indexOf('_windowEntry(win, focus, layout, titles) {'));
check(/\.\.\.\(token > 0 \? \{token\} : \{\}\),/.test(entry.slice(0, entry.indexOf('_snapshotJson('))),
    'a window entry carries "token" only when the window has one');
check(/\.\.\.WindowToken\.tagField\(win\),/.test(entry.slice(0, entry.indexOf('_snapshotJson('))),
    'a window entry carries "tag" where there is one');
check(/read = WindowToken\.read\(surfaceActorsOf\(actor\), actor\.get_texture\?\.\(\) \?\? null,/.test(src),
    'the token is read from the window actor\'s surfaces, main surface by texture');
check(/const surfaces = surfaceActorsOf\(actor\);\s+\/\/ The main surface by its texture/.test(src),
    'the move-sync tag is read from the same surface list');
check(/return WindowToken\.remember\(this\._tokens, win, read\);/.test(src), 'the last token read is remembered');
check(/this\._tokens\?\.delete\(win\);\s+this\._tokenRead\?\.delete\(win\);/.test(src),
    'and forgotten when the window is unmanaged');
check(/win\.connect\('size-changed', \(\) => \{\s+this\._tokenRead\?\.delete\(win\);/.test(src) &&
    /\['shown', \(\) => \{\s+this\._tokenRead\?\.delete\(win\);/.test(src),
    'a window\'s surfaces are looked at again after it is shown or resized');
check(/<method name="RefreshTokens">\s+<arg type="b" direction="out" name="changed"\/>/.test(src) &&
    /RefreshTokens\(\) \{[\s\S]{0,700}if \(changed\)\s+this\._queueEmit\(\);/.test(src),
    'RefreshTokens re-reads and emits only when something changed');
check(/<interface name="org\.displayxr\.WindowPlacement2">/.test(src) &&
    /this\._dbus2\.export\(Gio\.DBus\.session, '\/org\/displayxr\/WindowPlacement'\);/.test(src),
    'WindowPlacement2 is a second interface of the same object');
const v2 = src.slice(src.indexOf('<interface name="org.displayxr.WindowPlacement2">'));
const v2xml = v2.slice(0, v2.indexOf('</interface>'));
for (const m of ['MoveWindow', 'SetDragLattice', 'SetDragLatticeAt', 'ClearDragLattice', 'BeginPointerDrag',
    'EndPointerDrag', 'SetKeepAbove', 'ActivateWindow', 'SetMinimized']) {
    check(new RegExp(`<method name="${m}">\\s+<arg type="u" direction="in" name="pid"/>\\s+` +
        '<arg type="u" direction="in" name="window"/>').test(v2xml), `WindowPlacement2.${m} takes (pid, window, ...)`);
}
check(!/EnableMoveSync/.test(v2xml), 'EnableMoveSync stays per process (WindowPlacement1 only)');
check(/<signal name="DragLatticeNeeded">\s+<arg type="u" name="pid"\/>\s+<arg type="u" name="window"\/>\s+<arg type="t" name="id"\/>/.test(v2xml) &&
    /<signal name="DragLatticeDone">\s+<arg type="u" name="pid"\/>\s+<arg type="u" name="window"\/>\s+<arg type="t" name="id"\/>/.test(v2xml),
    'WindowPlacement2\'s signals say which window: its token and its id');
// WindowPlacement1 must stay exactly as released clients know it.
const v1 = src.slice(src.indexOf('<interface name="org.displayxr.WindowPlacement1">'));
const v1xml = v1.slice(0, v1.indexOf('</interface>'));
check(!/name="window"/.test(v1xml), 'WindowPlacement1 has no window argument (unchanged)');
check(/<signal name="DragLatticeNeeded">\s+<arg type="u" name="pid"\/>\s+<arg type="i" name="dx"\/>\s+<arg type="i" name="dy"\/>\s+<\/signal>/.test(v1xml),
    'WindowPlacement1.DragLatticeNeeded is still (pid, dx, dy)');
check(/this\._dbus\.emit_signal\('DragLatticeNeeded',\s+new GLib\.Variant\('\(uii\)'/.test(src) &&
    /this\._dbus2\.emit_signal\('DragLatticeNeeded',\s+new GLib\.Variant\('\(uutii\)'/.test(src),
    'both interfaces\' DragLatticeNeeded are emitted');
check(/this\._dbus\.emit_signal\('DragLatticeDone', new GLib\.Variant\('\(uuuuuub\)'/.test(src) &&
    /this\._dbus2\.emit_signal\('DragLatticeDone', new GLib\.Variant\('\(uutuuuuub\)'/.test(src),
    'both interfaces\' DragLatticeDone are emitted');
check(/const PLACEMENT_CAP_WINDOW_ADDRESSED = 256;/.test(src) &&
    /PLACEMENT_CAP_MINIMIZE \|\s+PLACEMENT_CAP_WINDOW_ADDRESSED;/.test(src), 'capability bit 8 (256) is reported');
check(/return OwnWindow\.choose\(cands, token\);/.test(src) &&
    /token: token > 0 \? this\._tokenOf\(win\) : 0,/.test(src),
    'every request finds its window through OwnWindow.choose');
check(!/this\._windowOfPid\(senderPid\)[;,)]/.test(src),
    'no request handler picks its window without the token it was given');
check(/win\.get_pid\(\) !== pid \|\| win\.get_window_type\(\) !== Meta\.WindowType\.NORMAL\)\s+continue;/.test(src),
    'a token only ever picks among the caller\'s own windows');

if (failed) {
    print(`${failed} check(s) FAILED`);
    imports.system.exit(1);
}
print('all window-token checks passed');
