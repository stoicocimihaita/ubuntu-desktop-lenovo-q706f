"""q706f fingerprint enrolment service.

Listens on a root-owned UNIX socket (mode 0660, group fprint). Requests are
JSON lines. Only the owner of a user's account, or root, may act for that user
(SO_PEERCRED).

Ops:
  {"op":"enrol","uid":U[,"window":S]}  policy gate, then one enrolment session
  {"op":"list","uid":U}                 finger ids of U that the TA still has
  {"op":"remove","uid":U,"fid":F}       remove a finger id owned by U
  {"op":"token","uid":U,"challenge":H}  policy token only (no sensor; for tests)
One sensor operation at a time; others get "busy".
"""
import json
import logging
import os
import socket
import socketserver
import struct
import sys
import threading

import q706f_fp_backend as be
import q706f_fp_owners as own
import q706f_fp_policy as pol

log = logging.getLogger("q706f-fp")
DEFAULT_SOCK = "/run/q706f-fp/fp.sock"
DEFAULT_POLICY = "/etc/q706f-fp/policy"


class Context:
    """What the request handler needs; built once by the server."""

    def __init__(self, policy, backend=None, owners=None, session=None):
        self.policy = policy
        self.backend = backend
        self.owners = owners
        self.session = session or (lambda: _NullSession())
        self.lock = threading.Lock()


class _NullSession:
    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False


def _check_peer(peer_uid, req):
    user_uid = req.get("uid")
    if not isinstance(user_uid, int) or isinstance(user_uid, bool) or user_uid < 0:
        return None, {"ok": False, "error": "uid required"}
    if peer_uid != 0 and peer_uid != user_uid:
        log.warning("refused %s: peer uid %s for uid %s", req.get("op"), peer_uid, user_uid)
        return None, {"ok": False, "error": "not allowed for this user"}
    return user_uid, None


def handle_request(ctx, peer_uid, req):
    """Pure logic, testable without a socket. Returns a response dict."""
    if isinstance(ctx, pol.Policy):          # policy-only use (token op)
        ctx = Context(ctx)
    op = req.get("op")
    if op not in ("enrol", "list", "remove", "token"):
        return {"ok": False, "error": "unknown op"}
    uid, err = _check_peer(peer_uid, req)
    if err:
        return err

    if op == "token":
        try:
            challenge = bytes.fromhex(req.get("challenge", ""))
            token = pol.make_token(ctx.policy, challenge, str(uid))
        except (pol.ProviderUnavailable, ValueError) as e:
            return {"ok": False, "error": str(e)}
        return {"ok": True, "token": token.hex()}

    if op == "enrol":
        try:
            pol.authorize_enrolment(ctx.policy, str(uid))
        except pol.ProviderUnavailable as e:
            return {"ok": False, "error": str(e)}

    if ctx.backend is None or ctx.owners is None:
        return {"ok": False, "error": "sensor backend not available"}
    if not ctx.lock.acquire(blocking=False):
        return {"ok": False, "error": "busy"}
    try:
        with ctx.session():
            if op == "enrol":
                window = req.get("window", 300)
                if not isinstance(window, int):
                    return {"ok": False, "error": "bad window"}
                fid = ctx.backend.enroll_loop(window)
                ctx.owners.add(fid, uid)
                log.warning("enrolled finger 0x%08x for uid %s (challenge-only)", fid, uid)
                return {"ok": True, "fid": "0x%08x" % fid}
            present = ctx.backend.enumerate()
            if op == "list":
                fids = present if peer_uid == 0 and req.get("all") else ctx.owners.of(uid, present)
                return {"ok": True, "fids": ["0x%08x" % f for f in fids]}
            # remove
            try:
                fid = be.parse_fid(req.get("fid", ""))
            except (be.BackendError, ValueError):
                return {"ok": False, "error": "bad fid"}
            if ctx.owners.owner(fid) != uid and peer_uid != 0:
                return {"ok": False, "error": "not your finger"}
            if fid not in present:
                ctx.owners.drop(fid)
                return {"ok": False, "error": "no such finger"}
            ctx.backend.remove(fid)
            ctx.owners.drop(fid)
            log.info("removed finger 0x%08x (uid %s, by %s)", fid, uid, peer_uid)
            return {"ok": True}
    except be.BackendError as e:
        return {"ok": False, "error": str(e)}
    finally:
        ctx.lock.release()


class Handler(socketserver.StreamRequestHandler):
    def handle(self):
        cred = self.request.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED,
                                       struct.calcsize("3i"))
        _, uid, _ = struct.unpack("3i", cred)
        line = self.rfile.readline(4096)
        try:
            req = json.loads(line)
        except ValueError:
            resp = {"ok": False, "error": "bad json"}
        else:
            resp = handle_request(self.server.ctx, uid, req)
        self.wfile.write((json.dumps(resp) + "\n").encode())


class Server(socketserver.ThreadingUnixStreamServer):
    allow_reuse_address = True

    def __init__(self, path, ctx):
        if os.path.exists(path):
            os.unlink(path)
        super().__init__(path, Handler)
        self.ctx = ctx
        os.chmod(path, 0o660)


def load_policy(path):
    try:
        with open(path) as f:
            return pol.parse_policy(f.read())
    except FileNotFoundError:
        return pol.Policy()


def main():
    logging.basicConfig(level=logging.INFO, stream=sys.stderr)
    sock = os.environ.get("Q706F_FP_SOCK", DEFAULT_SOCK)
    os.makedirs(os.path.dirname(sock), exist_ok=True)
    policy = load_policy(os.environ.get("Q706F_FP_POLICY", DEFAULT_POLICY))
    log.info("listening on %s, provider %s, challenge-only %s", sock,
             policy.enrol_provider.value, policy.allow_challenge_only)
    ctx = Context(policy, backend=be.Backend(), owners=own.Owners(),
                  session=lambda: be.TaSession())
    with Server(sock, ctx) as srv:
        srv.serve_forever()


if __name__ == "__main__":
    main()
