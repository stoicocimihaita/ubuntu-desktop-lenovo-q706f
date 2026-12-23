"""Enrolment policy for the q706f fingerprint service.

Providers supply the 69-byte token (HAT) that goodixfp requires at enrolment.
- signed: Gatekeeper-signed HAT. NOT WIRED (needs owner approval: it talks to
  Gatekeeper/Keymaster, which keep persistent TrustZone state).
- challenge-only: unsigned 69-byte HAT as the public libfprint goodixqsee
  driver does. Off by default; opt-in via the policy file; every use is logged.
"""
import logging
from dataclasses import dataclass
from enum import Enum

log = logging.getLogger("q706f-fp")

HAT_SIZE = 69


class Provider(Enum):
    SIGNED = "signed"
    CHALLENGE_ONLY = "challenge-only"


class ProviderUnavailable(Exception):
    pass


@dataclass
class Policy:
    enrol_provider: Provider = Provider.SIGNED   # default: signed only
    allow_challenge_only: bool = False           # owner opt-in, default OFF


def parse_policy(text: str) -> Policy:
    p = Policy()
    for raw in text.splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line or "=" not in line:
            continue
        key, value = (s.strip() for s in line.split("=", 1))
        if key == "enrol_provider":
            p.enrol_provider = Provider(value)
        elif key == "allow_challenge_only":
            p.allow_challenge_only = value.lower() in ("1", "yes", "true")
    return p


def signed_token(challenge: bytes) -> bytes:
    """Gatekeeper-signed HAT. Not wired: see module docstring."""
    raise ProviderUnavailable("signed provider is not wired (owner approval pending)")


def challenge_only_token(challenge: bytes) -> bytes:
    """69 bytes: the challenge, no signature (public libfprint fallback)."""
    if len(challenge) != 8:
        raise ValueError("challenge must be 8 bytes")
    return challenge + bytes(HAT_SIZE - len(challenge))


def authorize_enrolment(policy: Policy, user: str) -> Provider:
    """Gate for enrolment paths that build the token elsewhere (the harness
    makes the challenge-only HAT itself). Raises unless the policy allows it."""
    if policy.enrol_provider is Provider.SIGNED:
        signed_token(b"")          # raises: not wired
    if not policy.allow_challenge_only:
        raise ProviderUnavailable("challenge-only enrolment is disabled in policy")
    log.warning("enrolment by challenge-only token for user %s (not a signed credential proof)", user)
    return Provider.CHALLENGE_ONLY


def make_token(policy: Policy, challenge: bytes, user: str) -> bytes:
    authorize_enrolment(policy, user)
    return challenge_only_token(challenge)
