// WiFi hardware test — see wifi_test.h. Built only in env:ori_wifi_test.
//
// Load it adds, all at once, on top of the normal firmware (BLE, ANCS, UI):
//   • Bulk HTTP: back-to-back 4 MB downloads from the PC tool, every byte copied
//     into a 1 MB PSRAM ring — the PSRAM write traffic a staged ICS feed or
//     firmware image will cause, competing with LCD_CAM's continuous
//     framebuffer scan-out. Each chunk is checked twice: as it arrives (network
//     path) and again half a ring behind the write head, far enough back to be
//     out of cache, so that read comes from PSRAM itself.
//   • HTTPS: a real TLS request to Open-Meteo every N seconds, from its own
//     task, so the handshake's internal-RAM peak lands on top of everything else.
//   • Full-screen LVGL redraw at N Hz, so rendering adds its own PSRAM traffic.
// What it can't measure is picture drift. That's what the gold frame on the top
// layer is for: it must stay pinned to the screen edges.
//
// Serial protocol (USB CDC, one command per line, fields tab-separated):
//   PC → Ori  "#wtest cfg\t<ssid>\t<pass>\t<host>\t<port>\t<redraw_hz>\t<tls_s>"
//               saves to NVS and (re)starts the load
//             "#wtest stop"  stops the load and erases the saved config
//   Ori → PC  "[wtest] stats k=v ..." every 2 s while running
//             "[wtest] event <what> k=v ..." on anything notable
// The config lives in NVS so a crash mid-soak resumes on its own; the PC tool
// counts the reboots.

#include "wifi_test.h"

#include <Arduino.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>
#include <lvgl.h>

#include "ble/ancs_client.h"
#include "ble/ble_manager.h"
#include "ori_log.h"
#include "theme.h"

