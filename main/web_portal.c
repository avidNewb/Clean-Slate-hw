#include "web_portal.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "sdkconfig.h"

#include "api_client.h"
#include "gfx_font.h"
#include "ha_mqtt.h"
#include "hub75_driver.h"
#include "json_min.h"
#include "peripherals.h"
#include "sntp_time.h"
#include "wifi_manager.h"

static const char *TAG = "web_portal";

extern const uint8_t web_ui_html_gz_start[] asm("_binary_web_ui_html_gz_start");
extern const uint8_t web_ui_html_gz_end[] asm("_binary_web_ui_html_gz_end");
extern const uint8_t remote_ui_html_gz_start[] asm("_binary_remote_ui_html_gz_start");
extern const uint8_t remote_ui_html_gz_end[] asm("_binary_remote_ui_html_gz_end");
extern const uint8_t favicon_svg_start[] asm("_binary_favicon_svg_start");
extern const uint8_t favicon_svg_end[] asm("_binary_favicon_svg_end");
extern const uint8_t favicon_ico_start[] asm("_binary_favicon_ico_start");
extern const uint8_t favicon_ico_end[] asm("_binary_favicon_ico_end");
extern const uint8_t apple_touch_icon_png_start[] asm("_binary_apple_touch_icon_png_start");
extern const uint8_t apple_touch_icon_png_end[] asm("_binary_apple_touch_icon_png_end");
extern const uint8_t site_webmanifest_start[] asm("_binary_site_webmanifest_start");
extern const uint8_t site_webmanifest_end[] asm("_binary_site_webmanifest_end");

static httpd_handle_t s_server = NULL;
static web_portal_hooks_t s_hooks;

typedef enum {
    DEFER_NONE = 0,
    DEFER_APPLY_STA,
    DEFER_ENTER_SETUP,
    DEFER_REBOOT,
    DEFER_FACTORY_RESET,
} deferred_op_t;

static esp_timer_handle_t s_defer_timer = NULL;
static deferred_op_t s_defer_op = DEFER_NONE;
static char s_defer_ssid[33];
static char s_defer_pass[65];

static void deferred_op_cb(void *arg)
{
    (void)arg;
    deferred_op_t op = s_defer_op;
    s_defer_op = DEFER_NONE;

    if (op == DEFER_APPLY_STA) {
        wifi_manager_apply_sta_credentials(s_defer_ssid, s_defer_pass, true);
    } else if (op == DEFER_ENTER_SETUP) {
        wifi_manager_enter_setup_mode();
    } else if (op == DEFER_REBOOT) {
        esp_restart();
    } else if (op == DEFER_FACTORY_RESET) {
        settings_store_factory_reset();
        esp_wifi_restore();
        esp_restart();
    }
}

static void schedule_deferred(deferred_op_t op, uint32_t delay_ms)
{
    if (!s_defer_timer) {
        const esp_timer_create_args_t args = {
            .callback = deferred_op_cb,
            .name = "portal_defer",
        };
        if (esp_timer_create(&args, &s_defer_timer) != ESP_OK) {
            return;
        }
    }
    s_defer_op = op;
    esp_timer_stop(s_defer_timer);
    esp_timer_start_once(s_defer_timer, (uint64_t)delay_ms * 1000ULL);
}

static void sanitize_teams_csv(char *s)
{
    if (!s) {
        return;
    }
    size_t w = 0;
    for (size_t r = 0; s[r] != '\0'; r++) {
        unsigned char c = (unsigned char)s[r];
        if (isalnum(c) || c == ',') {
            s[w++] = (char)toupper(c);
        }
    }
    while (w > 0 && s[w - 1] == ',') {
        w--;
    }
    s[w] = '\0';
}

static void trim_url(char *s)
{
    if (!s) {
        return;
    }
    size_t start = 0;
    while (s[start] && isspace((unsigned char)s[start])) {
        start++;
    }
    if (start > 0) {
        memmove(s, s + start, strlen(s + start) + 1U);
    }
    size_t len = strlen(s);
    while (len > 0 && (isspace((unsigned char)s[len - 1]) || s[len - 1] == '/')) {
        s[--len] = '\0';
    }
}

static size_t append_json_fmt(char *dst, size_t cap, size_t pos, const char *fmt, ...)
{
    if (!dst || cap == 0 || pos >= cap) {
        return (cap > 0) ? (cap - 1U) : 0U;
    }
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(dst + pos, cap - pos, fmt, args);
    va_end(args);
    if (n <= 0) {
        return pos;
    }
    size_t next = pos + (size_t)n;
    return (next < cap) ? next : (cap - 1U);
}

static bool is_allowed_local_host(const char *host_hdr)
{
    if (!host_hdr || !host_hdr[0]) {
        return false;
    }
    char host[96];
    size_t i = 0;
    while (host_hdr[i] && host_hdr[i] != ':' && host_hdr[i] != '/' && i + 1U < sizeof(host)) {
        host[i] = host_hdr[i];
        i++;
    }
    host[i] = '\0';
    if (!host[0]) {
        return false;
    }
    if (strcmp(host, "192.168.4.1") == 0 ||
        strcasecmp(host, "localhost") == 0 ||
        strcmp(host, "127.0.0.1") == 0) {
        return true;
    }
    char sta_ip[16] = {0};
    wifi_manager_get_ip_str(sta_ip, sizeof(sta_ip));
    if (sta_ip[0] && strcmp(sta_ip, "0.0.0.0") != 0 && strcmp(host, sta_ip) == 0) {
        return true;
    }
    const char *dev_id = wifi_manager_get_device_id();
    if (dev_id && dev_id[0]) {
        char mdns_host[64];
        snprintf(mdns_host, sizeof(mdns_host), "%s.local", dev_id);
        if (strcasecmp(host, mdns_host) == 0) {
            return true;
        }
    }
    return false;
}

static esp_err_t validate_local_request_security(httpd_req_t *req, bool is_post)
{
    char host[128] = {0};
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK ||
        !is_allowed_local_host(host)) {
        httpd_resp_set_status(req, "403 Forbidden");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        httpd_resp_sendstr(req, "{\"error\":\"invalid_host\"}");
        return ESP_FAIL;
    }
    if (is_post) {
        char origin[160] = {0};
        if (httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) == ESP_OK && origin[0]) {
            const char *p = origin;
            if (strncmp(p, "http://", 7) == 0) {
                p += 7;
            } else if (strncmp(p, "https://", 8) == 0) {
                p += 8;
            }
            if (!is_allowed_local_host(p)) {
                httpd_resp_set_status(req, "403 Forbidden");
                httpd_resp_set_type(req, "application/json");
                httpd_resp_set_hdr(req, "Cache-Control", "no-store");
                httpd_resp_sendstr(req, "{\"error\":\"invalid_origin\"}");
                return ESP_FAIL;
            }
        }
        if (req->content_len > 0) {
            char ctype[64] = {0};
            if (httpd_req_get_hdr_value_str(req, "Content-Type", ctype, sizeof(ctype)) != ESP_OK ||
                strncasecmp(ctype, "application/json", 16) != 0) {
                httpd_resp_set_status(req, "415 Unsupported Media Type");
                httpd_resp_set_type(req, "application/json");
                httpd_resp_set_hdr(req, "Cache-Control", "no-store");
                httpd_resp_sendstr(req, "{\"error\":\"json_required\"}");
                return ESP_FAIL;
            }
        }
    }
    return ESP_OK;
}

static bool is_admin_request_authorized(httpd_req_t *req)
{
    if (!s_hooks.verify_admin_session) {
        return false;
    }
    char tok[40] = {0};
    if (httpd_req_get_hdr_value_str(req, "X-Admin-Session", tok, sizeof(tok)) != ESP_OK) {
        return false;
    }
    return s_hooks.verify_admin_session(tok);
}

