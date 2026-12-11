#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Host a viewer-tracking provider DLL directly and print its samples as NDJSON.

A development stand-in for `displayxr-cli tracking calibrate --watch --json`
that needs no registration: the CLI only finds providers registered under
HKLM (admin), while this loads a provider binary from a path, negotiates the
ABI (`xrt/xrt_tracking_plugin.h`, major 1), probes, describes, starts it and
prints one line per sample in the CLI's shape, until stdin closes or
--seconds elapse. Settings come from --set KEY=VALUE, then the environment
(`DXR_TRACKING_<ID>_<KEY>`, like the runtime), so the same knobs work.

The struct layouts below mirror xrt_tracking_plugin.h; the ABI asserts in that
header (sizes, the get_camera_pose slot) are what keep them honest, and
negotiate rejects any other major.

    python provider_host.py ../../_package/bin/DisplayXR-SimTracking.dll --set SOURCE=rig --seconds 10
"""

import argparse
import ctypes as C
import json
import os
import sys
import threading
import time

API_VERSION = 1
XRT_SUCCESS = 0

SAMPLE_EYES_VALID = 1 << 0
SAMPLE_TRACKING = 1 << 1
SAMPLE_CAMERA_VALID = 1 << 3


class CameraSample(C.Structure):
    _fields_ = [("camera_key", C.c_char * 128), ("left_dir", C.c_float * 3), ("left_distance_m", C.c_float),
                ("right_dir", C.c_float * 3), ("right_distance_m", C.c_float), ("reserved", C.c_uint32 * 8)]


class ViewerSample(C.Structure):
    _fields_ = [("struct_size", C.c_uint32), ("flags", C.c_uint32), ("capture_ns", C.c_int64),
                ("left_eye", C.c_float * 3), ("right_eye", C.c_float * 3), ("head_position", C.c_float * 3),
                ("head_orientation", C.c_float * 4), ("confidence", C.c_float), ("screen_hint", C.c_uint32),
                ("camera", CameraSample)]


class Sink(C.Structure):
    pass


PUSH_FN = C.CFUNCTYPE(None, C.POINTER(Sink), C.POINTER(ViewerSample))
Sink._fields_ = [("struct_size", C.c_uint32), ("reserved_0", C.c_uint32), ("push", PUSH_FN), ("ctx", C.c_void_p),
                 ("reserved", C.c_void_p * 4)]


class Geometry(C.Structure):
    _fields_ = [("struct_size", C.c_uint32), ("display_width_m", C.c_float), ("display_height_m", C.c_float),
                ("nominal_viewer_x_m", C.c_float), ("nominal_viewer_y_m", C.c_float),
                ("nominal_viewer_z_m", C.c_float)]


GET_SETTING_FN = C.CFUNCTYPE(C.c_bool, C.c_char_p, C.c_char_p, C.c_void_p, C.c_uint32)
GET_GEOMETRY_FN = C.CFUNCTYPE(C.c_int, C.POINTER(Geometry))


class HostIface(C.Structure):
    _fields_ = [("struct_size", C.c_uint32), ("host_api_version", C.c_uint32), ("get_setting", GET_SETTING_FN),
                ("get_display_geometry", GET_GEOMETRY_FN), ("get_camera_pose", C.c_void_p),
                ("reserved", C.c_void_p * 11)]


class ProviderInfo(C.Structure):
    _fields_ = [("struct_size", C.c_uint32), ("tracks", C.c_uint32), ("typical_latency_ns", C.c_int64),
                ("source", C.c_char * 128), ("camera_key", C.c_char * 128), ("reserved", C.c_uint32 * 8)]


PROBE_FN = C.CFUNCTYPE(C.c_int, C.POINTER(C.c_void_p))
DESCRIBE_FN = C.CFUNCTYPE(C.c_int, C.c_void_p, C.POINTER(ProviderInfo))
START_FN = C.CFUNCTYPE(C.c_int, C.c_void_p, C.POINTER(Sink))
STOP_FN = C.CFUNCTYPE(None, C.c_void_p)
STATUS_FN = C.CFUNCTYPE(C.c_int, C.c_void_p)


class PluginIface(C.Structure):
    _fields_ = [("struct_size", C.c_uint32), ("reserved_0", C.c_uint32), ("id", C.c_char_p),
                ("display_name", C.c_char_p), ("vendor", C.c_char_p), ("version", C.c_char_p), ("probe", PROBE_FN),
                ("describe", DESCRIBE_FN), ("start", START_FN), ("stop", STOP_FN), ("get_status", STATUS_FN),
                ("destroy", STOP_FN)]


def _assert_layout():
    p = C.sizeof(C.c_void_p)
    assert C.sizeof(HostIface) == 2 * 4 + 14 * p, "HostIface layout drifted from xrt_tracking_plugin.h"
    assert HostIface.get_camera_pose.offset == HostIface.get_display_geometry.offset + p


class Host:
    def __init__(self, dll_path, settings, geometry=(0.34, 0.2, 0.0, 0.0, 0.6)):
        _assert_layout()
        d = os.path.dirname(os.path.abspath(dll_path))
        self._dlldirs = []
        if hasattr(os, "add_dll_directory"):
            # The provider imports the runtime DLL: beside it, or one up (_package/bin/plugins -> _package/bin).
            for p in (d, os.path.dirname(d)):
                if os.path.isdir(p):
                    self._dlldirs.append(os.add_dll_directory(p))
        self.dll = C.CDLL(os.path.abspath(dll_path))
        self.settings = dict(settings)
        self.geometry = geometry
        self.id = None
        self.lock = threading.Lock()
        self.samples = []
        self.on_sample = None

        def get_setting(cid, key, buf, cap):
            cid, key = cid.decode(), key.decode()
            v = self.settings.get(key)
            if v is None:
                v = os.environ.get("DXR_TRACKING_%s_%s" % (cid.upper().replace("-", "_"), key))
            if v is None or cap == 0:
                if cap:
                    C.memset(buf, 0, 1)
                return False
            b = v.encode()[: cap - 1] + b"\0"
            C.memmove(buf, b, len(b))
            return True

        def get_geometry(g):
            w, h, x, y, z = self.geometry
            g.contents.display_width_m, g.contents.display_height_m = w, h
            g.contents.nominal_viewer_x_m, g.contents.nominal_viewer_y_m, g.contents.nominal_viewer_z_m = x, y, z
            return XRT_SUCCESS

        def push(sink, s):
            v = s.contents
            o = {"type": "sample", "capture_ns": v.capture_ns, "tracking": bool(v.flags & SAMPLE_TRACKING),
                 "confidence": round(v.confidence, 4),
                 "display": {"left_eye": [round(c, 6) for c in v.left_eye],
                             "right_eye": [round(c, 6) for c in v.right_eye]}}
            with self.lock:
                self.samples.append(o)
            if self.on_sample:
                self.on_sample(o)

        self._cb = (GET_SETTING_FN(get_setting), GET_GEOMETRY_FN(get_geometry), PUSH_FN(push))
        self.host = HostIface()
        self.host.struct_size = C.sizeof(HostIface)
        self.host.host_api_version = API_VERSION
        self.host.get_setting = self._cb[0]
        self.host.get_display_geometry = self._cb[1]
        self.sink = Sink()
        self.sink.struct_size = C.sizeof(Sink)
        self.sink.push = self._cb[2]

        neg = self.dll.xrtTrackingPluginNegotiate
        neg.argtypes = [C.c_uint32, C.POINTER(HostIface), C.POINTER(C.POINTER(PluginIface)), C.POINTER(C.c_uint32)]
        neg.restype = C.c_int
        out = C.POINTER(PluginIface)()
        ver = C.c_uint32(0)
        rc = neg(API_VERSION, C.byref(self.host), C.byref(out), C.byref(ver))
        if rc != XRT_SUCCESS or not out:
            raise RuntimeError("negotiate failed (xrt_result %d, provider major %d)" % (rc, ver.value))
        self.iface = out.contents
        self.id = self.iface.id.decode()
        self.inst = C.c_void_p()

    def probe(self):
        return self.iface.probe(C.byref(self.inst))

    def describe(self):
        info = ProviderInfo()
        info.struct_size = C.sizeof(ProviderInfo)
        rc = self.iface.describe(self.inst, C.byref(info)) if self.iface.describe else XRT_SUCCESS
        return rc, info.source.decode(errors="replace"), info.camera_key.decode(errors="replace")

    def start(self):
        return self.iface.start(self.inst, C.byref(self.sink))

    def stop(self):
        self.iface.stop(self.inst)

    def status(self):
        return self.iface.get_status(self.inst) if self.iface.get_status else 2


def stdin_closed_watch(ev):
    try:
        while sys.stdin.read(4096):
            pass
    except Exception:
        pass
    ev.set()


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("dll")
    ap.add_argument("--set", action="append", default=[], help="KEY=VALUE provider setting")
    ap.add_argument("--seconds", type=float, default=0.0, help="stop after this long (0 = until stdin closes)")
    a = ap.parse_args(argv)

    settings = dict(kv.split("=", 1) for kv in a.set)
    h = Host(a.dll, settings)
    out_lock = threading.Lock()

    def emit(o):
        with out_lock:
            sys.stdout.write(json.dumps(o) + "\n")
            sys.stdout.flush()

    if h.probe() != XRT_SUCCESS:
        emit({"type": "error", "error": "probe_declined", "reason": "provider '%s' declined its probe" % h.id})
        return 3
    _, source, cam = h.describe()
    emit({"type": "hello", "provider": h.id, "source": source, "camera_key": cam, "host": "provider_host.py"})
    seq = [0]

    def on_sample(o):
        seq[0] += 1
        o = dict(o, seq=seq[0])
        emit(o)

    h.on_sample = on_sample
    rc = h.start()
    if rc != XRT_SUCCESS:
        emit({"type": "error", "error": "start_failed", "reason": "start() returned %d" % rc})
        return 3
    done = threading.Event()
    if a.seconds <= 0:
        threading.Thread(target=stdin_closed_watch, args=(done,), daemon=True).start()
    try:
        done.wait(a.seconds if a.seconds > 0 else None)
    except KeyboardInterrupt:
        pass
    h.on_sample = None
    h.stop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
