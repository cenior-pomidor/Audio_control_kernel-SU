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
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define VIRTUAL_DEV_NAME "volmedia_virtual"
#define WAKELOCK_NAME    "audio_control_ksu"
#define MAX_INPUT_DEVS   32
#define WAKELOCK_HOLD_MS 1500
#define MEDIA_CACHE_MS   300
#define SCREEN_CACHE_MS  250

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

    InputDevice devs[MAX_INPUT_DEVS];
    int dev_count;
    int uinput_fd;

    GestureEngine engine;

    bool wakelock_held;
    int64_t wakelock_until_ms;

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
    clock_gettime(CLOCK_MONOTONIC, &ts);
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

static void write_sysfs(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return;
    ssize_t unused = write(fd, val, strlen(val));
    (void)unused;
    close(fd);
}

static void wakelock_acquire(DaemonCtx *ctx, int64_t now_ms, int hold_ms) {
    if (!ctx->wakelock_held) {
        write_sysfs("/sys/power/wake_lock", WAKELOCK_NAME);
        ctx->wakelock_held = true;
    }
    int64_t until = now_ms + hold_ms;
    if (until > ctx->wakelock_until_ms) {
        ctx->wakelock_until_ms = until;
    }
}

static void wakelock_release(DaemonCtx *ctx) {
    if (ctx->wakelock_held) {
        write_sysfs("/sys/power/wake_unlock", WAKELOCK_NAME);
        ctx->wakelock_held = false;
        ctx->wakelock_until_ms = 0;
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

/* Run an executable synchronously in a child process; returns exit code or -1 */
static int exec_wait(const char *path, char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        execv(path, argv);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
}

/* Double-fork helper so background commands never block the event loop or leave zombies */
static void trigger_haptic_async(int duration_ms) {
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid > 0) {
        waitpid(pid, NULL, 0);
        return;
    }
    pid_t grand = fork();
    if (grand != 0) _exit(0);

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
        waitpid(pid, NULL, 0);
        return;
    }
    pid_t grand = fork();
    if (grand != 0) _exit(0);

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
    if (pipe(pipefd) < 0) return NULL;

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return NULL;
    }
    if (pid == 0) {
        signal(SIGPIPE, SIG_DFL);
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
    if (read_int_file("/sys/class/leds/lcd-backlight/brightness", &val) == 0) {
        return val > 0 ? 1 : 0;
    }

    DIR *dir = opendir("/sys/class/backlight");
    if (!dir) return -1;

    int result = -1;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char bpath[320];
        int n = snprintf(bpath, sizeof(bpath), "/sys/class/backlight/%s/brightness", ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(bpath)) continue;
        if (read_int_file(bpath, &val) == 0) {
            result = (val > 0) ? 1 : 0;
            break;
        }
    }
    closedir(dir);
    return result;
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
    /* Fast check via dumpsys audio for active playback tracks or media_session state=3 (PLAYING) */
    FILE *fp = popen("/system/bin/dumpsys media_session 2>/dev/null", "r");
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
        pclose(fp);
        if (playing) return true;
    }

    fp = popen("/system/bin/dumpsys audio 2>/dev/null", "r");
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
        pclose(fp);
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
}

