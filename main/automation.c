#include "automation.h"

#include <esp_log.h>
#include <esp_sntp.h>
#include <nvs_flash.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <time.h>
#include <sys/time.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>

#include "state.h"
#include "server_client.h"
#include "power_off.h"
#include "telegram.h"
#include "wake_gate_logic.h"
#include "wol.h"
#include "system_health.h"

#include "sdkconfig.h"

static const char *TAG = "automation";

#define NTP_SERVER_1        "pool.ntp.org"
#define NTP_SERVER_2        "time.google.com"
#define GMT_OFFSET_PERU_SEC (-5 * 3600)  // Peru UTC-5, no DST

#define NVS_NAMESPACE        "automation"
#define NVS_KEY_ENABLED      "enabled"
#define NVS_KEY_SUSPEND_MIN  "suspend_min"
#define NVS_KEY_OFF_MIN      "off_min"
#define NVS_KEY_QUIET_START  "quiet_start"
#define NVS_KEY_QUIET_END    "quiet_end"
#define NVS_KEY_WAKE_START   "wake_start"
#define NVS_KEY_WAKE_END     "wake_end"
#define NVS_KEY_LAST_KICK_MS "last_kick_ms"

// Cada cuanto se escribe el kick en NVS (ver automation_kick). El valor
// en RAM se actualiza siempre; esto acota el desgaste de flash y el
// bloqueo que un commit le mete a los demas usuarios de NVS.
#define KICK_PERSIST_EVERY_MS 30000UL
#define NVS_KEY_OFF_CYCLE    "off_cycle"
#define NVS_KEY_OFF_DEADLINE "off_deadline"
#define NVS_KEY_SYNC_PENDING "sync_pending"

#define CHECK_INTERVAL_S     30
#define KICK_TASK_STACK      8192
#define KICK_TASK_PRIO       4

// Defaults: vienen de Kconfig en tiempo de compilación, pero también se
// usan como fallback si NVS no tiene valores guardados.
static const automation_config_t DEFAULTS = {
    .enabled           = CONFIG_AUTO_DEFAULT_ENABLED,
    .suspend_after_min = CONFIG_AUTO_SUSPEND_AFTER_MIN,
    .off_after_min     = CONFIG_AUTO_OFF_AFTER_MIN,
    .quiet_start_min   = CONFIG_AUTO_QUIET_START_MIN,
    .quiet_end_min     = CONFIG_AUTO_QUIET_END_MIN,
    .wake_start_min    = CONFIG_AUTO_WAKE_START_MIN,
    .wake_end_min      = CONFIG_AUTO_WAKE_END_MIN,
};

static automation_config_t g_cfg;
static volatile uint32_t   g_last_interaction_ms = 0;
static volatile bool       g_initialized         = false;
static volatile bool       g_last_in_quiet       = false;

// Backoff state: cuando el intento de auto-off falla (server no wake-up
// desde S3, o /off no llega), NO seguimos reintentando cada 30s. Aplicamos
// backoff exponencial para no spammear y notificar al usuario.
static volatile uint32_t   g_off_last_failure_ms = 0;
static volatile uint32_t   g_off_failure_count   = 0;

// Ciclo interno de auto-off: activo desde que mandamos /suspend (o
// detectamos SUSPEND externo) hasta que el /off termina o se cancela.
// Es INDEPENDIENTE del estado reportado por el poll: el poll degrada
// SUSPEND -> OFF a los 5 min sin respuesta (LAST_ON_HEURISTIC_MS) y eso
// NO debe matar el WOL+/off pendiente. Persistido en NVS para sobrevivir
// al auto-reboot del ESP32 (60 min) a mitad del ciclo.
static volatile bool     g_off_cycle_active    = false;
static volatile uint32_t g_off_deadline_unix   = 0;  // 0 = sin deadline
static volatile bool     g_server_sync_pending = false;

#define OFF_BACKOFF_BASE_S    300  // 5 min tras 1er fallo
#define OFF_BACKOFF_MAX_S     1800 // 30 min tras varios fallos
#define OFF_BACKOFF_FACTOR    2

// ─── NVS helpers ──────────────────────────────────────────────
static esp_err_t nvs_open_read(nvs_handle_t *out) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return err;
    *out = h;
    return err;
}

