"""Sensor backend for the q706f fingerprint service (profile 2, goodixfp).

Talks to the TA only through the verified harness binary (gfharness-s6), in
allow-listed sub-commands. The harness itself guards the TA command ids.

Enrolment: the harness runs PRE_ENROLL and ENROLL in one TA session and builds
the challenge-only 69-byte token itself, so no token is passed in from here.
The caller (the service) must check the enrolment policy BEFORE calling
enroll_loop(); this module does not decide whether enrolment is allowed.

The TA always works in group 0: it does not separate users. Ownership of
finger ids is kept by the service (q706f_fp_owners), not here.

Nothing here writes outside the harness's own paths (/var/lib/goodix-fp).
"""
import re
import subprocess
import time

HARNESS = "/usr/local/sbin/gfharness-s6"
TA_NAME = "goodixfp"
ALLOWED = {"enumerate", "enroll-loop", "remove"}   # no raw command IDs from callers

_ENUM_RE = re.compile(r"group(\d+):(0x[0-9a-fA-F]+)")
_ENROLL_OK_RE = re.compile(r"^RESULT enroll: OK group=(\d+) finger=(0x[0-9a-fA-F]+)", re.M)


class BackendError(Exception):
    pass


class EnrolIncomplete(BackendError):
    pass


def parse_fid(value):
    """Finger id from an int or a decimal/0x string; 0 and negatives refused."""
    fid = value if isinstance(value, int) else int(str(value), 0)
    if fid <= 0 or fid > 0xFFFFFFFF:
        raise BackendError("finger id must be 1..0xffffffff")
    return fid


class Backend:
    def __init__(self, run=None, harness=HARNESS, timeout=300):
        self._run = run or self._default_run
        self.harness = harness
        self.timeout = timeout

    def _default_run(self, args, timeout=None):
        return subprocess.run([self.harness] + args, capture_output=True, text=True,
                              timeout=timeout or self.timeout)

    def _call(self, sub, *args, timeout=None):
        if sub not in ALLOWED:
            raise BackendError("sub-command not allowed: %s" % sub)
        argv = ["--" + sub] + [str(a) for a in args] + [TA_NAME]
        res = self._run(argv, timeout=timeout) if timeout else self._run(argv)
        return res

    def enumerate(self):
        res = self._call("enumerate")
        if res.returncode != 0:
            raise BackendError("enumerate failed (exit %d)" % res.returncode)
        for line in res.stdout.splitlines():
            if line.startswith("RESULT enumerate: count="):
                fids = [int(f, 16) for g, f in _ENUM_RE.findall(line) if g == "0"]
                return sorted(set(fids))
        raise BackendError("enumerate: no RESULT line")

    def remove(self, fid):
        fid = parse_fid(fid)
        res = self._call("remove", "0x%08x" % fid)
        if res.returncode != 0 or "RESULT remove: OK" not in res.stdout:
            raise BackendError("remove 0x%08x failed (exit %d)" % (fid, res.returncode))

    def enroll_loop(self, window=300):
        """One enrolment session; returns the new finger id. Policy is the caller's job."""
        if not 30 <= int(window) <= 600:
            raise BackendError("window must be 30..600 s")
        res = self._call("enroll-loop", int(window), timeout=int(window) + 120)
        m = _ENROLL_OK_RE.search(res.stdout or "")
        if res.returncode == 0 and m:
            return int(m.group(2), 16)
        if res.returncode == 3:
            raise EnrolIncomplete("enrolment not complete (window over)")
        raise BackendError("enroll-loop failed (exit %d)" % res.returncode)


class TaSession:
    """Supplicant + loaded TA for the duration of a with-block (as fp-stage6.sh does).

    The holder ("--load", stdin kept open) keeps the TA loaded; closing its stdin
    lets it close the session itself.
    """

    def __init__(self, harness=HARNESS, popen=subprocess.Popen, settle=(3, 5), log_dir="/var/log"):
        self.harness, self.popen, self.settle, self.log_dir = harness, popen, settle, log_dir
        self.supp = self.load = None

    def __enter__(self):
        self._supp_log = open("%s/q706f-fp-supp.log" % self.log_dir, "a")
        self._load_log = open("%s/q706f-fp-load.log" % self.log_dir, "a")
        self.supp = self.popen([self.harness, "--supp", "0", "serve"],
                               stdout=self._supp_log, stderr=subprocess.STDOUT)
        time.sleep(self.settle[0])
        self.load = self.popen([self.harness, "--load", TA_NAME], stdin=subprocess.PIPE,
                               stdout=self._load_log, stderr=subprocess.STDOUT)
        time.sleep(self.settle[1])
        if self.supp.poll() is not None or self.load.poll() is not None:
            self.__exit__(None, None, None)
            raise BackendError("supplicant or TA load failed (see %s)" % self.log_dir)
        return self

    def __exit__(self, *exc):
        if self.load is not None:
            try:
                self.load.stdin.close()
                self.load.wait(timeout=5)
            except Exception:
                self.load.kill()
        if self.supp is not None:
            time.sleep(2 if self.settle[0] else 0)
            self.supp.terminate()
            try:
                self.supp.wait(timeout=5)
            except Exception:
                self.supp.kill()
        for f in (getattr(self, "_supp_log", None), getattr(self, "_load_log", None)):
            if f:
                f.close()
        return False
