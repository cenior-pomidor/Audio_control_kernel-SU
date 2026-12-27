#define _GNU_SOURCE
#include "config.h"
#include "gesture.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define VIRTUAL_DEV_NAME     "volmedia_virtual"
#define WAKELOCK_NAME        "audio_control_ksu"
#define MAX_INPUT_DEVS       32
#define WAKELOCK_HOLD_MS     1200
#define WAKELOCK_TAP_HOLD_MS 250
#define WAKELOCK_MAX_HOLD_MS 3500
#define MEDIA_CACHE_MS       300
#define SCREEN_CACHE_MS      250
#define RESCAN_MIN_BACKOFF_S 2
#define RESCAN_MAX_BACKOFF_S 60

#define BITS_PER_LONG (sizeof(unsigned long) * 8)
#define NBITS(x)      ((((x) - 1) / BITS_PER_LONG) + 1)
#define TEST_BIT(bit, arr) (((arr)[(bit) / BITS_PER_LONG] >> ((bit) % BITS_PER_LONG)) & 1UL)
#define SET_BIT(bit, arr)  ((arr)[(bit) / BITS_PER_LONG] |= (1UL << ((bit) % BITS_PER_LONG)))

typedef struct {
    int fd;
    char path[300];
    char name[128];
    uint16_t bustype;
    bool has_vol_up;
    bool has_vol_down;
    bool has_power;
    bool grabbed;
} InputDevice;

typedef struct {
    AppConfig cfg;
    char config_path[256];
    char pid_path[256];
    char log_path[256];

    int pid_lock_fd;

    InputDevice devs[MAX_INPUT_DEVS];
    int dev_count;
    int uinput_fd;

    GestureEngine engine;

    bool wakelock_held;
    bool wakelock_post_event;
    int64_t wakelock_until_ms;
    int64_t wakelock_kernel_until_ms;

    bool media_cache_valid;
    int64_t media_cache_time_ms;
    bool media_cache_val;

    bool screen_cache_valid;
    int64_t screen_cache_time_ms;
    bool screen_cache_val;
} DaemonCtx;

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_reload = 0;

static void handle_signal(int sig) {
    if (sig == SIGINT || sig == SIGTERM) {
        g_stop = 1;
    } else if (sig == SIGHUP) {
        g_reload = 1;
    }
}

static int64_t monotonic_ms(void) {
    struct timespec ts;
#ifdef CLOCK_BOOTTIME
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) {
        clock_gettime(CLOCK_MONOTONIC, &ts);
    }
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void log_msg(const DaemonCtx *ctx, bool is_debug, const char *fmt, ...) {
    if (is_debug && (!ctx || !ctx->cfg.debug_log)) return;

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm_now;
    localtime_r(&ts.tv_sec, &tm_now);

    char tbuf[32];
    strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tm_now);

    FILE *out = stderr;
    FILE *fp = NULL;
    if (ctx && ctx->log_path[0] != '\0') {
        struct stat st;
        if (stat(ctx->log_path, &st) == 0 && st.st_size > 262144) {
            char old_path[272];
            snprintf(old_path, sizeof(old_path), "%s.old", ctx->log_path);
            rename(ctx->log_path, old_path);
        }
        fp = fopen(ctx->log_path, "a");
        if (fp) out = fp;
    }

    fprintf(out, "[%s] %s", tbuf, is_debug ? "[DBG] " : "");
    va_list ap;
    va_start(ap, fmt);
    vfprintf(out, fmt, ap);
    va_end(ap);
    fprintf(out, "\n");
    fflush(out);

    if (fp) fclose(fp);
}

static bool write_sysfs(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t len = strlen(val);
    ssize_t wr = write(fd, val, len);
    close(fd);
    return wr == (ssize_t)len;
}

static void wakelock_force_unlock(void) {
    write_sysfs("/sys/power/wake_unlock", WAKELOCK_NAME);
}

static bool wakelock_write_timed(int timeout_ms) {
    if (timeout_ms < 200) timeout_ms = 200;
    if (timeout_ms > WAKELOCK_MAX_HOLD_MS + 500) {
        timeout_ms = WAKELOCK_MAX_HOLD_MS + 500;
    }
    unsigned long long timeout_ns = (unsigned long long)timeout_ms * 1000000ULL;
    char buf[96];
    snprintf(buf, sizeof(buf), "%s %llu\n", WAKELOCK_NAME, timeout_ns);
    return write_sysfs("/sys/power/wake_lock", buf);
}

static void wakelock_release(DaemonCtx *ctx) {
    if (ctx->wakelock_held) {
        write_sysfs("/sys/power/wake_unlock", WAKELOCK_NAME);
        ctx->wakelock_held = false;
        ctx->wakelock_post_event = false;
        ctx->wakelock_until_ms = 0;
        ctx->wakelock_kernel_until_ms = 0;
    }
}

static void wakelock_acquire(DaemonCtx *ctx, int64_t now_ms, int hold_ms, bool is_post_event) {
    if (hold_ms < 50) hold_ms = 50;
    if (hold_ms > WAKELOCK_MAX_HOLD_MS) hold_ms = WAKELOCK_MAX_HOLD_MS;

    int64_t until = now_ms + hold_ms;
    if (!ctx->wakelock_held || until > ctx->wakelock_until_ms) {
        ctx->wakelock_until_ms = until;
    }
    if (is_post_event) {
        ctx->wakelock_post_event = true;
    }

    int64_t target_ms = ctx->wakelock_until_ms - now_ms;
    if (target_ms < 50) target_ms = 50;
    if (target_ms > WAKELOCK_MAX_HOLD_MS) target_ms = WAKELOCK_MAX_HOLD_MS;

    if (!ctx->wakelock_held || ctx->wakelock_kernel_until_ms < ctx->wakelock_until_ms + 150) {
        int kernel_ms = (int)target_ms + 500;
        if (wakelock_write_timed(kernel_ms)) {
            ctx->wakelock_held = true;
            ctx->wakelock_kernel_until_ms = now_ms + kernel_ms;
        }
    }
}