static esp_err_t nvs_open_write(nvs_handle_t *out) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open write failed: %s", esp_err_to_name(err));
        return err;
    }
    *out = h;
    return ESP_OK;
}

static void cycle_persist(void) {
    nvs_handle_t h;
    if (nvs_open_write(&h) != ESP_OK) return;
    nvs_set_u8(h,  NVS_KEY_OFF_CYCLE,    g_off_cycle_active ? 1 : 0);
    nvs_set_u32(h, NVS_KEY_OFF_DEADLINE, g_off_deadline_unix);
    nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "off-cycle persisted: active=%d deadline=%lu",
             (int)g_off_cycle_active, (unsigned long)g_off_deadline_unix);
}

static void cycle_clear(void) {
    g_off_cycle_active = false;
    g_off_deadline_unix = 0;
    nvs_handle_t h;
    if (nvs_open_write(&h) != ESP_OK) return;
    nvs_set_u8(h, NVS_KEY_OFF_CYCLE, 0);
    nvs_set_u32(h, NVS_KEY_OFF_DEADLINE, 0);
    nvs_commit(h);
    nvs_close(h);
}

static void sync_pending_persist(bool pending) {
    g_server_sync_pending = pending;
    nvs_handle_t h;
    if (nvs_open_write(&h) != ESP_OK) return;
    nvs_set_u8(h, NVS_KEY_SYNC_PENDING, pending ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}

static bool sync_server_now(void) {
    esp_err_t err = server_send_auto_suspend(g_cfg.enabled, g_cfg.suspend_after_min);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "synced auto-suspend to server: enabled=%d idle_min=%u",
                 (int)g_cfg.enabled, (unsigned)g_cfg.suspend_after_min);
        if (g_server_sync_pending) {
            sync_pending_persist(false);
        }
        return true;
    }
    ESP_LOGW(TAG, "could not sync auto-suspend to server (%s); marked pending",
             esp_err_to_name(err));
    if (!g_server_sync_pending) {
        sync_pending_persist(true);
    }
    return false;
}

static esp_err_t load_from_nvs(void) {
    nvs_handle_t h;
    esp_err_t err = nvs_open_read(&h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "no NVS config — using defaults");
        g_cfg = DEFAULTS;
        return ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open read failed: %s — using defaults", esp_err_to_name(err));
        g_cfg = DEFAULTS;
        return err;
    }

    g_cfg = DEFAULTS;
    uint8_t u8 = 0;
    uint16_t u16 = 0;
    uint32_t u32 = 0;

    if (nvs_get_u8(h, NVS_KEY_ENABLED, &u8) == ESP_OK) {
        g_cfg.enabled = (u8 != 0);
    }
    if (nvs_get_u16(h, NVS_KEY_SUSPEND_MIN, &u16) == ESP_OK) {
        g_cfg.suspend_after_min = u16;
    }
    if (nvs_get_u16(h, NVS_KEY_OFF_MIN, &u16) == ESP_OK) {
        g_cfg.off_after_min = u16;
    }
    if (nvs_get_u16(h, NVS_KEY_QUIET_START, &u16) == ESP_OK) {
        g_cfg.quiet_start_min = u16;
    }
    if (nvs_get_u16(h, NVS_KEY_QUIET_END, &u16) == ESP_OK) {
        g_cfg.quiet_end_min = u16;
    }
    if (nvs_get_u16(h, NVS_KEY_WAKE_START, &u16) == ESP_OK) {
        g_cfg.wake_start_min = u16;
    }
    if (nvs_get_u16(h, NVS_KEY_WAKE_END, &u16) == ESP_OK) {
        g_cfg.wake_end_min = u16;
    }
    if (nvs_get_u32(h, NVS_KEY_LAST_KICK_MS, &u32) == ESP_OK) {
        g_last_interaction_ms = u32;
    }
    uint8_t cycle8 = 0;
    uint32_t deadline32 = 0;
    if (nvs_get_u8(h, NVS_KEY_OFF_CYCLE, &cycle8) == ESP_OK && cycle8) {
        g_off_cycle_active = true;
        nvs_get_u32(h, NVS_KEY_OFF_DEADLINE, &deadline32);
        g_off_deadline_unix = deadline32;
        ESP_LOGW(TAG, "resuming off-cycle after boot: deadline_unix=%lu",
                 (unsigned long)g_off_deadline_unix);
    }
    uint8_t sync8 = 0;
    if (nvs_get_u8(h, NVS_KEY_SYNC_PENDING, &sync8) == ESP_OK && sync8) {
        g_server_sync_pending = true;
    }

    nvs_close(h);
    ESP_LOGI(TAG, "loaded from NVS: en=%d sus=%u off=%u q=[%u..%u) kick=%u cycle=%d",
             (int)g_cfg.enabled,
             (unsigned)g_cfg.suspend_after_min,
             (unsigned)g_cfg.off_after_min,
             (unsigned)g_cfg.quiet_start_min,
             (unsigned)g_cfg.quiet_end_min,
             (unsigned)g_last_interaction_ms,
             (int)g_off_cycle_active);
    return ESP_OK;
}

