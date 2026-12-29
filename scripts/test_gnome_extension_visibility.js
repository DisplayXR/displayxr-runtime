// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
//
// Unit test for whether each window can be seen, the GNOME Shell extension's
// per-window "hidden" (Visibility in
// contrib/gnome-shell/window-geometry@displayxr.org/lib.js, extension version
// 20, displayxr-runtime#2689).
//
// Hermetic: plain gjs, no GNOME Shell. Visibility lives outside lib.js's
// GI-dependent build(), so this drives the shipped code with stand-in stacks.
//
//   gjs scripts/test_gnome_extension_visibility.js
//
// What it checks:
//   1. The rect math: intersection, the uncovered area after subtracting
//      occluders, the 2 % sliver tolerance, an empty target is never covered,
//      a remainder too fragmented to tell is "visible".
//   2. Which windows cover: shown, not minimized, on the active workspace,
//      another process, a window type a user calls a window, not the desktop,
//      opaque. Docks, the desktop, notifications, menus, tooltips, combos and
//      drag icons never do.
//   3. A stack: only windows ABOVE count, several occluders together can
//      cover, partial cover is "", the precedence locked > minimized >
//      workspace > covered, and the target is clipped to its monitor.
//   4. Version 21, the facts for an app with several windows: "z" (stacking
//      order) and "visible" (the frame rect minus every window above it, as
//      rects): windows of the SAME process cover here, nothing is rounded
//      off, the window is clipped to the monitors, a remainder too
//      fragmented to tell is "not known" (null), and "hidden" is unchanged.
//   5. The shipped wiring: the entry's "hidden", "z" and "visible" keys, one
//      stacking pass per snapshot, and the emits on restack, workspace
//      switch, lock and monitor change.
'use strict';

const GLib = imports.gi.GLib;

const here = GLib.path_get_dirname(imports.system.programPath ?? imports.system.programInvocationName);
imports.searchPath.unshift(GLib.build_filenamev([here, '..', 'contrib', 'gnome-shell',
    'window-geometry@displayxr.org']));
imports.lib; // side effect: globalThis.displayxrWindowGeometry
const V = globalThis.displayxrWindowGeometry.Visibility;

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

// Meta.WindowType as mutter numbers it.
const T = {
    NORMAL: 0, DESKTOP: 1, DOCK: 2, DIALOG: 3, MODAL_DIALOG: 4, TOOLBAR: 5, MENU: 6, UTILITY: 7,
    SPLASHSCREEN: 8, DROPDOWN_MENU: 9, POPUP_MENU: 10, TOOLTIP: 11, NOTIFICATION: 12, COMBO: 13, DND: 14,
    OVERRIDE_OTHER: 15,
};

//! One stack entry, an opaque normal window of @p pid at @p frame by default.
function win(pid, frame, more = {}) {
    return {
        pid, shown: true, minimized: false, onActiveWorkspace: true, covers: true, desktop: false,
        opacity: 255, frame, target: frame, ...more,
    };
}

print('1. the rect math');
check(same(V.intersect([0, 0, 100, 100], [50, 50, 100, 100]), [50, 50, 50, 50]), 'intersection');
check(V.intersect([0, 0, 100, 100], [100, 0, 10, 10]) === null, 'edge-adjacent rects do not intersect');
check(V.intersect(null, [0, 0, 1, 1]) === null, 'no rect: none');
check(V.uncoveredArea([0, 0, 100, 100], []) === 10000, 'nothing over it: all of it');
check(V.uncoveredArea([0, 0, 100, 100], [[-10, -10, 200, 200]]) === 0, 'one bigger window: none');
check(V.uncoveredArea([0, 0, 100, 100], [[0, 0, 50, 100], [50, 0, 50, 100]]) === 0,
    'two halves together: none');
check(V.uncoveredArea([0, 0, 100, 100], [[25, 25, 50, 50]]) === 7500, 'a hole in the middle: the ring');
check(V.uncoveredArea([0, 0, 100, 100], [[0, 0, 100, 50], [0, 25, 100, 50]]) === 2500,
    'overlapping occluders count once');