static void wakelock_trim(DaemonCtx *ctx, int64_t now_ms, int max_rem_ms) {
    if (!ctx->wakelock_held) return;
    if (max_rem_ms <= 0) {
        wakelock_release(ctx);
        return;
    }
    int64_t cap = now_ms + max_rem_ms;
    if (ctx->wakelock_until_ms > cap) {
        ctx->wakelock_until_ms = cap;
        int kernel_ms = max_rem_ms + 300;
        if (wakelock_write_timed(kernel_ms)) {
            ctx->wakelock_kernel_until_ms = now_ms + kernel_ms;
        }
    }
}

static void uinput_send_event(int ufd, uint16_t type, uint16_t code, int32_t value) {
    if (ufd < 0) return;
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.code = code;
    ev.value = value;
    ssize_t unused = write(ufd, &ev, sizeof(ev));
    (void)unused;
}

static void uinput_send_key_and_syn(int ufd, uint16_t code, int32_t value) {
    uinput_send_event(ufd, EV_KEY, code, value);
    uinput_send_event(ufd, EV_SYN, SYN_REPORT, 0);
}

static void uinput_tap_key(int ufd, uint16_t code) {
    uinput_send_key_and_syn(ufd, code, 1);
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 12 * 1000 * 1000 }; /* 12 ms */
    nanosleep(&ts, NULL);
    uinput_send_key_and_syn(ufd, code, 0);
}

static uint16_t action_to_linux_key(MediaAction action) {
    switch (action) {
        case ACTION_NEXT:         return KEY_NEXTSONG;
        case ACTION_PREV:         return KEY_PREVIOUSSONG;
        case ACTION_PLAY_PAUSE:   return KEY_PLAYPAUSE;
        case ACTION_PLAY:         return KEY_PLAYCD;
        case ACTION_PAUSE:        return KEY_PAUSECD;
        case ACTION_STOP:         return KEY_STOPCD;
        case ACTION_MUTE:         return KEY_MUTE;
        case ACTION_FAST_FORWARD: return KEY_FASTFORWARD;
        case ACTION_REWIND:       return KEY_REWIND;
        default:                  return 0;
    }
}

static const char *action_to_media_session_arg(MediaAction action) {
    switch (action) {
        case ACTION_NEXT:         return "next";
        case ACTION_PREV:         return "previous";
        case ACTION_PLAY_PAUSE:   return "play-pause";
        case ACTION_PLAY:         return "play";
        case ACTION_PAUSE:        return "pause";
        case ACTION_STOP:         return "stop";
        case ACTION_MUTE:         return "mute";
        case ACTION_FAST_FORWARD: return "fast-forward";
        case ACTION_REWIND:       return "rewind";
        default:                  return NULL;
    }
}

static const char *action_to_android_keycode(MediaAction action) {
    switch (action) {
        case ACTION_NEXT:         return "KEYCODE_MEDIA_NEXT";
        case ACTION_PREV:         return "KEYCODE_MEDIA_PREVIOUS";
        case ACTION_PLAY_PAUSE:   return "KEYCODE_MEDIA_PLAY_PAUSE";
        case ACTION_PLAY:         return "KEYCODE_MEDIA_PLAY";
        case ACTION_PAUSE:        return "KEYCODE_MEDIA_PAUSE";
        case ACTION_STOP:         return "KEYCODE_MEDIA_STOP";
        case ACTION_MUTE:         return "KEYCODE_VOLUME_MUTE";
        case ACTION_FAST_FORWARD: return "KEYCODE_MEDIA_FAST_FORWARD";
        case ACTION_REWIND:       return "KEYCODE_MEDIA_REWIND";
        default:                  return NULL;
    }
}

static void close_nonstd_fds(void) {
    for (int fd = 3; fd < 128; fd++) {
        close(fd);
    }
}

static void redirect_std_to_devnull(void) {
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        dup2(devnull, STDIN_FILENO);
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        if (devnull > 2) close(devnull);
    }
}

/* Run an executable synchronously in a child process; returns exit code or -1 */
static int exec_wait(const char *path, char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        alarm(5);
        redirect_std_to_devnull();
        execv(path, argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
}

/* Double-fork helper so background commands never block the event loop or leave zombies */
static void trigger_haptic_async(int duration_ms) {
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid > 0) {
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
        }
        return;
    }
    pid_t grand = fork();
    if (grand != 0) _exit(0);

    close_nonstd_fds();
    redirect_std_to_devnull();
    alarm(5);

    char ms_buf[16];
    snprintf(ms_buf, sizeof(ms_buf), "%d", duration_ms);

    /* 1. Modern Qualcomm QTI / LED class vibrator sysfs */
    if (access("/sys/class/leds/vibrator/activate", W_OK) == 0 &&
        access("/sys/class/leds/vibrator/duration", W_OK) == 0) {
        write_sysfs("/sys/class/leds/vibrator/duration", ms_buf);
        write_sysfs("/sys/class/leds/vibrator/activate", "1");
        _exit(0);
    }

    /* 2. Classic Android timed_output vibrator sysfs */
    if (access("/sys/class/timed_output/vibrator/enable", W_OK) == 0) {
        write_sysfs("/sys/class/timed_output/vibrator/enable", ms_buf);
        _exit(0);
    }

    /* 3. Android 12+ vibrator_manager Binder CLI */
    {
        char *argv[] = {
            "/system/bin/cmd", "vibrator_manager", "synced",
            "oneshot", ms_buf, NULL
        };
        if (exec_wait("/system/bin/cmd", argv) == 0) _exit(0);
    }

    /* 4. Android 10-11 vibrator Binder CLI */
    {
        char *argv[] = {
            "/system/bin/cmd", "vibrator", "vibrate",
            ms_buf, WAKELOCK_NAME, NULL
        };
        exec_wait("/system/bin/cmd", argv);
    }
    _exit(0);
}