static esp_err_t save_to_nvs(void) {
    nvs_handle_t h;
    esp_err_t err = nvs_open_write(&h);
    if (err != ESP_OK) return err;

    esp_err_t ret = ESP_OK;
    ret |= nvs_set_u8(h,  NVS_KEY_ENABLED,     g_cfg.enabled ? 1 : 0);
    ret |= nvs_set_u16(h, NVS_KEY_SUSPEND_MIN, g_cfg.suspend_after_min);
    ret |= nvs_set_u16(h, NVS_KEY_OFF_MIN,     g_cfg.off_after_min);
    ret |= nvs_set_u16(h, NVS_KEY_QUIET_START, g_cfg.quiet_start_min);
    ret |= nvs_set_u16(h, NVS_KEY_QUIET_END,   g_cfg.quiet_end_min);
    ret |= nvs_set_u16(h, NVS_KEY_WAKE_START,  g_cfg.wake_start_min);
    ret |= nvs_set_u16(h, NVS_KEY_WAKE_END,    g_cfg.wake_end_min);
    ret |= nvs_set_u32(h, NVS_KEY_LAST_KICK_MS, g_last_interaction_ms);
    if (ret == ESP_OK) {
        ret = nvs_commit(h);
    }
    nvs_close(h);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "save_to_nvs failed: %s", esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG, "saved to NVS: en=%d sus=%u off=%u q=[%u..%u)",
                 (int)g_cfg.enabled,
                 (unsigned)g_cfg.suspend_after_min,
                 (unsigned)g_cfg.off_after_min,
                 (unsigned)g_cfg.quiet_start_min,
                 (unsigned)g_cfg.quiet_end_min);
    }
    return ret;
}

// ─── Time helpers ─────────────────────────────────────────────
static bool in_quiet_hours(int now_min) {
    int qs = (int)g_cfg.quiet_start_min;
    int qe = (int)g_cfg.quiet_end_min;
    if (qs == qe) return false;
    if (qs < qe) {
        return (now_min >= qs && now_min < qe);
    }
    // wrap midnight (e.g., 22:00..08:00)
    return (now_min >= qs || now_min < qe);
}

static bool get_local_min(int *out_min) {
    time_t now = time(NULL);
    if (now == (time_t)-1 || now < 1704067200) { // pre-2024
        time_t rtc_now = 0;
        if (system_health_restore_rtc_time(&rtc_now)) {
            struct timeval tv = { .tv_sec = rtc_now, .tv_usec = 0 };
            settimeofday(&tv, NULL);
            now = rtc_now;
        } else {
            return false;
        }
    } else {
        system_health_save_rtc_time(now);
    }
    // El ESP-IDF base no tiene tzdata, así que convertimos manualmente a hora
    // de Perú (UTC-5, sin DST) en lugar de pelear con setenv("TZ", ...).
    now += GMT_OFFSET_PERU_SEC;
    struct tm timeinfo;
    gmtime_r(&now, &timeinfo);
    // 1970-era tm_year indica que SNTP nunca sincronizó.
    if (timeinfo.tm_year < (2020 - 1900)) return false;
    *out_min = timeinfo.tm_hour * 60 + timeinfo.tm_min;
    return true;
}

static void ntp_init(void) {
    if (esp_sntp_enabled()) {
        ESP_LOGI(TAG, "SNTP already running");
        return;
    }
    ESP_LOGI(TAG, "starting SNTP (%s, %s)", NTP_SERVER_1, NTP_SERVER_2);
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, NTP_SERVER_1);
    esp_sntp_setservername(1, NTP_SERVER_2);
    esp_sntp_set_sync_interval(6UL * 3600 * 1000);  // re-sync cada 6h
    esp_sntp_init();
}