static bool is_https_url_or_dev_allowed(const char *url)
{
    if (!url || !url[0]) {
        return false;
    }
#if CONFIG_ESP_HTTPS_OTA_ALLOW_HTTP
    return (strncmp(url, "https://", 8) == 0 || strncmp(url, "http://", 7) == 0);
#else
    return (strncmp(url, "https://", 8) == 0);
#endif
}

static esp_err_t send_admin_pin_required(httpd_req_t *req)
{
    httpd_resp_set_status(req, "403 Forbidden");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, "{\"error\":\"admin_pin_required\"}");
}

static size_t append_json_str(char *dst, size_t cap, size_t pos, const char *s)
{
    if (cap == 0 || pos >= cap) {
        return (cap > 0) ? (cap - 1U) : 0U;
    }
    if (pos + 1U < cap) {
        dst[pos++] = '"';
    }
    if (s) {
        for (size_t i = 0; s[i] != '\0' && pos + 7U < cap; i++) {
            unsigned char c = (unsigned char)s[i];
            if (c == '"' || c == '\\') {
                dst[pos++] = '\\';
                dst[pos++] = (char)c;
            } else if (c == '\n') {
                dst[pos++] = '\\';
                dst[pos++] = 'n';
            } else if (c == '\r') {
                dst[pos++] = '\\';
                dst[pos++] = 'r';
            } else if (c >= 0x20 && c != 0x7f) {
                dst[pos++] = (char)c;
            }
        }
    }
    if (pos + 1U < cap) {
        dst[pos++] = '"';
    }
    dst[pos] = '\0';
    return pos;
}

static esp_err_t read_req_body(httpd_req_t *req, size_t max_len, char **out_buf, size_t *out_len)
{
    *out_buf = NULL;
    *out_len = 0;
    if (req->content_len <= 0 || (size_t)req->content_len > max_len) {
        return ESP_ERR_INVALID_SIZE;
    }
    char *buf = malloc((size_t)req->content_len + 1U);
    if (!buf) {
        return ESP_ERR_NO_MEM;
    }
    size_t got = 0;
    while (got < (size_t)req->content_len) {
        int r = httpd_req_recv(req, buf + got, (size_t)req->content_len - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            free(buf);
            return ESP_FAIL;
        }
        got += (size_t)r;
    }
    buf[got] = '\0';
    *out_buf = buf;
    *out_len = got;
    return ESP_OK;
}

static esp_err_t handle_root(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Vary", "Accept-Encoding");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    size_t gz_len = (size_t)(web_ui_html_gz_end - web_ui_html_gz_start);
    return httpd_resp_send(req, (const char *)web_ui_html_gz_start, (ssize_t)gz_len);
}

static esp_err_t handle_remote(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Vary", "Accept-Encoding");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    size_t gz_len = (size_t)(remote_ui_html_gz_end - remote_ui_html_gz_start);
    return httpd_resp_send(req, (const char *)remote_ui_html_gz_start, (ssize_t)gz_len);
}

static esp_err_t send_embedded_asset(httpd_req_t *req,
                                     const uint8_t *start,
                                     const uint8_t *end,
                                     const char *content_type)
{
    httpd_resp_set_type(req, content_type);
    httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=86400");
    httpd_resp_set_hdr(req, "Connection", "close");
    size_t len = (size_t)(end - start);
    return httpd_resp_send(req, (const char *)start, (ssize_t)len);
}

static esp_err_t handle_favicon_svg(httpd_req_t *req)
{
    return send_embedded_asset(req, favicon_svg_start, favicon_svg_end, "image/svg+xml");
}

static esp_err_t handle_favicon_ico(httpd_req_t *req)
{
    return send_embedded_asset(req, favicon_ico_start, favicon_ico_end, "image/x-icon");
}

static esp_err_t handle_apple_touch_icon(httpd_req_t *req)
{
    return send_embedded_asset(req, apple_touch_icon_png_start, apple_touch_icon_png_end, "image/png");
}

static esp_err_t handle_webmanifest(httpd_req_t *req)
{
    return send_embedded_asset(req, site_webmanifest_start, site_webmanifest_end, "application/manifest+json");
}

static esp_err_t handle_captive_404(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    httpd_resp_set_hdr(req, "Connection", "close");
    if (wifi_manager_is_ap_mode()) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        return httpd_resp_send(req, "Redirecting to Clean Slate Setup...", HTTPD_RESP_USE_STRLEN);
    }
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
    return ESP_OK;
}

