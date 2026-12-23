#!/system/bin/sh
# KernelSU / Magisk Manager Action button: toggles media control on/off

MODDIR="${0%/*}"

res="$("$MODDIR/control.sh" toggle)"
echo "Audio Control (Volume Media Keys)"
echo "---------------------------------"
case "$res" in
  *enabled=1*)
    echo "Status: ENABLED (media gestures active)"
    ;;
  *enabled=0*)
    echo "Status: DISABLED (normal volume buttons only)"
    ;;
  *)
    echo "Result: $res"
    ;;
esac
"$MODDIR/control.sh" status
