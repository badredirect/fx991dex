#!/bin/sh
# Verified ROM dumper: each 4K chunk is read TWICE and accepted only if the
# two independent reads are byte-identical. This rejects the silent-corruption
# chunks (0x8000 fills / 0xFF tails) the plain dumper accepted.
#
# Run on the Pi:  nohup sh /root/verify_dump.sh > /root/verify.log 2>&1 &
P="-b gpio --reset-pin 5 --test-pin 13 --clk-low-ns 15 --clk-high-ns 1200"
PW="--password FFFF,FFFF,7379,6771,5961,4753,4143,3137,2329,1719,1113,2307"
cd /root/uEASE-RPi4 || exit 1
OUT=/root/dump_verified.bin
rm -f "$OUT"
TOTAL=64
n=0
for addr in $(seq 0 4096 258048); do
  n=$((n+1))
  pct=$((n*100/TOTAL))
  printf "[%2d/%d %3d%%] 0x%05X: " "$n" "$TOTAL" "$pct" "$addr"
  tries=0
  while :; do
    tries=$((tries+1))
    rm -f /tmp/a.bin /tmp/b.bin
    build/uease $P $PW --no-run read /tmp/a.bin -s "$addr" -n 4096 >/dev/null 2>&1
    build/uease $P $PW --no-run read /tmp/b.bin -s "$addr" -n 4096 >/dev/null 2>&1
    sa=$(stat -c%s /tmp/a.bin 2>/dev/null)
    sb=$(stat -c%s /tmp/b.bin 2>/dev/null)
    if [ "$sa" = "4096" ] && [ "$sb" = "4096" ] && cmp -s /tmp/a.bin /tmp/b.bin; then
      cat /tmp/a.bin >> "$OUT"
      printf "! (2 reads agree, %d tries)\n" "$tries"
      break
    fi
    printf "X"
    [ "$tries" -ge 40 ] && { printf " GIVEUP\n"; break; }
  done
done
echo "done"
ls -la "$OUT"
md5sum "$OUT"
