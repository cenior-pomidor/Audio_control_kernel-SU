#!/system/bin/sh
# Control helper for Audio Control (KernelSU) daemon, WebUI, and action.sh

MODDIR="${0%/*}"
BIN="$MODDIR/bin/volmedia_daemon"
DATA_DIR="/data/adb/audio_control_ksu"
CONFIG_FILE="$DATA_DIR/config.conf"
PID_FILE="$DATA_DIR/daemon.pid"
LOG_FILE="$DATA_DIR/daemon.log"

mkdir -p "$DATA_DIR"

ensure_config() {
  if [ ! -f "$CONFIG_FILE" ] && [ -f "$MODDIR/default_config.conf" ]; then
    cp -f "$MODDIR/default_config.conf" "$CONFIG_FILE"
    chmod 0644 "$CONFIG_FILE"
  fi
}

get_pid() {
  if [ -f "$PID_FILE" ]; then
    pid="$(cat "$PID_FILE" 2>/dev/null)"
    if [ -n "$pid" ] && [ -d "/proc/$pid" ]; then
      if grep -q "volmedia_daemon" "/proc/$pid/cmdline" 2>/dev/null; then
        echo "$pid"
        return 0
      fi
    fi
  fi
  # Fallback lookup via pidof
  pid="$(pidof volmedia_daemon 2>/dev/null | awk '{print $1}')"
  if [ -n "$pid" ] && [ -d "/proc/$pid" ]; then
    echo "$pid"
    return 0
  fi
  return 1
}

cmd_start() {
  ensure_config
  pid="$(get_pid)"
  if [ -n "$pid" ]; then
    echo "running:$pid"
    return 0
  fi
  if [ ! -x "$BIN" ]; then
    echo "error:binary_not_found"
    return 1
  fi
  nohup "$BIN" --config "$CONFIG_FILE" --pidfile "$PID_FILE" --log "$LOG_FILE" </dev/null >/dev/null 2>&1 &
  sleep 1
  pid="$(get_pid)"
  if [ -n "$pid" ]; then
    echo "started:$pid"
    return 0
  else
    echo "error:failed_to_start"
    return 1
  fi
}

cmd_stop() {
  pid="$(get_pid)"
  if [ -z "$pid" ]; then
    rm -f "$PID_FILE"
    [ -w /sys/power/wake_unlock ] && printf '%s' "audio_control_ksu" > /sys/power/wake_unlock 2>/dev/null
    echo "stopped"
    return 0
  fi
  kill -TERM "$pid" 2>/dev/null
  i=0
  while [ "$i" -lt 20 ]; do
    [ ! -d "/proc/$pid" ] && break
    sleep 0.1
    i=$((i + 1))
  done
  if [ -d "/proc/$pid" ]; then
    kill -KILL "$pid" 2>/dev/null
  fi
  [ -w /sys/power/wake_unlock ] && printf '%s' "audio_control_ksu" > /sys/power/wake_unlock 2>/dev/null
  rm -f "$PID_FILE"
  echo "stopped"
}

cmd_reload() {
  pid="$(get_pid)"
  if [ -n "$pid" ]; then
    kill -HUP "$pid" 2>/dev/null
    echo "reloaded:$pid"
  else
    cmd_start
  fi
}

cmd_restart() {
  cmd_stop >/dev/null
  cmd_start
}

cmd_status() {
  ensure_config
  pid="$(get_pid)"
  enabled="$(grep -E '^enabled=' "$CONFIG_FILE" 2>/dev/null | tail -n 1 | cut -d= -f2 | tr -d '[:space:]')"
  [ -z "$enabled" ] && enabled="1"
  uinput="0"
  if [ -e /dev/uinput ] || [ -e /dev/input/uinput ]; then
    uinput="1"
  fi
  if [ -n "$pid" ]; then
    echo "state=running"
    echo "pid=$pid"
  else
    echo "state=stopped"
    echo "pid="
  fi
  echo "enabled=$enabled"
  echo "uinput=$uinput"
}

cmd_toggle() {
  ensure_config
  cur="$(grep -E '^enabled=' "$CONFIG_FILE" 2>/dev/null | tail -n 1 | cut -d= -f2 | tr -d '[:space:]')"
  if [ "$cur" = "0" ]; then
    new_val="1"
  else
    new_val="0"
  fi
  if grep -qE '^enabled=' "$CONFIG_FILE" 2>/dev/null; then
    sed -i "s/^enabled=.*/enabled=$new_val/" "$CONFIG_FILE"
  else
    echo "enabled=$new_val" >> "$CONFIG_FILE"
  fi
  cmd_reload >/dev/null
  echo "enabled=$new_val"
}

cmd_get_config() {
  ensure_config
  cat "$CONFIG_FILE"
}

cmd_set_config() {
  # Accepts key=value pairs as arguments
  ensure_config
  for kv in "$@"; do
    key="${kv%%=*}"
    val="${kv#*=}"
    # Sanitize value to safe alphanumeric / underscore / dash characters only
    val="$(printf '%s' "$val" | tr -cd 'a-zA-Z0-9_-')"
    [ -z "$val" ] && continue
    case "$key" in
      enabled|long_vol_up|long_vol_down|long_power|both_press|double_vol_up|double_vol_down|\
      long_press_ms|double_press_ms|both_chord_ms|allow_when_screen_on|only_when_media_active|\
      dispatch_mode|haptic_feedback|haptic_ms|include_external_devices|debug_log)
        if grep -qE "^${key}=" "$CONFIG_FILE" 2>/dev/null; then
          sed -i "s|^${key}=.*|${key}=${val}|" "$CONFIG_FILE"
        else
          echo "${key}=${val}" >> "$CONFIG_FILE"
        fi
        ;;
    esac
  done
  cmd_reload
}