// ─── Public API ───────────────────────────────────────────────
void automation_kick(void) {
    if (!g_initialized) return;
    g_last_interaction_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    ESP_LOGD(TAG, "kick — last_interaction_ms=%u", (unsigned)g_last_interaction_ms);

    // Un kick cancela el ciclo de auto-off SOLO si el servidor esta ENCENDIDO:
    // ahi el kick significa "hay alguien usando el negocio".
    //
    // Si el servidor esta en S3 (suspendido), el kick no viene de un usuario:
    // viene del portal del ESP32 (el splash consulta /diag cada 1-2 s) o de un
    // comando de Telegram. Cancelar el ciclo en ese caso dejaba al servidor
    // SUSPENDIDO PARA SIEMPRE (con su Tailscale caida por el S3) y jamas se
    // apagaba de verdad: era exactamente el sintoma reportado.
    if (g_off_cycle_active && state_get() == SERVER_STATE_ON) {
        ESP_LOGI(TAG, "kick received while off-cycle active (server ON) -> cancelling off-cycle");
        cycle_clear();
    }

    // Persistir el kick tambien permite sobrevivir reboots: si server
    // sigue ON tras un reboot del ESP32, no queremos suspend inmediato
    // porque el usuario estuvo activo hace 1 minuto.
    //
    // PERO solo cada KICK_PERSIST_EVERY_MS: automation_kick() lo llama
    // CADA request (incluidos los polls del splash, que son 1 por segundo
    // mientras arranca el servidor) y un commit de NVS es un erase+write de
    // flash que ademas bloquea a los demas usuarios de NVS (el poll de estado
    // con boot_time, el watchdog). Un arranque en frio son ~40 requests por
    // minuto desde el splash: 40 commits de flash sin ningun aporte. El valor
    // en RAM siempre se actualiza; el throttle es solo de escritura.
    static uint32_t s_kick_persisted_ms = 0;
    if ((uint32_t)(g_last_interaction_ms - s_kick_persisted_ms) < KICK_PERSIST_EVERY_MS) {
        return;
    }
    nvs_handle_t h;
    if (nvs_open_write(&h) == ESP_OK) {
        nvs_set_u32(h, NVS_KEY_LAST_KICK_MS, g_last_interaction_ms);
        nvs_commit(h);
        nvs_close(h);
        s_kick_persisted_ms = g_last_interaction_ms;
    }
}

void automation_get_config(automation_config_t *out) {
    if (out == NULL) return;
    *out = g_cfg;
}

esp_err_t automation_set_config(const automation_config_t *cfg) {
    automation_config_t prev = g_cfg;
    if (cfg == NULL) {
        g_cfg = DEFAULTS;
    } else {
        g_cfg = *cfg;
    }
    esp_err_t err = save_to_nvs();
    if (err != ESP_OK) return err;

#if CONFIG_AUTO_SERVER_SIDE_SUSPEND
    if (prev.enabled != g_cfg.enabled ||
        prev.suspend_after_min != g_cfg.suspend_after_min ||
        g_server_sync_pending) {
        sync_pending_persist(true);
        sync_server_now();
    }
#else
    (void)prev;
#endif
    return ESP_OK;
}

esp_err_t automation_reset_defaults(void) {
    return automation_set_config(NULL);
}

bool automation_is_enabled(void) {
    return g_cfg.enabled;
}

bool automation_server_sync_pending(void) {
    return g_server_sync_pending;
}

bool automation_is_public_wake_allowed(uint16_t *out_start_min, uint16_t *out_end_min) {
    if (out_start_min) *out_start_min = g_cfg.wake_start_min;
    if (out_end_min)   *out_end_min   = g_cfg.wake_end_min;
    int now_min = -1;
    bool have_time = get_local_min(&now_min);
    return wake_gate_hours_allowed(g_cfg.wake_start_min, g_cfg.wake_end_min,
                                   have_time, now_min);
}