static void cb_trigger_action(void *user_data, MediaAction action) {
    DaemonCtx *ctx = (DaemonCtx *)user_data;
    int64_t now = monotonic_ms();
    wakelock_acquire(ctx, now, WAKELOCK_HOLD_MS);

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

static bool is_dedicated_power_key_device(int fd, const char *name,
                                          const unsigned long *key_bits) {
    unsigned long ev_bits[NBITS(EV_MAX + 1)];
    memset(ev_bits, 0, sizeof(ev_bits));
    if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0) {
        return false;
    }
    /* Never grab touchscreens, sensors, pointers, headsets, or full keyboards */
    if (TEST_BIT(EV_ABS, ev_bits) || TEST_BIT(EV_REL, ev_bits)) {
        return false;
    }
    if (TEST_BIT(KEY_A, key_bits) || TEST_BIT(KEY_MEDIA, key_bits)) {
        return false;
    }
    static const char *const blocked[] = {
        "touch", "finger", "fpc", "goodix", "focal", "synaptics",
        "atmel", "headset", "jack", "h2w", "hall", "lid", "sensor"
    };
    for (size_t i = 0; i < sizeof(blocked) / sizeof(blocked[0]); i++) {
        if (str_contains_icase(name, blocked[i])) {
            return false;
        }
    }
    return true;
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

        bool is_vol_dev = has_up || has_down;
        bool is_pwr_dev = !is_vol_dev && has_pwr && is_dedicated_power_key_device(fd, name, key_bits);

        if (!is_vol_dev && !is_pwr_dev) {
            close(fd);
            continue;
        }

        bool ext = is_external_bus(id.bustype);
        if (list_only) {
            printf("%s | name=\"%s\" | bus=0x%04x%s | vol_up=%d vol_down=%d power=%d\n",
                   path, name, id.bustype, ext ? " (external)" : " (internal)",
                   has_up, has_down, has_pwr);
            close(fd);
            continue;
        }

        if (ext && !ctx->cfg.include_external_devices) {
            log_msg(ctx, true, "Skipping external device %s (%s, bus=0x%04x)", path, name, id.bustype);
            close(fd);
            continue;
        }

        if (is_pwr_dev && ctx->cfg.long_power == ACTION_NONE) {
            log_msg(ctx, true, "Skipping power-only device %s (%s) since long_power=none", path, name);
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

    ctx->uinput_fd = ufd;
    return 0;
}

static int open_and_grab_all(DaemonCtx *ctx) {
    close_devices(ctx);

    int count = scan_devices(ctx, false);
    if (count <= 0) {
        log_msg(ctx, false, "No volume key input devices found");
        return -1;
    }

    if (setup_uinput(ctx) < 0) {
        close_devices(ctx);
        return -1;
    }

    for (int i = 0; i < ctx->dev_count; i++) {
        if (ioctl(ctx->devs[i].fd, EVIOCGRAB, 1) < 0) {
            log_msg(ctx, false, "Failed to grab %s (%s): %s",
                    ctx->devs[i].path, ctx->devs[i].name, strerror(errno));
            close_devices(ctx);
            return -1;
        }
        ctx->devs[i].grabbed = true;
        log_msg(ctx, false, "Grabbed %s (%s) [vol_up=%d vol_down=%d power=%d]",
                ctx->devs[i].path, ctx->devs[i].name,
                ctx->devs[i].has_vol_up, ctx->devs[i].has_vol_down, ctx->devs[i].has_power);
    }

    return 0;
}

static void write_pidfile(const char *path) {
    if (!path || path[0] == '\0') return;
    FILE *fp = fopen(path, "w");
    if (!fp) return;
    fprintf(fp, "%d\n", (int)getpid());
    fclose(fp);
}

static void print_usage(const char *prog) {
    printf("Usage: %s [options]\n"
           "  --config <path>   Path to config file (default: /data/adb/audio_control_ksu/config.conf)\n"
           "  --pidfile <path>  Path to PID file (default: /data/adb/audio_control_ksu/daemon.pid)\n"
           "  --log <path>      Path to log file (default: /data/adb/audio_control_ksu/daemon.log)\n"
           "  --list-devices    List detected volume input devices and exit\n"
           "  --help            Show this help\n",
           prog);
}

int main(int argc, char **argv) {
    DaemonCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.uinput_fd = -1;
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

    if (list_only) {
        ctx.log_path[0] = '\0';
        scan_devices(&ctx, true);
        return 0;
    }

    config_load_file(&ctx.cfg, ctx.config_path);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    write_pidfile(ctx.pid_path);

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

    /* Wait until volume input devices are available (e.g. during early boot) */
    while (!g_stop && open_and_grab_all(&ctx) < 0) {
        sleep(2);
    }

    struct pollfd pfds[MAX_INPUT_DEVS];
    while (!g_stop) {
        if (g_reload) {
            g_reload = 0;
            bool old_ext = ctx.cfg.include_external_devices;
            bool old_need_pwr = (ctx.cfg.long_power != ACTION_NONE);
            config_load_file(&ctx.cfg, ctx.config_path);
            gesture_update_config(&ctx.engine, &ctx.cfg);
            ctx.screen_cache_valid = false;
            ctx.media_cache_valid = false;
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
            if (old_ext != ctx.cfg.include_external_devices || old_need_pwr != new_need_pwr) {
                open_and_grab_all(&ctx);
            }
        }

        int64_t now = monotonic_ms();
        gesture_tick(&ctx.engine, now);

        /* Release wakelock once idle and hold window expired */
        if (ctx.wakelock_held && !gesture_is_busy(&ctx.engine) && now >= ctx.wakelock_until_ms) {
            wakelock_release(&ctx);
        }

        int timeout_ms = gesture_next_timeout_ms(&ctx.engine, now);
        if (ctx.wakelock_held && !gesture_is_busy(&ctx.engine)) {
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
            sleep(1);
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
                    if (errno == ENODEV) need_rescan = true;
                    break;
                }
                if (n != (ssize_t)sizeof(ev)) break;

                now = monotonic_ms();

                if (ev.type == EV_KEY && (ev.code == KEY_VOLUMEUP || ev.code == KEY_VOLUMEDOWN)) {
                    /* Keep CPU awake while button gesture is active */
                    wakelock_acquire(&ctx, now, ctx.cfg.long_press_ms + 500);
                    gesture_on_volume_key(&ctx.engine, ev.code, ev.value, now);
                } else if (ev.type == EV_KEY && ev.code == KEY_POWER) {
                    ctx.screen_cache_valid = false;
                    wakelock_acquire(&ctx, now, ctx.cfg.long_press_ms + 500);
                    gesture_on_power_key(&ctx.engine, ev.value, now);
                } else if (ev.type == EV_MSC) {
                    /* Skip raw scan codes so swallowed key presses emit nothing */
                    continue;
                } else if (ev.type == EV_SYN) {
                    if (forwarded_non_vol) {
                        uinput_send_event(ctx.uinput_fd, ev.type, ev.code, ev.value);
                        forwarded_non_vol = false;
                    }
                } else {
                    /* Forward all other events (e.g. EV_SW, other EV_KEY) immediately */
                    uinput_send_event(ctx.uinput_fd, ev.type, ev.code, ev.value);
                    forwarded_non_vol = true;
                }
            }
        }

        if (need_rescan && !g_stop) {
            sleep(1);
            while (!g_stop && open_and_grab_all(&ctx) < 0) {
                sleep(2);
            }
        }
    }

    log_msg(&ctx, false, "Shutting down Audio Control daemon");
    wakelock_release(&ctx);
    close_devices(&ctx);
    if (ctx.pid_path[0] != '\0') unlink(ctx.pid_path);
    return 0;
}
