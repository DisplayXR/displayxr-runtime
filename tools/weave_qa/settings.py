#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Weave QA, saved settings: stop retyping the same flags every run.

    weave_qa.py --live 60 --guide --levels dim --ffmpeg C:\\tools\\ffmpeg.exe --panel-id p15-a \\
                --save-settings desk          (runs, and remembers these flags as "desk")
    weave_qa.py --settings desk               (the same run; any flag typed now still wins)
    weave_qa.py --settings desk --repeat 5
    weave_qa.py --settings desk --sweep 4     (a typed mode replaces the saved one: this sweeps)
    weave_qa.py --settings desk --unset guide (leave a saved flag out of this run, e.g. an on/off one)
    python settings.py list | show NAME | delete NAME

Only the flags that differ from weave_qa.py's defaults are saved, and never the ones that are
about one run (--out, --note, --replay, --save-baseline, --baseline, --check, ...). The file is
plain JSON in %LOCALAPPDATA%\\DisplayXR\\weave_qa\\settings\\NAME.json. A saved name that no longer
matches a flag (the tool changed) is ignored with a warning rather than breaking the run.
"""
import argparse
import json
import os
import re
import sys

DIR = os.path.join(os.environ.get("LOCALAPPDATA") or os.path.expanduser("~"), "DisplayXR", "weave_qa", "settings")

# Flags about ONE run, or about settings themselves: never saved.
PER_RUN = {"out", "note", "replay", "save_baseline", "baseline", "check", "calibrate", "settings",
           "save_settings", "unset", "sim", "sim_switch", "no_report"}
NAME_RE = re.compile(r"^[A-Za-z0-9_.-]{1,64}$")
# What kind of run it is: one typed on the command line replaces every saved one, so a saved
# --live cannot quietly win over a typed --sweep.
MODES = {"live", "sweep", "positions"}


def path_of(name, directory=None):
    directory = directory or DIR    # read at call time, so a patched DIR (tests) applies
    if not NAME_RE.match(name or ""):
        raise ValueError(f"settings name {name!r}: letters, digits, '-', '_' and '.' only")
    return os.path.join(directory, f"{name}.json")


def to_save(args, defaults):
    """The parsed args that differ from the parser's defaults, minus per-run flags. JSON-safe."""
    out = {}
    for k, v in vars(args).items():
        if k in PER_RUN or k not in defaults or v == defaults[k]:
            continue
        out[k] = list(v) if isinstance(v, tuple) else v
    return out


def save(name, values, directory=None):
    directory = directory or DIR    # read at call time, so a patched DIR (tests) applies
    os.makedirs(directory, exist_ok=True)
    p = path_of(name, directory)
    with open(p, "w", encoding="utf-8") as f:
        json.dump({"name": name, "flags": values}, f, indent=2, sort_keys=True)
    return p


def load(name, directory=None):
    p = path_of(name, directory)
    if not os.path.isfile(p):
        have = ", ".join(names(directory)) or "none saved yet"
        raise FileNotFoundError(f"no saved settings {name!r} ({have}); save some with --save-settings {name}")
    with open(p, encoding="utf-8") as f:
        return json.load(f).get("flags", {})


def names(directory=None):
    directory = directory or DIR    # read at call time, so a patched DIR (tests) applies
    if not os.path.isdir(directory):
        return []
    return sorted(os.path.splitext(n)[0] for n in os.listdir(directory) if n.endswith(".json"))


def as_flags(values):
    """{'levels': 'dim', 'sweep': 4.0, 'guide': True} -> '--guide --levels dim --sweep 4.0' (for the log)."""
    parts = []
    for k in sorted(values):
        v = values[k]
        flag = "--" + k.replace("_", "-")
        if v is True:
            parts.append(flag)
        elif v is False or v is None:
            continue
        elif isinstance(v, list):
            parts.append(f"{flag} {'x'.join(str(x) for x in v)}")
        else:
            parts.append(f"{flag} {v}")
    return " ".join(parts)


def apply(parser, argv, directory=None, log=print):
    """Parse argv with saved settings as the defaults: --settings NAME loads them, anything typed
    still wins, --save-settings NAME stores what this run used. -> the parsed namespace."""
    pre = argparse.ArgumentParser(add_help=False)
    pre.add_argument("--settings")
    pre.add_argument("--save-settings")
    pre.add_argument("--unset", action="append", default=[])
    known, rest = pre.parse_known_args(argv)
    defaults = {a.dest: a.default for a in parser._actions if a.dest != "help"}
    if known.settings:
        saved = load(known.settings, directory)
        unknown = sorted(k for k in saved if k not in defaults)
        if unknown:
            log(f"settings {known.settings!r}: ignored {', '.join(unknown)} (no such flag any more)")
        use = {k: (tuple(v) if isinstance(defaults.get(k), tuple) and isinstance(v, list) else v)
               for k, v in saved.items() if k in defaults}
        dropped = []
        typed_modes = typed(parser, rest) & MODES
        if typed_modes:
            dropped += [k for k in sorted(use) if k in MODES and k not in typed_modes]
        for k in (u.lstrip("-").replace("-", "_") for u in known.unset):
            if k in use:
                dropped.append(k)
            else:
                log(f"settings {known.settings!r}: --unset {k.replace('_', '-')} ignored (not a saved flag)")
        for k in dropped:
            del use[k]
        parser.set_defaults(**use)
        log(f"settings {known.settings!r}: {as_flags(use) or '(nothing saved)'}"
            + (f" (left out: {', '.join(sorted(set(dropped)))})" if dropped else ""))
    a = parser.parse_args(argv)
    if known.save_settings:
        p = save(known.save_settings, to_save(a, defaults), directory)
        log(f"saved these flags as {known.save_settings!r}: {as_flags(to_save(a, defaults)) or '(all defaults)'} -> {p}")
    return a


def typed(parser, argv):
    """The dests of the options actually typed in argv, with argparse's abbreviations resolved
    (--swe 4 is --sweep 4) the way the parser itself resolves them (review on #3001)."""
    by_opt = {o: act.dest for act in parser._actions for o in act.option_strings}
    out = set()
    for tok in argv:
        opt = tok.split("=", 1)[0]
        if opt in by_opt:
            out.add(by_opt[opt])
        elif opt.startswith("--") and len(opt) > 2 and getattr(parser, "allow_abbrev", True):
            hits = {d for o, d in by_opt.items() if o.startswith(opt)}
            if len(hits) == 1:
                out |= hits
    return out


def add_args(ap):
    ap.add_argument("--settings", metavar="NAME", help="start from the flags saved as NAME (typed flags still win)")
    ap.add_argument("--save-settings", metavar="NAME", help="remember this run's flags (not the per-run ones) as NAME")
    ap.add_argument("--unset", metavar="FLAG", action="append", default=[],
                    help="leave this saved flag out of this run (repeatable), e.g. --unset no-preflight "
                         "(or --unset=--no-preflight)")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("list")
    s = sub.add_parser("show")
    s.add_argument("name")
    d = sub.add_parser("delete")
    d.add_argument("name")
    a = ap.parse_args(argv)
    if a.cmd == "list":
        for n in names():
            print(f"{n:<20} {as_flags(load(n))}")
        return 0
    if a.cmd == "show":
        print(as_flags(load(a.name)))
        return 0
    os.remove(path_of(a.name))
    print("deleted", a.name)
    return 0


if __name__ == "__main__":
    sys.exit(main())
