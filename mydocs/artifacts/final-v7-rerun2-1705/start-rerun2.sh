#!/bin/bash
D=/home/chaosboot/oscomp/final-v7-rerun2
L=/home/chaosboot/oscomp/eval-rerun2.log
echo "RERUN2_START $(date "+%F %T")" >> /home/chaosboot/oscomp/rerun2-start.log
rm -f $D/sdcard-*.img $D/sdcard-*.img.gz $D/os_serial_out_*.txt
sync
: > $L
setsid -f bash -c "cd $D && exec docker run --rm -v $D:/coursegrader/submit -v /home/chaosboot/oscomp/testdata:/coursegrader/testdata -v /home/chaosboot/oscomp/cg:/cg -v /home/chaosboot/oscomp/testdata:/mnt/cghook/ zhouzhouyi/os-contest:20260510 python3 /cg/kernel.zip" >> $L 2>&1 < /dev/null
