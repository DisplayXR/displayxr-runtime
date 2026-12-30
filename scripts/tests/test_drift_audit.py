#!/usr/bin/env python3
"""Unit tests for scripts/drift_audit.py's existing-issue lookup.

Hermetic: the gh calls are stubbed, nothing touches the network.

    python3 scripts/tests/test_drift_audit.py
"""
from __future__ import annotations

import json
import sys
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import drift_audit as da  # noqa: E402

MARK = da.ISSUE_MARKER


def issue(number: int, title: str = da.ISSUE_TITLE, body: str | None = None) -> dict:
    return {"number": number, "title": title, "body": f"{MARK}\n\nfindings" if body is None else body}


class PickMarkedIssue(unittest.TestCase):
    def test_none_open(self):
        self.assertIsNone(da.pick_marked_issue([], da.ISSUE_TITLE))

    def test_marker_matched_in_body(self):
        # The whole point: the marker is an HTML comment that GitHub search does
        # not index, so the match must happen on the body client-side.
        self.assertEqual(da.pick_marked_issue([issue(7)], da.ISSUE_TITLE), "7")

    def test_same_title_without_marker_is_not_ours(self):
        self.assertIsNone(da.pick_marked_issue([issue(7, body="hand-written")], da.ISSUE_TITLE))

    def test_null_body(self):
        self.assertIsNone(da.pick_marked_issue([{"number": 3, "title": da.ISSUE_TITLE, "body": None}],
                                               da.ISSUE_TITLE))

    def test_per_repo_and_aggregate_kept_apart(self):
        # displayxr-runtime holds both kinds; both carry the marker.
        issues = [issue(10), issue(11, title=da.AGGREGATE_ISSUE_TITLE)]
        self.assertEqual(da.pick_marked_issue(issues, da.ISSUE_TITLE), "10")
        self.assertEqual(da.pick_marked_issue(issues, da.AGGREGATE_ISSUE_TITLE), "11")

    def test_duplicates_pick_newest_stably(self):
        issues = [issue(5), issue(18), issue(9)]
        self.assertEqual(da.pick_marked_issue(issues, da.ISSUE_TITLE), "18")


class EmitIssue(unittest.TestCase):
    def run_emit(self, list_result, emit=da.emit_issue, arg=None):
        calls = []

        def fake(args):
            calls.append(args)
            if args[:2] == ["issue", "list"]:
                return list_result
            return (0, "", "")

        with mock.patch.object(da, "_gh_full", side_effect=fake), mock.patch("builtins.print"):
            ok = emit("displayxr-cef-host", [da.Finding("displayxr-cef-host", "pin", "x")]) if arg is None \
                else emit(arg)
        return ok, calls

    def test_updates_existing_instead_of_creating(self):
        ok, calls = self.run_emit((0, json.dumps([issue(4), issue(11)]), ""))
        self.assertTrue(ok)
        self.assertEqual(calls[1][:3], ["issue", "edit", "11"])
        self.assertFalse(any(c[:2] == ["issue", "create"] for c in calls))

    def test_lookup_does_not_use_search(self):
        _, calls = self.run_emit((0, "[]", ""))
        self.assertNotIn("--search", calls[0])
        self.assertIn("body", calls[0][calls[0].index("--json") + 1])

    def test_creates_when_none_open(self):
        ok, calls = self.run_emit((0, "[]", ""))
        self.assertTrue(ok)
        self.assertEqual(calls[1][:2], ["issue", "create"])

    def test_list_failure_opens_nothing(self):
        ok, calls = self.run_emit((1, "", "HTTP 403"))
        self.assertFalse(ok)
        self.assertEqual(len(calls), 1)

    def test_aggregate_updates_its_own_issue(self):
        listing = json.dumps([issue(2585), issue(2600, title=da.AGGREGATE_ISSUE_TITLE)])
        ok, calls = self.run_emit(
            (0, listing, ""),
            emit=da.emit_aggregate_issue,
            arg={"displayxr-cef-host": [da.Finding("displayxr-cef-host", "pin", "x")]},
        )
        self.assertTrue(ok)
        self.assertEqual(calls[1][:3], ["issue", "edit", "2600"])