cmd_reset_config() {
  if [ -f "$MODDIR/default_config.conf" ]; then
    cp -f "$MODDIR/default_config.conf" "$CONFIG_FILE"
    chmod 0644 "$CONFIG_FILE"
  fi
  cmd_reload
}

cmd_devices() {
  ensure_config
  if [ -x "$BIN" ]; then
    "$BIN" --config "$CONFIG_FILE" --list-devices
  else
    echo "Binary not found"
    return 1
  fi
}

cmd_power_diag() {
  pid="$(get_pid)"
  if [ -n "$pid" ]; then
    stat_tail="$(sed 's/.*) //' "/proc/$pid/stat" 2>/dev/null)"
    utime="$(printf '%s\n' "$stat_tail" | awk '{print $12}')"
    stime="$(printf '%s\n' "$stat_tail" | awk '{print $13}')"
    rss="$(grep '^VmRSS:' "/proc/$pid/status" 2>/dev/null | awk '{print $2, $3}')"
    fds="$(ls "/proc/$pid/fd" 2>/dev/null | wc -l | tr -d '[:space:]')"
    echo "daemon: running (pid=$pid, fds=${fds:-?}, rss=${rss:-?}, cpu_ticks=u:${utime:-?}/s:${stime:-?})"
  else
    echo "daemon: stopped"
  fi

  if [ -r /sys/power/wake_lock ]; then
    wls="$(cat /sys/power/wake_lock 2>/dev/null)"
    case " $wls " in
      *" audio_control_ksu "*)
        echo "wakelock(audio_control_ksu): ACTIVE"
        ;;
      *)
        echo "wakelock(audio_control_ksu): released (OK)"
        ;;
    esac
  else
    echo "wakelock(audio_control_ksu): unreadable"
  fi

  if [ -r /sys/power/suspend_stats/success ]; then
    s_ok="$(cat /sys/power/suspend_stats/success 2>/dev/null)"
    s_fail="$(cat /sys/power/suspend_stats/fail 2>/dev/null)"
    s_dev="$(cat /sys/power/suspend_stats/last_failed_dev 2>/dev/null | tr '\n' ' ')"
    echo "deep_sleep: success=${s_ok:-?} fail=${s_fail:-?} last_failed_dev=${s_dev:-none}"
  fi
}

cmd_logs() {
  lines="${1:-80}"
  if [ -f "$LOG_FILE" ]; then
    tail -n "$lines" "$LOG_FILE"
  else
    echo "(log file is empty)"
  fi
}

cmd_clear_logs() {
  : > "$LOG_FILE"
  rm -f "${LOG_FILE}.old"
  echo "cleared"
}

cmd_test_action() {
  act="$1"
  case "$act" in
    next)         arg="next"; kc="KEYCODE_MEDIA_NEXT" ;;
    prev)         arg="previous"; kc="KEYCODE_MEDIA_PREVIOUS" ;;
    play_pause)   arg="play-pause"; kc="KEYCODE_MEDIA_PLAY_PAUSE" ;;
    play)         arg="play"; kc="KEYCODE_MEDIA_PLAY" ;;
    pause)        arg="pause"; kc="KEYCODE_MEDIA_PAUSE" ;;
    stop)         arg="stop"; kc="KEYCODE_MEDIA_STOP" ;;
    mute)         arg="mute"; kc="KEYCODE_VOLUME_MUTE" ;;
    fast_forward) arg="fast-forward"; kc="KEYCODE_MEDIA_FAST_FORWARD" ;;
    rewind)       arg="rewind"; kc="KEYCODE_MEDIA_REWIND" ;;
    *)            echo "unknown_action"; return 1 ;;
  esac
  /system/bin/cmd media_session dispatch "$arg" 2>/dev/null \
    || /system/bin/media dispatch "$arg" 2>/dev/null \
    || /system/bin/input keyevent "$kc" 2>/dev/null
  echo "dispatched:$act"
}

case "$1" in
  start)        cmd_start ;;
  stop)         cmd_stop ;;
  restart)      cmd_restart ;;
  reload)       cmd_reload ;;
  status)       cmd_status ;;
  toggle)       cmd_toggle ;;
  get-config)   cmd_get_config ;;
  set-config)   shift; cmd_set_config "$@" ;;
  reset-config) cmd_reset_config ;;
  devices)      cmd_devices ;;
  power-diag)   cmd_power_diag ;;
  logs)         cmd_logs "$2" ;;
  clear-logs)   cmd_clear_logs ;;
  test-action)  cmd_test_action "$2" ;;
  *)
    echo "Usage: $0 {start|stop|restart|reload|status|toggle|get-config|set-config k=v...|reset-config|devices|power-diag|logs|clear-logs|test-action <act>}"
    exit 1
    ;;
esac