static esp_err_t handle_get_status(httpd_req_t *req)
{
    if (validate_local_request_security(req, false) != ESP_OK) {
        return ESP_FAIL;
    }
    cs_local_settings_t cfg;
    settings_store_get(&cfg);

    char ip[16] = {0};
    char dns_ip[16] = {0};
    char sta_ssid[33] = {0};
    wifi_manager_get_ip_str(ip, sizeof(ip));
    wifi_manager_get_dns_str(dns_ip, sizeof(dns_ip));
    wifi_manager_get_sta_ssid(sta_ssid, sizeof(sta_ssid));

    char active_app[64] = "clock";
    char pinned_app[64] = "";
    char temp_app[64] = "";
    uint32_t temp_remaining_sec = 0;
    char apps_arr[1024] = "[]";
    char ota_state[24] = "idle";
    char ota_detail[64] = "";
    uint8_t brightness = 128;
    bool quiet_mode = false;
    bool ev_known = false;
    bool bday_active = false;
    bool hol_active = false;
    if (s_hooks.get_display_status) {
        s_hooks.get_display_status(active_app, sizeof(active_app),
                                   pinned_app, sizeof(pinned_app),
                                   apps_arr, sizeof(apps_arr),
                                   &brightness, &quiet_mode);
    }
    if (s_hooks.get_temp_override) {
        s_hooks.get_temp_override(temp_app, sizeof(temp_app), &temp_remaining_sec);
    }
    if (s_hooks.get_ota_status) {
        s_hooks.get_ota_status(ota_state, sizeof(ota_state),
                               ota_detail, sizeof(ota_detail));
    }
    if (s_hooks.get_active_events) {
        ev_known = s_hooks.get_active_events(&bday_active, &hol_active);
    }
    bool alarm_ringing = s_hooks.is_alarm_ringing ? s_hooks.is_alarm_ringing() : false;

    cs_api_last_status_t api_st;
    api_client_get_last_status(&api_st);
    uint32_t api_fail_count = s_hooks.get_api_fail_count ? s_hooks.get_api_fail_count() : 0U;

    char *out = malloc(4096);
    if (!out) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_ERR_NO_MEM;
    }

    size_t cap = 4096;
    size_t pos = 0;
    if (apps_arr[0] != '[') {
        snprintf(apps_arr, sizeof(apps_arr), "[]");
    }
    pos = append_json_fmt(out, cap, pos,
                          "{\"ap_mode\":%s,\"ap_ssid\":",
                          wifi_manager_is_ap_mode() ? "true" : "false");
    pos = append_json_str(out, cap, pos, wifi_manager_get_ap_ssid());
    pos = append_json_fmt(out, cap, pos,
                          ",\"wifi_connected\":%s,\"wifi_ssid\":",
                          wifi_manager_is_connected() ? "true" : "false");
    pos = append_json_str(out, cap, pos, sta_ssid);
    pos = append_json_fmt(out, cap, pos, ",\"ip\":");
    pos = append_json_str(out, cap, pos, ip);
    pos = append_json_fmt(out, cap, pos, ",\"dns_ip\":");
    pos = append_json_str(out, cap, pos, dns_ip);
    pos = append_json_fmt(out, cap, pos, ",\"hostname\":");
    pos = append_json_str(out, cap, pos, wifi_manager_get_device_id());
    pos = append_json_fmt(out, cap, pos, ",\"device_id\":");
    pos = append_json_str(out, cap, pos, wifi_manager_get_device_id());
    pos = append_json_fmt(out, cap, pos,
                          ",\"rssi\":%d,\"sntp_synced\":%s,\"free_heap\":%lu,\"largest_free_block\":%lu,\"internal_free_heap\":%lu,\"internal_largest_block\":%lu,\"firmware_version\":",
                          wifi_manager_get_rssi(),
                          sntp_time_is_synced() ? "true" : "false",
                          (unsigned long)esp_get_free_heap_size(),
                          (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                          (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                          (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    pos = append_json_str(out, cap, pos, CONFIG_CS_FIRMWARE_VERSION);
    pos = append_json_fmt(out, cap, pos, ",\"active_app\":");
    pos = append_json_str(out, cap, pos, active_app);
    pos = append_json_fmt(out, cap, pos, ",\"pinned_app\":");
    pos = append_json_str(out, cap, pos, pinned_app);
    pos = append_json_fmt(out, cap, pos, ",\"temp_app\":");
    pos = append_json_str(out, cap, pos, temp_app);
    pos = append_json_fmt(out, cap, pos, ",\"temp_remaining_sec\":%lu",
                          (unsigned long)temp_remaining_sec);
    pos = append_json_fmt(out, cap, pos,
                          ",\"available_apps\":%s,\"active_events\":{\"known\":%s,\"birthdays\":%s,\"holidays\":%s},\"alarm_ringing\":%s,\"quiet_mode\":%s,\"brightness\":%u,\"ambient_raw\":%d,\"ota_status\":",
                          apps_arr,
                          ev_known ? "true" : "false",
                          bday_active ? "true" : "false",
                          hol_active ? "true" : "false",
                          alarm_ringing ? "true" : "false",
                          quiet_mode ? "true" : "false",
                          (unsigned)brightness, peripherals_get_ambient_raw());
    pos = append_json_str(out, cap, pos, ota_state);
    pos = append_json_fmt(out, cap, pos, ",\"ota_detail\":");
    pos = append_json_str(out, cap, pos, ota_detail);
    pos = append_json_fmt(out, cap, pos,
                          ",\"api_status\":{\"attempted\":%s,\"ok\":%s,\"fail_count\":%lu,"
                          "\"http_status\":%d,\"err\":",
                          api_st.attempted ? "true" : "false",
                          api_st.ok ? "true" : "false",
                          (unsigned long)api_fail_count,
                          api_st.http_status);
    pos = append_json_str(out, cap, pos, api_st.attempted ? esp_err_to_name(api_st.err) : "none");
    pos = append_json_fmt(out, cap, pos,
                          ",\"tls_err\":%d,\"cert_flags\":%lu,\"sock_errno\":%d,"
                          "\"latency_ms\":%lu,\"last_ok_age_sec\":%d,\"endpoint\":",
                          api_st.tls_err,
                          (unsigned long)api_st.cert_flags,
                          api_st.sock_errno,
                          (unsigned long)api_st.latency_ms,
                          api_st.last_ok_age_sec);
    pos = append_json_str(out, cap, pos, api_st.endpoint);
    pos = append_json_fmt(out, cap, pos, ",\"stage\":");
    pos = append_json_str(out, cap, pos, api_st.stage);
    pos = append_json_fmt(out, cap, pos, ",\"detail\":");
    pos = append_json_str(out, cap, pos, api_st.detail);
    pos = append_json_fmt(out, cap, pos, "}");

    bool admin_unlocked = is_admin_request_authorized(req);
    bool admin_pin_active = (s_hooks.is_admin_pin_active && s_hooks.is_admin_pin_active());
    pos = append_json_fmt(out, cap, pos,
                          ",\"has_device_token\":%s,\"admin_unlocked\":%s,\"admin_pin_active\":%s",
                          cfg.device_token[0] ? "true" : "false",
                          admin_unlocked ? "true" : "false",
                          admin_pin_active ? "true" : "false");

    pos = append_json_fmt(out, cap, pos, ",\"settings\":{\"wifi_ssid\":");
    pos = append_json_str(out, cap, pos, cfg.wifi_ssid);
    pos = append_json_fmt(out, cap, pos, ",\"device_name\":");
    pos = append_json_str(out, cap, pos, cfg.device_name);
    pos = append_json_fmt(out, cap, pos, ",\"favorite_teams\":");
    pos = append_json_str(out, cap, pos, cfg.favorite_teams);
    pos = append_json_fmt(out, cap, pos, ",\"api_base_url\":");
    pos = append_json_str(out, cap, pos, cfg.api_base_url);
    pos = append_json_fmt(out, cap, pos, ",\"timezone\":");
    pos = append_json_str(out, cap, pos, cfg.timezone);
    pos = append_json_fmt(out, cap, pos, ",\"ntp_server\":");
    pos = append_json_str(out, cap, pos, cfg.ntp_server);
    pos = append_json_fmt(out, cap, pos, ",\"quiet_enabled\":%s,\"quiet_start\":",
                          cfg.quiet_enabled ? "true" : "false");
    pos = append_json_str(out, cap, pos, cfg.quiet_start);
    pos = append_json_fmt(out, cap, pos, ",\"quiet_end\":");
    pos = append_json_str(out, cap, pos, cfg.quiet_end);
    pos = append_json_fmt(out, cap, pos,
                          ",\"brightness_override\":%d,\"brightness_min\":%u,\"brightness_max\":%u,"
                          "\"df_volume\":%u,\"df_eq\":%u,"
                          "\"boot_tone\":%s,\"hourly_chime\":%s,"
                          "\"rotary_idle_sec\":%u,\"poll_interval_sec\":%u,\"ota_enabled\":%s,"
                          "\"fight_folder\":%u,\"fight_track\":%u,"
                          "\"victory_folder\":%u,\"victory_track\":%u,"
                          "\"third_folder\":%u,\"third_track\":%u,"
                          "\"mqtt_enabled\":%s,\"mqtt_connected\":%s,\"mqtt_port\":%u,\"mqtt_has_pass\":%s,\"mqtt_host\":",
                          cfg.brightness_override,
                          (unsigned)cfg.brightness_min,
                          (unsigned)cfg.brightness_max,
                          (unsigned)cfg.df_volume,
                          (unsigned)cfg.df_eq,
                          cfg.boot_tone ? "true" : "false",
                          cfg.hourly_chime ? "true" : "false",
                          (unsigned)cfg.rotary_idle_sec,
                          (unsigned)cfg.poll_interval_sec,
                          cfg.ota_enabled ? "true" : "false",
                          (unsigned)cfg.fight_folder,
                          (unsigned)cfg.fight_track,
                          (unsigned)cfg.victory_folder,
                          (unsigned)cfg.victory_track,
                          (unsigned)cfg.third_folder,
                          (unsigned)cfg.third_track,
                          cfg.mqtt_enabled ? "true" : "false",
                          ha_mqtt_is_connected() ? "true" : "false",
                          (unsigned)(cfg.mqtt_port ? cfg.mqtt_port : 1883U),
                          cfg.mqtt_pass[0] ? "true" : "false");
    pos = append_json_str(out, cap, pos, cfg.mqtt_host);
    pos = append_json_fmt(out, cap, pos, ",\"mqtt_user\":");
    pos = append_json_str(out, cap, pos, cfg.mqtt_user);
    pos = append_json_fmt(out, cap, pos, ",\"ha_remote_enabled\":%s,\"ha_remote_lbl1\":",
                          cfg.ha_remote_enabled ? "true" : "false");
    pos = append_json_str(out, cap, pos, cfg.ha_remote_lbl1);
    pos = append_json_fmt(out, cap, pos, ",\"ha_remote_lbl2\":");
    pos = append_json_str(out, cap, pos, cfg.ha_remote_lbl2);
    pos = append_json_fmt(out, cap, pos, ",\"ha_remote_lbl3\":");
    pos = append_json_str(out, cap, pos, cfg.ha_remote_lbl3);
    pos = append_json_fmt(out, cap, pos, ",\"ha_remote_lbl4\":");
    pos = append_json_str(out, cap, pos, cfg.ha_remote_lbl4);
    pos = append_json_fmt(out, cap, pos, "}}");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t res = httpd_resp_send(req, out, (ssize_t)strlen(out));
    free(out);
    return res;
}

static char *s_scan_cache_json = NULL;
static int64_t s_scan_cache_at_us = 0;

static bool req_wants_fresh(httpd_req_t *req);

static esp_err_t handle_get_scan(httpd_req_t *req)
{
    if (validate_local_request_security(req, false) != ESP_OK) {
        return ESP_FAIL;
    }
    bool force_fresh = req_wants_fresh(req);
    int64_t now_us = esp_timer_get_time();
    if (!force_fresh && s_scan_cache_json && (now_us - s_scan_cache_at_us) < 15000000LL) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        return httpd_resp_send(req, s_scan_cache_json, (ssize_t)strlen(s_scan_cache_json));
    }

    wifi_scan_entry_t *entries = calloc(16, sizeof(wifi_scan_entry_t));
    if (!entries) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_ERR_NO_MEM;
    }

    size_t count = 0;
    esp_err_t err = wifi_manager_scan_networks(entries, 16, &count);
    if (err != ESP_OK) {
        free(entries);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Scan failed");
        return err;
    }

    size_t cap = 1536;
    char *out = malloc(cap);
    if (!out) {
        free(entries);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_ERR_NO_MEM;
    }

    size_t pos = 0;
    pos = append_json_fmt(out, cap, pos, "[");
    for (size_t i = 0; i < count && pos + 80 < cap; i++) {
        if (i > 0) {
            pos = append_json_fmt(out, cap, pos, ",");
        }
        pos = append_json_fmt(out, cap, pos, "{\"ssid\":");
        pos = append_json_str(out, cap, pos, entries[i].ssid);
        pos = append_json_fmt(out, cap, pos, ",\"rssi\":%d,\"open\":%s}",
                              (int)entries[i].rssi, entries[i].open ? "true" : "false");
    }
    pos = append_json_fmt(out, cap, pos, "]");

    free(entries);
    free(s_scan_cache_json);
    s_scan_cache_json = strdup(out);
    s_scan_cache_at_us = esp_timer_get_time();

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t res = httpd_resp_send(req, out, (ssize_t)strlen(out));
    free(out);
    return res;
}

static esp_err_t handle_post_setup(httpd_req_t *req)
{
    if (validate_local_request_security(req, true) != ESP_OK) {
        return ESP_FAIL;
    }
    if (!wifi_manager_is_unprovisioned_ap() && !is_admin_request_authorized(req)) {
        return send_admin_pin_required(req);
    }
    char *body = NULL;
    size_t body_len = 0;
    esp_err_t err = read_req_body(req, 2048, &body, &body_len);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid setup payload");
        return err;
    }

    json_span_t root = json_root(body, body_len);
    json_span_t fv;

    cs_local_settings_t cfg;
    settings_store_get(&cfg);

    if (!json_obj_get(root, "wifi_ssid", &fv) ||
        !json_as_str(fv, cfg.wifi_ssid, sizeof(cfg.wifi_ssid)) ||
        cfg.wifi_ssid[0] == '\0') {
        free(body);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "wifi_ssid is required");
        return ESP_ERR_INVALID_ARG;
    }

    if (json_obj_get(root, "wifi_pass", &fv)) {
        json_as_str(fv, cfg.wifi_pass, sizeof(cfg.wifi_pass));
    } else {
        cfg.wifi_pass[0] = '\0';
    }

    if (json_obj_get(root, "favorite_team", &fv)) {
        json_as_str(fv, cfg.favorite_teams, sizeof(cfg.favorite_teams));
    } else if (json_obj_get(root, "favorite_teams", &fv)) {
        json_as_str(fv, cfg.favorite_teams, sizeof(cfg.favorite_teams));
    }
    sanitize_teams_csv(cfg.favorite_teams);

    if (json_obj_get(root, "api_base_url", &fv)) {
        json_as_str(fv, cfg.api_base_url, sizeof(cfg.api_base_url));
    }
    trim_url(cfg.api_base_url);
    if (cfg.api_base_url[0] == '\0') {
        snprintf(cfg.api_base_url, sizeof(cfg.api_base_url), "%s", CONFIG_CS_API_BASE_URL);
    }
    if (!is_https_url_or_dev_allowed(cfg.api_base_url)) {
        free(body);
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        return httpd_resp_sendstr(req, "{\"error\":\"https_required\"}");
    }
    cfg.cloud_sync_pending = true;
    free(body);

    err = settings_store_save(&cfg);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed saving NVS");
        return err;
    }

    if (s_hooks.on_settings_updated) {
        s_hooks.on_settings_updated(&cfg, NULL);
    }

    snprintf(s_defer_ssid, sizeof(s_defer_ssid), "%s", cfg.wifi_ssid);
    snprintf(s_defer_pass, sizeof(s_defer_pass), "%s", cfg.wifi_pass);
    schedule_deferred(DEFER_APPLY_STA, 600);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_sendstr(req, "{\"ok\":true,\"mode\":\"connecting\"}");
}