static void dispatch_cmd_async(MediaAction action, DispatchMode mode) {
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid > 0) {
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
        }
        return;
    }
    pid_t grand = fork();
    if (grand != 0) _exit(0);

    close_nonstd_fds();
    redirect_std_to_devnull();
    alarm(5);

    const char *ms_arg = action_to_media_session_arg(action);
    const char *kc_arg = action_to_android_keycode(action);

    if (mode == DISPATCH_MEDIA_SESSION && ms_arg) {
        /* Android 11+ native Binder dispatch (works screen-on and screen-off) */
        char *argv1[] = {
            "/system/bin/cmd", "media_session", "dispatch", (char *)ms_arg, NULL
        };
        if (exec_wait("/system/bin/cmd", argv1) == 0) _exit(0);

        /* Android 8-10 fallback */
        char *argv2[] = {
            "/system/bin/media", "dispatch", (char *)ms_arg, NULL
        };
        if (exec_wait("/system/bin/media", argv2) == 0) _exit(0);
    }

    if (kc_arg) {
        char *argv3[] = {
            "/system/bin/input", "keyevent", (char *)kc_arg, NULL
        };
        exec_wait("/system/bin/input", argv3);
    }
    _exit(0);
}

static FILE *exec_read_stdout(const char *path, char *const argv[], pid_t *out_pid) {
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) < 0) return NULL;

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return NULL;
    }
    if (pid == 0) {
        signal(SIGPIPE, SIG_DFL);
        alarm(3);
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        execv(path, argv);
        _exit(127);
    }

    close(pipefd[1]);
    FILE *fp = fdopen(pipefd[0], "r");
    if (!fp) {
        close(pipefd[0]);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
        }
        return NULL;
    }
    *out_pid = pid;
    return fp;
}

static void exec_read_close(FILE *fp, pid_t pid) {
    if (fp) fclose(fp);
    if (pid > 0) {
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
        }
    }
}

static bool token_is_word(const char *s, const char *word) {
    size_t n = strlen(word);
    if (strncmp(s, word, n) != 0) return false;
    char c = s[n];
    return c == '\0' || c == '\n' || c == '\r' || c == ' ' || c == '\t' || c == ',' || c == ')';
}

static int parse_power_screen_line(const char *line) {
    const char *p = strstr(line, "mWakefulness=");
    if (p) {
        p += strlen("mWakefulness=");
        if (token_is_word(p, "Awake") || token_is_word(p, "Dreaming")) return 1;
        if (token_is_word(p, "Asleep") || token_is_word(p, "Dozing")) return 0;
    }

    p = strstr(line, "Display Power: state=");
    if (p) {
        p += strlen("Display Power: state=");
        if (token_is_word(p, "ON")) return 1;
        if (token_is_word(p, "OFF") || token_is_word(p, "DOZE") ||
            token_is_word(p, "DOZE_SUSPEND") || token_is_word(p, "ON_SUSPEND")) {
            return 0;
        }
    }

    p = strstr(line, "wakefulness=");
    if (p) {
        p += strlen("wakefulness=");
        if (token_is_word(p, "Awake") || token_is_word(p, "Dreaming")) return 1;
        if (token_is_word(p, "Asleep") || token_is_word(p, "Dozing")) return 0;
    }

    return -1;
}

static int parse_display_screen_line(const char *line) {
    const char *p = strstr(line, "mScreenState=");
    if (p) {
        p += strlen("mScreenState=");
    } else {
        p = strstr(line, "Display State=");
        if (p) p += strlen("Display State=");
    }
    if (!p) return -1;

    if (token_is_word(p, "ON")) return 1;
    if (token_is_word(p, "OFF") || token_is_word(p, "DOZE") ||
        token_is_word(p, "DOZE_SUSPEND") || token_is_word(p, "ON_SUSPEND")) {
        return 0;
    }
    return -1;
}

static int read_int_file(const char *path, int *out_val) {
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    int v = 0;
    int ok = (fscanf(fp, "%d", &v) == 1) ? 0 : -1;
    fclose(fp);
    if (ok == 0) *out_val = v;
    return ok;
}

static int query_screen_on_sysfs(void) {
    int val = 0;
    bool found = false;

    DIR *dir = opendir("/sys/class/backlight");
    if (dir) {
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            if (ent->d_name[0] == '.') continue;
            char bpath[320];
            int n = snprintf(bpath, sizeof(bpath), "/sys/class/backlight/%s/brightness", ent->d_name);
            if (n <= 0 || (size_t)n >= sizeof(bpath)) continue;
            if (read_int_file(bpath, &val) == 0) {
                found = true;
                if (val > 0) {
                    closedir(dir);
                    return 1;
                }
            }
        }
        closedir(dir);
    }

    if (read_int_file("/sys/class/leds/lcd-backlight/brightness", &val) == 0) {
        found = true;
        if (val > 0) return 1;
    }

    return found ? 0 : -1;
}

static bool query_screen_on_system(void) {
    pid_t pid = -1;
    char *argv_power[] = { "/system/bin/dumpsys", "power", NULL };
    FILE *fp = exec_read_stdout("/system/bin/dumpsys", argv_power, &pid);
    if (fp) {
        char line[512];
        int state = -1;
        while (fgets(line, sizeof(line), fp)) {
            state = parse_power_screen_line(line);
            if (state >= 0) break;
        }
        exec_read_close(fp, pid);
        if (state >= 0) return state != 0;
    }

    pid = -1;
    char *argv_display[] = { "/system/bin/dumpsys", "display", NULL };
    fp = exec_read_stdout("/system/bin/dumpsys", argv_display, &pid);
    if (fp) {
        char line[512];
        int state = -1;
        while (fgets(line, sizeof(line), fp)) {
            state = parse_display_screen_line(line);
            if (state >= 0) break;
        }
        exec_read_close(fp, pid);
        if (state >= 0) return state != 0;
    }

    int sysfs_state = query_screen_on_sysfs();
    if (sysfs_state >= 0) return sysfs_state != 0;

    /* Fail safe: assume screen is on so normal volume buttons are not disrupted */
    return true;
}