namespace wifi_test {
namespace {

// A multiple of RING_BYTES, and every download starts at ring offset 0, so ring
// byte p always holds pattern_at(p) — any part of the ring can be checked at
// any time, whichever download wrote it.
constexpr uint32_t BLOB_BYTES          = 4u * 1024u * 1024u;
constexpr size_t   RING_BYTES          = 1024u * 1024u;
constexpr uint32_t STALL_TIMEOUT_MS    = 10000;
constexpr uint32_t STATS_INTERVAL_MS   = 2000;
constexpr uint32_t OVERLAY_INTERVAL_MS = 1000;
constexpr char     NVS_NS[]            = "wtest";
// Same provider the WiFi build will poll for weather (.claude/memory.md).
constexpr char     TLS_URL[] =
    "https://api.open-meteo.com/v1/forecast"
    "?latitude=49.28&longitude=-123.12&current=temperature_2m,weather_code";

struct Config {
    char     ssid[33];
    char     pass[65];
    char     host[64];
    uint16_t port;
    uint8_t  redraw_hz;
    uint16_t tls_s;
};

Config            g_cfg       = {};
SemaphoreHandle_t g_cfg_mutex = nullptr;
volatile bool     g_running   = false;

// Written by the load tasks on core 0, read by poll() on core 1.
volatile uint32_t g_rx_total    = 0;  // bytes; wraps at 4 GB, only deltas matter
volatile uint32_t g_blobs_ok    = 0;
volatile uint32_t g_http_err    = 0;
volatile uint32_t g_net_bad     = 0;  // bytes wrong on arrival
volatile uint32_t g_psram_bad   = 0;  // bytes wrong on read-back from PSRAM
volatile uint32_t g_tls_ok      = 0;
volatile uint32_t g_tls_err     = 0;
volatile uint32_t g_tls_last_ms = 0;
volatile uint32_t g_wifi_drops  = 0;

uint32_t g_last_kbps = 0;  // main task only

uint8_t*     g_ring         = nullptr;
uint8_t      g_rx_buf[4096];
TaskHandle_t g_bulk_task    = nullptr;
TaskHandle_t g_tls_task     = nullptr;
lv_obj_t*    g_label        = nullptr;
lv_timer_t*  g_redraw_timer = nullptr;

char   g_line[256];
size_t g_line_len = 0;

// Must match pattern_block() in tools/wifi_hw_test.py.
inline uint8_t pattern_at(uint32_t off) {
    uint32_t j = off & 0xFFFFu;
    return (uint8_t)((j * 31u) ^ (j >> 8) ^ 0x5Au);
}

Config cfg_snapshot() {
    xSemaphoreTake(g_cfg_mutex, portMAX_DELAY);
    Config c = g_cfg;
    xSemaphoreGive(g_cfg_mutex);
    return c;
}

// ── Load tasks (core 0) ────────────────────────────────────────────────────

// Counts bytes in [ring+pos, ring+pos+len) that don't match the pattern.
uint32_t ring_mismatches(size_t pos, size_t len) {
    uint32_t bad = 0;
    for (size_t i = 0; i < len; ++i) {
        size_t p = (pos + i) % RING_BYTES;
        if (g_ring[p] != pattern_at((uint32_t)p)) ++bad;
    }
    return bad;
}

void download_one(const Config& cfg) {
    char url[128];
    snprintf(url, sizeof(url), "http://%s:%u/blob?bytes=%u",
             cfg.host, (unsigned)cfg.port, (unsigned)BLOB_BYTES);

    WiFiClient client;
    HTTPClient http;
    http.setTimeout(STALL_TIMEOUT_MS);
    if (!http.begin(client, url)) {
        g_http_err++;
        vTaskDelay(pdMS_TO_TICKS(2000));
        return;
    }
    int code = http.GET();
    if (code != HTTP_CODE_OK) {
        g_http_err++;
        LOG("[wtest] event http_fail code=%d (%s)\n", code,
            HTTPClient::errorToString(code).c_str());
        http.end();
        vTaskDelay(pdMS_TO_TICKS(2000));
        return;
    }

    auto*    stream        = http.getStreamPtr();
    uint32_t got           = 0;
    uint32_t last_progress = millis();
    bool     logged_bad    = false;
    while (got < BLOB_BYTES && g_running) {
        int avail = stream->available();
        if (avail <= 0) {
            if (!stream->connected() || millis() - last_progress > STALL_TIMEOUT_MS) break;
            vTaskDelay(1);
            continue;
        }
        size_t want = min((size_t)avail, sizeof(g_rx_buf));
        want        = min(want, (size_t)(BLOB_BYTES - got));
        int n = stream->read(g_rx_buf, want);
        if (n <= 0) continue;

        uint32_t net_bad = 0;
        for (int i = 0; i < n; ++i) {
            if (g_rx_buf[i] != pattern_at(got + i)) ++net_bad;
        }

        size_t pos  = got % RING_BYTES;
        size_t done = 0;
        while (done < (size_t)n) {
            size_t chunk = min((size_t)n - done, RING_BYTES - pos);
            memcpy(g_ring + pos, g_rx_buf + done, chunk);
            pos   = (pos + chunk) % RING_BYTES;
            done += chunk;
        }
        uint32_t psram_bad = ring_mismatches((got % RING_BYTES + RING_BYTES / 2) % RING_BYTES, n);

        if ((net_bad || psram_bad) && !logged_bad) {
            logged_bad = true;
            LOG("[wtest] event data_mismatch at=%u net_bad=%u psram_bad=%u\n",
                (unsigned)got, (unsigned)net_bad, (unsigned)psram_bad);
        }
        g_net_bad     += net_bad;
        g_psram_bad   += psram_bad;
        got           += n;
        g_rx_total    += n;
        last_progress  = millis();
    }

    if (got == BLOB_BYTES) {
        g_blobs_ok++;
    } else if (g_running) {
        g_http_err++;
        LOG("[wtest] event short_read got=%u of=%u\n", (unsigned)got, (unsigned)BLOB_BYTES);
    }
    http.end();
}

void bulk_task(void*) {
    for (;;) {
        Config cfg = cfg_snapshot();
        if (!g_running || WiFi.status() != WL_CONNECTED || cfg.host[0] == '\0') {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        download_one(cfg);
    }
}

void tls_task(void*) {
    uint32_t next_ms = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        Config cfg = cfg_snapshot();
        if (!g_running || cfg.tls_s == 0 || WiFi.status() != WL_CONNECTED) continue;
        if (next_ms && (int32_t)(millis() - next_ms) < 0) continue;
        next_ms = millis() + cfg.tls_s * 1000u;

        // Insecure on purpose: this measures the handshake's time and memory,
        // not the server's identity. The real fetchers must verify certificates.
        WiFiClientSecure client;
        client.setInsecure();
        HTTPClient http;
        http.setTimeout(15000);
        uint32_t t0   = millis();
        int      code = -1;
        if (http.begin(client, TLS_URL)) {
            code = http.GET();
            if (code == HTTP_CODE_OK) http.getString();
            http.end();
        }
        g_tls_last_ms = millis() - t0;
        if (code == HTTP_CODE_OK) {
            g_tls_ok++;
        } else {
            g_tls_err++;
            LOG("[wtest] event tls_fail code=%d ms=%u\n", code, (unsigned)g_tls_last_ms);
        }
    }
}

void on_wifi_event(arduino_event_id_t event, arduino_event_info_t info) {
    if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
        LOG("[wtest] event wifi_up ip=%s rssi=%d modem_sleep=%d\n",
            WiFi.localIP().toString().c_str(), (int)WiFi.RSSI(), (int)WiFi.getSleep());
    } else if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
        g_wifi_drops++;
        LOG("[wtest] event wifi_down reason=%d\n", (int)info.wifi_sta_disconnected.reason);
    }
}

