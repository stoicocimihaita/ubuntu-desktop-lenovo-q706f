"""Which account owns which finger id.

The goodixfp TA keeps every template in group 0 and does not know about Linux
users, so the service records the owner of each finger id it enrolled. The
file is root-owned (0600) and rewritten atomically.
"""
import json
import os
import tempfile

DEFAULT_PATH = "/var/lib/q706f-fp/owners.json"


class Owners:
    def __init__(self, path=DEFAULT_PATH):
        self.path = path
        try:
            with open(path) as f:
                raw = json.load(f)
            self.map = {int(k, 0): int(v) for k, v in raw.items()}
        except FileNotFoundError:
            self.map = {}

    def _save(self):
        d = os.path.dirname(self.path) or "."
        os.makedirs(d, mode=0o700, exist_ok=True)
        fd, tmp = tempfile.mkstemp(dir=d, prefix=".owners.")
        with os.fdopen(fd, "w") as f:
            json.dump({"0x%08x" % k: v for k, v in sorted(self.map.items())}, f)
            f.flush()
            os.fsync(f.fileno())
        os.chmod(tmp, 0o600)
        os.replace(tmp, self.path)

    def owner(self, fid):
        return self.map.get(fid)

    def add(self, fid, uid):
        self.map[fid] = uid
        self._save()

    def drop(self, fid):
        if self.map.pop(fid, None) is not None:
            self._save()

    def of(self, uid, present):
        """Finger ids owned by uid among those the TA reports."""
        return [f for f in present if self.map.get(f) == uid]
