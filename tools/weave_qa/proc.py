"""Process setup for Weave QA runs (Windows; no-ops elsewhere).

keep_awake():       no sleep and no screen-off while the run lasts (SetThreadExecutionState).
pin_performance():  high priority on the performance cores (--pin; off by default). The SR eye
                    tracker runs on the CPU, but with the analysis in C++ (native/) pinning gave
                    no gain: 20 s live runs with the tracker on analysed 571/600 frames pinned,
                    591 and 595/600 not (2026-12-03).
"""
import ctypes
import sys

_ES_CONTINUOUS, _ES_SYSTEM_REQUIRED, _ES_DISPLAY_REQUIRED = 0x80000000, 0x1, 0x2


def keep_awake():
    """Keep the PC and the panel on until the process ends. -> True if set."""
    if sys.platform != "win32":
        return False
    k = ctypes.WinDLL("kernel32")
    k.SetThreadExecutionState.restype = ctypes.c_uint32
    k.SetThreadExecutionState.argtypes = [ctypes.c_uint32]
    return bool(k.SetThreadExecutionState(_ES_CONTINUOUS | _ES_SYSTEM_REQUIRED | _ES_DISPLAY_REQUIRED))


def performance_mask():
    """Affinity mask of the logical CPUs on the highest efficiency class (P-cores), or None when
    every core is the same class (nothing to choose) or the query fails."""
    if sys.platform != "win32":
        return None
    k = ctypes.windll.kernel32
    n = ctypes.c_uint32(0)
    k.GetLogicalProcessorInformationEx(0, None, ctypes.byref(n))        # RelationProcessorCore
    buf = ctypes.create_string_buffer(n.value)
    if not n.value or not k.GetLogicalProcessorInformationEx(0, buf, ctypes.byref(n)):
        return None
    raw, off, cores = buf.raw, 0, []
    while off < n.value:
        size = int.from_bytes(raw[off + 4:off + 8], "little")
        eff = raw[off + 9]                                               # PROCESSOR_RELATIONSHIP.EfficiencyClass
        group = int.from_bytes(raw[off + 40:off + 42], "little")
        mask = int.from_bytes(raw[off + 32:off + 40], "little")          # GroupMask[0].Mask
        if group == 0:
            cores.append((eff, mask))
        off += size
    if not cores or len({e for e, _ in cores}) < 2:
        return None
    top = max(e for e, _ in cores)
    m = 0
    for e, mask in cores:
        if e == top:
            m |= mask
    return m or None


def pin_performance():
    """High priority on the P-cores. -> description of what was set."""
    if sys.platform != "win32":
        return "not Windows: left alone"
    # typed: untyped ctypes passes the -1 pseudo-handle as a 32-bit int and both calls then fail
    # with ERROR_INVALID_HANDLE (found 2026-12-03: an earlier "pinned" test had pinned nothing)
    k = ctypes.WinDLL("kernel32", use_last_error=True)
    k.GetCurrentProcess.restype = ctypes.c_void_p
    k.SetPriorityClass.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
    k.SetProcessAffinityMask.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
    h = k.GetCurrentProcess()
    pri = "high priority" if k.SetPriorityClass(h, 0x80) else f"priority unchanged (error {ctypes.get_last_error()})"
    m = performance_mask()
    if m is None:
        return pri + ", all cores (one core class)"
    if k.SetProcessAffinityMask(h, m):
        return pri + f", performance cores (mask 0x{m:x})"
    return pri + f", all cores (affinity error {ctypes.get_last_error()})"
