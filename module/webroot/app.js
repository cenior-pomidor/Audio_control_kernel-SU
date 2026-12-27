(function () {
  "use strict";

  const CTRL = "/data/adb/modules/audio_control_ksu/control.sh";

  const ACTIONS = [
    ["none", "Отключено"],
    ["next", "Следующий трек"],
    ["prev", "Предыдущий трек"],
    ["play_pause", "Воспроизведение / Пауза"],
    ["play", "Воспроизвести"],
    ["pause", "Пауза"],
    ["stop", "Стоп"],
    ["mute", "Без звука (Mute)"],
    ["fast_forward", "Перемотка вперёд"],
    ["rewind", "Перемотка назад"]
  ];

  const BOOL_KEYS = [
    "enabled",
    "allow_when_screen_on",
    "only_when_media_active",
    "haptic_feedback",
    "include_external_devices",
    "debug_log"
  ];

  const BOOL_DEFAULTS = {
    enabled: true,
    allow_when_screen_on: false,
    only_when_media_active: false,
    haptic_feedback: true,
    include_external_devices: false,
    debug_log: false
  };

  const SELECT_KEYS = [
    "long_vol_up",
    "long_vol_down",
    "long_power",
    "both_press",
    "double_vol_up",
    "double_vol_down",
    "dispatch_mode"
  ];

  const SELECT_DEFAULTS = {
    long_vol_up: "next",
    long_vol_down: "prev",
    long_power: "play_pause",
    both_press: "play_pause",
    double_vol_up: "none",
    double_vol_down: "none",
    dispatch_mode: "media_session"
  };

  const RANGE_KEYS = [
    "long_press_ms",
    "double_press_ms",
    "both_chord_ms",
    "haptic_ms"
  ];

  function hasKsu() {
    return typeof window.ksu !== "undefined" && typeof window.ksu.exec === "function";
  }

  function ksuExec(cmd) {
    return new Promise((resolve, reject) => {
      if (!hasKsu()) {
        reject(new Error("KernelSU API unavailable"));
        return;
      }
      const cbName = "ksu_cb_" + Date.now() + "_" + Math.floor(Math.random() * 1000000);
      window[cbName] = function (errno, stdout, stderr) {
        delete window[cbName];
        resolve({ errno: Number(errno), stdout: stdout || "", stderr: stderr || "" });
      };
      try {
        window.ksu.exec(cmd, "{}", cbName);
      } catch (e) {
        delete window[cbName];
        reject(e);
      }
    });
  }

  let toastTimer = null;
  function showToast(msg) {
    if (hasKsu() && typeof window.ksu.toast === "function") {
      try {
        window.ksu.toast(msg);
      } catch (_) {}
    }
    const el = document.getElementById("toast");
    el.textContent = msg;
    el.classList.remove("hidden");
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => el.classList.add("hidden"), 2500);
  }

  function populateActionSelects() {
    document.querySelectorAll("select.action-select").forEach((sel) => {
      sel.innerHTML = "";
      ACTIONS.forEach(([val, label]) => {
        const opt = document.createElement("option");
        opt.value = val;
        opt.textContent = label;
        sel.appendChild(opt);
      });
    });
  }

  function bindRanges() {
    RANGE_KEYS.forEach((id) => {
      const el = document.getElementById(id);
      const valEl = document.getElementById(id + "_val");
      const update = () => {
        valEl.textContent = el.value + " мс";
      };
      el.addEventListener("input", update);
      update();
    });
  }

  function parseKv(text) {
    const out = {};
    text.split(/\r?\n/).forEach((line) => {
      const clean = line.replace(/#.*$/, "").trim();
      const idx = clean.indexOf("=");
      if (idx > 0) {
        const k = clean.slice(0, idx).trim();
        const v = clean.slice(idx + 1).trim();
        out[k] = v;
      }
    });
    return out;
  }

  async function refreshStatus() {
    const badge = document.getElementById("status-badge");
    const meta = document.getElementById("daemon-meta");
    try {
      const res = await ksuExec(`sh "${CTRL}" status`);
      const st = parseKv(res.stdout);
      const running = st.state === "running";
      const enabled = st.enabled !== "0";
      if (running && enabled) {
        badge.textContent = "Активен";
        badge.className = "badge badge-ok";
      } else if (running && !enabled) {
        badge.textContent = "Приостановлен";
        badge.className = "badge badge-warn";
      } else {
        badge.textContent = "Остановлен";
        badge.className = "badge badge-err";
      }
      meta.textContent = `PID: ${st.pid || "—"} • uinput: ${st.uinput === "1" ? "OK" : "нет"}`;
    } catch (e) {
      badge.textContent = "Нет API";
      badge.className = "badge badge-err";
    }
  }

  async function loadConfig() {
    try {
      const res = await ksuExec(`sh "${CTRL}" get-config`);
      const cfg = parseKv(res.stdout);

      BOOL_KEYS.forEach((k) => {
        document.getElementById(k).checked = (k in cfg)
          ? (cfg[k] === "1" || cfg[k] === "true")
          : Boolean(BOOL_DEFAULTS[k]);
      });

      SELECT_KEYS.forEach((k) => {
        const el = document.getElementById(k);
        el.value = (k in cfg) ? cfg[k] : SELECT_DEFAULTS[k];
      });

      RANGE_KEYS.forEach((k) => {
        if (k in cfg) {
          const el = document.getElementById(k);
          el.value = cfg[k];
          document.getElementById(k + "_val").textContent = el.value + " мс";
        }
      });
    } catch (_) {}
  }

  async function saveConfig() {
    const pairs = [];
    BOOL_KEYS.forEach((k) => {
      pairs.push(`${k}=${document.getElementById(k).checked ? "1" : "0"}`);
    });
    SELECT_KEYS.forEach((k) => {
      pairs.push(`${k}=${document.getElementById(k).value}`);
    });
    RANGE_KEYS.forEach((k) => {
      pairs.push(`${k}=${document.getElementById(k).value}`);
    });

    try {
      const res = await ksuExec(`sh "${CTRL}" set-config ${pairs.join(" ")}`);
      if (res.errno === 0) {
        showToast("Настройки сохранены и применены");
      } else {
        showToast("Ошибка сохранения: " + (res.stderr || res.stdout));
      }
      await refreshStatus();
      await loadDiagnostics();
    } catch (e) {
      showToast("Ошибка: " + e.message);
    }
  }

  async function loadDiagnostics() {
    const devBox = document.getElementById("devices-box");
    const powerBox = document.getElementById("power-box");
    const logBox = document.getElementById("logs-box");
    try {
      const [devs, power, logs] = await Promise.all([
        ksuExec(`sh "${CTRL}" devices`),
        ksuExec(`sh "${CTRL}" power-diag`),
        ksuExec(`sh "${CTRL}" logs 60`)
      ]);
      devBox.textContent = devs.stdout.trim() || "(устройства не найдены)";
      if (powerBox) powerBox.textContent = power.stdout.trim() || "(нет данных)";
      logBox.textContent = logs.stdout.trim() || "(лог пуст)";
    } catch (_) {
      devBox.textContent = "Недоступно вне KernelSU Manager";
      if (powerBox) powerBox.textContent = "Недоступно вне KernelSU Manager";
      logBox.textContent = "Недоступно вне KernelSU Manager";
    }
  }

  function applyPresetHold() {
    document.getElementById("long_vol_up").value = "next";
    document.getElementById("long_vol_down").value = "prev";
    document.getElementById("long_power").value = "play_pause";
    document.getElementById("both_press").value = "play_pause";
    document.getElementById("double_vol_up").value = "none";
    document.getElementById("double_vol_down").value = "none";
    showToast("Пресет «Удержание» выбран — нажмите Сохранить");
  }

  function applyPresetDouble() {
    document.getElementById("long_vol_up").value = "none";
    document.getElementById("long_vol_down").value = "none";
    document.getElementById("long_power").value = "play_pause";
    document.getElementById("both_press").value = "play_pause";
    document.getElementById("double_vol_up").value = "next";
    document.getElementById("double_vol_down").value = "prev";
    showToast("Пресет «Двойное нажатие» выбран — нажмите Сохранить");
  }

  async function init() {
    populateActionSelects();
    bindRanges();

    if (!hasKsu()) {
      document.getElementById("api-warning").classList.remove("hidden");
    }

    document.getElementById("preset-hold").addEventListener("click", applyPresetHold);
    document.getElementById("preset-double").addEventListener("click", applyPresetDouble);

    document.getElementById("btn-save").addEventListener("click", saveConfig);
    document.getElementById("btn-refresh").addEventListener("click", async () => {
      await refreshStatus();
      await loadConfig();
      await loadDiagnostics();
      showToast("Обновлено");
    });

    document.getElementById("btn-restart").addEventListener("click", async () => {
      try {
        await ksuExec(`sh "${CTRL}" restart`);
        await refreshStatus();
        await loadDiagnostics();
        showToast("Демон перезапущен");
      } catch (e) {
        showToast("Ошибка: " + e.message);
      }
    });

    document.getElementById("btn-reset").addEventListener("click", async () => {
      try {
        await ksuExec(`sh "${CTRL}" reset-config`);
        await loadConfig();
        await refreshStatus();
        showToast("Настройки сброшены по умолчанию");
      } catch (e) {
        showToast("Ошибка: " + e.message);
      }
    });

    document.getElementById("btn-load-diag").addEventListener("click", loadDiagnostics);
    document.getElementById("btn-clear-log").addEventListener("click", async () => {
      try {
        await ksuExec(`sh "${CTRL}" clear-logs`);
        await loadDiagnostics();
        showToast("Лог очищен");
      } catch (e) {
        showToast("Ошибка: " + e.message);
      }
    });

    document.querySelectorAll("[data-test]").forEach((btn) => {
      btn.addEventListener("click", async () => {
        const act = btn.getAttribute("data-test");
        try {
          await ksuExec(`sh "${CTRL}" test-action ${act}`);
          showToast("Отправлено: " + act);
        } catch (e) {
          showToast("Ошибка: " + e.message);
        }
      });
    });

    await refreshStatus();
    await loadConfig();
    await loadDiagnostics();
  }

  document.addEventListener("DOMContentLoaded", init);
})();
