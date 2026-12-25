#!/bin/sh
# Quick connectivity test: tries to talk to the chip, reports pass/fail
P="-b gpio --reset-pin 5 --test-pin 13 --clk-low-ns 80 --clk-high-ns 80"
PW="--password FFFF,FFFF,7379,6771,5961,4753,4143,3137,2329,1719,1113,2307"
cd /root/uEASE-RPi4 || exit 1
while true; do
  result=$(build/uease $P $PW --no-run probe 2>&1)
  if echo "$result" | grep -q "target ID"; then
    echo "$(date +%H:%M:%S)  OK  chip connected"
  else
    echo "$(date +%H:%M:%S)  FAIL"
  fi
  sleep 1
done