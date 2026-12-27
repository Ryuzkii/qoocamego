#!/bin/sh
# Safe zero-flash live test script for QooCam EGO (run on camera via telnet).
# Assumes files are placed in /mnt/mmc/egomod/ (SD card root folder "egomod"):
#   /mnt/mmc/egomod/libegomod_eagle.so
#   /mnt/mmc/egomod/libegomod_cardv.so
#   /mnt/mmc/egomod/egomod.conf
#
# Rebooting the camera returns it to 100% stock firmware (nothing in NAND is touched).

set -e
SRC=/mnt/mmc/egomod
[ -f "$SRC/libegomod_eagle.so" ] || { echo "Missing $SRC/libegomod_eagle.so"; exit 1; }
[ -f "$SRC/libegomod_cardv.so" ] || { echo "Missing $SRC/libegomod_cardv.so"; exit 1; }

cp -f "$SRC/egomod.conf" /data/egomod.conf 2>/dev/null || true
rm -f /tmp/egomod_eagle.log /tmp/egomod_cardv.log

echo "[1/3] Stopping stock eagle and cardv..."
killall eagle 2>/dev/null || true
sleep 1
killall cardv 2>/dev/null || true
sleep 2

echo "[2/3] Launching cardv with libegomod_cardv.so..."
LD_PRELOAD="$SRC/libegomod_cardv.so" /customer/bin/cardv /customer/bin/default.ini -l w &
sleep 3

echo "[3/3] Launching eagle with libegomod_eagle.so..."
LD_PRELOAD="$SRC/libegomod_eagle.so" /customer/bin/eagle -l w &

sleep 2
echo "Done! Check logs with:"
echo "  tail -f /tmp/egomod_eagle.log /tmp/egomod_cardv.log"
