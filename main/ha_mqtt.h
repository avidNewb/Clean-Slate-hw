#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "settings_store.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void (*on_display_power)(bool on);
    void (*on_brightness)(uint8_t brightness);
    void (*on_select_screen)(const char *screen_label);
    void (*on_volume)(uint8_t volume);
    void (*on_quiet_mode)(bool enabled);
    void (*on_notify_text)(const char *text, uint8_t r, uint8_t g, uint8_t b,
                           uint16_t duration_sec, uint8_t sound_folder, uint8_t sound_track);
    void (*on_button)(const char *button_id);
    void (*on_trigger_alarm)(const char *label, uint8_t folder, uint8_t track, uint16_t duration_sec);
    void (*on_quick_alarm)(const char *hhmm_or_off);
    void (*on_remote_label)(uint8_t slot_index, const char *label);
} ha_mqtt_callbacks_t;

typedef struct {
    bool display_on;
    uint8_t brightness;
    const char *screen_label;
    uint8_t volume;
    bool quiet_enabled;
    bool alarm_ringing;
    const char *active_app;
    const char *next_alarm;
    int rssi;
} ha_mqtt_state_t;

/**
 * Initialize Home Assistant MQTT integration with callbacks.
 */
esp_err_t ha_mqtt_init(const ha_mqtt_callbacks_t *callbacks);

/**
 * Start or reconfigure MQTT client using current settings_store values.
 * Safe to call on Wi-Fi connect or whenever settings change.
 */
void ha_mqtt_apply_settings(void);

/**
 * Stop MQTT client (e.g., on Wi-Fi disconnect or when disabled).
 */
void ha_mqtt_stop(void);

/**
 * Return true when connected to the MQTT broker.
 */
bool ha_mqtt_is_connected(void);

/**
 * Publish current device state snapshot to Home Assistant state topics.
 */
void ha_mqtt_publish_state(const ha_mqtt_state_t *st);

/**
 * Fire a Smart Remote device trigger event to Home Assistant:
 * "remote_click_1", "remote_click_2", "remote_click_3", or "remote_hold".
 */
void ha_mqtt_publish_remote_event(const char *event_name);

/**
 * Re-publish per-alarm Home Assistant MQTT Device Triggers for alarms with ha_trigger=true.
 */
void ha_mqtt_publish_alarm_discovery(void);

/**
 * Publish a per-alarm Home Assistant trigger event ("ring" or "dismiss") when item->ha_trigger is true.
 */
void ha_mqtt_publish_alarm_event(const cs_alarm_item_t *item, const char *phase);

#ifdef __cplusplus
}
#endif
