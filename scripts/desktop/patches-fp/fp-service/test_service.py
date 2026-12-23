import unittest
from q706f_fp_policy import Policy, Provider, HAT_SIZE, parse_policy
from q706f_fp_service import handle_request

OPEN = "enrol_provider = challenge-only\nallow_challenge_only = yes\n"


class ServiceTest(unittest.TestCase):
    def test_default_refuses_enrol(self):
        r = handle_request(Policy(), 1000, {"op": "token", "uid": 1000, "challenge": "01" * 8})
        self.assertFalse(r["ok"])

    def test_other_user_refused_unless_root(self):
        p = parse_policy(OPEN)
        self.assertFalse(handle_request(p, 1001, {"op": "token", "uid": 1000, "challenge": "01" * 8})["ok"])
        self.assertTrue(handle_request(p, 0, {"op": "token", "uid": 1000, "challenge": "01" * 8})["ok"])

    def test_challenge_only_token_returned(self):
        r = handle_request(parse_policy(OPEN), 1000, {"op": "token", "uid": 1000, "challenge": "07" * 8})
        self.assertTrue(r["ok"])
        self.assertEqual(len(bytes.fromhex(r["token"])), HAT_SIZE)

    def test_bad_input_and_unknown_op(self):
        p = parse_policy(OPEN)
        self.assertFalse(handle_request(p, 0, {"op": "token", "challenge": "01" * 8})["ok"])
        self.assertFalse(handle_request(p, 0, {"op": "token", "uid": 0, "challenge": "zz"})["ok"])
        self.assertFalse(handle_request(p, 0, {"op": "delete-all"})["ok"])

    def test_signed_provider_reports_not_wired(self):
        r = handle_request(Policy(enrol_provider=Provider.SIGNED), 0,
                           {"op": "token", "uid": 0, "challenge": "01" * 8})
        self.assertFalse(r["ok"])
        self.assertIn("not wired", r["error"])


if __name__ == "__main__":
    unittest.main()
