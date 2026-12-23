#!/bin/sh
# Alternates psmsgr-bench 1.1.2 and 1.2.0. Installs nothing, changes no setting.
set -eu
cd "$(dirname "$0")"
mkdir -p out
for v in 1.1.2 1.2.0; do mkdir -p root-$v; for p in libpsmsgr1 psmsgr-tools; do dpkg -x ${p}_${v}_armhf.deb root-$v; done; done
b() { v=$1; shift; o=$1; shift; LD_LIBRARY_PATH="$PWD/root-$v/usr/lib/arm-linux-gnueabihf" "$@" "$PWD/root-$v/usr/bin/psmsgr-bench" --csv $X > "out/$o-$v-$r.csv"; }
for r in 1 2 3; do
  if [ $((r % 2)) = 1 ]; then order="1.1.2 1.2.0"; else order="1.2.0 1.1.2"; fi
  for v in $order; do
    X="--iterations 30000 --seconds 4"; b $v fifo chrt -f 50
    X="--batch 100 --iterations 1000 --seconds 1"; b $v batch env
  done
done