check(V.covered([0, 0, 100, 100], [[0, 0, 99, 100]]), '1 % sliver left: covered (2 % tolerance)');
check(!V.covered([0, 0, 100, 100], [[0, 0, 97, 100]]), '3 % left: not covered');
check(V.covered([0, 0, 100, 100], [[0, 0, 98, 100]]), 'exactly 2 % left: covered');
check(!V.covered([0, 0, 100, 100], [[0, 0, 98, 100]], 0), 'zero tolerance: 2 % left is not covered');
check(!V.covered([0, 0, 0, 100], [[-10, -10, 200, 200]]), 'an empty target is never covered');
check(!V.covered(null, [[0, 0, 1, 1]]), 'no target (on no monitor): not covered');
// A comb of 1-px teeth: every tooth splits each piece, past the work list.
const comb = [];
for (let x = 0; x < 400; x += 2)
    comb.push([x, 0, 1, 1]);
for (let y = 2; y < 400; y += 2)
    comb.push([0, y, 400, 1]);
check(V.uncoveredArea([0, 0, 400, 400], comb) === -1 && !V.covered([0, 0, 400, 400], comb),
    'too fragmented to tell: not covered (the lens stays 3D)');

print('2. which windows cover');
check(V.occluderSkip(win(2, [0, 0, 1, 1]), 1) === '', 'an opaque normal window of another app');
check(V.occluderSkip(win(2, [0, 0, 1, 1], {shown: false}), 1) === 'not-shown', 'not shown');
check(V.occluderSkip(win(2, [0, 0, 1, 1], {minimized: true}), 1) === 'minimized', 'minimized');
check(V.occluderSkip(win(2, [0, 0, 1, 1], {onActiveWorkspace: false}), 1) === 'workspace',
    'on another workspace');
check(V.occluderSkip(win(1, [0, 0, 1, 1]), 1) === 'same-pid', 'the same process (its own dialog)');
check(V.occluderSkip(win(0, [0, 0, 1, 1]), 0) === '', 'pid 0 on both sides is not "the same process"');
check(V.occluderSkip(win(2, [0, 0, 1, 1], {opacity: 254}), 1) === 'translucent', 'actor opacity below 255');
check(V.occluderSkip(win(2, [0, 0, 1, 1], {opacity: undefined}), 1) === 'translucent',
    'no opacity known: translucent (the visible side)');
check(V.occluderSkip(win(2, [0, 0, 1, 1], {desktop: true}), 1) === 'type', 'the desktop-icons window');
check(V.occluderSkip(win(2, [0, 0, 1, 1], {covers: false}), 1) === 'type', 'a type that does not cover');
for (const t of ['NORMAL', 'DIALOG', 'MODAL_DIALOG', 'UTILITY', 'TOOLBAR', 'SPLASHSCREEN'])
    check(V.coversType(T[t], T), `${t} covers`);
for (const t of ['DESKTOP', 'DOCK', 'MENU', 'DROPDOWN_MENU', 'POPUP_MENU', 'TOOLTIP', 'NOTIFICATION', 'COMBO',
    'DND', 'OVERRIDE_OTHER'])
    check(!V.coversType(T[t], T), `${t} never covers`);

print('3. a stack (bottom to top)');
const mon = [0, 0, 1920, 1080];
const target = win(1, [100, 100, 800, 600]);
check(same(V.compute([target], false), ['']), 'alone: seen');
check(same(V.compute([target, win(2, [0, 0, 1920, 1080])], false), ['covered', '']),
    'a maximized window above: the target is "covered", the top one seen');
check(V.compute([win(2, [0, 0, 1920, 1080]), target], false)[0] === '', 'the same window BELOW: seen');
check(V.compute([target, win(2, [0, 0, 500, 1080]), win(3, [500, 0, 1420, 1080])], false)[0] === 'covered',
    'two windows side by side cover it together');
check(V.compute([target, win(2, [0, 0, 600, 1080])], false)[0] === '', 'partly covered: seen');
check(V.compute([target, win(1, [0, 0, 1920, 1080])], false)[0] === '', 'its own app\'s window over it: seen');
check(V.compute([target, win(2, [0, 0, 1920, 1080], {opacity: 200})], false)[0] === '',
    'a translucent window over it: seen');
