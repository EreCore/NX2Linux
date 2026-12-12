#!/bin/bash
# End-to-end test of the Development Bridge in the sandbox (127.0.0.1):
# pairing (wrong code refused, second pairing refused), INFO, EXEC in the
# guest, PUT/GET with SHA-256, path escapes refused, .nro staged, wrong key
# refused. Exit 0 only if every check holds.
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT/sandbox" || exit 1
export NX2SIM_SD=${NX2SIM_SD:-$PWD/sd}
test_dir=$(mktemp -d) || exit 1
T=$test_dir
export XDG_CONFIG_HOME=$test_dir/config
key=$XDG_CONFIG_HOME/nx2dev/127.0.0.1.key
app_dir=$NX2SIM_SD/switch/NX2Linux
trap 'rm -rf -- "$test_dir"' EXIT
N="python3 -I $ROOT/tools/nx2dev"; fail=0
check() { if eval "$2"; then echo "OK    $1"; else echo "FAILED $1"; fail=1; fi; }
if ss -ltn 2>/dev/null | grep -q ":47360 "; then echo "port 47360 in use (is another sandbox running?)"; exit 2; fi
rm -rf -- "$app_dir/bridge" "$app_dir/update"
NX2_BRIDGE_TEST=120 timeout 180 ../toolchain/host/usr/bin/qemu-aarch64-static -cpu cortex-a78ae \
  ../build-sim/rt/nx2run x > "$T/run.txt" 2>&1 &
for i in $(seq 1 40); do grep -q "^BRIDGE" "$T/run.txt" && break; sleep 1; done
CODE=$(grep "^BRIDGE" "$T/run.txt" | awk '{print $NF}')
check "pairing code displayed" '[ ${#CODE} = 26 ]'
check "incorrect pairing code rejected" '! $N pair 127.0.0.1 AAAAAAAAAAAAAAAAAAAAAAAAAA >/dev/null 2>&1'
check "pairing" '$N pair 127.0.0.1 $CODE >/dev/null'
check "second pairing attempt rejected" '! $N pair 127.0.0.1 $CODE >/dev/null 2>&1'
check "INFO" '$N info 127.0.0.1 | grep -q "^version="'
check "EXEC in the guest" '[ "$($N exec 127.0.0.1 "echo \$((6*7)); uname -m" | head -2 | tr "\n" " ")" = "42 aarch64 " ]'
head -c 300000 /dev/urandom > "$T/blob"
check "PUT with SHA-256" '$N put 127.0.0.1 "$T/blob" app/test/blob.bin | grep -q " ok$"'
check "download matches upload" '$N get 127.0.0.1 app/test/blob.bin "$T/blob2" >/dev/null && cmp -s "$T/blob" "$T/blob2"'
for p in ../etc/passwd app/../../x /etc/passwd app/a/../../b sdmc:/hbmenu.nro diag/./x; do
  check "path rejected: $p" '! $N get 127.0.0.1 "$p" "$T/x" >/dev/null 2>&1'
done
check "NRO staged instead of overwritten" '$N put 127.0.0.1 "$T/blob" app/NX2Linux-dev.nro >/dev/null && $N ls 127.0.0.1 app/update | grep -q NX2Linux-dev.nro'
cp "$key" "$T/key"; head -c 32 /dev/urandom > "$key"
check "wrong key refused" '! $N info 127.0.0.1 >/dev/null 2>&1'
cp "$T/key" "$key"
check "audit log" '$N log 127.0.0.1 | grep -q "bridge 13012 command PUT"'
rm -rf -- "$app_dir/update" "$app_dir/test"
wait $! || fail=1
exit $fail
