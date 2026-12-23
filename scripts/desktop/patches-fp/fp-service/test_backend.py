import unittest
from q706f_fp_backend import Backend, BackendError, EnrolIncomplete, parse_fid


class Fake:
    def __init__(self, rc=0, out=""):
        self.rc, self.out, self.calls = rc, out, []

    def __call__(self, args, timeout=None):
        self.calls.append(args)
        class R: pass
        r = R(); r.returncode = self.rc; r.stdout = self.out
        return r


class BackendTest(unittest.TestCase):
    def test_enumerate_parses_real_harness_format(self):
        f = Fake(out="  enrolled: 2\nRESULT enumerate: count=2 group0:0x00000005 group0:0x0a0b0c0d\n")
        b = Backend(run=f)
        self.assertEqual(b.enumerate(), [5, 0x0a0b0c0d])
        self.assertEqual(f.calls[-1], ["--enumerate", "goodixfp"])

    def test_enumerate_empty(self):
        self.assertEqual(Backend(run=Fake(out="RESULT enumerate: count=0\n")).enumerate(), [])

    def test_enumerate_without_result_line_fails(self):
        with self.assertRaises(BackendError):
            Backend(run=Fake(out="")).enumerate()

    def test_remove_refuses_zero_and_passes_hex_id(self):
        f = Fake(out="RESULT remove: OK (finger 0x00000005)\n")
        b = Backend(run=f)
        with self.assertRaises(BackendError):
            b.remove(0)
        b.remove(5)
        self.assertEqual(f.calls[-1], ["--remove", "0x00000005", "goodixfp"])

    def test_remove_needs_ok_line(self):
        with self.assertRaises(BackendError):
            Backend(run=Fake(rc=1, out="RESULT remove: FAILED (1013 x)\n")).remove(5)

    def test_enroll_loop_returns_fid(self):
        f = Fake(out="RESULT enroll: OK group=0 finger=0x1234abcd\n")
        self.assertEqual(Backend(run=f).enroll_loop(120), 0x1234ABCD)
        self.assertEqual(f.calls[-1], ["--enroll-loop", "120", "goodixfp"])

    def test_enroll_loop_incomplete_and_failure(self):
        with self.assertRaises(EnrolIncomplete):
            Backend(run=Fake(rc=3, out="RESULT enroll: NOT COMPLETE (window over, remaining=4)\n")).enroll_loop()
        with self.assertRaises(BackendError):
            Backend(run=Fake(rc=1, out="RESULT enroll: SAVE FAILED 1 x\n")).enroll_loop()

    def test_enroll_window_bounds(self):
        with self.assertRaises(BackendError):
            Backend(run=Fake()).enroll_loop(5)

    def test_no_raw_command_ids(self):
        with self.assertRaises(BackendError):
            Backend(run=Fake())._call("cmd", 1003)

    def test_parse_fid(self):
        self.assertEqual(parse_fid("0x10"), 16)
        for bad in (0, "0", -1, "0x100000000"):
            with self.assertRaises(BackendError):
                parse_fid(bad)


if __name__ == "__main__":
    unittest.main()
