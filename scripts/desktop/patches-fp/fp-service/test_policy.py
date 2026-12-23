import unittest
from q706f_fp_policy import (HAT_SIZE, Policy, Provider, ProviderUnavailable,
                             make_token, parse_policy)


class PolicyTest(unittest.TestCase):
    def test_default_is_signed_and_refuses(self):
        p = parse_policy("")
        self.assertIs(p.enrol_provider, Provider.SIGNED)
        self.assertFalse(p.allow_challenge_only)
        with self.assertRaises(ProviderUnavailable):
            make_token(p, b"\x01" * 8, "u")

    def test_challenge_only_refused_unless_opted_in(self):
        p = Policy(enrol_provider=Provider.CHALLENGE_ONLY)
        with self.assertRaises(ProviderUnavailable):
            make_token(p, b"\x01" * 8, "u")

    def test_challenge_only_opt_in_gives_69_bytes(self):
        p = parse_policy("enrol_provider = challenge-only\nallow_challenge_only = yes  # owner\n")
        tok = make_token(p, b"\x07" * 8, "u")
        self.assertEqual(len(tok), HAT_SIZE)
        self.assertEqual(tok[:8], b"\x07" * 8)
        self.assertEqual(tok[8:], bytes(HAT_SIZE - 8))

    def test_bad_challenge_size_rejected(self):
        p = parse_policy("enrol_provider = challenge-only\nallow_challenge_only = 1\n")
        with self.assertRaises(ValueError):
            make_token(p, b"\x01" * 7, "u")


if __name__ == "__main__":
    unittest.main()
