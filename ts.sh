#!/bin/bash
D=/tmp/opencode/final-ext4fix-run
for side in rv la; do
  ( setsid -f python3 /tmp/opencode/ts_file.py $D/os_serial_out_$side.txt $D/timed-$side.log >/dev/null 2>&1 < /dev/null ) &
done
wait
