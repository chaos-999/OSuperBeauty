#!/bin/bash
D=/home/chaosboot/oscomp/final-v7-watchdog
L=/home/chaosboot/oscomp/watchdog-start.log
echo "WATCHDOG_START $(date "+%F %T")" >> $L
rm -f $D/sdcard-*.img $D/os_serial_out_*.txt
: > /home/chaosboot/oscomp/eval-watchdog.log
setsid -f bash -c "cd $D && exec docker run --rm -v $D:/coursegrader/submit -v /home/chaosboot/oscomp/testdata:/coursegrader/testdata -v /home/chaosboot/oscomp/cg:/cg -v /home/chaosboot/oscomp/testdata:/mnt/cghook/ zhouzhouyi/os-contest:20260510 python3 /cg/kernel.zip" >> /home/chaosboot/oscomp/eval-watchdog.log 2>&1 < /dev/null