int automation_parse_hhmm(const char *s) {
    if (s == NULL) return -1;
    while (*s && isspace((unsigned char)*s)) s++;
    if (!isdigit((unsigned char)*s)) return -1;

    int h = 0, m = 0;
    int n = 0;
    while (isdigit((unsigned char)*s) && n < 3) {
        h = h * 10 + (*s - '0');
        s++; n++;
    }
    if (h < 0 || h > 23) return -1;
    if (*s != ':') return -1;
    s++;
    n = 0;
    while (isdigit((unsigned char)*s) && n < 3) {
        m = m * 10 + (*s - '0');
        s++; n++;
    }
    if (m < 0 || m > 59) return -1;
    while (*s && isspace((unsigned char)*s)) s++;
    if (*s != 0) return -1;
    return h * 60 + m;
}

static void format_min(uint16_t min_of_day, char *out, size_t out_size) {
    snprintf(out, out_size, "%02u:%02u", min_of_day / 60, min_of_day % 60);
}

void automation_status_str(char *out, size_t out_size) {
    if (out == NULL || out_size == 0) return;
    char qs[8], qe[8], ws[8], we[8], wh[40];
    format_min(g_cfg.quiet_start_min, qs, sizeof(qs));
    format_min(g_cfg.quiet_end_min,   qe, sizeof(qe));
    if (g_cfg.wake_start_min == g_cfg.wake_end_min) {
        snprintf(wh, sizeof(wh), "disabled (24/7)");
    } else {
        format_min(g_cfg.wake_start_min, ws, sizeof(ws));
        format_min(g_cfg.wake_end_min,   we, sizeof(we));
        snprintf(wh, sizeof(wh), "%s - %s (Peru UTC-5)", ws, we);
    }

    uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    uint32_t idle_ms = (g_last_interaction_ms > 0 && now_ms >= g_last_interaction_ms)
                     ? (now_ms - g_last_interaction_ms) : 0;
    uint32_t idle_min = idle_ms / 60000UL;

    server_state_t st = state_get();

    char sus_str[64];
#if CONFIG_AUTO_SERVER_SIDE_SUSPEND
    const char *sync_note = g_server_sync_pending ? ", sync pendiente" : "";
    if (g_cfg.suspend_after_min == 0) {
        snprintf(sus_str, sizeof(sus_str), "disabled (server-controlled%s)", sync_note);
    } else {
        snprintf(sus_str, sizeof(sus_str), "%u min inactivity (server%s)",
                 (unsigned)g_cfg.suspend_after_min, sync_note);
    }
#else
    if (g_cfg.suspend_after_min == 0) {
        snprintf(sus_str, sizeof(sus_str), "disabled");
    } else {
        snprintf(sus_str, sizeof(sus_str), "%u min inactivity", (unsigned)g_cfg.suspend_after_min);
    }
#endif

    int p = snprintf(out, out_size,
        "Automation: %s\n"
        "  suspend after: %s\n"
        "  off after:     %u min post-suspend\n"
        "  quiet hours:   %s - %s (Peru UTC-5)\n"
        "  wake hours:    %s\n"
        "  state: %s\n"
        "  last interaction: %u min ago",
        g_cfg.enabled ? "ENABLED" : "DISABLED",
        sus_str,
        (unsigned)g_cfg.off_after_min,
        qs, qe,
        wh,
        server_state_str(st),
        (unsigned)idle_min);

#if !CONFIG_AUTO_SERVER_SIDE_SUSPEND
    if (g_cfg.enabled && st == SERVER_STATE_ON && g_cfg.suspend_after_min > 0) {
        uint32_t left = (idle_min < g_cfg.suspend_after_min)
                      ? (g_cfg.suspend_after_min - idle_min) : 0;
        p += snprintf(out + p, out_size - p,
            "\n  next action: suspend in %u min", (unsigned)left);
    } else
#endif
    if (g_cfg.enabled && st == SERVER_STATE_SUSPEND && g_cfg.off_after_min > 0) {
        uint32_t left = (idle_min < g_cfg.off_after_min)
                      ? (g_cfg.off_after_min - idle_min) : 0;
        int now_min_local = -1;
        bool quiet = !get_local_min(&now_min_local) || in_quiet_hours(now_min_local);
        p += snprintf(out + p, out_size - p,
            "\n  next action: off in %u min%s",
            (unsigned)left,
            quiet ? " (SUPPRESSED — quiet hours or NTP unsynced)" : "");
    }

    (void)p;
}