static bool query_media_active_system(void) {
    /* Direct exec without shell; SIGPIPE terminates dumpsys immediately on match */
    pid_t pid = -1;
    char *argv_ms[] = { "/system/bin/dumpsys", "media_session", NULL };
    FILE *fp = exec_read_stdout("/system/bin/dumpsys", argv_ms, &pid);
    if (fp) {
        char line[512];
        bool playing = false;
        while (fgets(line, sizeof(line), fp)) {
            /* PlaybackState.STATE_PLAYING == 3 */
            if (strstr(line, "state=PlaybackState {state=3") != NULL ||
                strstr(line, "state=PLAYING(3)") != NULL) {
                playing = true;
                break;
            }
        }
        exec_read_close(fp, pid);
        if (playing) return true;
    }

    pid = -1;
    char *argv_audio[] = { "/system/bin/dumpsys", "audio", NULL };
    fp = exec_read_stdout("/system/bin/dumpsys", argv_audio, &pid);
    if (fp) {
        char line[512];
        bool active = false;
        while (fgets(line, sizeof(line), fp)) {
            if (strstr(line, "state:started") != NULL &&
                strstr(line, "USAGE_MEDIA") != NULL) {
                active = true;
                break;
            }
        }
        exec_read_close(fp, pid);
        if (active) return true;
    }

    return false;
}

/* GestureEngine callbacks */
static void cb_emit_key(void *user_data, int code, int value) {
    DaemonCtx *ctx = (DaemonCtx *)user_data;
    log_msg(ctx, true, "uinput emit key=%d val=%d", code, value);
    uinput_send_key_and_syn(ctx->uinput_fd, (uint16_t)code, value);
}

static void cb_emit_tap(void *user_data, int code) {
    DaemonCtx *ctx = (DaemonCtx *)user_data;
    log_msg(ctx, true, "uinput tap key=%d", code);
    uinput_tap_key(ctx->uinput_fd, (uint16_t)code);
    /* Keep only a brief grace hold when waking/tapping from an active timer */
    if (ctx->wakelock_held && !ctx->wakelock_post_event) {
        ctx->wakelock_post_event = true;
        wakelock_trim(ctx, monotonic_ms(), WAKELOCK_TAP_HOLD_MS);
    }
}

static void cb_trigger_action(void *user_data, MediaAction action) {
    DaemonCtx *ctx = (DaemonCtx *)user_data;
    int64_t now = monotonic_ms();
    int hold_ms = (ctx->cfg.dispatch_mode == DISPATCH_UINPUT && !ctx->cfg.haptic_feedback)
                      ? WAKELOCK_TAP_HOLD_MS
                      : WAKELOCK_HOLD_MS;
    wakelock_acquire(ctx, now, hold_ms, true);

    log_msg(ctx, false, "Action triggered: %s (mode=%s)",
            action_to_string(action),
            dispatch_mode_to_string(ctx->cfg.dispatch_mode));

    if (ctx->cfg.haptic_feedback) {
        trigger_haptic_async(ctx->cfg.haptic_ms);
    }

    if (ctx->cfg.dispatch_mode == DISPATCH_UINPUT) {
        uint16_t k = action_to_linux_key(action);
        if (k != 0) {
            uinput_tap_key(ctx->uinput_fd, k);
        }
    } else {
        dispatch_cmd_async(action, ctx->cfg.dispatch_mode);
    }
}

static bool cb_is_media_active(void *user_data) {
    DaemonCtx *ctx = (DaemonCtx *)user_data;
    int64_t now = monotonic_ms();
    if (ctx->media_cache_valid && (now - ctx->media_cache_time_ms) <= MEDIA_CACHE_MS) {
        return ctx->media_cache_val;
    }
    ctx->media_cache_val = query_media_active_system();
    ctx->media_cache_time_ms = now;
    ctx->media_cache_valid = true;
    log_msg(ctx, true, "media_active=%d", ctx->media_cache_val ? 1 : 0);
    return ctx->media_cache_val;
}

static bool cb_is_screen_on(void *user_data) {
    DaemonCtx *ctx = (DaemonCtx *)user_data;
    int64_t now = monotonic_ms();
    if (ctx->screen_cache_valid && (now - ctx->screen_cache_time_ms) <= SCREEN_CACHE_MS) {
        return ctx->screen_cache_val;
    }
    ctx->screen_cache_val = query_screen_on_system();
    ctx->screen_cache_time_ms = now;
    ctx->screen_cache_valid = true;
    log_msg(ctx, true, "screen_on=%d", ctx->screen_cache_val ? 1 : 0);
    return ctx->screen_cache_val;
}

static bool is_external_bus(uint16_t bustype) {
    return bustype == BUS_USB || bustype == BUS_BLUETOOTH;
}

static bool str_contains_icase(const char *haystack, const char *needle) {
    if (!haystack || !needle || !*needle) return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

static const char *classify_device_skip_reason(int fd, const char *name, uint16_t bustype,
                                               const unsigned long *key_bits,
                                               bool has_up, bool has_down,
                                               bool include_external, bool allow_power_only) {
#ifdef BUS_VIRTUAL
    if (bustype == BUS_VIRTUAL) {
        return "virtual_bus";
    }
#endif

    bool ext = is_external_bus(bustype);
    if (ext && !include_external) {
        return "external_bus";
    }

    unsigned long ev_bits[NBITS(EV_MAX + 1)];
    memset(ev_bits, 0, sizeof(ev_bits));
    if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0) {
        return "evbit_error";
    }

    /* Never grab touchscreens, touchpads, sensors, pointers, or joysticks */
    if (TEST_BIT(EV_ABS, ev_bits) || TEST_BIT(EV_REL, ev_bits)) {
        return "has_abs_or_rel";
    }

    /* Never grab full alphanumeric keyboards */
    if (TEST_BIT(KEY_A, key_bits)) {
        return "full_keyboard";
    }

    if (!ext) {
        /* Internal audio headset / inline remotes expose media/voice keys or jack switches */
        if (TEST_BIT(KEY_MEDIA, key_bits)
#ifdef KEY_VOICECOMMAND
            || TEST_BIT(KEY_VOICECOMMAND, key_bits)
#endif
        ) {
            return "headset_or_media_remote";
        }

        unsigned long sw_bits[NBITS(SW_MAX + 1)];
        memset(sw_bits, 0, sizeof(sw_bits));
        if (ioctl(fd, EVIOCGBIT(EV_SW, sizeof(sw_bits)), sw_bits) >= 0) {
            if (
#ifdef SW_HEADPHONE_INSERT
                TEST_BIT(SW_HEADPHONE_INSERT, sw_bits) ||
#endif
#ifdef SW_MICROPHONE_INSERT
                TEST_BIT(SW_MICROPHONE_INSERT, sw_bits) ||
#endif
#ifdef SW_LINEOUT_INSERT
                TEST_BIT(SW_LINEOUT_INSERT, sw_bits) ||
#endif
#ifdef SW_JACK_PHYSICAL_INSERT
                TEST_BIT(SW_JACK_PHYSICAL_INSERT, sw_bits) ||
#endif
                false) {
                return "headset_switch";
            }
        }

        static const char *const blocked[] = {
            "touch", "ts_", "_ts", "tpd",
            "finger", "fpc", "goodix", "focal", "synaptics", "atmel",
            "silead", "egis", "qbt", "chipone", "jiiov", "cdfinger",
            "gf_input", "biometric", "_fp", "-fp", "fp_",
            "uinput", "virtual", "uhid",
            "headset", "jack", "h2w", "accdet", "snd-card", "snd_card",
            "codec", "audio", "avrcp",
            "hall", "lid", "sensor", "prox", "sar",
            "stylus", "wacom", "spen", "cover", "flip",
            "haptic", "vibrator", "charger", "battery", "thermal", "modem", "typec"
        };
        for (size_t i = 0; i < sizeof(blocked) / sizeof(blocked[0]); i++) {
            if (str_contains_icase(name, blocked[i])) {
                return "blocked_name";
            }
        }
    }

    if (!has_up && !has_down && !allow_power_only) {
        return "long_power_disabled";
    }

    return NULL;
}

