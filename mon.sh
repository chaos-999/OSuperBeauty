#!/bin/bash
D=/tmp/opencode/final-ext4fix-run
for side in rv la; do
(
  f=$D/os_serial_out_$side.txt
  while [ ! -f "$f" ]; do sleep 1; done
  prev=""
  while true; do
    line=$(grep -aE 'TEST GROUP (START|END)|kill hackbench|cleanup |panic|All tests' "$f" 2>/dev/null | tail -1)
    if [ "$line" != "$prev" ]; then
      echo "$(date '+%F %T.%N') $side $line" >> $D/mon-$side.log
      prev="$line"
    fi
    sleep 2
  done
) &
done
wait