class SpecFloor(unittest.TestCase):
    """``drift_audit.py spec-floor`` (browser-pvt#491) against a fake runtime.

    Fake history: weave reaches spec 8 at v2.8.0 and 24 only on HEAD (unreleased);
    app_share appears at v2.62.0.
    """

    TAGS = ["v2.0.0", "v2.7.2", "v2.8.0", "v2.61.0", "v2.62.0", "v2.70.0"]
    SPECS = {
        "weave": {"v2.0.0": 3, "v2.7.2": 6, "v2.8.0": 8, "v2.61.0": 20, "v2.62.0": 21, "v2.70.0": 22, "HEAD": 24},
        "app_share": {"v2.62.0": 1, "v2.70.0": 1, "HEAD": 1},
    }

    def run_cmd(self, header: str | None, *extra: str) -> tuple[int, str]:
        import io
        import tempfile
        from contextlib import redirect_stderr, redirect_stdout

        def fake_spec(ext, ref="HEAD"):
            return self.SPECS.get(ext, {}).get(ref)

        argv = list(extra)
        with tempfile.TemporaryDirectory() as d:
            if header is not None:
                p = Path(d) / "req.h"
                p.write_text(header)
                argv = ["--scan", str(p), *argv]
            out, err = io.StringIO(), io.StringIO()
            with mock.patch.object(da, "list_tags", return_value=list(reversed(self.TAGS))), \
                 mock.patch.object(da, "runtime_spec", side_effect=fake_spec), \
                 redirect_stdout(out), redirect_stderr(err):
                try:
                    rc = da.spec_floor_main(argv)
                except SystemExit as e:  # argparse
                    rc = e.code
        return rc, out.getvalue() + err.getvalue()

    REQ = "#define XR_DXR_weave_SPEC_VERSION 8\n#define XR_DXR_app_share_SPEC_VERSION 1\n"

    def test_floor_is_the_latest_requirement(self):
        rc, out = self.run_cmd(self.REQ)
        self.assertEqual(rc, 0, out)
        self.assertIn("XR_DXR_weave spec 8: first released in v2.8.0", out)
        self.assertIn("spec floor: v2.62.0 (XR_DXR_app_share spec 1)", out)

    def test_declared_equal_passes(self):
        self.assertEqual(self.run_cmd(self.REQ, "--declared", "2.62.0")[0], 0)

    def test_declared_higher_passes(self):
        # A behaviour floor above the spec floor is legitimate.
        self.assertEqual(self.run_cmd(self.REQ, "--declared", "2.70.0")[0], 0)

    def test_declared_lower_fails(self):
        rc, out = self.run_cmd(self.REQ, "--declared", "2.61.0")
        self.assertEqual(rc, 1)
        self.assertIn("is below the spec floor v2.62.0", out)

    def test_unreleased_requirement_fails(self):
        rc, out = self.run_cmd("#define XR_DXR_weave_SPEC_VERSION 24\n", "--declared", "9.0.0")
        self.assertEqual(rc, 1)
        self.assertIn("no release does yet", out)

    def test_above_head_and_gone_fail(self):
        self.assertEqual(self.run_cmd(None, "--require", "weave=25")[0], 1)
        self.assertEqual(self.run_cmd(None, "--require", "nonesuch=1")[0], 1)

    def test_cannot_decide_is_exit_2(self):
        self.assertEqual(self.run_cmd("no defines here\n")[0], 2)
        self.assertEqual(self.run_cmd(None)[0], 2)
        self.assertEqual(self.run_cmd(self.REQ, "--declared", "2.62")[0], 2)
        with mock.patch.object(da, "list_tags", return_value=[]):
            self.assertEqual(da.spec_floor_main(["--require", "weave=8"]), 2)

    def test_audit_and_gate_share_the_derivation(self):
        with mock.patch.object(da, "runtime_spec", side_effect=lambda e, r="HEAD": self.SPECS.get(e, {}).get(r)):
            self.assertEqual(da.spec_floor_for("weave", 8, self.TAGS), ("ok", "v2.8.0"))
            self.assertEqual(da.spec_floor_for("weave", 24, self.TAGS), ("unreleased", ""))
            self.assertEqual(da.spec_floor_for("weave", 25, self.TAGS), ("unsatisfiable", "24"))
            self.assertEqual(da.spec_floor_for("nonesuch", 1, self.TAGS), ("gone", ""))

if __name__ == "__main__":
    unittest.main()
