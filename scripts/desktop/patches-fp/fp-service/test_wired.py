import os
import tempfile
import unittest

from q706f_fp_backend import BackendError, EnrolIncomplete
from q706f_fp_owners import Owners
from q706f_fp_policy import Policy, parse_policy
from q706f_fp_service import Context, handle_request

OPEN = parse_policy("enrol_provider = challenge-only\nallow_challenge_only = yes\n")


class FakeBackend:
    def __init__(self):
        self.present, self.next_fid, self.calls, self.fail = [], 0x100, [], None

    def enroll_loop(self, window=300):
        self.calls.append(("enroll", window))
        if self.fail:
            raise self.fail
        fid = self.next_fid; self.next_fid += 1
        self.present.append(fid)
        return fid

    def enumerate(self):
        self.calls.append(("enumerate",))
        return list(self.present)

    def remove(self, fid):
        self.calls.append(("remove", fid))
        self.present.remove(fid)


class Sess:
    entered = 0
    def __enter__(self):
        Sess.entered += 1
        return self
    def __exit__(self, *e):
        return False


class WiredTest(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.path = os.path.join(self.dir.name, "owners.json")
        self.be = FakeBackend()
        self.ctx = Context(OPEN, backend=self.be, owners=Owners(self.path), session=Sess)

    def tearDown(self):
        self.dir.cleanup()

    def test_default_policy_never_touches_sensor(self):
        ctx = Context(Policy(), backend=self.be, owners=Owners(self.path), session=Sess)
        r = handle_request(ctx, 1000, {"op": "enrol", "uid": 1000})
        self.assertFalse(r["ok"])
        self.assertIn("not wired", r["error"])
        self.assertEqual(self.be.calls, [])

    def test_enrol_records_owner_and_persists(self):
        r = handle_request(self.ctx, 1000, {"op": "enrol", "uid": 1000, "window": 120})
        self.assertEqual(r, {"ok": True, "fid": "0x00000100"})
        self.assertEqual(self.be.calls, [("enroll", 120)])
        self.assertEqual(Owners(self.path).owner(0x100), 1000)
        self.assertEqual(os.stat(self.path).st_mode & 0o777, 0o600)

    def test_list_shows_only_own_fingers(self):
        handle_request(self.ctx, 1000, {"op": "enrol", "uid": 1000})
        handle_request(self.ctx, 1001, {"op": "enrol", "uid": 1001})
        self.assertEqual(handle_request(self.ctx, 1000, {"op": "list", "uid": 1000})["fids"], ["0x00000100"])
        self.assertEqual(len(handle_request(self.ctx, 0, {"op": "list", "uid": 0, "all": True})["fids"]), 2)

    def test_remove_only_own_finger(self):
        handle_request(self.ctx, 1000, {"op": "enrol", "uid": 1000})
        r = handle_request(self.ctx, 1001, {"op": "remove", "uid": 1001, "fid": "0x100"})
        self.assertEqual(r["error"], "not your finger")
        self.assertNotIn(("remove", 0x100), self.be.calls)
        self.assertTrue(handle_request(self.ctx, 1000, {"op": "remove", "uid": 1000, "fid": "0x100"})["ok"])
        self.assertIsNone(Owners(self.path).owner(0x100))

    def test_remove_zero_refused(self):
        r = handle_request(self.ctx, 0, {"op": "remove", "uid": 0, "fid": "0"})
        self.assertEqual(r["error"], "bad fid")

    def test_other_peer_cannot_act_for_user(self):
        self.assertFalse(handle_request(self.ctx, 1001, {"op": "list", "uid": 1000})["ok"])
        self.assertFalse(handle_request(self.ctx, 1001, {"op": "enrol", "uid": 1000})["ok"])
        self.assertEqual(self.be.calls, [])

    def test_backend_errors_reported_and_lock_released(self):
        self.be.fail = EnrolIncomplete("enrolment not complete (window over)")
        r = handle_request(self.ctx, 1000, {"op": "enrol", "uid": 1000})
        self.assertFalse(r["ok"])
        self.assertIn("not complete", r["error"])
        self.be.fail = None
        self.assertTrue(handle_request(self.ctx, 1000, {"op": "enrol", "uid": 1000})["ok"])

    def test_busy_when_locked(self):
        self.ctx.lock.acquire()
        try:
            self.assertEqual(handle_request(self.ctx, 1000, {"op": "list", "uid": 1000})["error"], "busy")
        finally:
            self.ctx.lock.release()

    def test_bool_uid_rejected(self):
        self.assertFalse(handle_request(self.ctx, 0, {"op": "list", "uid": True})["ok"])


if __name__ == "__main__":
    unittest.main()