check(V.compute([target, win(2, [0, 0, 1920, 1080], {covers: false})], false)[0] === '',
    'a dock / notification / menu over it: seen');
check(V.compute([target, win(2, [0, 0, 1920, 1080], {minimized: true})], false)[0] === '',
    'a minimized window "over" it: seen');
check(V.compute([target, win(2, [0, 0, 1920, 1080], {onActiveWorkspace: false})], false)[0] === '',
    'a window on another workspace "over" it: seen');
check(V.compute([win(1, [0, 0, 10, 10], {minimized: true})], false)[0] === 'minimized', 'minimized');
check(V.compute([win(1, [0, 0, 10, 10], {onActiveWorkspace: false})], false)[0] === 'workspace',
    'on another workspace');
check(V.compute([win(1, [0, 0, 10, 10], {minimized: true})], true)[0] === 'locked', 'locked beats minimized');
check(V.compute([target, win(2, [0, 0, 1920, 1080])], true).every(r => r === 'locked'),
    'locked: every window says "locked"');
check(V.compute([win(1, [0, 0, 10, 10], {minimized: true, onActiveWorkspace: false})], false)[0] === 'minimized',
    'minimized beats workspace');
check(V.compute([win(1, [0, 0, 10, 10], {onActiveWorkspace: false}), win(2, [0, 0, 1920, 1080])], false)[0] ===
    'workspace', 'workspace beats covered');
// Clipped to the monitor: a window hanging off the right edge, the part on
// its monitor covered.
const hanging = win(1, [1500, 100, 800, 600], {target: V.intersect([1500, 100, 800, 600], mon)});
check(V.compute([hanging, win(2, [1400, 0, 520, 1080])], false)[0] === 'covered',
    'only the part on its monitor is judged');
check(V.compute([win(1, [0, 0, 10, 10], {target: null}), win(2, [0, 0, 1920, 1080])], false)[0] === '',
    'on no monitor: seen');
const reasons = V.compute([win(1, [0, 0, 1920, 1080]), win(2, [100, 100, 400, 300]),
    win(3, [0, 0, 1920, 1080])], false);
check(same(reasons, ['covered', 'covered', '']), 'every window of the stack gets its own answer');

print('4. z order and the visible rects (version 21)');
//! Total area of a rect list, and whether any two of its rects overlap.
const area = rs => rs.reduce((a, r) => a + r[2] * r[3], 0);
const disjoint = rs => rs.every((a, i) => rs.every((b, j) => i >= j || V.intersect(a, b) === null));
check(same(V.subtract([0, 0, 100, 100], []), [[0, 0, 100, 100]]), 'subtract: nothing over it, the rect itself');
check(same(V.subtract([0, 0, 100, 100], [[-10, -10, 200, 200]]), []), 'subtract: all of it gone');
const ring = V.subtract([0, 0, 100, 100], [[25, 25, 50, 50]]);
check(ring.length === 4 && area(ring) === 7500 && disjoint(ring), 'subtract: a hole leaves four rects, 7500 px');
check(V.subtract([0, 0, 400, 400], comb) === null, 'subtract: too fragmented is null');
check(V.uncoveredArea([0, 0, 100, 100], [[25, 25, 50, 50]]) === 7500, 'the area is the sum of the pieces');
check(same(V.merge([[0, 0, 50, 10], [50, 0, 50, 10]]), [[0, 0, 100, 10]]), 'merge: side by side, same height');
check(same(V.merge([[0, 0, 50, 10], [0, 10, 50, 5]]), [[0, 0, 50, 15]]), 'merge: stacked, same width');
check(same(V.merge([[0, 0, 50, 10], [50, 0, 50, 11]]), [[0, 0, 50, 10], [50, 0, 50, 11]]),
    'merge: different heights stay apart');
check(same(V.merge([[50, 0, 10, 10], [0, 20, 10, 10], [0, 0, 10, 10]]),
    [[0, 0, 10, 10], [50, 0, 10, 10], [0, 20, 10, 10]]), 'merge: sorted top to bottom, left to right');
check(same(V.merge([[0, 0, 10, 10], [10, 0, 10, 10], [0, 10, 20, 10]]), [[0, 0, 20, 20]]),
    'merge: joins again after a join');