static void close_devices(DaemonCtx *ctx) {
    for (int i = 0; i < ctx->dev_count; i++) {
        if (ctx->devs[i].fd >= 0) {
            if (ctx->devs[i].grabbed) {
                ioctl(ctx->devs[i].fd, EVIOCGRAB, 0);
            }
            close(ctx->devs[i].fd);
        }
    }
    ctx->dev_count = 0;

    if (ctx->uinput_fd >= 0) {
        ioctl(ctx->uinput_fd, UI_DEV_DESTROY);
        close(ctx->uinput_fd);
        ctx->uinput_fd = -1;
    }
}

static int scan_devices(DaemonCtx *ctx, bool list_only) {
    DIR *dir = opendir("/dev/input");
    if (!dir) {
        log_msg(ctx, false, "Failed to open /dev/input: %s", strerror(errno));
        return -1;
    }

    ctx->dev_count = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && ctx->dev_count < MAX_INPUT_DEVS) {
        if (strncmp(ent->d_name, "event", 5) != 0) continue;

        char path[300];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);

        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;

        char name[128] = "unknown";
        ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        name[sizeof(name) - 1] = '\0';

        if (strcmp(name, VIRTUAL_DEV_NAME) == 0) {
            close(fd);
            continue;
        }

        struct input_id id;
        memset(&id, 0, sizeof(id));
        ioctl(fd, EVIOCGID, &id);

        unsigned long key_bits[NBITS(KEY_MAX + 1)];
        memset(key_bits, 0, sizeof(key_bits));
        if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0) {
            close(fd);
            continue;
        }

        bool has_up = TEST_BIT(KEY_VOLUMEUP, key_bits) != 0;
        bool has_down = TEST_BIT(KEY_VOLUMEDOWN, key_bits) != 0;
        bool has_pwr = TEST_BIT(KEY_POWER, key_bits) != 0;

        if (!has_up && !has_down && !has_pwr) {
            close(fd);
            continue;
        }

        bool ext = is_external_bus(id.bustype);
        const char *skip_reason = classify_device_skip_reason(
            fd, name, id.bustype, key_bits,
            has_up, has_down,
            ctx->cfg.include_external_devices,
            ctx->cfg.long_power != ACTION_NONE);

        if (list_only) {
            if (skip_reason) {
                printf("%s | name=\"%s\" | bus=0x%04x%s | vol_up=%d vol_down=%d power=%d | [SKIP:%s]\n",
                       path, name, id.bustype, ext ? " (external)" : " (internal)",
                       has_up, has_down, has_pwr, skip_reason);
            } else {
                printf("%s | name=\"%s\" | bus=0x%04x%s | vol_up=%d vol_down=%d power=%d | [GRAB]\n",
                       path, name, id.bustype, ext ? " (external)" : " (internal)",
                       has_up, has_down, has_pwr);
            }
            close(fd);
            continue;
        }

        if (skip_reason) {
            log_msg(ctx, true, "Skipping %s (%s, bus=0x%04x): %s",
                    path, name, id.bustype, skip_reason);
            close(fd);
            continue;
        }

        InputDevice *d = &ctx->devs[ctx->dev_count++];
        d->fd = fd;
        memcpy(d->path, path, sizeof(d->path));
        d->path[sizeof(d->path) - 1] = '\0';
        memcpy(d->name, name, sizeof(d->name));
        d->name[sizeof(d->name) - 1] = '\0';
        d->bustype = id.bustype;
        d->has_vol_up = has_up;
        d->has_vol_down = has_down;
        d->has_power = has_pwr;
        d->grabbed = false;
    }

    closedir(dir);
    return ctx->dev_count;
}

