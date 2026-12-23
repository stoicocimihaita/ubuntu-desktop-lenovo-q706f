#!/bin/bash
# Fingerprint stage 6 (first enrolment), one sub-step per run:
#   fp-stage6.sh 6a|6b|6c|6d|6e|6f|6g [fid] | enumerate | remove <fid>
# Plan and GO/NO-GO table: docs/amprenta-etapa6/PLAN-ETAPA6.md. Each sub-step needs the
# owner's approval. Run ONLY on the 7.3.4-fp kernel booted from RAM.
#
# Commands: the gfharness-s6 build (scripts/desktop/patches-fp/gfharness-p2) refuses
# anything outside DETECT 1000, INIT 1001, INIT_FINISHED 1005, PRE_ENROLL 1006, ENROLL
# 1007, CANCEL 1009, GET_AUTH_ID 1011, SAVE 1012, REMOVE 1013, SET_ACTIVE_GROUP 1014,
# ENUMERATE 1015, IRQ 1016, GET_DEV_INFO 1089 (class 1). Never 1003/1004/1053-1056,
# 1060-1062, 109, classes 2-4, keymaster64 or gatekeeper.
#
# Writes: only the rootfs. The TA's sealed files go under /var/lib/goodix-fp (through the
# supplicant), harness markers under /var/lib/goodix-fp/harness, this script's state under
# /var/lib/q706f/fp-stage6, the log to /var/log/q706f-fp-stage6.log. Nothing is deleted
# except by the REMOVE command of 6g / remove (and raw frames, if SAVE_FRAMES=1, which go to
# tmpfs and are deleted at the end of the run).
#
# Steps:
#   6a  SET_ACTIVE_GROUP, PRE_ENROLL only, CANCEL          expect: challenge != 0
#   6b  ENROLL with a corrupted challenge, no finger      expect: refused (1056)
#   6c  ENROLL challenge-only token + probe SAVE, CANCEL  GO/NO-GO: ENROLL 0 and SAVE 1047
#   6d  real enrolment (needs 6c = GO): touch/lift prompts until remaining=0, SAVE
#   6e  new session, ENUMERATE                            expect: count 1, same finger id
#   6f  after a reboot into the RAM kernel, ENUMERATE      expect: count 1
#   6g  REMOVE <fid> (default: the one 6d saved), ENUMERATE   expect: count 0
#       (then 6d again to enrol for stage 7)
set -u

STEP=${1:-}
ARG=${2:-}
GFH=${GFH:-/usr/local/sbin/gfharness-s6}
L=/var/log/q706f-fp-stage6.log
ST=/var/lib/q706f/fp-stage6
FP=/var/lib/goodix-fp
WINDOW=${WINDOW:-300}

case "$STEP" in
6a|6b|6c|6d|6e|6f|6g|enumerate|remove) ;;
*) echo "usage: $0 6a|6b|6c|6d|6e|6f|6g [fid] | enumerate | remove <fid>"; exit 64 ;;
esac

uname -r | grep -q -- '-fp$' || { echo "not the fp kernel ($(uname -r)), abort"; exit 1; }
[ "$(id -u)" = 0 ] || { echo "run as root"; exit 1; }
[ -x "$GFH" ] || { echo "missing $GFH (build gfharness-p2 first)"; exit 1; }

mkdir -p "$ST" "$FP"
# Everything to the log; only the operator lines (">>>", RESULT, GATE, REFUSED, step
# headers) also to the console.
exec 3>&1
exec >>"$L" 2>&1
say() { echo "$*"; echo "$*" >&3; }

say "===== stage 6 step $STEP ${ARG:+($ARG) }-- $(date -Is) -- $(uname -r) ====="
"$GFH" --help 2>&1 | head -1

need() {	# need <state file> <expected first word> <message>
	if [ "$(cut -d' ' -f1 "$ST/$1" 2>/dev/null)" != "$2" ]; then
		say "STOP: $3 (state $ST/$1: $(cat "$ST/$1" 2>/dev/null || echo missing))"
		exit 2
	fi
}
case "$STEP" in
6b) need step-6a OK "6a has not passed" ;;
6c) need step-6b OK "6b has not passed" ;;
6d) need gate-6c GO "the 6c gate is not GO" ;;
esac

# The finger to remove (6g: default = the one 6d saved), checked before anything starts.
if [ "$STEP" = 6g ] || [ "$STEP" = remove ]; then
	FID=${ARG:-}
	[ -z "$FID" ] && [ "$STEP" = 6g ] && FID=$(cut -d' ' -f1 "$ST/enrolled-fid" 2>/dev/null)
	case "$FID" in
	0x[0-9a-fA-F]*|[1-9]*) ;;
	*) say "STOP: give a non-zero finger id (6g <fid> / remove <fid>)"; exit 64 ;;
	esac
fi

# Snapshot of the TA's store, once, before stage 6 first touches it.
if [ ! -e "$ST/goodix-fp-before.tar" ]; then
	ls -laR "$FP" > "$ST/before.txt" 2>&1
	tar -C / -cf "$ST/goodix-fp-before.tar" "${FP#/}"
	say "snapshot: $ST/goodix-fp-before.tar, $ST/before.txt"