const mons = [mon];
check(same(V.onMonitors([100, 100, 800, 600], mons), [[100, 100, 800, 600]]), 'on one monitor: itself');
check(same(V.onMonitors([1500, 100, 800, 600], mons), [[1500, 100, 420, 600]]), 'hanging off: clipped');
check(same(V.onMonitors([1500, 100, 800, 600], [mon, [1920, 0, 1920, 1080]]),
    [[1500, 100, 420, 600], [1920, 100, 380, 600]]), 'across two monitors: a piece on each');
check(same(V.onMonitors([100, 100, 800, 600], [mon, mon]), [[100, 100, 800, 600]]),
    'mirrored monitors: counted once');
check(same(V.onMonitors([5000, 5000, 10, 10], mons), []), 'on no monitor: nothing');

let f = V.facts([target], false, mons);
check(f[0].z === 0 && same(f[0].visible, [[100, 100, 800, 600]]), 'alone: z 0, all of its frame');
f = V.facts([target, win(2, [0, 0, 1920, 1080])], false, mons);
check(same(f.map(x => x.z), [0, 1]) && same(f[0].visible, []) && same(f[1].visible, [[0, 0, 1920, 1080]]),
    'a maximized window above: nothing of the lower one, all of the upper');
f = V.facts([target, win(2, [0, 0, 600, 1080])], false, mons);
check(same(f[0].visible, [[600, 100, 300, 600]]), 'partly covered: the part beside the occluder');
// THE version 21 difference: a window of the same process covers.
f = V.facts([target, win(1, [0, 0, 600, 1080])], false, mons);
check(same(f[0].visible, [[600, 100, 300, 600]]), 'a window of the SAME process covers');
f = V.facts([target, win(1, [0, 0, 1920, 1080])], false, mons);
check(same(f[0].visible, []), 'two windows of one app, one over the other: nothing of the lower one');
check(V.compute([target, win(1, [0, 0, 1920, 1080])], false)[0] === '',
    '... while "hidden" still leaves the same process out (unchanged meaning)');
// No tolerance: a 1 % sliver is reported, where "hidden" says covered.
f = V.facts([win(1, [0, 0, 100, 100]), win(2, [0, 0, 99, 100])], false, mons);
check(same(f[0].visible, [[99, 0, 1, 100]]), 'a 1 % sliver is still reported');
check(V.compute([win(1, [0, 0, 100, 100]), win(2, [0, 0, 99, 100])], false)[0] === 'covered',
    '... while "hidden" calls it covered');
f = V.facts([target, win(2, [0, 0, 1920, 1080], {opacity: 200})], false, mons);
check(same(f[0].visible, [[100, 100, 800, 600]]), 'a translucent window above does not cover');
f = V.facts([target, win(2, [0, 0, 1920, 1080], {covers: false})], false, mons);
check(same(f[0].visible, [[100, 100, 800, 600]]), 'a dock / menu / notification above does not cover');
f = V.facts([target, win(2, [0, 0, 1920, 1080], {minimized: true})], false, mons);
check(same(f[0].visible, [[100, 100, 800, 600]]) && same(f[1].visible, []),
    'a minimized window above does not cover, and nothing of it is visible');
f = V.facts([win(1, [0, 0, 10, 10], {onActiveWorkspace: false}), win(1, [0, 0, 10, 10], {shown: false})],
    false, mons);
check(same(f[0].visible, []) && same(f[1].visible, []), 'another workspace, an actor not shown: nothing');
f = V.facts([target, win(2, [0, 0, 10, 10])], true, mons);
check(f.every(x => same(x.visible, [])) && same(f.map(x => x.z), [0, 1]), 'locked: nothing of any window, z kept');
f = V.facts([win(1, [0, 0, 100, 100]), win(2, [200, 200, 50, 50]), win(3, [50, 50, 100, 100])], false, mons);
check(same(f.map(x => x.z), [0, 1, 2]), 'z is the index, bottom to top');
check(area(f[0].visible) === 7500 && disjoint(f[0].visible) && f[0].visible.length === 2,
    'an L-shaped remainder: two rects, merged where they can be');