static int setup_uinput(DaemonCtx *ctx) {
    int ufd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (ufd < 0) {
        ufd = open("/dev/input/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    }
    if (ufd < 0) {
        log_msg(ctx, false, "Failed to open /dev/uinput: %s", strerror(errno));
        return -1;
    }

    ioctl(ufd, UI_SET_EVBIT, EV_KEY);
    ioctl(ufd, UI_SET_EVBIT, EV_SYN);

    unsigned long combined_keys[NBITS(KEY_MAX + 1)];
    unsigned long combined_sw[NBITS(SW_MAX + 1)];
    memset(combined_keys, 0, sizeof(combined_keys));
    memset(combined_sw, 0, sizeof(combined_sw));
    bool any_sw = false;

    /* Mirror key and switch capabilities from all grabbed physical devices */
    for (int i = 0; i < ctx->dev_count; i++) {
        unsigned long kbits[NBITS(KEY_MAX + 1)];
        memset(kbits, 0, sizeof(kbits));
        if (ioctl(ctx->devs[i].fd, EVIOCGBIT(EV_KEY, sizeof(kbits)), kbits) >= 0) {
            for (size_t j = 0; j < NBITS(KEY_MAX + 1); j++) {
                combined_keys[j] |= kbits[j];
            }
        }

        unsigned long sbits[NBITS(SW_MAX + 1)];
        memset(sbits, 0, sizeof(sbits));
        if (ioctl(ctx->devs[i].fd, EVIOCGBIT(EV_SW, sizeof(sbits)), sbits) >= 0) {
            for (size_t j = 0; j < NBITS(SW_MAX + 1); j++) {
                if (sbits[j]) any_sw = true;
                combined_sw[j] |= sbits[j];
            }
        }
    }

    /* Ensure volume, power, and media control keys are always registered */
    static const int extra_keys[] = {
        KEY_VOLUMEDOWN, KEY_VOLUMEUP, KEY_POWER, KEY_MUTE,
        KEY_NEXTSONG, KEY_PREVIOUSSONG, KEY_PLAYPAUSE,
        KEY_PLAYCD, KEY_PAUSECD, KEY_STOPCD,
        KEY_FASTFORWARD, KEY_REWIND
    };
    for (size_t i = 0; i < sizeof(extra_keys) / sizeof(extra_keys[0]); i++) {
        SET_BIT(extra_keys[i], combined_keys);
    }

    for (int k = 0; k <= KEY_MAX; k++) {
        if (TEST_BIT(k, combined_keys)) {
            ioctl(ufd, UI_SET_KEYBIT, k);
        }
    }

    if (any_sw) {
        ioctl(ufd, UI_SET_EVBIT, EV_SW);
        for (int s = 0; s <= SW_MAX; s++) {
            if (TEST_BIT(s, combined_sw)) {
                ioctl(ufd, UI_SET_SWBIT, s);
            }
        }
    }

    bool setup_ok = false;
#ifdef UI_DEV_SETUP
    struct uinput_setup usetup;
    memset(&usetup, 0, sizeof(usetup));
    usetup.id.bustype = BUS_HOST;
    usetup.id.vendor = 0x1d6b;
    usetup.id.product = 0x0104;
    usetup.id.version = 1;
    snprintf(usetup.name, sizeof(usetup.name), "%s", VIRTUAL_DEV_NAME);
    if (ioctl(ufd, UI_DEV_SETUP, &usetup) == 0) {
        setup_ok = true;
    }
#endif

    if (!setup_ok) {
        struct uinput_user_dev udev;
        memset(&udev, 0, sizeof(udev));
        udev.id.bustype = BUS_HOST;
        udev.id.vendor = 0x1d6b;
        udev.id.product = 0x0104;
        udev.id.version = 1;
        snprintf(udev.name, sizeof(udev.name), "%s", VIRTUAL_DEV_NAME);
        if (write(ufd, &udev, sizeof(udev)) != (ssize_t)sizeof(udev)) {
            log_msg(ctx, false, "Failed to write uinput_user_dev: %s", strerror(errno));
            close(ufd);
            return -1;
        }
    }

    if (ioctl(ufd, UI_DEV_CREATE) < 0) {
        log_msg(ctx, false, "UI_DEV_CREATE failed: %s", strerror(errno));
        close(ufd);
        return -1;
    }

#ifdef EVIOCGSW
    if (any_sw) {
        unsigned long sw_state[NBITS(SW_MAX + 1)];
        bool sent_sw = false;
        for (int i = 0; i < ctx->dev_count; i++) {
            memset(sw_state, 0, sizeof(sw_state));
            if (ioctl(ctx->devs[i].fd, EVIOCGSW(sizeof(sw_state)), sw_state) >= 0) {
                for (int s = 0; s <= SW_MAX; s++) {
                    if (TEST_BIT(s, combined_sw) && TEST_BIT(s, sw_state)) {
                        uinput_send_event(ufd, EV_SW, (uint16_t)s, 1);
                        sent_sw = true;
                    }
                }
            }
        }
        if (sent_sw) {
            uinput_send_event(ufd, EV_SYN, SYN_REPORT, 0);
        }
    }
#endif

    ctx->uinput_fd = ufd;
    return 0;
}

static void release_runtime_resources(DaemonCtx *ctx) {
    gesture_reset(&ctx->engine);
    wakelock_release(ctx);
    close_devices(ctx);
}

static int open_and_grab_all(DaemonCtx *ctx) {
    release_runtime_resources(ctx);

    int count = scan_devices(ctx, false);
    if (count <= 0) {
        log_msg(ctx, false, "No hardware volume/power key input devices found");
        return -1;
    }

    /* Grab devices BEFORE creating uinput so a busy node never causes uinput thrashing */
    int kept = 0;
    for (int i = 0; i < ctx->dev_count; i++) {
        if (ioctl(ctx->devs[i].fd, EVIOCGRAB, 1) < 0) {
            log_msg(ctx, false, "Warning: failed to grab %s (%s): %s — skipping device",
                    ctx->devs[i].path, ctx->devs[i].name, strerror(errno));
            close(ctx->devs[i].fd);
            ctx->devs[i].fd = -1;
            continue;
        }
        ctx->devs[i].grabbed = true;
        if (kept != i) {
            ctx->devs[kept] = ctx->devs[i];
        }
        log_msg(ctx, false, "Grabbed %s (%s) [vol_up=%d vol_down=%d power=%d]",
                ctx->devs[kept].path, ctx->devs[kept].name,
                ctx->devs[kept].has_vol_up, ctx->devs[kept].has_vol_down, ctx->devs[kept].has_power);
        kept++;
    }
    ctx->dev_count = kept;

    if (ctx->dev_count == 0) {
        log_msg(ctx, false, "Failed to grab any input device");
        return -1;
    }

    if (setup_uinput(ctx) < 0) {
        close_devices(ctx);
        return -1;
    }

    return 0;
}

static int acquire_pidfile_lock(DaemonCtx *ctx) {
    if (ctx->pid_path[0] == '\0') return 0;

    int fd = open(ctx->pid_path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        log_msg(ctx, false, "Warning: cannot open pidfile %s: %s", ctx->pid_path, strerror(errno));
        return 0;
    }

    if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
        if (errno == EWOULDBLOCK || errno == EAGAIN) {
            log_msg(ctx, false, "Another volmedia_daemon instance is already running (%s locked), exiting",
                    ctx->pid_path);
            close(fd);
            return -1;
        }
    }

    if (ftruncate(fd, 0) == 0) {
        char pbuf[32];
        int n = snprintf(pbuf, sizeof(pbuf), "%d\n", (int)getpid());
        if (n > 0) {
            ssize_t unused = write(fd, pbuf, (size_t)n);
            (void)unused;
        }
    }

    ctx->pid_lock_fd = fd;
    return 0;
}

static void release_pidfile_lock(DaemonCtx *ctx) {
    if (ctx->pid_path[0] != '\0') {
        unlink(ctx->pid_path);
    }
    if (ctx->pid_lock_fd >= 0) {
        close(ctx->pid_lock_fd);
        ctx->pid_lock_fd = -1;
    }
}

static void interruptible_sleep_s(int seconds) {
    if (seconds <= 0 || g_stop || g_reload) return;
    int64_t end_ms = monotonic_ms() + (int64_t)seconds * 1000LL;
    while (!g_stop && !g_reload) {
        int64_t rem = end_ms - monotonic_ms();
        if (rem <= 0) break;
        if (rem > 60000) rem = 60000;
        int ret = poll(NULL, 0, (int)rem);
        if (ret < 0 && errno == EINTR) continue;
        if (ret == 0) break;
    }
}

static void print_usage(const char *prog) {
    printf("Usage: %s [options]\n"
           "  --config <path>   Path to config file (default: /data/adb/audio_control_ksu/config.conf)\n"
           "  --pidfile <path>  Path to PID file (default: /data/adb/audio_control_ksu/daemon.pid)\n"
           "  --log <path>      Path to log file (default: /data/adb/audio_control_ksu/daemon.log)\n"
           "  --list-devices    List detected input devices and grab/skip status\n"
           "  --help            Show this help\n",
           prog);
}

int main(int argc, char **argv) {
    DaemonCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.uinput_fd = -1;
    ctx.pid_lock_fd = -1;
    snprintf(ctx.config_path, sizeof(ctx.config_path), "%s", "/data/adb/audio_control_ksu/config.conf");
    snprintf(ctx.pid_path, sizeof(ctx.pid_path), "%s", "/data/adb/audio_control_ksu/daemon.pid");
    snprintf(ctx.log_path, sizeof(ctx.log_path), "%s", "/data/adb/audio_control_ksu/daemon.log");

    bool list_only = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            snprintf(ctx.config_path, sizeof(ctx.config_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--pidfile") == 0 && i + 1 < argc) {
            snprintf(ctx.pid_path, sizeof(ctx.pid_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--log") == 0 && i + 1 < argc) {
            snprintf(ctx.log_path, sizeof(ctx.log_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--list-devices") == 0) {
            list_only = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        }
    }

    config_load_file(&ctx.cfg, ctx.config_path);

    if (list_only) {
        ctx.log_path[0] = '\0';
        scan_devices(&ctx, true);
        return 0;
    }

    (void)setsid();

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    if (acquire_pidfile_lock(&ctx) < 0) {
        return 0;
    }

    /* Clear any stale kernel wakelock left behind by an unclean previous exit */
    wakelock_force_unlock();

    GestureCallbacks cbs = {
        .user_data = &ctx,
        .emit_key = cb_emit_key,
        .emit_tap = cb_emit_tap,
        .trigger_action = cb_trigger_action,
        .is_media_active = cb_is_media_active,
        .is_screen_on = cb_is_screen_on
    };
    gesture_init(&ctx.engine, &ctx.cfg, cbs);

    log_msg(&ctx, false,
            "Starting Audio Control daemon (pid=%d, enabled=%d, long_up=%s, long_down=%s, long_pwr=%s, both=%s, dbl_up=%s, dbl_down=%s, allow_screen_on=%d, only_media=%d, dispatch=%s)",
            (int)getpid(), ctx.cfg.enabled ? 1 : 0,
            action_to_string(ctx.cfg.long_vol_up),
            action_to_string(ctx.cfg.long_vol_down),
            action_to_string(ctx.cfg.long_power),
            action_to_string(ctx.cfg.both_press),
            action_to_string(ctx.cfg.double_vol_up),
            action_to_string(ctx.cfg.double_vol_down),
            ctx.cfg.allow_when_screen_on ? 1 : 0,
            ctx.cfg.only_when_media_active ? 1 : 0,
            dispatch_mode_to_string(ctx.cfg.dispatch_mode));

    int rescan_backoff_s = RESCAN_MIN_BACKOFF_S;
    bool paused_logged = false;
    struct pollfd pfds[MAX_INPUT_DEVS];

    while (!g_stop) {
        if (g_reload) {
            g_reload = 0;
            bool old_enabled = ctx.cfg.enabled;
            bool old_ext = ctx.cfg.include_external_devices;
            bool old_need_pwr = (ctx.cfg.long_power != ACTION_NONE);
            config_load_file(&ctx.cfg, ctx.config_path);
            gesture_update_config(&ctx.engine, &ctx.cfg);
            ctx.screen_cache_valid = false;
            ctx.media_cache_valid = false;
            rescan_backoff_s = RESCAN_MIN_BACKOFF_S;
            log_msg(&ctx, false,
                    "Config reloaded (enabled=%d, long_up=%s, long_down=%s, long_pwr=%s, both=%s, dbl_up=%s, dbl_down=%s, allow_screen_on=%d, only_media=%d, dispatch=%s)",
                    ctx.cfg.enabled ? 1 : 0,
                    action_to_string(ctx.cfg.long_vol_up),
                    action_to_string(ctx.cfg.long_vol_down),
                    action_to_string(ctx.cfg.long_power),
                    action_to_string(ctx.cfg.both_press),
                    action_to_string(ctx.cfg.double_vol_up),
                    action_to_string(ctx.cfg.double_vol_down),
                    ctx.cfg.allow_when_screen_on ? 1 : 0,
                    ctx.cfg.only_when_media_active ? 1 : 0,
                    dispatch_mode_to_string(ctx.cfg.dispatch_mode));
            bool new_need_pwr = (ctx.cfg.long_power != ACTION_NONE);
            if (!ctx.cfg.enabled) {
                if (ctx.dev_count > 0 || ctx.uinput_fd >= 0) {
                    release_runtime_resources(&ctx);
                }
                paused_logged = false;
            } else if (!old_enabled || old_ext != ctx.cfg.include_external_devices ||
                       old_need_pwr != new_need_pwr) {
                if (open_and_grab_all(&ctx) == 0) {
                    rescan_backoff_s = RESCAN_MIN_BACKOFF_S;
                }
            }
        }

        /* When disabled, release all grabs/uinput and sleep with zero wakeups */
        if (!ctx.cfg.enabled) {
            if (ctx.dev_count > 0 || ctx.uinput_fd >= 0 || ctx.wakelock_held) {
                release_runtime_resources(&ctx);
            }
            if (!paused_logged) {
                log_msg(&ctx, false, "Paused (enabled=0): released input devices");
                paused_logged = true;
            }
            int pret = poll(NULL, 0, -1);
            if (pret < 0 && errno != EINTR) {
                interruptible_sleep_s(2);
            }
            continue;
        }
        paused_logged = false;

        /* Acquire input devices with exponential backoff if none are currently open */
        if (ctx.dev_count <= 0 || ctx.uinput_fd < 0) {
            if (open_and_grab_all(&ctx) == 0) {
                rescan_backoff_s = RESCAN_MIN_BACKOFF_S;
            } else {
                interruptible_sleep_s(rescan_backoff_s);
                rescan_backoff_s *= 2;
                if (rescan_backoff_s > RESCAN_MAX_BACKOFF_S) {
                    rescan_backoff_s = RESCAN_MAX_BACKOFF_S;
                }
                continue;
            }
        }

        int64_t now = monotonic_ms();
        gesture_tick(&ctx.engine, now);

        bool has_timer = gesture_has_active_timer(&ctx.engine);
        if (has_timer) {
            int next_t = gesture_next_timeout_ms(&ctx.engine, now);
            if (next_t >= 0) {
                wakelock_acquire(&ctx, now, next_t + 300, false);
            }
        } else if (ctx.wakelock_held &&
                   (!ctx.wakelock_post_event || now >= ctx.wakelock_until_ms)) {
            wakelock_release(&ctx);
        }

        int timeout_ms = gesture_next_timeout_ms(&ctx.engine, now);
        if (ctx.wakelock_held && !has_timer) {
            int64_t wl_rem = ctx.wakelock_until_ms - now;
            if (wl_rem < 0) wl_rem = 0;
            if (timeout_ms < 0 || (int)wl_rem < timeout_ms) {
                timeout_ms = (int)wl_rem;
            }
        }

        for (int i = 0; i < ctx.dev_count; i++) {
            pfds[i].fd = ctx.devs[i].fd;
            pfds[i].events = POLLIN;
            pfds[i].revents = 0;
        }

        int ret = poll(pfds, (nfds_t)ctx.dev_count, timeout_ms);
        if (ret < 0) {
            if (errno == EINTR) continue;
            log_msg(&ctx, false, "poll() error: %s", strerror(errno));
            interruptible_sleep_s(1);
            continue;
        }

        now = monotonic_ms();
        if (ret == 0) {
            gesture_tick(&ctx.engine, now);
            continue;
        }

        bool need_rescan = false;
        for (int i = 0; i < ctx.dev_count; i++) {
            if (pfds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                log_msg(&ctx, false, "Device %s disconnected, will rescan", ctx.devs[i].path);
                need_rescan = true;
                break;
            }
            if (!(pfds[i].revents & POLLIN)) continue;

            struct input_event ev;
            bool forwarded_non_vol = false;
            while (true) {
                ssize_t n = read(ctx.devs[i].fd, &ev, sizeof(ev));
                if (n < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    if (errno == EINTR) continue;
                    log_msg(&ctx, false, "Read error on %s (%s): %s — will rescan",
                            ctx.devs[i].path, ctx.devs[i].name, strerror(errno));
                    need_rescan = true;
                    break;
                }
                if (n == 0) {
                    log_msg(&ctx, false, "EOF on %s (%s) — will rescan",
                            ctx.devs[i].path, ctx.devs[i].name);
                    need_rescan = true;
                    break;
                }
                if (n != (ssize_t)sizeof(ev)) break;

                now = monotonic_ms();

                if (ev.type == EV_KEY && (ev.code == KEY_VOLUMEUP || ev.code == KEY_VOLUMEDOWN)) {
                    gesture_on_volume_key(&ctx.engine, ev.code, ev.value, now);
                } else if (ev.type == EV_KEY && ev.code == KEY_POWER) {
                    ctx.screen_cache_valid = false;
                    gesture_on_power_key(&ctx.engine, ev.value, now);
                } else if (ev.type == EV_MSC) {
                    /* Skip raw scan codes so swallowed key presses emit nothing */
                    continue;
                } else if (ev.type == EV_SYN) {
#ifdef SYN_DROPPED
                    if (ev.code == SYN_DROPPED) {
                        log_msg(&ctx, false, "SYN_DROPPED on %s — resetting gesture state",
                                ctx.devs[i].path);
                        gesture_reset(&ctx.engine);
                        forwarded_non_vol = false;
                        continue;
                    }
#endif
                    if (forwarded_non_vol) {
                        uinput_send_event(ctx.uinput_fd, ev.type, ev.code, ev.value);
                        forwarded_non_vol = false;
                    }
                } else if (ev.type == EV_KEY || ev.type == EV_SW) {
                    /* Forward only event types registered on the virtual uinput device */
                    uinput_send_event(ctx.uinput_fd, ev.type, ev.code, ev.value);
                    forwarded_non_vol = true;
                }
            }
            if (need_rescan) break;
        }

        if (need_rescan && !g_stop) {
            release_runtime_resources(&ctx);
            interruptible_sleep_s(1);
        }
    }

    log_msg(&ctx, false, "Shutting down Audio Control daemon");
    release_runtime_resources(&ctx);
    wakelock_force_unlock();
    release_pidfile_lock(&ctx);
    return 0;
}