// ── Main task: config, screen, stats ──────────────────────────────────────

void redraw_cb(lv_timer_t*) { lv_obj_invalidate(lv_scr_act()); }

void set_redraw(uint8_t hz) {
    if (g_redraw_timer) {
        lv_timer_delete(g_redraw_timer);
        g_redraw_timer = nullptr;
    }
    if (hz) g_redraw_timer = lv_timer_create(redraw_cb, 1000u / hz, nullptr);
}

void start_load() {
    Config cfg = cfg_snapshot();
    LOG("[wtest] event start ssid=%s host=%s:%u redraw_hz=%u tls_s=%u\n",
        cfg.ssid, cfg.host, (unsigned)cfg.port, (unsigned)cfg.redraw_hz, (unsigned)cfg.tls_s);
    // Our own NVS copy is the only source of truth for the test credentials.
    // Modem sleep stays at its default: ESP-IDF requires it while BLE is up.
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.disconnect();
    WiFi.begin(cfg.ssid, cfg.pass);
    set_redraw(cfg.redraw_hz);
    g_running = true;
}

void stop_load() {
    g_running = false;
    set_redraw(0);
    WiFi.disconnect(/*wifioff=*/true);
    WiFi.mode(WIFI_OFF);
    LOG("[wtest] event stop\n");
}

bool load_cfg() {
    Preferences p;
    // readOnly=false: creates the namespace instead of logging NOT_FOUND on a
    // unit that has never run the test.
    if (!p.begin(NVS_NS, /*readOnly=*/false)) return false;
    bool on = p.getBool("on", false);
    p.getString("ssid", g_cfg.ssid, sizeof(g_cfg.ssid));
    p.getString("pass", g_cfg.pass, sizeof(g_cfg.pass));
    p.getString("host", g_cfg.host, sizeof(g_cfg.host));
    g_cfg.port      = p.getUShort("port", 8765);
    g_cfg.redraw_hz = p.getUChar("redraw", 10);
    g_cfg.tls_s     = p.getUShort("tls", 60);
    p.end();
    return on && g_cfg.ssid[0];
}

