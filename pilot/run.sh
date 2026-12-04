#!/bin/bash
# b19 inotify pilot: build both kernels with the inotify-only init and run
# RV/LA concurrently on the private image copies (read-only snapshots).
set -u
ROOT=/tmp/opencode/round2/b19-inotify
IMG=/tmp/opencode
cd "$ROOT" || exit 1

cp pilot/init-inotify.c user/init-rv.c
cp pilot/init-inotify.c user/init-la.c
touch user/init-rv.c user/init-la.c
nice -n 10 docker run --rm --cpuset-cpus=9,11 -v "$ROOT:/w" -w /w \
    --entrypoint bash zhouzhouyi/os-contest:20260510 -lc "make kernel-rv kernel-la -j4" \
    > pilot/build.log 2>&1
rc=$?
cp pilot/orig/init-rv.c user/init-rv.c
cp pilot/orig/init-la.c user/init-la.c
touch user/init-rv.c user/init-la.c
if [ $rc -ne 0 ]; then
    echo "BUILD FAILED"; grep -n "error:" pilot/build.log | head
    exit 1
fi

RVQ="qemu-system-riscv64 -machine virt -kernel /w/kernel-rv -m 1G -nographic -smp 1 -bios default -drive file=/img/sdcard-rv-fresh.img,if=none,format=raw,id=x0 -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0 -no-reboot -snapshot -rtc base=utc"
LAQ="qemu-system-loongarch64 -kernel /w/kernel-la -m 1G -nographic -smp 1 -drive file=/img/sdcard-la-fresh.img,if=none,format=raw,id=x0 -device virtio-blk-pci,drive=x0 -no-reboot -snapshot -rtc base=utc"

echo "START $(date +%H:%M:%S)" > pilot/rv.log
echo "START $(date +%H:%M:%S)" > pilot/la.log
( timeout 2400 nice -n 10 docker run --rm --name b19p-rv --cpuset-cpus=9 \
    -v "$ROOT:/w" -v "$IMG:/img" --entrypoint bash \
    zhouzhouyi/os-contest:20260510 -lc "exec $RVQ" >> pilot/rv.log 2>&1
  echo "END $(date +%H:%M:%S)" >> pilot/rv.log ) &
( timeout 2400 nice -n 10 docker run --rm --name b19p-la --cpuset-cpus=11 \
    -v "$ROOT:/w" -v "$IMG:/img" --entrypoint bash \
    zhouzhouyi/os-contest:20260510 -lc "exec $LAQ" >> pilot/la.log 2>&1
  echo "END $(date +%H:%M:%S)" >> pilot/la.log ) &
wait
echo DONE
grep -hE "^(RESULT|PILOT DONE|panic)" pilot/rv.log pilot/la.log