static char *dup_json_span(json_span_t root, const char *key, char expected_open)
{
    json_span_t fv;
    if (!json_obj_get(root, key, &fv) || json_is_null(fv) ||
        !fv.ptr || fv.len < 2 || fv.ptr[0] != expected_open) {
        return NULL;
    }
    char *copy = malloc(fv.len + 1U);
    if (copy) {
        memcpy(copy, fv.ptr, fv.len);
        copy[fv.len] = '\0';
    }
    return copy;
}

static esp_err_t handle_post_settings(httpd_req_t *req)
{
    if (validate_local_request_security(req, true) != ESP_OK) {
        return ESP_FAIL;
    }
    char *body = NULL;
    size_t body_len = 0;
    esp_err_t err = read_req_body(req, 16384, &body, &body_len);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid settings payload");
        return err;
    }

    bool unprov_ap = wifi_manager_is_unprovisioned_ap();
    bool admin_ok = is_admin_request_authorized(req);

    json_span_t root = json_root(body, body_len);
    json_span_t fv;

    cs_local_settings_t cfg;
    settings_store_get(&cfg);

    if (json_obj_get(root, "device_name", &fv)) {
        json_as_str(fv, cfg.device_name, sizeof(cfg.device_name));
    }
    if (json_obj_get(root, "favorite_teams", &fv)) {
        json_as_str(fv, cfg.favorite_teams, sizeof(cfg.favorite_teams));
        sanitize_teams_csv(cfg.favorite_teams);
    }
    if (json_obj_get(root, "api_base_url", &fv)) {
        char req_url[sizeof(cfg.api_base_url)] = {0};
        json_as_str(fv, req_url, sizeof(req_url));
        trim_url(req_url);
        if (req_url[0] == '\0') {
            snprintf(req_url, sizeof(req_url), "%s", CONFIG_CS_API_BASE_URL);
        }
        if (strcmp(req_url, cfg.api_base_url) != 0) {
            if (!unprov_ap && !admin_ok) {
                free(body);
                return send_admin_pin_required(req);
            }
            if (!is_https_url_or_dev_allowed(req_url)) {
                free(body);
                httpd_resp_set_status(req, "400 Bad Request");
                httpd_resp_set_type(req, "application/json");
                httpd_resp_set_hdr(req, "Cache-Control", "no-store");
                return httpd_resp_sendstr(req, "{\"error\":\"https_required\"}");
            }
        }
        snprintf(cfg.api_base_url, sizeof(cfg.api_base_url), "%s", req_url);
    }
    if (json_obj_get(root, "timezone", &fv)) {
        json_as_str(fv, cfg.timezone, sizeof(cfg.timezone));
    }
    if (json_obj_get(root, "ntp_server", &fv)) {
        char req_ntp[sizeof(cfg.ntp_server)] = {0};
        json_as_str(fv, req_ntp, sizeof(req_ntp));
        if (strcmp(req_ntp, cfg.ntp_server) != 0 && !unprov_ap && !admin_ok) {
            free(body);
            return send_admin_pin_required(req);
        }
        snprintf(cfg.ntp_server, sizeof(cfg.ntp_server), "%s", req_ntp);
    }
    if (json_obj_get(root, "quiet_enabled", &fv)) {
        json_as_bool(fv, &cfg.quiet_enabled);
    }
    if (json_obj_get(root, "quiet_start", &fv)) {
        json_as_str(fv, cfg.quiet_start, sizeof(cfg.quiet_start));
    }
    if (json_obj_get(root, "quiet_end", &fv)) {
        json_as_str(fv, cfg.quiet_end, sizeof(cfg.quiet_end));
    }
    int64_t iv = 0;
    if (json_obj_get(root, "brightness_override", &fv) && json_as_int(fv, &iv)) {
        cfg.brightness_override = (iv >= 0 && iv <= 255) ? (int)iv : -1;
    }
    if (json_obj_get(root, "brightness_min", &fv) && json_as_int(fv, &iv) && iv >= 1 && iv <= 255) {
        cfg.brightness_min = (uint8_t)iv;
    }
    if (json_obj_get(root, "brightness_max", &fv) && json_as_int(fv, &iv) && iv >= 1 && iv <= 255) {
        cfg.brightness_max = (uint8_t)iv;
    }
    if (cfg.brightness_max < cfg.brightness_min) {
        cfg.brightness_max = cfg.brightness_min;
    }
    if (json_obj_get(root, "df_volume", &fv) && json_as_int(fv, &iv) && iv >= 0 && iv <= 30) {
        cfg.df_volume = (uint8_t)iv;
    }
    if (json_obj_get(root, "df_eq", &fv) && json_as_int(fv, &iv) && iv >= 0 && iv <= 5) {
        cfg.df_eq = (uint8_t)iv;
    }
    if (json_obj_get(root, "boot_tone", &fv)) {
        json_as_bool(fv, &cfg.boot_tone);
    }
    if (json_obj_get(root, "hourly_chime", &fv)) {
        json_as_bool(fv, &cfg.hourly_chime);
    }
    if (json_obj_get(root, "rotary_idle_sec", &fv) && json_as_int(fv, &iv) && iv >= 0 && iv <= 600) {
        cfg.rotary_idle_sec = (uint16_t)iv;
    }
    if (json_obj_get(root, "poll_interval_sec", &fv) && json_as_int(fv, &iv) && iv >= 1 && iv <= 3600) {
        cfg.poll_interval_sec = (uint16_t)iv;
    }
    cfg.ota_enabled = true; /* OTA is always enabled */
    if (json_obj_get(root, "fight_folder", &fv) && json_as_int(fv, &iv) && iv >= 0 && iv <= 99) {
        cfg.fight_folder = (uint8_t)iv;
    }
    if (json_obj_get(root, "fight_track", &fv) && json_as_int(fv, &iv) && iv >= 1 && iv <= 2999) {
        cfg.fight_track = (uint16_t)iv;
    }
    if (json_obj_get(root, "victory_folder", &fv) && json_as_int(fv, &iv) && iv >= 0 && iv <= 99) {
        cfg.victory_folder = (uint8_t)iv;
    }
    if (json_obj_get(root, "victory_track", &fv) && json_as_int(fv, &iv) && iv >= 1 && iv <= 2999) {
        cfg.victory_track = (uint16_t)iv;
    }
    if (json_obj_get(root, "third_folder", &fv) && json_as_int(fv, &iv) && iv >= 0 && iv <= 99) {
        cfg.third_folder = (uint8_t)iv;
    }
    if (json_obj_get(root, "third_track", &fv) && json_as_int(fv, &iv) && iv >= 1 && iv <= 2999) {
        cfg.third_track = (uint16_t)iv;
    }
    if (json_obj_get(root, "mqtt_enabled", &fv)) {
        json_as_bool(fv, &cfg.mqtt_enabled);
    }
    char new_mqtt_host[sizeof(cfg.mqtt_host)];
    snprintf(new_mqtt_host, sizeof(new_mqtt_host), "%s", cfg.mqtt_host);
    uint16_t new_mqtt_port = cfg.mqtt_port;
    bool mqtt_host_present = false;
    bool mqtt_port_present = false;
    if (json_obj_get(root, "mqtt_host", &fv)) {
        json_as_str(fv, new_mqtt_host, sizeof(new_mqtt_host));
        mqtt_host_present = true;
    }
    if (json_obj_get(root, "mqtt_port", &fv) && json_as_int(fv, &iv) && iv >= 1 && iv <= 65535) {
        new_mqtt_port = (uint16_t)iv;
        mqtt_port_present = true;
    }
    bool mqtt_endpoint_changed =
        (mqtt_host_present && strcmp(new_mqtt_host, cfg.mqtt_host) != 0) ||
        (mqtt_port_present && new_mqtt_port != cfg.mqtt_port);
    if (mqtt_endpoint_changed && !unprov_ap && !admin_ok) {
        free(body);
        return send_admin_pin_required(req);
    }
    if (mqtt_host_present) {
        snprintf(cfg.mqtt_host, sizeof(cfg.mqtt_host), "%s", new_mqtt_host);
    }
    if (mqtt_port_present) {
        cfg.mqtt_port = new_mqtt_port;
    }
    if (json_obj_get(root, "mqtt_user", &fv)) {
        json_as_str(fv, cfg.mqtt_user, sizeof(cfg.mqtt_user));
    }
    bool mqtt_new_pass = false;
    if (json_obj_get(root, "mqtt_pass", &fv)) {
        char mp[64] = "";
        if (json_as_str(fv, mp, sizeof(mp)) && mp[0] != '\0') {
            snprintf(cfg.mqtt_pass, sizeof(cfg.mqtt_pass), "%s", mp);
            mqtt_new_pass = true;
        }
    }
    if (mqtt_endpoint_changed && !mqtt_new_pass) {
        cfg.mqtt_pass[0] = '\0';
    }
    if (json_obj_get(root, "ha_remote_enabled", &fv)) {
        json_as_bool(fv, &cfg.ha_remote_enabled);
    }
    if (json_obj_get(root, "ha_remote_lbl1", &fv)) {
        json_as_str(fv, cfg.ha_remote_lbl1, sizeof(cfg.ha_remote_lbl1));
    }
    if (json_obj_get(root, "ha_remote_lbl2", &fv)) {
        json_as_str(fv, cfg.ha_remote_lbl2, sizeof(cfg.ha_remote_lbl2));
    }
    if (json_obj_get(root, "ha_remote_lbl3", &fv)) {
        json_as_str(fv, cfg.ha_remote_lbl3, sizeof(cfg.ha_remote_lbl3));
    }
    if (json_obj_get(root, "ha_remote_lbl4", &fv)) {
        json_as_str(fv, cfg.ha_remote_lbl4, sizeof(cfg.ha_remote_lbl4));
    }

    char pinned_app[64] = "";
    bool have_pinned = false;
    if (json_obj_get(root, "pinned_app", &fv)) {
        have_pinned = json_as_str(fv, pinned_app, sizeof(pinned_app));
        if (have_pinned) {
            snprintf(cfg.pinned_app, sizeof(cfg.pinned_app), "%s", pinned_app);
        }
    }

    char *enabled_apps_raw = dup_json_span(root, "enabled_apps", '[');
    char selection_mode[16] = "";
    if (json_obj_get(root, "selection_mode", &fv) && !json_is_null(fv)) {
        json_as_str(fv, selection_mode, sizeof(selection_mode));
    }
    int rotation_seconds = 0;
    if (json_obj_get(root, "rotation_seconds", &fv) && json_as_int(fv, &iv) &&
        iv >= 5 && iv <= 300) {
        rotation_seconds = (int)iv;
    }
    int rotate_include_clock = -1;
    if (json_obj_get(root, "rotate_include_clock", &fv) && !json_is_null(fv)) {
        bool b = false;
        if (json_as_bool(fv, &b)) {
            rotate_include_clock = b ? 1 : 0;
        }
    }
    char *app_settings_raw = dup_json_span(root, "app_settings", '{');
    char *app_schedules_raw = dup_json_span(root, "app_schedules", '{');

    /* Update local NVS alarm schedule immediately on Save so zero-delay alarms take effect at once */
    if (enabled_apps_raw || app_settings_raw) {
        bool alarm_en = false;
        if (enabled_apps_raw) {
            json_span_t en_arr = json_root(enabled_apps_raw, strlen(enabled_apps_raw));
            size_t cur = 0;
            json_span_t elem;
            while (json_arr_iter(en_arr, &cur, &elem)) {
                char aid[32] = {0};
                if (json_as_str(elem, aid, sizeof(aid)) && strcmp(aid, "alarm") == 0) {
                    alarm_en = true;
                    break;
                }
            }
        } else {
            cs_alarm_schedule_t prev;
            settings_store_get_alarms(&prev);
            alarm_en = prev.app_enabled;
        }
        json_span_t alarm_obj = {0};
        if (app_settings_raw) {
            json_span_t as_root = json_root(app_settings_raw, strlen(app_settings_raw));
            json_obj_get(as_root, "alarm", &alarm_obj);
        }
        if (enabled_apps_raw || (alarm_obj.ptr && alarm_obj.len >= 2)) {
            cs_alarm_schedule_t local_alarms;
            settings_store_clear_all_pending_alarm_deletes();
            settings_store_parse_alarms_json(alarm_en, alarm_obj.ptr, alarm_obj.len, &local_alarms);
            settings_store_save_alarms(&local_alarms);
        }
    }

    free(body);

    bool cloud_synced = false;
    if (wifi_manager_is_connected()) {
        cs_cloud_config_extras_t extras = {
            .enabled_apps_json = enabled_apps_raw,
            .selection_mode = selection_mode[0] ? selection_mode : NULL,
            .rotation_seconds = rotation_seconds,
            .rotate_include_clock = rotate_include_clock,
            .app_settings_json = app_settings_raw,
            .app_schedules_json = app_schedules_raw,
        };
        cloud_synced = (api_client_post_config_ext(&cfg, &extras) == ESP_OK);
    }
    free(enabled_apps_raw);
    free(app_settings_raw);
    free(app_schedules_raw);

    cfg.cloud_sync_pending = !cloud_synced;
    err = settings_store_save(&cfg);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed saving NVS");
        return err;
    }

    if (s_hooks.on_settings_updated) {
        s_hooks.on_settings_updated(&cfg, have_pinned ? pinned_app : NULL);
    }
    if (s_hooks.on_request_refresh) {
        s_hooks.on_request_refresh();
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_sendstr(req, cloud_synced
                                       ? "{\"ok\":true,\"cloud_synced\":true}"
                                       : "{\"ok\":true,\"cloud_synced\":false}");
}

