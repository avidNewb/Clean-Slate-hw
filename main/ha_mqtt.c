#include "ha_mqtt.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mqtt_client.h"

#include "json_min.h"
#include "settings_store.h"
#include "wifi_manager.h"

static const char *TAG = "ha_mqtt";

static esp_mqtt_client_handle_t s_client = NULL;
static SemaphoreHandle_t s_ctrl_mutex = NULL;
static ha_mqtt_callbacks_t s_cb = {0};
static bool s_connected = false;
static char s_dev_id[32] = "cleanslate";
static char s_dev_name[48] = "Clean Slate";
static char s_base[64] = "cleanslate/cleanslate";
static char s_last_host[64] = "";
static uint16_t s_last_port = 0;
static char s_last_user[48] = "";
static char s_last_pass[64] = "";

static void init_device_id(void)
{
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        snprintf(s_dev_id, sizeof(s_dev_id), "cs_%02x%02x%02x", mac[3], mac[4], mac[5]);
    } else {
        snprintf(s_dev_id, sizeof(s_dev_id), "cs_matrix");
    }
    snprintf(s_base, sizeof(s_base), "cleanslate/%s", s_dev_id);
}

static void json_escape_copy(const char *src, char *dst, size_t cap)
{
    if (!cap) return;
    size_t j = 0;
    for (size_t i = 0; src && src[i] && j + 2 < cap; i++) {
        char c = src[i];
        if (c == '"' || c == '\\') {
            dst[j++] = '\\';
            dst[j++] = c;
        } else if ((unsigned char)c >= 0x20) {
            dst[j++] = c;
        }
    }
    dst[j] = '\0';
}