// ─── Task ─────────────────────────────────────────────────────
static void notify_authorized(const char *text) {
    if (text == NULL || *text == 0) return;
    // Reusamos la API pública: telegram_send_text a un chat_id. Como
    // automation.c no conoce los IDs autorizados (privados en telegram.c),
    // usamos telegram_broadcast — función agregada en telegram.h.
    telegram_broadcast(text);
}

static void automation_task(void *arg) {
    ESP_LOGI(TAG, "task started: enabled=%d sus=%u off=%u q=[%u..%u)",
             (int)g_cfg.enabled,
             (unsigned)g_cfg.suspend_after_min,
             (unsigned)g_cfg.off_after_min,
             (unsigned)g_cfg.quiet_start_min,
             (unsigned)g_cfg.quiet_end_min);

    // Si el NVS tenía un last_kick_ms y la diferencia es razonable (< 24h),
    // mantenerlo. Si pasó más de un día, forzar kick (no queremos
    // suspend inmediato post-reboot).
    uint32_t boot_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    if (g_last_interaction_ms == 0 ||
        (boot_ms - g_last_interaction_ms) > 24UL * 3600UL * 1000UL) {
        g_last_interaction_ms = boot_ms;
    }

    while (1) {
        system_health_heartbeat(HEALTH_CHANNEL_AUTOMATION);
        vTaskDelay(pdMS_TO_TICKS(CHECK_INTERVAL_S * 1000));
        system_health_heartbeat(HEALTH_CHANNEL_AUTOMATION);

        server_state_t st = state_get();

#if CONFIG_AUTO_SERVER_SIDE_SUSPEND
        if (g_server_sync_pending && st == SERVER_STATE_ON) {
            if (sync_server_now()) {
                char msg[160];
                snprintf(msg, sizeof(msg),
                         "Automation: sincronizado con server (enabled=%d, suspend=%u min).",
                         (int)g_cfg.enabled, (unsigned)g_cfg.suspend_after_min);
                notify_authorized(msg);
            }
        }
#endif

        if (!g_cfg.enabled) continue;

        // Si el poll degradó SUSPEND -> OFF (5 min sin respuesta del S3) pero
        // nuestro ciclo de auto-off sigue activo, NO abandonar: seguimos en el
        // brazo de off. El estado reportado pasa a OFF pero el server físico
        // sigue en S3. Antes moría aquí y el /off nunca se enviaba.
        bool in_off_cycle = g_off_cycle_active;

        if (st == SERVER_STATE_OFF && in_off_cycle) {
            ESP_LOGD(TAG, "state=OFF but off-cycle active (poll degraded SUSPEND->OFF), continuing off branch");
        }

        if (st != SERVER_STATE_ON && st != SERVER_STATE_SUSPEND && !in_off_cycle) {
            // OFF real sin ciclo o UNKNOWN: nada que temporizar.
            continue;
        }

        uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        uint32_t idle_ms = now_ms - g_last_interaction_ms;
        uint32_t idle_min = idle_ms / 60000UL;

        if (st == SERVER_STATE_ON) {
            // El server está ON: si veníamos de un ciclo de off (p.ej. WOL
            // del brazo de off lo despertó, o alguien lo encendió), el ciclo
            // ya no aplica salvo que sea el nuestro. El brazo de off maneja
            // su propio WOL dentro de la misma iteración; al volver aquí con
            // ON y ciclo activo, lo cancelamos (fue despertado).
            if (in_off_cycle) {
                ESP_LOGI(TAG, "off-cycle cancelled: server is ON");
                cycle_clear();
            }
#if CONFIG_AUTO_SERVER_SIDE_SUSPEND
            // server controla ON -> SUSPEND segun actividad real del servidor.
            continue;
#else
            if (g_cfg.suspend_after_min == 0) continue;
            if (idle_min < g_cfg.suspend_after_min) continue;

            ESP_LOGI(TAG,
                "ACTION: idle %u min >= %u min threshold. POST /suspend to server:%d",
                (unsigned)idle_min, (unsigned)g_cfg.suspend_after_min,
                CONFIG_SERVER_HTTP_PORT);
            char msg[160];
            snprintf(msg, sizeof(msg),
                "Automation: server idle %u min. Sending /suspend.",
                (unsigned)idle_min);
            notify_authorized(msg);

            esp_err_t sres = server_send_suspend();
            if (sres == ESP_OK) {
                ESP_LOGI(TAG, "ACTION: /suspend OK, state -> SUSPEND, off-timer reset");
                state_set(SERVER_STATE_SUSPEND);
                g_last_interaction_ms = now_ms;  // arranca el segundo timer
                g_last_in_quiet = false;
                // Activar ciclo interno de auto-off: inmune a la degradacion
                // SUSPEND->OFF del poll y persistido (sobrevive reboots).
                if (g_cfg.off_after_min > 0) {
                    g_off_cycle_active = true;
                    g_off_deadline_unix = (uint32_t)time(NULL)
                                        + (uint32_t)g_cfg.off_after_min * 60U;
                    cycle_persist();
                }
            } else if (power_off_wait_until_down(6000, HEALTH_CHANNEL_AUTOMATION)) {
                // Al igual que en telegram.c: el daemon suspende la maquina ANTES
                // de responder, asi que la respuesta HTTP se pierde casi siempre.
                // Si :22 deja de responder, el suspend funciono: se confirma por sonda.
                ESP_LOGI(TAG, "ACTION: /suspend confirmado por sonda (:22 caido), state -> SUSPEND");
                state_set(SERVER_STATE_SUSPEND);
                g_last_interaction_ms = now_ms;
                g_last_in_quiet = false;
                if (g_cfg.off_after_min > 0) {
                    g_off_cycle_active = true;
                    g_off_deadline_unix = (uint32_t)time(NULL)
                                        + (uint32_t)g_cfg.off_after_min * 60U;
                    cycle_persist();
                }
            } else {
                ESP_LOGW(TAG, "ACTION: /suspend failed (%s), will retry next cycle",
                         esp_err_to_name(sres));
            }
#endif
        } else {
            // SERVER_STATE_SUSPEND (o OFF con ciclo activo tras degradacion)
            //
            // "OFF con rastro de suspension" = el servidor esta en S3 y el poll
            // ya lo degrado a OFF (a los 5 min sin respuesta). Para el
            // apagado es lo mismo que SUSPEND: hay que despertarlo con WOL
            // antes de poder mandarle /off. Sin esto, un /off contestaba
            // "already off" y el servidor se quedaba encendido para siempre.
            bool like_suspend = (st == SERVER_STATE_SUSPEND) ||
                                (st == SERVER_STATE_OFF && state_suspect_suspended());
            if (!in_off_cycle && !like_suspend) continue;  // OFF real

            // Estado SUSPEND observado sin ciclo propio (p.ej. /suspend manual
            // por Telegram o auto-suspend iniciado por server): adoptarlo como ciclo de auto-off.
            // Reiniciamos g_last_interaction_ms y idle_min para que off_after_min cuente
            // desde el momento en que entro a S3, no desde la ultima interaccion en S0.
            if (!in_off_cycle && like_suspend && g_cfg.off_after_min > 0) {
                ESP_LOGI(TAG, "adopting observed SUSPEND as off-cycle");
                g_last_interaction_ms = now_ms;
                idle_min = 0;
                g_off_cycle_active = true;
                g_off_deadline_unix = (uint32_t)time(NULL)
                                    + (uint32_t)g_cfg.off_after_min * 60U;
                cycle_persist();
                in_off_cycle = true;
            }

            if (g_cfg.off_after_min == 0) continue;

            // Disparo por tiempo: idle >= off_after_min, O deadline Unix
            // alcanzado (cubre el caso en que el ESP32 se reinició a mitad
            // del ciclo y el contador idle monótono se perdió).
            uint32_t now_unix = (uint32_t)time(NULL);
            bool deadline_due = (g_off_deadline_unix != 0 && now_unix >= g_off_deadline_unix);
            if (idle_min < g_cfg.off_after_min && !deadline_due) continue;

            // Backoff: si un intento anterior falló, esperamos antes de reintentar.
            if (g_off_last_failure_ms != 0) {
                uint32_t since_ms = now_ms - g_off_last_failure_ms;
                uint32_t cooldown_ms = OFF_BACKOFF_BASE_S * 1000UL;
                for (uint32_t i = 1; i < g_off_failure_count && cooldown_ms < (uint32_t)OFF_BACKOFF_MAX_S * 1000UL; i++) {
                    cooldown_ms *= OFF_BACKOFF_FACTOR;
                }
                if (cooldown_ms > (uint32_t)OFF_BACKOFF_MAX_S * 1000UL) {
                    cooldown_ms = OFF_BACKOFF_MAX_S * 1000UL;
                }
                if (since_ms < cooldown_ms) {
                    ESP_LOGD(TAG, "off-action in backoff (%u s / %u s remaining, %u failures)",
                             (unsigned)(since_ms / 1000),
                             (unsigned)((cooldown_ms - since_ms) / 1000),
                             (unsigned)g_off_failure_count);
                    continue;
                }
            }

            int now_min_local = -1;
            bool have_time = get_local_min(&now_min_local);
            bool quiet = !have_time || in_quiet_hours(now_min_local);

            if (have_time && quiet != g_last_in_quiet) {
                ESP_LOGI(TAG, "quiet hours state changed: %s",
                         quiet ? "ENTERED" : "EXITED");
                g_last_in_quiet = quiet;
            }

            if (quiet) {
                ESP_LOGI(TAG,
                    "idle %u min >= %u min but in quiet hours (or NTP unsynced) — skipping /off",
                    (unsigned)idle_min, (unsigned)g_cfg.off_after_min);
                continue;
            }

            ESP_LOGI(TAG,
                "ACTION: suspended %u min >= %u min, outside quiet hours. WOL + /off",
                (unsigned)idle_min, (unsigned)g_cfg.off_after_min);
            char msg[200];
            snprintf(msg, sizeof(msg),
                "Automation: server suspended for %u min (outside quiet hours). Waking + /off.",
                (unsigned)idle_min);
            notify_authorized(msg);

            // server in S3 has NIC down, so /off can't reach it.
            // ACPI doesn't allow S3->S5 directly; we have to go S3 -> S0 (WOL)
            // -> S5 (/off). Toda la secuencia vive en power_off.c (la misma
            // que usa el /off de Telegram): decide con datos reales, espera
            // con latidos (para que el supervisor de salud no reinicie el
            // ESP32 por una espera larga) y verifica el apagado por sonda
            // cuando la respuesta HTTP se pierde al apagar.
            ESP_LOGI(TAG, "ACTION: secuencia de apagado (WOL si hace falta + /off)");
            power_off_report_t rep;
            power_off_run("automation", HEALTH_CHANNEL_AUTOMATION, &rep);
            if (rep.result == POWER_OFF_RESULT_OK ||
                rep.result == POWER_OFF_RESULT_ALREADY_OFF) {
                ESP_LOGI(TAG, "ACTION: apagado confirmado (%s)", rep.detail);
                g_off_last_failure_ms = 0;
                g_off_failure_count  = 0;
                cycle_clear();
                state_set(SERVER_STATE_OFF);
                char em[220];
                snprintf(em, sizeof(em),
                    "Automation: server apagado (%s).", rep.detail);
                notify_authorized(em);
            } else {
                g_off_last_failure_ms = now_ms;
                g_off_failure_count++;
                uint32_t backoff_s = OFF_BACKOFF_BASE_S;
                for (uint32_t i = 1; i < g_off_failure_count && backoff_s < (uint32_t)OFF_BACKOFF_MAX_S; i++) {
                    backoff_s *= OFF_BACKOFF_FACTOR;
                }
                if (backoff_s > (uint32_t)OFF_BACKOFF_MAX_S) backoff_s = OFF_BACKOFF_MAX_S;
                ESP_LOGW(TAG, "ACTION: apagado NO confirmado (%s), backoff %u s",
                         rep.detail, (unsigned)backoff_s);
                char em[240];
                snprintf(em, sizeof(em),
                    "Automation: no se pudo confirmar el apagado de server (%s). "
                    "Reintento en %u min.",
                    rep.detail, (unsigned)(backoff_s / 60));
                notify_authorized(em);
            }
        }
    }
}

esp_err_t automation_init(void) {
    g_cfg = DEFAULTS;
    g_last_interaction_ms = 0;

    ntp_init();

    esp_err_t err = load_from_nvs();
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "load_from_nvs returned %s — continuing with whatever was loaded",
                 esp_err_to_name(err));
    }

    g_last_interaction_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);

    BaseType_t ok = xTaskCreate(automation_task, "automation",
                                KICK_TASK_STACK, NULL, KICK_TASK_PRIO, NULL);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "xTaskCreate failed");
        return ESP_FAIL;
    }

    g_initialized = true;
    ESP_LOGI(TAG, "init OK");
    return ESP_OK;
}
