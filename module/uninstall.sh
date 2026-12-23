#!/system/bin/sh
# Cleanup on module uninstall

MODDIR="${0%/*}"
DATA_DIR="/data/adb/audio_control_ksu"

if [ -x "$MODDIR/control.sh" ]; then
  "$MODDIR/control.sh" stop >/dev/null 2>&1
else
  killall volmedia_daemon 2>/dev/null
fi

rm -rf "$DATA_DIR"