static void pub_discovery(const char *component, const char *obj_id, const char *extra_fields)
{
    if (!s_client || !s_connected) return;
    char topic[128];
    snprintf(topic, sizeof(topic), "homeassistant/%s/%s_%s/config", component, s_dev_id, obj_id);

    char safe_name[64];
    json_escape_copy(s_dev_name, safe_name, sizeof(safe_name));

    const size_t cap = 768;
    char *payload = malloc(cap);
    if (!payload) return;
    int n = snprintf(
        payload, cap,
        "{\"uniq_id\":\"%s_%s\","
        "\"avty_t\":\"%s/status\","
        "\"dev\":{\"ids\":[\"%s\"],\"name\":\"%s\",\"mf\":\"Clean Slate\",\"mdl\":\"64x32 Matrix\",\"sw\":\"%s\"},"
        "%s}",
        s_dev_id, obj_id,
        s_base,
        s_dev_id, safe_name, CONFIG_CS_FIRMWARE_VERSION,
        extra_fields);
    if (n > 0 && (size_t)n < cap) {
        esp_mqtt_client_publish(s_client, topic, payload, n, 0, 1);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    free(payload);
}

static void pub_trigger_discovery(const char *obj_id, const char *ha_type, const char *subtype, const char *ev_payload, bool enabled)
{
    if (!s_client || !s_connected) return;
    char topic[128];
    snprintf(topic, sizeof(topic), "homeassistant/device_automation/%s_%s/config", s_dev_id, obj_id);

    if (!enabled) {
        esp_mqtt_client_publish(s_client, topic, "", 0, 0, 1);
        return;
    }

    char safe_name[64];
    json_escape_copy(s_dev_name, safe_name, sizeof(safe_name));

    const size_t cap = 512;
    char *payload = malloc(cap);
    if (!payload) return;
    int n = snprintf(
        payload, cap,
        "{\"atype\":\"trigger\",\"type\":\"%s\",\"subtype\":\"%s\","
        "\"topic\":\"%s/remote/event\",\"payload\":\"%s\","
        "\"dev\":{\"ids\":[\"%s\"],\"name\":\"%s\",\"mf\":\"Clean Slate\",\"mdl\":\"64x32 Matrix\"}}",
        ha_type, subtype,
        s_base, ev_payload,
        s_dev_id, safe_name);
    if (n > 0 && (size_t)n < cap) {
        esp_mqtt_client_publish(s_client, topic, payload, n, 0, 1);
    }
    free(payload);
}

static void publish_all_discovery(void)
{
    const size_t extra_cap = 512;
    char *extra = malloc(extra_cap);
    if (!extra) return;

    /* 1. Display Light (On/Off + Brightness 0..255) */
    snprintf(extra, extra_cap,
             "\"name\":\"Display\",\"ic\":\"mdi:led-strip-variant\","
             "\"cmd_t\":\"%s/display/set\",\"stat_t\":\"%s/display/state\","
             "\"bri_cmd_t\":\"%s/brightness/set\",\"bri_stat_t\":\"%s/brightness/state\",\"bri_scl\":255",
             s_base, s_base, s_base, s_base);
    pub_discovery("light", "display", extra);

    /* 2. Active Screen Select */
    snprintf(extra, extra_cap,
             "\"name\":\"Screen\",\"ic\":\"mdi:television-guide\","
             "\"cmd_t\":\"%s/screen/set\",\"stat_t\":\"%s/screen/state\","
             "\"ops\":[\"Auto\",\"Clock\",\"CFB\",\"MBB\",\"Weather\",\"Bible VOTD\",\"Birthdays\",\"Holidays\",\"Alarm\",\"Smart Remote\"]",
             s_base, s_base);
    pub_discovery("select", "screen", extra);

    /* 3. Speaker Volume Number (0..30) */
    snprintf(extra, extra_cap,
             "\"name\":\"Speaker Volume\",\"ic\":\"mdi:volume-high\","
             "\"cmd_t\":\"%s/volume/set\",\"stat_t\":\"%s/volume/state\","
             "\"min\":0,\"max\":30,\"step\":1,\"mode\":\"slider\"",
             s_base, s_base);
    pub_discovery("number", "volume", extra);

    /* 4. Quiet Hours Switch */
    snprintf(extra, extra_cap,
             "\"name\":\"Quiet Hours\",\"ic\":\"mdi:weather-night\","
             "\"cmd_t\":\"%s/quiet/set\",\"stat_t\":\"%s/quiet/state\"",
             s_base, s_base);
    pub_discovery("switch", "quiet_hours", extra);

    /* 5. Display Message Text (arbitrary text banner on 64x32 matrix) */
    snprintf(extra, extra_cap,
             "\"name\":\"Display Message\",\"ic\":\"mdi:message-text\","
             "\"cmd_t\":\"%s/notify\",\"stat_t\":\"%s/notify/state\",\"max\":96",
             s_base, s_base);
    pub_discovery("text", "message", extra);

    /* 6. Quick Alarm Time Text (HH:MM or OFF) */
    snprintf(extra, extra_cap,
             "\"name\":\"Quick Alarm (HH:MM)\",\"ic\":\"mdi:alarm-plus\","
             "\"cmd_t\":\"%s/alarm/quick\",\"stat_t\":\"%s/alarm/next\",\"max\":16",
             s_base, s_base);
    pub_discovery("text", "quick_alarm", extra);

    /* 7. Action Buttons */
    snprintf(extra, extra_cap,
             "\"name\":\"Play Fight Song\",\"ic\":\"mdi:music-note\",\"cmd_t\":\"%s/button/song_1\"",
             s_base);
    pub_discovery("button", "song_1", extra);

    snprintf(extra, extra_cap,
             "\"name\":\"Play Victory Song\",\"ic\":\"mdi:trophy\",\"cmd_t\":\"%s/button/song_2\"",
             s_base);
    pub_discovery("button", "song_2", extra);

    snprintf(extra, extra_cap,
             "\"name\":\"Dismiss Alarm\",\"ic\":\"mdi:alarm-off\",\"cmd_t\":\"%s/button/dismiss_alarm\"",
             s_base);
    pub_discovery("button", "dismiss_alarm", extra);

    snprintf(extra, extra_cap,
             "\"name\":\"Ring Alarm Now\",\"ic\":\"mdi:alarm-light\",\"cmd_t\":\"%s/alarm/trigger\"",
             s_base);
    pub_discovery("button", "ring_alarm", extra);

    /* 8. Binary Sensor: Alarm Ringing */
    snprintf(extra, extra_cap,
             "\"name\":\"Alarm Ringing\",\"ic\":\"mdi:alarm-bell\",\"stat_t\":\"%s/alarm/ringing\"",
             s_base);
    pub_discovery("binary_sensor", "alarm_ringing", extra);

    /* 9. Diagnostic Sensors */
    snprintf(extra, extra_cap,
             "\"name\":\"Active App\",\"ic\":\"mdi:apps\",\"stat_t\":\"%s/app/state\"",
             s_base);
    pub_discovery("sensor", "active_app", extra);

    snprintf(extra, extra_cap,
             "\"name\":\"Next Alarm\",\"ic\":\"mdi:alarm\",\"stat_t\":\"%s/alarm/next\"",
             s_base);
    pub_discovery("sensor", "next_alarm", extra);

    snprintf(extra, extra_cap,
             "\"name\":\"Wi-Fi Signal\",\"dev_cla\":\"signal_strength\",\"unit_of_meas\":\"dBm\","
             "\"ent_cat\":\"diagnostic\",\"stat_t\":\"%s/rssi\"",
             s_base);
    pub_discovery("sensor", "rssi", extra);

    /* 10. Smart Remote Click Labels (configurable text entities in HA) */
    {
        static const struct {
            const char *obj_id;
            const char *name;
            const char *icon;
            uint8_t slot;
        } k_lbls[4] = {
            { "remote_lbl_1", "Remote 1x Label",   "mdi:numeric-1-box-outline", 1 },
            { "remote_lbl_2", "Remote 2x Label",   "mdi:numeric-2-box-outline", 2 },
            { "remote_lbl_3", "Remote 3x Label",   "mdi:numeric-3-box-outline", 3 },
            { "remote_lbl_4", "Remote Hold Label", "mdi:gesture-tap-hold",      4 },
        };
        for (int i = 0; i < 4; i++) {
            snprintf(extra, extra_cap,
                     "\"name\":\"%s\",\"ic\":\"%s\","
                     "\"cmd_t\":\"%s/remote_lbl%u/set\",\"stat_t\":\"%s/remote_lbl%u/state\","
                     "\"max\":11,\"ent_cat\":\"config\"",
                     k_lbls[i].name, k_lbls[i].icon,
                     s_base, (unsigned)k_lbls[i].slot,
                     s_base, (unsigned)k_lbls[i].slot);
            pub_discovery("text", k_lbls[i].obj_id, extra);
        }
    }

    free(extra);

    /* 11. Smart Remote Device Triggers + Per-Alarm Home Assistant Triggers */
    ha_mqtt_publish_alarm_discovery();

    ESP_LOGI(TAG, "Published Home Assistant MQTT discovery (%s)", s_base);
}

static void publish_remote_label_states(void)
{
    if (!s_client || !s_connected) return;
    cs_local_settings_t *loc = calloc(1, sizeof(*loc));
    if (!loc) return;
    settings_store_get(loc);
    const char *vals[4] = {
        loc->ha_remote_lbl1[0] ? loc->ha_remote_lbl1 : "LIGHTS",
        loc->ha_remote_lbl2[0] ? loc->ha_remote_lbl2 : "MOVIE",
        loc->ha_remote_lbl3[0] ? loc->ha_remote_lbl3 : "FAN",
        loc->ha_remote_lbl4[0] ? loc->ha_remote_lbl4 : "BEDTIME",
    };
    char topic[96];
    for (int i = 0; i < 4; i++) {
        snprintf(topic, sizeof(topic), "%s/remote_lbl%d/state", s_base, i + 1);
        esp_mqtt_client_publish(s_client, topic, vals[i], 0, 0, 1);
    }
    free(loc);
}

static void pub_alarm_trigger_slot(uint8_t slot, const char *phase, const cs_alarm_item_t *item)
{
    if (!s_client || !s_connected) return;
    char topic[128];
    snprintf(topic, sizeof(topic), "homeassistant/device_automation/%s_alarm_%u_%s/config",
             s_dev_id, (unsigned)(slot + 1U), phase);

    if (!item || !item->ha_trigger) {
        /* Clear stale discovery entry when alarm is removed or ha_trigger disabled */
        esp_mqtt_client_publish(s_client, topic, "", 0, 0, 1);
        return;
    }

    char safe_name[64];
    json_escape_copy(s_dev_name, safe_name, sizeof(safe_name));
    char safe_lbl[32];
    json_escape_copy(item->label[0] ? item->label : "ALARM", safe_lbl, sizeof(safe_lbl));
    char safe_id[32];
    json_escape_copy(item->id[0] ? item->id : "alarm", safe_id, sizeof(safe_id));

    char subtype[64];
    snprintf(subtype, sizeof(subtype), "Alarm %s (%02u:%02u %s)",
             (strcmp(phase, "ring") == 0) ? "Ringing" : "Dismissed",
             (unsigned)item->hour, (unsigned)item->minute, safe_lbl);
    char ev_pay[48];
    snprintf(ev_pay, sizeof(ev_pay), "%s:%s", safe_id, phase);

    const size_t cap = 512;
    char *payload = malloc(cap);
    if (!payload) return;
    int n = snprintf(
        payload, cap,
        "{\"atype\":\"trigger\",\"type\":\"%s\",\"subtype\":\"%s\","
        "\"topic\":\"%s/alarm/event\",\"payload\":\"%s\","
        "\"dev\":{\"ids\":[\"%s\"],\"name\":\"%s\",\"mf\":\"Clean Slate\",\"mdl\":\"64x32 Matrix\"}}",
        (strcmp(phase, "ring") == 0) ? "button_short_press" : "button_long_press",
        subtype,
        s_base, ev_pay,
        s_dev_id, safe_name);
    if (n > 0 && (size_t)n < cap) {
        esp_mqtt_client_publish(s_client, topic, payload, n, 0, 1);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    free(payload);
}

void ha_mqtt_publish_alarm_discovery(void)
{
    if (!s_client || !s_connected) return;
    bool rem_en = false;
    cs_local_settings_t *loc = calloc(1, sizeof(*loc));
    if (loc) {
        settings_store_get(loc);
        rem_en = loc->ha_remote_enabled;
        free(loc);
    }
    pub_trigger_discovery("remote_1x", "button_short_press", "remote_1x_click", "remote_click_1", rem_en);
    pub_trigger_discovery("remote_2x", "button_double_press", "remote_2x_click", "remote_click_2", rem_en);
    pub_trigger_discovery("remote_3x", "button_triple_press", "remote_3x_click", "remote_click_3", rem_en);
    pub_trigger_discovery("remote_hold", "button_long_press", "remote_hold", "remote_hold", rem_en);

    cs_alarm_schedule_t *sched = calloc(1, sizeof(*sched));
    if (sched) {
        settings_store_get_alarms(sched);
        for (uint8_t i = 0; i < CS_MAX_LOCAL_ALARMS; i++) {
            const cs_alarm_item_t *it = (i < sched->count) ? &sched->items[i] : NULL;
            pub_alarm_trigger_slot(i, "ring", it);
            pub_alarm_trigger_slot(i, "dismiss", it);
        }
        free(sched);
    }
    publish_remote_label_states();
}

void ha_mqtt_publish_alarm_event(const cs_alarm_item_t *item, const char *phase)
{
    if (!s_client || !s_connected || !item || !phase || !item->ha_trigger) return;
    char topic[96];
    char ev_pay[48];
    snprintf(topic, sizeof(topic), "%s/alarm/event", s_base);
    snprintf(ev_pay, sizeof(ev_pay), "%s:%s", item->id[0] ? item->id : "alarm", phase);
    esp_mqtt_client_publish(s_client, topic, ev_pay, 0, 0, 0);

    char safe_lbl[40];
    json_escape_copy(item->label[0] ? item->label : "ALARM", safe_lbl, sizeof(safe_lbl));
    char safe_id[32];
    json_escape_copy(item->id[0] ? item->id : "alarm", safe_id, sizeof(safe_id));
    char meta[160];
    snprintf(topic, sizeof(topic), "%s/alarm/last_event", s_base);
    snprintf(meta, sizeof(meta),
             "{\"event\":\"%s\",\"id\":\"%s\",\"label\":\"%s\",\"time\":\"%02u:%02u\"}",
             phase, safe_id, safe_lbl, (unsigned)item->hour, (unsigned)item->minute);
    esp_mqtt_client_publish(s_client, topic, meta, 0, 0, 0);
    ESP_LOGI(TAG, "Published HA alarm trigger: %s (%s)", ev_pay, safe_lbl);
}

static bool parse_hex_color(const char *s, uint8_t *r, uint8_t *g, uint8_t *b)
{
    if (!s) return false;
    if (s[0] == '#') s++;
    if (strlen(s) != 6) return false;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 16);
    if (!end || *end != '\0') return false;
    *r = (uint8_t)((v >> 16) & 0xFF);
    *g = (uint8_t)((v >> 8) & 0xFF);
    *b = (uint8_t)(v & 0xFF);
    return true;
}

static void handle_incoming_message(const char *topic, int topic_len, const char *data, int data_len)
{
    char tbuf[128];
    int tl = (topic_len < (int)sizeof(tbuf) - 1) ? topic_len : (int)sizeof(tbuf) - 1;
    memcpy(tbuf, topic, (size_t)tl);
    tbuf[tl] = '\0';

    char pbuf[256];
    int dl = (data_len < (int)sizeof(pbuf) - 1) ? data_len : (int)sizeof(pbuf) - 1;
    if (dl > 0 && data) {
        memcpy(pbuf, data, (size_t)dl);
    }
    pbuf[dl > 0 ? dl : 0] = '\0';

    if (strcmp(tbuf, "homeassistant/status") == 0) {
        if (strcasecmp(pbuf, "online") == 0) {
            publish_all_discovery();
        }
        return;
    }

    size_t blen = strlen(s_base);
    if (strncmp(tbuf, s_base, blen) != 0 || tbuf[blen] != '/') {
        return;
    }
    const char *sub = tbuf + blen + 1;

    if (strcmp(sub, "display/set") == 0) {
        bool on = (strcasecmp(pbuf, "ON") == 0 || strcmp(pbuf, "1") == 0);
        if (s_cb.on_display_power) s_cb.on_display_power(on);
    } else if (strcmp(sub, "brightness/set") == 0) {
        int v = atoi(pbuf);
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        if (s_cb.on_brightness) s_cb.on_brightness((uint8_t)v);
    } else if (strcmp(sub, "screen/set") == 0) {
        if (s_cb.on_select_screen) s_cb.on_select_screen(pbuf);
    } else if (strcmp(sub, "volume/set") == 0) {
        int v = atoi(pbuf);
        if (v < 0) v = 0;
        if (v > 30) v = 30;
        if (s_cb.on_volume) s_cb.on_volume((uint8_t)v);
    } else if (strcmp(sub, "quiet/set") == 0) {
        bool en = (strcasecmp(pbuf, "ON") == 0 || strcmp(pbuf, "1") == 0);
        if (s_cb.on_quiet_mode) s_cb.on_quiet_mode(en);
    } else if (strcmp(sub, "notify") == 0) {
        if (!s_cb.on_notify_text) return;
        char text[128] = "";
        uint8_t r = 255, g = 215, b = 0;
        uint16_t dur = 15;
        uint8_t fld = 0, trk = 0;
        if (pbuf[0] == '{') {
            json_span_t root = { .ptr = pbuf, .len = (size_t)dl };
            json_span_t fv;
            int64_t iv = 0;
            char col_s[16] = "";
            if (json_obj_get(root, "text", &fv)) {
                json_as_str(fv, text, sizeof(text));
            }
            if (json_obj_get(root, "color", &fv) && json_as_str(fv, col_s, sizeof(col_s))) {
                parse_hex_color(col_s, &r, &g, &b);
            }
            if (json_obj_get(root, "duration", &fv) && json_as_int(fv, &iv) && iv >= 2 && iv <= 300) {
                dur = (uint16_t)iv;
            }
            if (json_obj_get(root, "folder", &fv) && json_as_int(fv, &iv) && iv >= 1 && iv <= 99) {
                fld = (uint8_t)iv;
            }
            if (json_obj_get(root, "track", &fv) && json_as_int(fv, &iv) && iv >= 1 && iv <= 255) {
                trk = (uint8_t)iv;
            }
        } else {
            snprintf(text, sizeof(text), "%.127s", pbuf);
        }
        s_cb.on_notify_text(text, r, g, b, dur, fld, trk);
        if (s_client && s_connected) {
            char st_topic[96];
            snprintf(st_topic, sizeof(st_topic), "%s/notify/state", s_base);
            esp_mqtt_client_publish(s_client, st_topic, text, 0, 0, 0);
        }
    } else if (strncmp(sub, "button/", 7) == 0) {
        if (s_cb.on_button) s_cb.on_button(sub + 7);
    } else if (strcmp(sub, "alarm/trigger") == 0) {
        if (!s_cb.on_trigger_alarm) return;
        char lbl[25] = "HA ALARM!";
        uint8_t fld = 4, trk = 1;
        uint16_t dur = 120;
        if (pbuf[0] == '{') {
            json_span_t root = { .ptr = pbuf, .len = (size_t)dl };
            json_span_t fv;
            int64_t iv = 0;
            if (json_obj_get(root, "label", &fv)) {
                json_as_str(fv, lbl, sizeof(lbl));
            }
            if (json_obj_get(root, "folder", &fv) && json_as_int(fv, &iv) && iv >= 1 && iv <= 99) {
                fld = (uint8_t)iv;
            }
            if (json_obj_get(root, "track", &fv) && json_as_int(fv, &iv) && iv >= 1 && iv <= 255) {
                trk = (uint8_t)iv;
            }
            if (json_obj_get(root, "duration", &fv) && json_as_int(fv, &iv) && iv >= 10 && iv <= 900) {
                dur = (uint16_t)iv;
            }
        }
        s_cb.on_trigger_alarm(lbl, fld, trk, dur);
    } else if (strcmp(sub, "alarm/quick") == 0) {
        if (s_cb.on_quick_alarm) s_cb.on_quick_alarm(pbuf);
    } else if (strncmp(sub, "remote_lbl", 10) == 0 &&
               sub[10] >= '1' && sub[10] <= '4' &&
               strcmp(sub + 11, "/set") == 0) {
        uint8_t idx = (uint8_t)(sub[10] - '1');
        if (s_cb.on_remote_label) s_cb.on_remote_label(idx, pbuf);
    }
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_mqtt_event_handle_t ev = (esp_mqtt_event_handle_t)event_data;
    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED: {
        s_connected = true;
        ESP_LOGI(TAG, "MQTT connected to broker");
        char topic[96];
        snprintf(topic, sizeof(topic), "%s/status", s_base);
        esp_mqtt_client_publish(s_client, topic, "online", 0, 1, 1);

        esp_mqtt_client_subscribe(s_client, "homeassistant/status", 0);
        snprintf(topic, sizeof(topic), "%s/+/set", s_base);
        esp_mqtt_client_subscribe(s_client, topic, 0);
        snprintf(topic, sizeof(topic), "%s/notify", s_base);
        esp_mqtt_client_subscribe(s_client, topic, 0);
        snprintf(topic, sizeof(topic), "%s/button/+", s_base);
        esp_mqtt_client_subscribe(s_client, topic, 0);
        snprintf(topic, sizeof(topic), "%s/alarm/+", s_base);
        esp_mqtt_client_subscribe(s_client, topic, 0);

        publish_all_discovery();
        break;
    }
    case MQTT_EVENT_DISCONNECTED:
        s_connected = false;
        ESP_LOGW(TAG, "MQTT disconnected");
        break;
    case MQTT_EVENT_DATA:
        if (ev->topic && ev->topic_len > 0) {
            handle_incoming_message(ev->topic, ev->topic_len, ev->data, ev->data_len);
        }
        break;
    case MQTT_EVENT_ERROR:
        ESP_LOGW(TAG, "MQTT transport/client error");
        break;
    default:
        break;
    }
}

