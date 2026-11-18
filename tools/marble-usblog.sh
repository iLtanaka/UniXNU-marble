#!/bin/sh
# tools/marble-usblog.sh [LOGFILE] - live marble kernel log over USB CDC-ACM.
#
# Phone side: kernel built with usblog=2 (package/MarbleUsbLog.c). The gadget enumerates as
# 1209:0001 "marble UniXNU (log)"; the kernel message buffer replays from the oldest byte and
# then streams. This host side needs no sudo for the port itself once the udev rule below is
# installed; the stty call is termios only, the bulk rate is fixed by USB.
#
# Optional udev rule to drop both sudo uses (MODE 0666 also keeps ModemManager away):
#   SUBSYSTEM=="tty", ATTRS{idVendor}=="1209", ENV{ID_MM_DEVICE_IGNORE}="1", MODE="0666"
set -eu
vid=1209 pid=0001
# ModemManager must not probe the gadget while we read.
command -v systemctl >/dev/null 2>&1 && sudo systemctl stop ModemManager 2>/dev/null || true
modprobe cdc_acm 2>/dev/null || true
tty=""
while :; do
  for c in /dev/ttyACM*; do
    [ -e "$c" ] || continue
    if udevadm info -q property "$c" 2>/dev/null | grep -q "ID_VENDOR_ID=$vid"; then
      tty="$c"; break 2
    fi
  done
  sleep 1
done
echo "phone log on $tty" >&2
sudo stty -F "$tty" raw -echo 115200 2>/dev/null || true   # termios only; bulk speed is fixed
if [ $# -ge 1 ]; then
  sudo cat "$tty" | tee -a "$1"
else
  sudo cat "$tty"
fi
