#!/system/bin/sh
# late_start service script: starts the volume media daemon after Android boot

MODDIR="${0%/*}"

# Wait for boot completion (max ~90s)
i=0
while [ "$(getprop sys.boot_completed)" != "1" ] && [ "$i" -lt 45 ]; do
  sleep 2
  i=$((i + 1))
done

# Brief settle delay for /dev/input and /dev/uinput initialization
sleep 2

"$MODDIR/control.sh" start >/dev/null 2>&1
