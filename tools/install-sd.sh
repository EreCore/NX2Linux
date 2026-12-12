#!/bin/bash
# Installs a tested NX2Linux build on the console's SD card (mounted on the PC; NX2_SD_MOUNT).
#   install-sd.sh dev|release <build dir> [--disk <disk dir>]
# - writes every file as <name>.part, verifies it by reading it back from the
#   card with O_DIRECT (not from the page cache), then renames it
# - backs up a previous file of the same name to /switch/NX2Linux/backup/<time>/
# - dev and release have different file names (NX2Linux-dev.nro / NX2Linux.nro);
#   one never replaces the other
# - writes /switch/NX2Linux/SHA256SUMS-<profile> and a local log
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
PROFILE=${1:?dev|release}
BUILD=${2:?build dir}
DISK=""
[ "${3:-}" = "--disk" ] && DISK=${4:?disk dir}
SD=${NX2_SD_MOUNT:-/run/media/$USER/SWITCH2}   # mount point of the SD card
[ -d "$SD/switch" ] || { echo "SD card not mounted ($SD, see NX2_SD_MOUNT)"; exit 1; }
case "$PROFILE" in
  dev) NRO=NX2Linux-dev.nro ;;
  release) NRO=NX2Linux.nro ;;
  *) echo "profile: dev or release"; exit 1 ;;
esac
DEST=$SD/switch/NX2Linux
STAMP=$(date +%Y%m%d-%H%M%S)
LOG=$ROOT/logs/install-$PROFILE-$STAMP.log
mkdir -p "$ROOT/logs" "$DEST"
exec > >(tee "$LOG") 2>&1

need=$(du -sb "$BUILD/$NRO" ${DISK:+"$DISK"} | awk '{s+=$1} END {print s}')
free=$(df -B1 --output=avail "$SD" | tail -1)
echo "needed $((need >> 20)) MiB, free $((free >> 20)) MiB"
[ "$free" -gt $((need + (1 << 30))) ] || { echo "not enough space"; exit 1; }

direct_sha() { dd if="$1" iflag=direct bs=4M status=none | sha256sum | cut -d' ' -f1; }

put() {   # put <source> <target relative to $DEST>
  local src=$1 rel=$2 dst=$DEST/$2
  local want; want=$(sha256sum "$src" | cut -d' ' -f1)
  mkdir -p "$(dirname "$dst")"
  if [ -f "$dst" ]; then
    if [ "$(direct_sha "$dst")" = "$want" ]; then echo "unchanged    $rel"; echo "$want  $rel" >> "$SUMS.new"; return; fi
    mkdir -p "$DEST/backup/$STAMP/$(dirname "$rel")"
    cp -p "$dst" "$DEST/backup/$STAMP/$rel" && sync
    echo "backed up    $rel -> backup/$STAMP/$rel"
  fi
  cp "$src" "$dst.part"
  sync -f "$dst.part"
  local got; got=$(direct_sha "$dst.part")
  if [ "$got" != "$want" ]; then echo "ERROR checksum $rel: $got != $want"; rm -f "$dst.part"; exit 1; fi
  mv -f "$dst.part" "$dst"
  sync -f "$dst"
  echo "installed    $rel  $want"
  echo "$want  $rel" >> "$SUMS.new"
}

SUMS=$DEST/SHA256SUMS-$PROFILE
: > "$SUMS.new"
put "$BUILD/$NRO" "$NRO"
if [ -n "$DISK" ]; then
  for f in "$DISK"/root.[0-9][0-9][0-9]; do put "$f" "disk/$(basename "$f")"; done
fi
# dev: the bring-up ladder in its own folder (Sphaira lists /switch/<dir>/*.nro)
if [ "$PROFILE" = dev ] && ls "$BUILD"/NX2Linux-Stage[0-9].nro >/dev/null 2>&1; then
  mkdir -p "$SD/switch/NX2Linux-Stages"
  for f in "$BUILD"/NX2Linux-Stage[0-9].nro; do
    t=$SD/switch/NX2Linux-Stages/$(basename "$f"); want=$(sha256sum "$f" | cut -d' ' -f1)
    cp "$f" "$t.part"; sync -f "$t.part"
    [ "$(direct_sha "$t.part")" = "$want" ] || { echo "ERROR checksum $t"; rm -f "$t.part"; exit 1; }
    mv -f "$t.part" "$t"; sync -f "$t"
    echo "installed    ../NX2Linux-Stages/$(basename "$f")  $want"
    echo "$want  ../NX2Linux-Stages/$(basename "$f")" >> "$SUMS.new"
  done
fi
# keep entries of files this run did not touch (e.g. the disk on an NRO-only update)
if [ -f "$SUMS" ]; then
  while read -r sum rel; do grep -q "  $rel\$" "$SUMS.new" || echo "$sum  $rel" >> "$SUMS.new"; done < "$SUMS"
fi
mv -f "$SUMS.new" "$SUMS"
sync
echo "check (read back directly from the card):"
(cd "$DEST" && while read -r sum rel; do
   got=$(direct_sha "$rel"); [ "$got" = "$sum" ] && echo "OK  $rel" || { echo "WRONG  $rel"; exit 1; }
 done < "$SUMS")
python3 -I "$ROOT/tools/nro-info.py" "$DEST/$NRO" 2>/dev/null || true
echo "log: $LOG"