void save_cfg() {
    Config cfg = cfg_snapshot();
    Preferences p;
    if (!p.begin(NVS_NS, /*readOnly=*/false)) return;
    p.putBool("on", true);
    p.putString("ssid", cfg.ssid);
    p.putString("pass", cfg.pass);
    p.putString("host", cfg.host);
    p.putUShort("port", cfg.port);
    p.putUChar("redraw", cfg.redraw_hz);
    p.putUShort("tls", cfg.tls_s);
    p.end();
}

// The WiFi password must not outlive the test: nvs::factory_reset() only
// clears the "ori" namespace, so nothing else would ever remove it.
void erase_cfg() {
    Preferences p;
    if (!p.begin(NVS_NS, /*readOnly=*/false)) return;
    p.clear();
    p.end();
}

void handle_line(char* line) {
    if (strncmp(line, "#wtest ", 7) != 0) return;
    char* cmd = line + 7;

    if (strcmp(cmd, "stop") == 0) {
        stop_load();
        erase_cfg();
        return;
    }
    if (strncmp(cmd, "cfg\t", 4) != 0) {
        LOG("[wtest] event bad_command\n");
        return;
    }

    char* field[6] = {};
    char* p        = cmd + 4;
    for (int i = 0; i < 6; ++i) {
        field[i] = p;
        char* tab = strchr(p, '\t');
        if (!tab) {
            if (i != 5) {
                LOG("[wtest] event bad_config fields=%d\n", i + 1);
                return;
            }
            break;
        }
        *tab = '\0';
        p    = tab + 1;
    }

    Config c = {};
    strlcpy(c.ssid, field[0], sizeof(c.ssid));
    strlcpy(c.pass, field[1], sizeof(c.pass));
    strlcpy(c.host, field[2], sizeof(c.host));
    c.port      = (uint16_t)atoi(field[3]);
    c.redraw_hz = (uint8_t)constrain(atoi(field[4]), 0, 30);
    c.tls_s     = (uint16_t)constrain(atoi(field[5]), 0, 3600);

    xSemaphoreTake(g_cfg_mutex, portMAX_DELAY);
    g_cfg = c;
    xSemaphoreGive(g_cfg_mutex);
    save_cfg();
    start_load();
}

void read_serial() {
    while (Serial.available() > 0) {
        int b = Serial.read();
        if (b < 0) break;
        if (b == '\r') continue;
        if (b == '\n') {
            g_line[g_line_len] = '\0';
            handle_line(g_line);
            g_line_len = 0;
            continue;
        }
        if (g_line_len < sizeof(g_line) - 1) g_line[g_line_len++] = (char)b;
    }
}

