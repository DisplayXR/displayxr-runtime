"""One weave_qa analysis on the GPU at a time, across processes (standard library only, so
its tests run where OpenCV and CUDA are not installed)."""

import os


class gpu_lock:
    """One weave_qa analysis on the GPU at a time, across processes. Two at once (a run's report
    while the simulated selftest analysed, 12-07) both hung for good in nvJPEG's decode; each
    alone takes under a minute. A lock file the OS releases when its holder exits or dies."""

    def __init__(self, log=print, path=None):
        import tempfile
        self.path = path or os.path.join(tempfile.gettempdir(), "weave_qa_gpu.lock")
        self.log, self.f = log, None

    def __enter__(self):
        import time
        self.f = open(self.path, "a+")
        told = False
        while True:
            try:
                if os.name == "nt":
                    import msvcrt
                    self.f.seek(0)
                    msvcrt.locking(self.f.fileno(), msvcrt.LK_NBLCK, 1)
                else:
                    import fcntl
                    fcntl.flock(self.f.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
                return self
            except OSError:
                if not told:
                    self.log("another weave_qa analysis is using the GPU; waiting for it to finish")
                    told = True
                time.sleep(0.5)

    def __exit__(self, *exc):
        try:
            if os.name == "nt":
                import msvcrt
                self.f.seek(0)
                msvcrt.locking(self.f.fileno(), msvcrt.LK_UNLCK, 1)
            else:
                import fcntl
                fcntl.flock(self.f.fileno(), fcntl.LOCK_UN)
        except OSError:
            pass
        self.f.close()
        return False