esp_err_t ha_mqtt_init(const ha_mqtt_callbacks_t *callbacks)
{
    if (!s_ctrl_mutex) {
        s_ctrl_mutex = xSemaphoreCreateMutex();
    }
    if (callbacks) {
        s_cb = *callbacks;
    }
    init_device_id();
    return ESP_OK;
}

static void ha_mqtt_stop_locked(void)
{
    s_connected = false;
    if (s_client) {
        esp_mqtt_client_stop(s_client);
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
    }
    s_last_host[0] = '\0';
    s_last_port = 0;
}

void ha_mqtt_stop(void)
{
    if (s_ctrl_mutex && xSemaphoreTake(s_ctrl_mutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
        ha_mqtt_stop_locked();
        xSemaphoreGive(s_ctrl_mutex);
    } else {
        ha_mqtt_stop_locked();
    }
}

void ha_mqtt_apply_settings(void)
{
    if (s_ctrl_mutex && xSemaphoreTake(s_ctrl_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
        return;
    }

    cs_local_settings_t *cfg = calloc(1, sizeof(*cfg));
    if (!cfg) {
        if (s_ctrl_mutex) xSemaphoreGive(s_ctrl_mutex);
        return;
    }
    settings_store_get(cfg);
    snprintf(s_dev_name, sizeof(s_dev_name), "%s",
             cfg->device_name[0] ? cfg->device_name : "Clean Slate");

    if (!cfg->mqtt_enabled || !cfg->mqtt_host[0] || !wifi_manager_is_connected()) {
        ha_mqtt_stop_locked();
        free(cfg);
        if (s_ctrl_mutex) xSemaphoreGive(s_ctrl_mutex);
        return;
    }

    if (s_client &&
        strcmp(s_last_host, cfg->mqtt_host) == 0 &&
        s_last_port == cfg->mqtt_port &&
        strcmp(s_last_user, cfg->mqtt_user) == 0 &&
        strcmp(s_last_pass, cfg->mqtt_pass) == 0) {
        free(cfg);
        if (s_ctrl_mutex) xSemaphoreGive(s_ctrl_mutex);
        return;
    }

    ha_mqtt_stop_locked();

    char uri[128];
    if (strncmp(cfg->mqtt_host, "mqtt://", 7) == 0 || strncmp(cfg->mqtt_host, "mqtts://", 8) == 0) {
        snprintf(uri, sizeof(uri), "%s", cfg->mqtt_host);
    } else {
        snprintf(uri, sizeof(uri), "mqtt://%s:%u", cfg->mqtt_host,
                 (unsigned)(cfg->mqtt_port ? cfg->mqtt_port : 1883U));
    }

    char lwt_topic[96];
    snprintf(lwt_topic, sizeof(lwt_topic), "%s/status", s_base);

    esp_mqtt_client_config_t mcfg = {0};
    mcfg.broker.address.uri = uri;
    if (strncmp(uri, "mqtts://", 8) == 0) {
        mcfg.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
    }
    if (cfg->mqtt_user[0]) {
        mcfg.credentials.username = cfg->mqtt_user;
    }
    if (cfg->mqtt_pass[0]) {
        mcfg.credentials.authentication.password = cfg->mqtt_pass;
    }
    mcfg.session.last_will.topic = lwt_topic;
    mcfg.session.last_will.msg = "offline";
    mcfg.session.last_will.msg_len = 7;
    mcfg.session.last_will.qos = 1;
    mcfg.session.last_will.retain = 1;
    mcfg.buffer.size = 1024;
    mcfg.buffer.out_size = 1024;
    mcfg.task.stack_size = 8192;

    s_client = esp_mqtt_client_init(&mcfg);
    if (!s_client) {
        ESP_LOGE(TAG, "esp_mqtt_client_init failed");
        free(cfg);
        if (s_ctrl_mutex) xSemaphoreGive(s_ctrl_mutex);
        return;
    }
    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(s_client);

    snprintf(s_last_host, sizeof(s_last_host), "%s", cfg->mqtt_host);
    s_last_port = cfg->mqtt_port;
    snprintf(s_last_user, sizeof(s_last_user), "%s", cfg->mqtt_user);
    snprintf(s_last_pass, sizeof(s_last_pass), "%s", cfg->mqtt_pass);
    ESP_LOGI(TAG, "Started Home Assistant MQTT client -> %s", uri);

    free(cfg);
    if (s_ctrl_mutex) xSemaphoreGive(s_ctrl_mutex);
}

bool ha_mqtt_is_connected(void)
{
    return s_connected;
}

void ha_mqtt_publish_state(const ha_mqtt_state_t *st)
{
    if (!s_client || !s_connected || !st) return;
    char topic[96];
    char val[64];

    snprintf(topic, sizeof(topic), "%s/display/state", s_base);
    esp_mqtt_client_publish(s_client, topic, st->display_on ? "ON" : "OFF", 0, 0, 1);

    snprintf(topic, sizeof(topic), "%s/brightness/state", s_base);
    snprintf(val, sizeof(val), "%u", (unsigned)st->brightness);
    esp_mqtt_client_publish(s_client, topic, val, 0, 0, 1);

    if (st->screen_label) {
        snprintf(topic, sizeof(topic), "%s/screen/state", s_base);
        esp_mqtt_client_publish(s_client, topic, st->screen_label, 0, 0, 1);
    }

    snprintf(topic, sizeof(topic), "%s/volume/state", s_base);
    snprintf(val, sizeof(val), "%u", (unsigned)st->volume);
    esp_mqtt_client_publish(s_client, topic, val, 0, 0, 1);

    snprintf(topic, sizeof(topic), "%s/quiet/state", s_base);
    esp_mqtt_client_publish(s_client, topic, st->quiet_enabled ? "ON" : "OFF", 0, 0, 1);

    snprintf(topic, sizeof(topic), "%s/alarm/ringing", s_base);
    esp_mqtt_client_publish(s_client, topic, st->alarm_ringing ? "ON" : "OFF", 0, 0, 1);

    if (st->active_app) {
        snprintf(topic, sizeof(topic), "%s/app/state", s_base);
        esp_mqtt_client_publish(s_client, topic, st->active_app, 0, 0, 1);
    }

    snprintf(topic, sizeof(topic), "%s/alarm/next", s_base);
    esp_mqtt_client_publish(s_client, topic, (st->next_alarm && st->next_alarm[0]) ? st->next_alarm : "None", 0, 0, 1);

    snprintf(topic, sizeof(topic), "%s/rssi", s_base);
    snprintf(val, sizeof(val), "%d", st->rssi);
    esp_mqtt_client_publish(s_client, topic, val, 0, 0, 0);

    publish_remote_label_states();
}

void ha_mqtt_publish_remote_event(const char *event_name)
{
    if (!s_client || !s_connected || !event_name || !event_name[0]) return;
    char topic[96];
    snprintf(topic, sizeof(topic), "%s/remote/event", s_base);
    esp_mqtt_client_publish(s_client, topic, event_name, 0, 0, 0);
    ESP_LOGI(TAG, "Published Smart Remote trigger: %s", event_name);
}
