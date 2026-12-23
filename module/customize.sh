#!/system/bin/sh
# KernelSU / Magisk / APatch module installer script

DATA_DIR="/data/adb/audio_control_ksu"
CONFIG_FILE="$DATA_DIR/config.conf"

ui_print "========================================="
ui_print " Audio Control (Volume Media Keys)       "
ui_print " KernelSU / APatch / Magisk Module       "
ui_print "========================================="

ui_print "- Device architecture: $ARCH (API $API)"

case "$ARCH" in
  arm64|arm|x64|x86)
    BIN_SRC="$MODPATH/bin/$ARCH/volmedia_daemon"
    ;;
  *)
    abort "! Unsupported architecture: $ARCH"
    ;;
esac

if [ ! -f "$BIN_SRC" ]; then
  abort "! Missing binary for architecture $ARCH ($BIN_SRC)"
fi

ui_print "- Installing volmedia_daemon for $ARCH"
mv -f "$BIN_SRC" "$MODPATH/bin/volmedia_daemon"
rm -rf "$MODPATH/bin/arm64" "$MODPATH/bin/arm" "$MODPATH/bin/x64" "$MODPATH/bin/x86"

mkdir -p "$DATA_DIR"
if [ ! -f "$CONFIG_FILE" ]; then
  ui_print "- Creating default configuration at $CONFIG_FILE"
  cp -f "$MODPATH/default_config.conf" "$CONFIG_FILE"
else
  ui_print "- Keeping existing configuration at $CONFIG_FILE"
fi

set_perm_recursive "$MODPATH" 0 0 0755 0644
set_perm "$MODPATH/bin/volmedia_daemon" 0 0 0755
set_perm "$MODPATH/service.sh" 0 0 0755
set_perm "$MODPATH/action.sh" 0 0 0755
set_perm "$MODPATH/uninstall.sh" 0 0 0755
set_perm "$MODPATH/control.sh" 0 0 0755
set_perm "$MODPATH/system/usr/idc/volmedia_virtual.idc" 0 0 0644
chmod 0644 "$CONFIG_FILE"

if [ ! -e /dev/uinput ] && [ ! -e /dev/input/uinput ]; then
  ui_print "! Warning: /dev/uinput not found right now (may initialize after boot)"
fi

ui_print "- Installation complete! Reboot to activate."
ui_print "- Open WebUI in KernelSU Manager to customize gestures."