check(same(f[1].visible, [[200, 200, 50, 50]]), 'a window nothing overlaps: itself');
// Across two monitors, the upper window on the right one only.
f = V.facts([win(1, [1500, 100, 800, 600]), win(2, [1920, 0, 1920, 1080])], false,
    [mon, [1920, 0, 1920, 1080]]);
check(same(f[0].visible, [[1500, 100, 420, 600]]), 'across two monitors: only the part on the free one');
f = V.facts([win(1, [0, 0, 400, 400]), ...comb.map(c => win(2, c))], false, [[0, 0, 400, 400]]);
check(f[0].visible === null, 'too fragmented to tell: null (not known), never []');
// More rects than may be published: 40 one-pixel columns leave 41 strips.
const bars = [];
for (let x = 0; x < 200; x += 5)
    bars.push(win(2, [x, 0, 1, 10]));
f = V.facts([win(1, [0, 0, 300, 10]), ...bars], false, mons);
check(f[0].visible.length === 40 && area(f[0].visible) === 3000 - 400, 'forty strips are still a list');
const many = [];
for (let x = 0; x < 2 * (V.VISIBLE_MAX_RECTS + 1); x += 2)
    many.push(win(2, [x, 0, 1, 10]));
f = V.facts([win(1, [0, 0, 300, 10]), ...many], false, mons);
check(f[0].visible === null, `more than ${V.VISIBLE_MAX_RECTS} rects: null`);

print('5. the shipped wiring');
const [, bytes] = GLib.file_get_contents(GLib.build_filenamev([here, '..', 'contrib', 'gnome-shell',
    'window-geometry@displayxr.org', 'lib.js']));
const src = new TextDecoder().decode(bytes);
const entry = src.slice(src.indexOf('_windowEntry(win, focus, layout, titles) {'));
const entryBody = entry.slice(0, entry.indexOf('_snapshotJson('));
check(/hidden: facts\.hidden,/.test(entryBody), 'a window entry carries "hidden"');
check(/\bz: facts\.z,/.test(entryBody), 'a window entry carries "z" (version 21)');
check(/\.\.\.\(facts\.visible !== null \? \{visible: facts\.visible\} : \{\}\),/.test(entryBody),
    'a window entry carries "visible", absent when it cannot be told (version 21)');
check(/this\._stackCache = this\._stackFacts\(\);/.test(src) && /this\._stackCache = null;/.test(src),
    'one stacking pass per snapshot');
check(/const locked = Main\?\.sessionMode\?\.isLocked === true;\s+const reasons = Visibility\.compute\(stack, locked\);\s+const facts = Visibility\.facts\(stack, locked, monitors\);/.test(src),
    'the stack is judged with the lock state, "hidden" and the version 21 facts from the same stack');
check(/for \(const actor of global\.get_window_actors\(\)\)[\s\S]{0,400}const f = win\.get_frame_rect\(\);/.test(src),
    'the stack is global.get_window_actors(), bottom to top');
check(/target = Visibility\.intersect\(\[f\.x, f\.y, f\.width, f\.height\], monitors\[mon\]\)/.test(src) &&
    !/target = Visibility\.intersect\(\[b\.x/.test(src),
    'the covered target is the FRAME rect (a CSD buffer rect holds its shadow)');
check(/this\._connectOther\(display, 'restacked'\);/.test(src), 'a restack emits');
check(/this\._connectOther\(global\.workspace_manager, 'active-workspace-changed'\);/.test(src),
    'a workspace switch emits');
check(/this\._connectOther\(Main\?\.layoutManager, 'monitors-changed'\);/.test(src), 'a monitor change emits');
check(/sessionMode\.connect\('updated', \(\) => \{[\s\S]{0,300}this\._queueEmit\(\);/.test(src),
    'the lock screen coming or going emits');
check(/\['workspace-changed', \(\) => this\._queueEmit\(\)\]/.test(src), 'a window moved to another workspace emits');
check(/win\.connect\('notify::minimized'/.test(src), 'minimize / unminimize emits (since version 15)');
check(/if \(now !== opaque\) \{/.test(src), 'an actor opacity change emits only at the opaque edge');

if (failed) {
    print(`${failed} check(s) FAILED`);
    imports.system.exit(1);
}
print('all visibility checks passed');
