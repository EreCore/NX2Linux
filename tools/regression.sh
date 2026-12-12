#!/bin/bash
# Full sandbox regression of NX2Linux (PC, not hardware): host unit tests,
# interactive terminal under the Civ VII and MKW profiles, Development
# Bridge under both, network + pacman, guest runtime tests (wake, exitwait).
# Prints one summary line per part; exit 1 if any part failed.
set -uo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
Q="$ROOT/toolchain/host/usr/bin/qemu-aarch64-static -cpu cortex-a78ae"
cd "$ROOT/sandbox" || exit 1
export NX2SIM_SD=${NX2SIM_SD:-$PWD/sd}
fail=0
part() { echo "== $1: $2"; case "$2" in *FAILED*) fail=1;; esac; }
test_ctest() {
	local output
	if output=$(ctest --test-dir "$ROOT/build-$1" --output-on-failure 2>&1); then
		part "ctest $1" "$(grep 'tests passed' <<< "$output")"
	else
		printf '%s\n' "$output"
		part "ctest $1" "FAILED"
	fi
}
test_terminal() {
	local name=$1 expected=$2 output
	shift 2
	if output=$(env "$@" 2>&1) && grep -q "^${expected} of ${expected} checks passed" <<< "$output"; then
		part "$name" "$expected of $expected checks passed"
	else
		printf '%s\n' "$output"
		part "$name" "FAILED"
	fi
}
test_ctest host
test_ctest sim
for prof in civ7 mkw; do
	extra=""; [ $prof = civ7 ] && extra="NX2SIM_DATA=anywhere"
	test_terminal "Terminal $prof" 33 NX2SIM_PROFILE=$prof $extra timeout 900 $Q "$ROOT/build-sim/term/nx2term"
	if r=$(env NX2SIM_PROFILE=$prof $extra bash "$ROOT/tools/test-bridge.sh" 2>&1) && [ "$(grep -c '^OK' <<< "$r")" = 17 ]; then
		part "Bridge $prof" "17/17"
	else
		printf '%s\n' "$r"
		part "Bridge $prof" "FAILED"
	fi
done
test_terminal Network 23 NX2SIM_PROFILE=mkw NX2TERM_NET=1 NX2TERM_NET_ONLY=1 timeout 1200 $Q "$ROOT/build-sim/term/nx2term"
if [ -x "$ROOT/build-guest/wake" ] && [ -x "$ROOT/build-guest/exitwait" ]; then
	r=$(env NX2SIM_PROFILE=mkw NX2RUN_COPY=$ROOT/build-guest/wake=/usr/local/bin/wake,$ROOT/build-guest/exitwait=/usr/local/bin/exitwait \
		timeout 300 $Q "$ROOT/build-sim/rt/nx2run" /usr/bin/bash -c 'wake >/dev/null && echo WAKE-OK; timeout 20 exitwait; echo "EXIT-$?"; timeout 20 exitwait abort; echo "ABORT-$?"' 2>&1)
	echo "$r" | grep -q WAKE-OK && echo "$r" | grep -q EXIT-3 && echo "$r" | grep -q ABORT-134 && part "runtime wake/exitwait" "passed" || part "runtime wake/exitwait" "FAILED"
fi
# parts of one mapping with other rights, then fork (0.5.0: the snapshot read
# a PROT_NONE part -> the whole process ended); build: rt/tests/guest/mprotfork.c
if [ -x "$ROOT/build-guest/mprotfork" ]; then
	r=$(env NX2SIM_PROFILE=mkw NX2RUN_COPY=$ROOT/build-guest/mprotfork=/usr/local/bin/mprotfork timeout 120 $Q "$ROOT/build-sim/rt/nx2run" /usr/local/bin/mprotfork 2>&1)
	echo "$r" | grep -q 'child 0, parent sees m\[1\]=x' && part "mprotect of parts + fork" "passed" || part "mprotect of parts + fork" "FAILED"
fi
# fork without exec that keeps running while its parent execs (P2-16 variant,
# 0.5: the parent's new program was overwritten or the pair deadlocked),
# process substitution (needs /dev/fd), the old way (child execs at once)
r=$(env NX2SIM_PROFILE=mkw timeout 300 $Q "$ROOT/build-sim/rt/nx2run" /usr/bin/bash -c \
	'( sleep 2; echo child-alive; ls / >/dev/null; echo child-done ) & exec /usr/bin/bash -c "for i in \$(seq 1 40); do md5sum /usr/lib/libc.so.6 >/dev/null || echo FAILED; sleep 0.1; done; echo parent-ok"' 2>&1)
echo "$r" | grep -q child-done && echo "$r" | grep -q parent-ok && ! echo "$r" | grep -q FAILED && part "fork without exec + exec" "passed" || part "fork without exec + exec" "FAILED"
r=$(env NX2SIM_PROFILE=mkw timeout 300 $Q "$ROOT/build-sim/rt/nx2run" /usr/bin/bash -c \
	'n=0; while read l; do n=$((n+l)); done < <(seq 1 50); echo "sum=$n"; ( sleep 2; for i in 1 2 3; do ls /usr/lib >/dev/null; done; echo child-ok ) & exec /usr/bin/qdbus6 --help' 2>&1)
echo "$r" | grep -q sum=1275 && echo "$r" | grep -q child-ok && echo "$r" | grep -q -i usage && part "process substitution, fork+exec qdbus6" "passed" || part "process substitution, fork+exec qdbus6" "FAILED"
exit $fail