fi

set -x
modprobe goodix_fp_spi; modprobe qseecomtee
ls -la /dev/goodix_fp /dev/tee0 /dev/teepriv0
dmesg | tail -n 5

SP=; LD=
cleanup() {
	set +e
	# End of the holder's stdin lets "--load" return and close its session itself.
	pkill -P $$ -x sleep 2>/dev/null
	for _ in 1 2 3 4 5; do [ -n "$LD" ] && kill -0 "$LD" 2>/dev/null || break; sleep 1; done
	[ -n "$LD" ] && kill "$LD" 2>/dev/null
	sleep 2
	[ -n "$SP" ] && kill "$SP" 2>/dev/null
	sleep 1
	[ -n "${FRAMES:-}" ] && rm -rf -- "$FRAMES"
}
trap cleanup EXIT

# Supplicant and TA, as in stage 5 (the holder is released by the trap).
"$GFH" --supp 0 serve > /var/log/q706f-gfh-supp.log 2>&1 &
SP=$!; sleep 3
sleep 1200 | "$GFH" --load goodixfp > /var/log/q706f-gfh-load.log 2>&1 &
LD=$!; sleep 5
cat /var/log/q706f-gfh-supp.log /var/log/q706f-gfh-load.log
grep -q "listener 28672 registered" /var/log/q706f-gfh-supp.log &&
	grep -q "loaded 'goodixfp'" /var/log/q706f-gfh-load.log ||
	{ set +x; say "STOP: supplicant or TA load failed (see $L)"; exit 3; }
sync

# Raw IRQ frames (fingerprint images): off unless SAVE_FRAMES=1, then tmpfs only.
OPTS=()
FRAMES=
if [ "${SAVE_FRAMES:-0}" = 1 ]; then
	FRAMES=$(mktemp -d /run/q706f-fp-frames.XXXXXX)
	OPTS+=(--save-frames "$FRAMES")
fi

run() {	# run <timeout> <gfharness args...>; console gets the operator lines
	local t=$1; shift
	timeout "$t" "$GFH" "${OPTS[@]}" "$@" goodixfp 2>&1 |
		tee -a "$L" | grep --line-buffered -E '^(>>>|RESULT|GATE)|REFUSED' >&3
	return "${PIPESTATUS[0]}"
}

RC=0
case "$STEP" in
6a)
	run 60 --step6a; RC=$?
	[ $RC = 0 ] && echo "OK $(date -Is)" > "$ST/step-6a" || echo "FAIL rc=$RC $(date -Is)" > "$ST/step-6a"
	;;
6b)
	run 60 --step6b; RC=$?
	[ $RC = 0 ] && echo "OK $(date -Is)" > "$ST/step-6b" || echo "FAIL rc=$RC $(date -Is)" > "$ST/step-6b"
	;;
6c)
	run 60 --step6c; RC=$?
	case $RC in
	0) echo "GO $(date -Is)" > "$ST/gate-6c" ;;
	1) echo "NO-GO $(date -Is)" > "$ST/gate-6c" ;;
	*) echo "INCONCLUSIVE rc=$RC $(date -Is)" > "$ST/gate-6c" ;;
	esac
	set +x
	say "6c gate: $(cat "$ST/gate-6c")"
	[ $RC = 0 ] || say "STOP: stage 6 ends here (plan s.4); do not run 6d"
	set -x
	;;
6d)
	set +x
	say ">>> enrolment window ${WINDOW} s: touch the sensor when asked, lift fully, shift slightly, repeat"
	set -x
	run $((WINDOW + 120)) --enroll-loop "$WINDOW"; RC=$?
	FID=$(grep -a '^RESULT enroll: OK' "$L" | tail -n 1 | sed -n 's/.*finger=\(0x[0-9a-f]*\).*/\1/p')
	if [ $RC = 0 ] && [ -n "$FID" ]; then
		echo "$FID $(date -Is)" > "$ST/enrolled-fid"
		set +x; say "enrolled finger $FID (saved in $ST/enrolled-fid)"; set -x
	fi
	;;
6e|6f|enumerate)
	run 60 --enumerate; RC=$?
	;;
6g|remove)
	run 60 --remove "$FID"; RC=$?
	run 60 --enumerate
	;;
esac
set +x

sync
say "step $STEP: harness exit code $RC"
dmesg | tail -n 60
tail -n 40 /var/log/q706f-gfh-supp.log

# What is on disk now (names, sizes, hashes; contents are sealed by the TA).
say "----- $FP after step $STEP -----"
ls -laR "$FP" | tee /dev/fd/3
find "$FP" -type f -print0 | sort -z | xargs -0 -r sha256sum | tee /dev/fd/3
say "undo: protocol = '$0 remove <fid>' (6g); full = stop gfharness, then"
say "      rm -rf $FP/data/vendor_de/0/fpdata  (or restore $ST/goodix-fp-before.tar), reboot"
say "log: $L"
exit $RC
