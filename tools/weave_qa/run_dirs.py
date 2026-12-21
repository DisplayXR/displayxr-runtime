"""The run folders under %TEMP%/weave_qa: a lock that marks a folder as in use, and the start-up
clean-up that keeps the newest N (standard library only, so its tests run without OpenCV and CUDA).

A 24/7 rig makes a run folder a minute; nothing removed them (48 GB on one PC, 12-15). The clean-up
never touches a folder another weave_qa process is still writing: each run holds a lock file in its
folder that the OS releases when the process exits or dies, like gpu_lock."""

import os
import shutil
import tempfile
import time

LOCK_NAME = ".in_use"
_HELD = []                      # open lock files of this process's run folders: held until it exits


def root():
    return os.path.join(tempfile.gettempdir(), "weave_qa")


def _lock(f):
    """Lock byte 0 of an open file without waiting; OSError when someone else holds it."""
    f.seek(0)
    if os.name == "nt":
        import msvcrt
        msvcrt.locking(f.fileno(), msvcrt.LK_NBLCK, 1)
    else:
        import fcntl
        fcntl.flock(f.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)


def _unlock(f):
    try:
        f.seek(0)
        if os.name == "nt":
            import msvcrt
            msvcrt.locking(f.fileno(), msvcrt.LK_UNLCK, 1)
        else:
            import fcntl
            fcntl.flock(f.fileno(), fcntl.LOCK_UN)
    except OSError:
        pass


def hold(path):
    """Mark a run folder as in use for as long as this process runs."""
    f = open(os.path.join(path, LOCK_NAME), "a+")
    try:
        _lock(f)
    except OSError:
        f.close()
        raise
    _HELD.append(f)


def in_use(path):
    """True when a live process holds the folder's lock."""
    p = os.path.join(path, LOCK_NAME)
    if not os.path.exists(p):
        return False
    try:
        f = open(p, "a+")
    except OSError:
        return True
    try:
        _lock(f)
    except OSError:
        f.close()
        return True
    _unlock(f)
    f.close()
    return False


def prune(keep, log=print, base=None, min_age_s=3600.0, now=None):
    """Delete all but the newest `keep` run folders in base (default %TEMP%/weave_qa). Never a folder
    in use, or one changed in the last min_age_s (a run started by an older weave_qa holds no
    lock). keep <= 0 keeps everything. -> the folders deleted."""
    if keep is None or keep <= 0:
        return []
    base = base or root()
    try:
        names = os.listdir(base)
    except OSError:
        return []
    now = time.time() if now is None else now
    dirs = []
    for n in names:
        p = os.path.join(base, n)
        try:
            if os.path.isdir(p) and not os.path.islink(p):
                dirs.append((os.stat(p).st_mtime, p))
        except OSError:
            continue
    dirs.sort(reverse=True)                                  # newest first
    gone = []
    for mtime, p in dirs[keep:]:
        if now - mtime < min_age_s or in_use(p):
            continue
        shutil.rmtree(p, ignore_errors=True)
        if not os.path.exists(p):
            gone.append(p)
    if gone:
        log(f"removed {len(gone)} old run folder(s) from {base}, keeping the newest {keep}")
    return gone


def release_all():
    """Let go of every lock this process holds (tests: a held lock file cannot be deleted on Windows)."""
    while _HELD:
        f = _HELD.pop()
        _unlock(f)
        f.close()