void build_overlay() {
    // Drift marker: a frame exactly on the panel edges. If LCD_CAM falls behind
    // under load the picture shifts and wraps, and this frame visibly moves.
    lv_obj_t* frame = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(frame);
    lv_obj_set_size(frame, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_border_width(frame, 2, LV_PART_MAIN);
    lv_obj_set_style_border_color(frame, theme::color(theme::COLOR_ACCENT), LV_PART_MAIN);
    lv_obj_set_style_border_opa(frame, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_clear_flag(frame, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(frame, LV_OBJ_FLAG_SCROLLABLE);

    g_label = lv_label_create(lv_layer_top());
    lv_obj_set_style_text_font(g_label, theme::font_body(), LV_PART_MAIN);
    lv_obj_set_style_text_color(g_label, theme::color(theme::COLOR_TEXT_PRIMARY), LV_PART_MAIN);
    lv_obj_set_style_bg_color(g_label, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(g_label, LV_OPA_70, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(g_label, 8, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(g_label, 4, LV_PART_MAIN);
    lv_obj_align(g_label, LV_ALIGN_BOTTOM_LEFT, 6, -6);
    lv_obj_clear_flag(g_label, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_text(g_label, "WiFi test: idle - run tools/wifi_hw_test.py");
}

void update_overlay() {
    if (!g_label || !g_running) return;
    char buf[160];
    bool up = WiFi.status() == WL_CONNECTED;
    snprintf(buf, sizeof(buf),
             "WiFi %s %d dBm  %u KB/s  SRAM %uK min %uK  TLS %u/%u  Orion %d  iPhone %d",
             up ? "up" : "DOWN", up ? (int)WiFi.RSSI() : 0, (unsigned)g_last_kbps,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)g_tls_ok, (unsigned)g_tls_err,
             (int)ble_manager::is_orion_connected(), (int)ble_manager::is_iphone_connected());
    lv_label_set_text(g_label, buf);
}

void print_stats(uint32_t now) {
    static uint32_t s_last_rx = 0;
    static uint32_t s_last_ms = 0;
    uint32_t rx = g_rx_total;
    uint32_t dt = now - s_last_ms;
    g_last_kbps = (s_last_ms && dt) ? (uint32_t)((uint64_t)(rx - s_last_rx) * 1000u / dt / 1024u) : 0;
    s_last_rx   = rx;
    s_last_ms   = now;

    ancs_client::PhoneStats ps = ancs_client::phone_stats();
    bool up = WiFi.status() == WL_CONNECTED;
    LOG("[wtest] stats t=%u wifi=%d rssi=%d kbps=%u blobs=%u http_err=%u net_bad=%u "
        "psram_bad=%u tls_ok=%u tls_err=%u tls_ms=%u drops=%u sram_free=%u sram_min=%u "
        "sram_big=%u psram_free=%u orion=%d iphone=%d ancs=%u bulk_stack=%u tls_stack=%u\n",
        (unsigned)(now / 1000), (int)up, up ? (int)WiFi.RSSI() : 0, (unsigned)g_last_kbps,
        (unsigned)g_blobs_ok, (unsigned)g_http_err, (unsigned)g_net_bad,
        (unsigned)g_psram_bad, (unsigned)g_tls_ok, (unsigned)g_tls_err,
        (unsigned)g_tls_last_ms, (unsigned)g_wifi_drops,
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
        (int)ble_manager::is_orion_connected(), (int)ble_manager::is_iphone_connected(),
        (unsigned)(ps.missed + ps.unread + ps.total),
        (unsigned)uxTaskGetStackHighWaterMark(g_bulk_task),
        (unsigned)uxTaskGetStackHighWaterMark(g_tls_task));
}

}  // namespace

void init() {
    g_cfg_mutex = xSemaphoreCreateMutex();
    LOG("[wtest] boot reset_reason=%d\n", (int)esp_reset_reason());

    g_ring = (uint8_t*)heap_caps_malloc(RING_BYTES, MALLOC_CAP_SPIRAM);
    if (!g_ring) {
        LOG("[wtest] event fatal no_psram_ring\n");
        return;
    }
    for (size_t i = 0; i < RING_BYTES; ++i) g_ring[i] = pattern_at((uint32_t)i);

    build_overlay();
    WiFi.onEvent(on_wifi_event);
    xTaskCreatePinnedToCore(bulk_task, "wtest_bulk", 8192, nullptr, 1, &g_bulk_task, 0);
    xTaskCreatePinnedToCore(tls_task, "wtest_tls", 16384, nullptr, 1, &g_tls_task, 0);

    if (load_cfg()) {
        start_load();
    } else {
        LOG("[wtest] idle - waiting for config from tools/wifi_hw_test.py\n");
    }
}

void poll() {
    if (!g_ring) return;
    read_serial();

    static uint32_t s_last_stats   = 0;
    static uint32_t s_last_overlay = 0;
    uint32_t now = millis();
    if (now - s_last_stats >= STATS_INTERVAL_MS) {
        s_last_stats = now;
        if (g_running) print_stats(now);
    }
    if (now - s_last_overlay >= OVERLAY_INTERVAL_MS) {
        s_last_overlay = now;
        update_overlay();
    }
}

}  // namespace wifi_test