static bool req_wants_fresh(httpd_req_t *req)
{
    char qbuf[64] = {0};
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) != ESP_OK) {
        return false;
    }
    char val[8] = {0};
    if (httpd_query_key_value(qbuf, "fresh", val, sizeof(val)) == ESP_OK) {
        return (strcmp(val, "1") == 0 || strcasecmp(val, "true") == 0);
    }
    return false;
}

static esp_err_t handle_get_apps(httpd_req_t *req)
{
    if (validate_local_request_security(req, false) != ESP_OK) {
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    bool force_fresh = req_wants_fresh(req);
    char *json = NULL;
    size_t len = 0;
    esp_err_t err = api_client_get_cached_apps_json(force_fresh, &json, &len);
    if (err != ESP_OK || !json) {
        if (!wifi_manager_is_connected()) {
            httpd_resp_set_status(req, "503 Service Unavailable");
            return httpd_resp_sendstr(req, "{\"error\":\"offline\"}");
        }
        httpd_resp_set_status(req, "502 Bad Gateway");
        return httpd_resp_sendstr(req, "{\"error\":\"server_unreachable\"}");
    }
    if (force_fresh && s_hooks.on_apps_metadata_synced) {
        s_hooks.on_apps_metadata_synced();
    }
    esp_err_t res = httpd_resp_send(req, json, (ssize_t)len);
    free(json);
    return res;
}

static esp_err_t handle_get_cloud_config(httpd_req_t *req)
{
    if (validate_local_request_security(req, false) != ESP_OK) {
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    bool force_fresh = req_wants_fresh(req);
    char *json = NULL;
    size_t len = 0;
    esp_err_t err = api_client_get_cached_device_config_json(force_fresh, &json, &len);
    if (err != ESP_OK || !json) {
        if (!wifi_manager_is_connected()) {
            httpd_resp_set_status(req, "503 Service Unavailable");
            return httpd_resp_sendstr(req, "{\"error\":\"offline\"}");
        }
        httpd_resp_set_status(req, "502 Bad Gateway");
        return httpd_resp_sendstr(req, "{\"error\":\"server_unreachable\"}");
    }
    esp_err_t res = httpd_resp_send(req, json, (ssize_t)len);
    free(json);
    return res;
}

static void render_redacted_pin_preview(uint8_t *fb)
{
    memset(fb, 0, CS_FRAME_RGB888_BYTES);
    gfx_draw_text_aligned(fb, CS_FRAME_WIDTH, CS_FRAME_HEIGHT,
                          32, 6, "PIN HIDDEN", GFX_FONT_3X5, GFX_ALIGN_CENTER, 255, 190, 60);
    gfx_draw_text_aligned(fb, CS_FRAME_WIDTH, CS_FRAME_HEIGHT,
                          32, 18, "CHECK CLOCK", GFX_FONT_3X5, GFX_ALIGN_CENTER, 140, 200, 255);
}

static esp_err_t handle_get_frame(httpd_req_t *req)
{
    if (validate_local_request_security(req, false) != ESP_OK) {
        return ESP_FAIL;
    }
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    uint8_t *fb = malloc(CS_FRAME_RGB888_BYTES);
    if (!fb) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_ERR_NO_MEM;
    }
    if (s_hooks.is_admin_pin_active && s_hooks.is_admin_pin_active()) {
        render_redacted_pin_preview(fb);
    } else {
        esp_err_t err = hub75_get_frame_rgb888(fb);
        if (err != ESP_OK) {
            free(fb);
            httpd_resp_set_status(req, "503 Service Unavailable");
            httpd_resp_sendstr(req, "Display not ready");
            return err;
        }
        /* Re-check after copying so a PIN triggered mid-copy can never leak */
        if (s_hooks.is_admin_pin_active && s_hooks.is_admin_pin_active()) {
            render_redacted_pin_preview(fb);
        }
    }
    httpd_resp_set_type(req, "application/octet-stream");
    esp_err_t res = httpd_resp_send(req, (const char *)fb, CS_FRAME_RGB888_BYTES);
    free(fb);
    return res;
}

static esp_err_t handle_post_action(httpd_req_t *req)
{
    if (validate_local_request_security(req, true) != ESP_OK) {
        return ESP_FAIL;
    }
    char *body = NULL;
    size_t body_len = 0;
    esp_err_t err = read_req_body(req, 256, &body, &body_len);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid action payload");
        return err;
    }

    char action[32] = {0};
    char app_arg[32] = {0};
    char screen_arg[24] = {0};
    int64_t vol_arg = -1;
    int64_t bright_arg = -2;
    int64_t delta_arg = 1;
    int64_t dur_arg = 180;
    json_span_t root = json_root(body, body_len);
    json_span_t fv;
    if (json_obj_get(root, "action", &fv)) {
        json_as_str(fv, action, sizeof(action));
    }
    if (json_obj_get(root, "app_id", &fv)) {
        json_as_str(fv, app_arg, sizeof(app_arg));
    }
    if (json_obj_get(root, "screen_id", &fv) && !json_is_null(fv)) {
        json_as_str(fv, screen_arg, sizeof(screen_arg));
    } else if (json_obj_get(root, "screen", &fv) && !json_is_null(fv)) {
        json_as_str(fv, screen_arg, sizeof(screen_arg));
    }
    if (json_obj_get(root, "volume", &fv)) {
        json_as_int(fv, &vol_arg);
    }
    if (json_obj_get(root, "brightness", &fv)) {
        json_as_int(fv, &bright_arg);
    }
    if (json_obj_get(root, "delta", &fv)) {
        json_as_int(fv, &delta_arg);
    }
    if (json_obj_get(root, "duration_sec", &fv)) {
        json_as_int(fv, &dur_arg);
    }
    free(body);

    if (strcmp(action, "refresh") == 0) {
        if (s_hooks.on_request_refresh) {
            s_hooks.on_request_refresh();
        }
    } else if (strcmp(action, "check_ota") == 0) {
        if (s_hooks.on_request_ota) {
            s_hooks.on_request_ota();
        }
    } else if (strcmp(action, "step_app") == 0) {
        int step = (delta_arg < 0) ? -1 : 1;
        if (delta_arg >= -10 && delta_arg <= 10 && delta_arg != 0) {
            step = (int)delta_arg;
        }
        if (s_hooks.on_step_app) {
            s_hooks.on_step_app(step);
        }
    } else if (strcmp(action, "set_app") == 0) {
        char slot_key[64] = {0};
        if (app_arg[0] != '\0' && screen_arg[0] != '\0' && strchr(app_arg, ':') == NULL) {
            snprintf(slot_key, sizeof(slot_key), "%s:%s", app_arg, screen_arg);
        } else {
            snprintf(slot_key, sizeof(slot_key), "%s", app_arg);
        }
        cs_local_settings_t cfg;
        settings_store_get(&cfg);
        snprintf(cfg.pinned_app, sizeof(cfg.pinned_app), "%s", slot_key);
        settings_store_save(&cfg);
        if (s_hooks.on_set_pinned_app) {
            s_hooks.on_set_pinned_app(slot_key);
        }
    } else if (strcmp(action, "show_temp_app") == 0 && app_arg[0] != '\0') {
        char slot_key[64] = {0};
        if (screen_arg[0] != '\0' && strchr(app_arg, ':') == NULL) {
            snprintf(slot_key, sizeof(slot_key), "%s:%s", app_arg, screen_arg);
        } else {
            snprintf(slot_key, sizeof(slot_key), "%s", app_arg);
        }
        if (dur_arg < 15) {
            dur_arg = 15;
        } else if (dur_arg > 3600) {
            dur_arg = 3600;
        }
        if (s_hooks.on_show_temp_app) {
            s_hooks.on_show_temp_app(slot_key, (uint32_t)dur_arg);
        }
    } else if (strcmp(action, "set_brightness") == 0 && bright_arg >= -1 && bright_arg <= 255) {
        cs_local_settings_t cfg;
        settings_store_get(&cfg);
        cfg.brightness_override = (int)bright_arg;
        settings_store_save(&cfg);
        if (s_hooks.on_apply_brightness) {
            s_hooks.on_apply_brightness(cfg.brightness_override);
        }
    } else if (strcmp(action, "set_volume") == 0 && vol_arg >= 0 && vol_arg <= 30) {
        cs_local_settings_t cfg;
        settings_store_get(&cfg);
        cfg.df_volume = (uint8_t)vol_arg;
        settings_store_save(&cfg);
        if (s_hooks.on_audio_action) {
            s_hooks.on_audio_action("apply_volume");
        }
    } else if (strcmp(action, "play_fight_song") == 0 ||
               strcmp(action, "play_victory_song") == 0 ||
               strcmp(action, "play_third_song") == 0 ||
               strcmp(action, "test_boot_tone") == 0 ||
               strcmp(action, "test_chime") == 0 ||
               strcmp(action, "stop_audio") == 0 ||
               strcmp(action, "dismiss_alarm") == 0) {
        if (s_hooks.on_audio_action) {
            s_hooks.on_audio_action(strcmp(action, "dismiss_alarm") == 0 ? "stop_audio" : action);
        }
    } else if (strcmp(action, "reboot") == 0) {
        schedule_deferred(DEFER_REBOOT, 400);
    } else if (strcmp(action, "reset_wifi") == 0) {
        if (!wifi_manager_is_unprovisioned_ap() && !is_admin_request_authorized(req)) {
            return send_admin_pin_required(req);
        }
        settings_store_clear_wifi();
        schedule_deferred(DEFER_ENTER_SETUP, 400);
    } else if (strcmp(action, "factory_reset") == 0) {
        if (!wifi_manager_is_unprovisioned_ap() && !is_admin_request_authorized(req)) {
            return send_admin_pin_required(req);
        }
        schedule_deferred(DEFER_FACTORY_RESET, 400);
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Unknown action");
        return ESP_ERR_INVALID_ARG;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t handle_post_test_server(httpd_req_t *req)
{
    if (validate_local_request_security(req, true) != ESP_OK) {
        return ESP_FAIL;
    }
    char test_url[192] = {0};
    if (req->content_len > 0) {
        char *body = NULL;
        size_t body_len = 0;
        if (read_req_body(req, 512, &body, &body_len) == ESP_OK && body) {
            json_span_t root = json_root(body, body_len);
            json_span_t fv;
            if (json_obj_get(root, "api_base_url", &fv)) {
                json_as_str(fv, test_url, sizeof(test_url));
            }
            free(body);
        }
    }
    trim_url(test_url);
    if (test_url[0]) {
        char saved_url[192] = {0};
        settings_store_get_api_base_url(saved_url, sizeof(saved_url));
        trim_url(saved_url);
        if (strcmp(test_url, saved_url) != 0 &&
            !wifi_manager_is_unprovisioned_ap() &&
            !is_admin_request_authorized(req)) {
            return send_admin_pin_required(req);
        }
    }

    cs_server_diag_t *diag = calloc(1, sizeof(cs_server_diag_t));
    char *out = malloc(2560);
    if (!diag || !out) {
        free(diag);
        free(out);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_ERR_NO_MEM;
    }

    api_client_diagnose_server(test_url[0] ? test_url : NULL, diag);

    size_t cap = 2560;
    size_t pos = 0;
    pos = append_json_fmt(out, cap, pos, "{\"url\":");
    pos = append_json_str(out, cap, pos, diag->url);
    pos = append_json_fmt(out, cap, pos,
                          ",\"url_valid\":%s,\"is_https\":%s,\"host\":",
                          diag->url_valid ? "true" : "false",
                          diag->is_https ? "true" : "false");
    pos = append_json_str(out, cap, pos, diag->host);
    pos = append_json_fmt(out, cap, pos,
                          ",\"port\":%u,\"wifi_connected\":%s,\"wifi_ssid\":",
                          (unsigned)diag->port,
                          diag->wifi_connected ? "true" : "false");
    pos = append_json_str(out, cap, pos, diag->wifi_ssid);
    pos = append_json_fmt(out, cap, pos, ",\"ip\":");
    pos = append_json_str(out, cap, pos, diag->ip);
    pos = append_json_fmt(out, cap, pos, ",\"dns_server\":");
    pos = append_json_str(out, cap, pos, diag->dns_server);
    pos = append_json_fmt(out, cap, pos,
                          ",\"rssi\":%d,\"dns_ok\":%s,\"resolved_ip\":",
                          diag->rssi, diag->dns_ok ? "true" : "false");
    pos = append_json_str(out, cap, pos, diag->resolved_ip);
    pos = append_json_fmt(out, cap, pos,
                          ",\"dns_ms\":%lu,\"dns_err\":%d,\"apps_ok\":%s,"
                          "\"apps_status\":%d,\"apps_err\":",
                          (unsigned long)diag->dns_ms,
                          diag->dns_err,
                          diag->apps_ok ? "true" : "false",
                          diag->apps_status);
    pos = append_json_str(out, cap, pos, esp_err_to_name(diag->apps_err));
    pos = append_json_fmt(out, cap, pos,
                          ",\"apps_ms\":%lu,\"tls_err\":%d,\"cert_flags\":%lu,"
                          "\"sock_errno\":%d,\"redirect_location\":",
                          (unsigned long)diag->apps_ms,
                          diag->tls_err,
                          (unsigned long)diag->cert_flags,
                          diag->sock_errno);
    pos = append_json_str(out, cap, pos, diag->redirect_location);
    pos = append_json_fmt(out, cap, pos,
                          ",\"config_ok\":%s,\"config_status\":%d,\"config_err\":",
                          diag->config_ok ? "true" : "false",
                          diag->config_status);
    pos = append_json_str(out, cap, pos, esp_err_to_name(diag->config_err));
    pos = append_json_fmt(out, cap, pos, ",\"config_ms\":%lu,\"stage\":",
                          (unsigned long)diag->config_ms);
    pos = append_json_str(out, cap, pos, diag->stage);
    pos = append_json_fmt(out, cap, pos, ",\"hint\":");
    pos = append_json_str(out, cap, pos, diag->hint);
    pos = append_json_fmt(out, cap, pos, ",\"ok\":%s}",
                          (diag->apps_ok && diag->config_ok) ? "true" : "false");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t res = httpd_resp_send(req, out, (ssize_t)strlen(out));
    free(out);
    free(diag);
    return res;
}

static esp_err_t handle_post_admin_pin_request(httpd_req_t *req)
{
    if (validate_local_request_security(req, true) != ESP_OK) {
        return ESP_FAIL;
    }
    char challenge[24] = {0};
    uint32_t retry_after = 0;
    bool ok = (s_hooks.on_request_admin_pin &&
               s_hooks.on_request_admin_pin(challenge, sizeof(challenge), &retry_after));
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (!ok) {
        char resp[96];
        snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"rate_limited\",\"retry_after_sec\":%lu}",
                 (unsigned long)(retry_after ? retry_after : 60U));
        httpd_resp_set_status(req, "429 Too Many Requests");
        return httpd_resp_sendstr(req, resp);
    }
    char resp[96];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"ttl_sec\":60,\"challenge\":\"%s\"}", challenge);
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t handle_post_admin_pin_verify(httpd_req_t *req)
{
    if (validate_local_request_security(req, true) != ESP_OK) {
        return ESP_FAIL;
    }
    char *body = NULL;
    size_t body_len = 0;
    esp_err_t err = read_req_body(req, 256, &body, &body_len);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
        return err;
    }
    char pin[12] = {0};
    json_span_t root = json_root(body, body_len);
    json_span_t fv;
    if (json_obj_get(root, "pin", &fv)) {
        json_as_str(fv, pin, sizeof(pin));
    }
    free(body);

    char token[40] = {0};
    uint32_t retry_after = 0;
    int rc = s_hooks.on_verify_admin_pin
                 ? s_hooks.on_verify_admin_pin(pin, token, sizeof(token), &retry_after)
                 : 0;
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (rc < 0) {
        char resp[96];
        snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"rate_limited\",\"retry_after_sec\":%lu}",
                 (unsigned long)(retry_after ? retry_after : 60U));
        httpd_resp_set_status(req, "429 Too Many Requests");
        return httpd_resp_sendstr(req, resp);
    }
    if (rc == 0 || !token[0]) {
        httpd_resp_set_status(req, "403 Forbidden");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"invalid_pin\"}");
    }
    char resp[128];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"unlocked_sec\":300,\"token\":\"%s\"}", token);
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t handle_post_admin_pin_claim(httpd_req_t *req)
{
    if (validate_local_request_security(req, true) != ESP_OK) {
        return ESP_FAIL;
    }
    char *body = NULL;
    size_t body_len = 0;
    esp_err_t err = read_req_body(req, 256, &body, &body_len);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
        return err;
    }
    char challenge[24] = {0};
    json_span_t root = json_root(body, body_len);
    json_span_t fv;
    if (json_obj_get(root, "challenge", &fv)) {
        json_as_str(fv, challenge, sizeof(challenge));
    }
    free(body);

    char token[40] = {0};
    bool ok = (s_hooks.on_claim_admin_session &&
               s_hooks.on_claim_admin_session(challenge, token, sizeof(token)) &&
               token[0] != '\0');
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (!ok) {
        return httpd_resp_sendstr(req, "{\"ok\":false}");
    }
    char resp[128];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"unlocked_sec\":300,\"token\":\"%s\"}", token);
    return httpd_resp_sendstr(req, resp);
}

esp_err_t web_portal_start(const web_portal_hooks_t *hooks)
{
    if (s_server) {
        return ESP_OK;
    }
    if (hooks) {
        s_hooks = *hooks;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 12288;
    config.max_uri_handlers = 20;
    config.max_open_sockets = 6;
    config.recv_wait_timeout = 10;
    config.send_wait_timeout = 15;
    config.lru_purge_enable = true;

    ESP_RETURN_ON_ERROR(httpd_start(&s_server, &config), TAG, "httpd_start failed");

    const httpd_uri_t routes[] = {
        { .uri = "/",                       .method = HTTP_GET,  .handler = handle_root },
        { .uri = "/remote",                 .method = HTTP_GET,  .handler = handle_remote },
        { .uri = "/favicon.svg",            .method = HTTP_GET,  .handler = handle_favicon_svg },
        { .uri = "/favicon.ico",            .method = HTTP_GET,  .handler = handle_favicon_ico },
        { .uri = "/apple-touch-icon.png",   .method = HTTP_GET,  .handler = handle_apple_touch_icon },
        { .uri = "/site.webmanifest",       .method = HTTP_GET,  .handler = handle_webmanifest },
        { .uri = "/api/local/status",       .method = HTTP_GET,  .handler = handle_get_status },
        { .uri = "/api/local/frame",        .method = HTTP_GET,  .handler = handle_get_frame },
        { .uri = "/api/local/scan",         .method = HTTP_GET,  .handler = handle_get_scan },
        { .uri = "/api/local/setup",        .method = HTTP_POST, .handler = handle_post_setup },
        { .uri = "/api/local/settings",     .method = HTTP_POST, .handler = handle_post_settings },
        { .uri = "/api/local/apps",         .method = HTTP_GET,  .handler = handle_get_apps },
        { .uri = "/api/local/cloud-config", .method = HTTP_GET,  .handler = handle_get_cloud_config },
        { .uri = "/api/local/action",       .method = HTTP_POST, .handler = handle_post_action },
        { .uri = "/api/local/test-server",  .method = HTTP_POST, .handler = handle_post_test_server },
        { .uri = "/api/local/admin-pin/request", .method = HTTP_POST, .handler = handle_post_admin_pin_request },
        { .uri = "/api/local/admin-pin/verify",  .method = HTTP_POST, .handler = handle_post_admin_pin_verify },
        { .uri = "/api/local/admin-pin/claim",   .method = HTTP_POST, .handler = handle_post_admin_pin_claim },
    };

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server, &routes[i]),
                            TAG, "register route failed");
    }
    httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, handle_captive_404);

    ESP_LOGI(TAG, "Local web portal started on port %u", config.server_port);
    return ESP_OK;
}
