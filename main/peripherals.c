#include "peripherals.h"

#include "sdkconfig.h"
#include "board_pins.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"

static const char *TAG = "peripherals";

static QueueHandle_t s_event_queue = NULL;
static TaskHandle_t s_periph_task = NULL;
static volatile int s_ambient_ema = -1;
static volatile bool s_fast_click = false;
static volatile uint8_t s_max_clicks = 3;

#ifdef CONFIG_CS_ENABLE_LIGHT_SENSOR
#define BH1750_ADDR_LOW         0x23
#define BH1750_ADDR_HIGH        0x5C
#define BH1750_CMD_POWER_ON     0x01
#define BH1750_CMD_CONT_HRES    0x10
#define BH1750_MAX_LUX          1000.0f

static i2c_master_bus_handle_t s_i2c_bus = NULL;
static i2c_master_dev_handle_t s_bh1750_dev = NULL;

static esp_err_t bh1750_init(void)
{
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = CS_PIN_I2C_SDA,
        .scl_io_num = CS_PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = false, // 4.7k external pull-ups (R12/R13) on PCB
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_i2c_bus), TAG, "i2c_new_master_bus failed");

    uint8_t found_addr = 0;
    if (i2c_master_probe(s_i2c_bus, BH1750_ADDR_LOW, 50) == ESP_OK) {
        found_addr = BH1750_ADDR_LOW;
    } else if (i2c_master_probe(s_i2c_bus, BH1750_ADDR_HIGH, 50) == ESP_OK) {
        found_addr = BH1750_ADDR_HIGH;
    }

    if (found_addr == 0) {
        ESP_LOGW(TAG, "BH1750 not detected on Qwiic I2C (SCL=%d, SDA=%d) — auto-brightness inactive",
                 CS_PIN_I2C_SCL, CS_PIN_I2C_SDA);
        return ESP_ERR_NOT_FOUND;
    }

    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = found_addr,
        .scl_speed_hz = 100000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_bh1750_dev),
                        TAG, "BH1750 add device failed");

    uint8_t cmd_pwr = BH1750_CMD_POWER_ON;
    uint8_t cmd_mode = BH1750_CMD_CONT_HRES;
    ESP_RETURN_ON_ERROR(i2c_master_transmit(s_bh1750_dev, &cmd_pwr, 1, 50), TAG, "BH1750 power on failed");
    ESP_RETURN_ON_ERROR(i2c_master_transmit(s_bh1750_dev, &cmd_mode, 1, 50), TAG, "BH1750 mode set failed");

    ESP_LOGI(TAG, "BH1750 ambient light sensor ready on Qwiic I2C (addr=0x%02X, SCL=%d, SDA=%d)",
             found_addr, CS_PIN_I2C_SCL, CS_PIN_I2C_SDA);
    return ESP_OK;
}

static esp_err_t bh1750_read_scaled_4095(int *out_scaled)
{
    if (!s_bh1750_dev || !out_scaled) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t raw[2] = {0, 0};
    esp_err_t err = i2c_master_receive(s_bh1750_dev, raw, sizeof(raw), 50);
    if (err != ESP_OK) {
        return err;
    }
    uint16_t counts = (uint16_t)(((uint16_t)raw[0] << 8) | raw[1]);
    float lux = (float)counts / 1.2f;
    if (lux > BH1750_MAX_LUX) {
        lux = BH1750_MAX_LUX;
    }
    int scaled = (int)((lux / BH1750_MAX_LUX) * 4095.0f + 0.5f);
    if (scaled < 0) scaled = 0;
    if (scaled > 4095) scaled = 4095;
    *out_scaled = scaled;
    return ESP_OK;
}
#endif

#ifdef CONFIG_CS_ENABLE_ENCODER
/* Gray-code quadrature transitions matching (old_ab << 2) | new_ab */
static const int8_t k_qdec_lut[16] = {
     0,  1, -1,  0,
    -1,  0,  0,  1,
     1,  0,  0, -1,
     0, -1,  1,  0
};
static esp_timer_handle_t s_enc_timer = NULL;
static uint8_t s_enc_stable_ab = 0;
static uint8_t s_enc_cand_ab = 0;
static uint8_t s_enc_cand_cnt = 0;
static uint8_t s_enc_rest_ab = 0;
static int8_t s_enc_accum = 0;
static int64_t s_enc_last_edge_us = 0;

static void enc_poll_timer_cb(void *arg)
{
    (void)arg;
    uint8_t ab = (uint8_t)((gpio_get_level(CS_PIN_ENCODER_A) << 1) |
                           gpio_get_level(CS_PIN_ENCODER_B));
    int64_t now_us = esp_timer_get_time();

    if (ab == s_enc_stable_ab) {
        s_enc_cand_ab = ab;
        s_enc_cand_cnt = 0;
        if (s_enc_accum != 0 && (now_us - s_enc_last_edge_us) >= 120000LL &&
            (ab == 0U || ab == 3U)) {
            s_enc_accum = 0;
            s_enc_rest_ab = ab;
        }
        return;
    }

    if (ab != s_enc_cand_ab) {
        s_enc_cand_ab = ab;
        s_enc_cand_cnt = 1;
        return;
    }

    if (++s_enc_cand_cnt < 2U) {
        return;
    }

    s_enc_cand_cnt = 0;
    if ((now_us - s_enc_last_edge_us) >= 120000LL && (ab == 0U || ab == 3U)) {
        if (ab == s_enc_rest_ab || s_enc_accum == 0 ||
            (s_enc_rest_ab != 0U && s_enc_rest_ab != 3U)) {
            s_enc_accum = 0;
            s_enc_rest_ab = ab;
        }
    }

    int8_t step = k_qdec_lut[(s_enc_stable_ab << 2) | ab];
    s_enc_stable_ab = ab;
    if (step == 0) {
        return;
    }

    s_enc_last_edge_us = now_us;
    int8_t accum = (int8_t)(s_enc_accum + step);

    if (ab == s_enc_rest_ab) {
        if (accum == 3) {
            accum = 4;
        } else if (accum == -3) {
            accum = -4;
        }
    }

    while (accum >= 4) {
        accum -= 4;
        if (s_event_queue) {
            cs_input_event_t ev = { .type = CS_INPUT_ENC_CW, .delta = 1 };
            xQueueSend(s_event_queue, &ev, 0);
        }
    }
    while (accum <= -4) {
        accum += 4;
        if (s_event_queue) {
            cs_input_event_t ev = { .type = CS_INPUT_ENC_CCW, .delta = -1 };
            xQueueSend(s_event_queue, &ev, 0);
        }
    }
    s_enc_accum = accum;
}
#endif

#ifdef CONFIG_CS_ENABLE_BUTTON
static void IRAM_ATTR btn_gpio_isr(void *arg)
{
    (void)arg;
    if (s_periph_task) {
        BaseType_t hpw = pdFALSE;
        vTaskNotifyGiveFromISR(s_periph_task, &hpw);
        portYIELD_FROM_ISR(hpw);
    }
}
#endif

static void configure_input_gpio(gpio_num_t pin, gpio_int_type_t intr_type)
{
    // External 10k pull-up + 100nF RC debounce on CleanSlate_S3 PCB (J8)
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << pin),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = intr_type,
    };
    gpio_config(&cfg);
}

static void peripherals_task(void *arg)
{
    (void)arg;
    int btn_stable = 1;
    int btn_last_raw = 1;
    int64_t btn_debounce_ts = 0;
    int64_t btn_press_ts = 0;
    int64_t btn_release_ts = 0;
    bool btn_long_fired = false;
    uint8_t btn_click_pending = 0;
    int64_t last_lux_ms = -1000;

#ifdef CONFIG_CS_ENABLE_BUTTON
    btn_stable = gpio_get_level(CS_PIN_BUTTON);
    btn_last_raw = btn_stable;
#endif

    while (1) {
        const int64_t now_ms = esp_timer_get_time() / 1000;
        uint32_t wait_ms = 200;

#ifdef CONFIG_CS_ENABLE_BUTTON
        int raw = gpio_get_level(CS_PIN_BUTTON);
        if (raw != btn_last_raw) {
            btn_last_raw = raw;
            btn_debounce_ts = now_ms;
            wait_ms = 5;
        } else if ((now_ms - btn_debounce_ts) >= 25 && raw != btn_stable) {
            btn_stable = raw;
            if (btn_stable == 0) {
                btn_press_ts = now_ms;
                btn_long_fired = false;
            } else {
                int32_t held_ms = (int32_t)(now_ms - btn_press_ts);
                if (!btn_long_fired && held_ms >= 25) {
                    uint8_t max_clicks = s_fast_click ? 1 : s_max_clicks;
                    if (max_clicks < 1) {
                        max_clicks = 1;
                    } else if (max_clicks > 3) {
                        max_clicks = 3;
                    }
                    uint8_t next_count = (uint8_t)(btn_click_pending + 1);
                    if (next_count >= max_clicks) {
                        btn_click_pending = 0;
                        cs_input_event_type_t type = (next_count >= 3)
                                                         ? CS_INPUT_BTN_TRIPLE
                                                         : ((next_count == 2) ? CS_INPUT_BTN_DOUBLE : CS_INPUT_BTN_SHORT);
                        cs_input_event_t ev = { .type = type, .delta = held_ms };
                        xQueueSend(s_event_queue, &ev, 0);
                    } else {
                        btn_click_pending = next_count;
                        btn_release_ts = now_ms;
                    }
                }
            }
        } else if (raw != btn_stable) {
            wait_ms = 5;
        }

        if (btn_stable == 0 && !btn_long_fired) {
            if ((now_ms - btn_press_ts) >= 900) {
                btn_long_fired = true;
                btn_click_pending = 0;
                cs_input_event_t ev = { .type = CS_INPUT_BTN_LONG, .delta = (int32_t)(now_ms - btn_press_ts) };
                xQueueSend(s_event_queue, &ev, 0);
            } else if (wait_ms > 20) {
                wait_ms = 20;
            }
        }
        if (btn_click_pending > 0 && btn_stable == 1) {
            if ((now_ms - btn_release_ts) >= 350) {
                uint8_t count = btn_click_pending;
                btn_click_pending = 0;
                cs_input_event_type_t type = (count >= 2) ? CS_INPUT_BTN_DOUBLE : CS_INPUT_BTN_SHORT;
                cs_input_event_t ev = { .type = type, .delta = count };
                xQueueSend(s_event_queue, &ev, 0);
            } else if (wait_ms > 20) {
                wait_ms = 20;
            }
        }
#endif

#ifdef CONFIG_CS_ENABLE_LIGHT_SENSOR
        if (s_bh1750_dev && (now_ms - last_lux_ms) >= 200) {
            last_lux_ms = now_ms;
            int scaled = 0;
            if (bh1750_read_scaled_4095(&scaled) == ESP_OK) {
                if (s_ambient_ema < 0) {
                    s_ambient_ema = scaled;
                } else {
                    s_ambient_ema = (s_ambient_ema * 7 + scaled) / 8;
                }
            }
        }
#endif

        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
    }
}

esp_err_t peripherals_init(QueueHandle_t *out_event_queue)
{
    s_event_queue = xQueueCreate(32, sizeof(cs_input_event_t));
    ESP_RETURN_ON_FALSE(s_event_queue != NULL, ESP_ERR_NO_MEM, TAG, "event queue alloc failed");

#ifdef CONFIG_CS_ENABLE_BUTTON
    esp_err_t isr_err = gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
    if (isr_err != ESP_OK && isr_err != ESP_ERR_INVALID_STATE) {
        return isr_err;
    }
    configure_input_gpio(CS_PIN_BUTTON, GPIO_INTR_ANYEDGE);
#endif

#ifdef CONFIG_CS_ENABLE_ENCODER
    configure_input_gpio(CS_PIN_ENCODER_A, GPIO_INTR_DISABLE);
    configure_input_gpio(CS_PIN_ENCODER_B, GPIO_INTR_DISABLE);
    s_enc_stable_ab = (uint8_t)((gpio_get_level(CS_PIN_ENCODER_A) << 1) |
                                gpio_get_level(CS_PIN_ENCODER_B));
    s_enc_cand_ab = s_enc_stable_ab;
    s_enc_cand_cnt = 0;
    s_enc_rest_ab = s_enc_stable_ab;
    s_enc_accum = 0;
    s_enc_last_edge_us = esp_timer_get_time();
    const esp_timer_create_args_t enc_timer_args = {
        .callback = enc_poll_timer_cb,
        .name = "enc_poll",
        .dispatch_method = ESP_TIMER_TASK,
        .skip_unhandled_events = true,
    };
    ESP_RETURN_ON_ERROR(esp_timer_create(&enc_timer_args, &s_enc_timer),
                        TAG, "encoder poll timer create failed");
    ESP_RETURN_ON_ERROR(esp_timer_start_periodic(s_enc_timer, 1000),
                        TAG, "encoder poll timer start failed");
    ESP_LOGI(TAG, "Rotary encoder 1kHz debounced polling enabled on GPIO %d / %d",
             CS_PIN_ENCODER_A, CS_PIN_ENCODER_B);
#endif

#ifdef CONFIG_CS_ENABLE_LIGHT_SENSOR
    (void)bh1750_init(); // Optional Qwiic sensor; gracefully degrades if unplugged
#endif

    BaseType_t ok = xTaskCreate(peripherals_task, "periph_task", 3072, NULL, 7, &s_periph_task);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "task create failed");

#ifdef CONFIG_CS_ENABLE_BUTTON
    ESP_RETURN_ON_ERROR(gpio_isr_handler_add(CS_PIN_BUTTON, btn_gpio_isr, NULL),
                        TAG, "button ISR add failed");
    ESP_LOGI(TAG, "Button GPIO interrupt enabled on GPIO %d", CS_PIN_BUTTON);
#endif

    if (out_event_queue) {
        *out_event_queue = s_event_queue;
    }
    return ESP_OK;
}

int peripherals_get_ambient_raw(void)
{
    return s_ambient_ema;
}

void peripherals_set_fast_click(bool fast)
{
    s_fast_click = fast;
}

void peripherals_set_max_clicks(uint8_t max_clicks)
{
    if (max_clicks < 1) {
        max_clicks = 1;
    } else if (max_clicks > 3) {
        max_clicks = 3;
    }
    s_max_clicks = max_clicks;
}

uint8_t peripherals_ambient_to_brightness_range(int raw_adc, uint8_t min_b, uint8_t max_b)
{
    int lo = (min_b < 1U) ? 1 : (int)min_b;
    int hi = ((int)max_b < lo) ? lo : (int)max_b;
    if (raw_adc < 0) {
        int def_b = CONFIG_CS_HUB75_DEFAULT_BRIGHTNESS;
        if (def_b < lo) def_b = lo;
        if (def_b > hi) def_b = hi;
        return (uint8_t)def_b;
    }
    if (raw_adc > 4095) {
        raw_adc = 4095;
    }
    float t = (float)raw_adc / 4095.0f;
    int b = lo + (int)(t * (float)(hi - lo) + 0.5f);
    if (b < lo) b = lo;
    if (b > hi) b = hi;
    return (uint8_t)b;
}

uint8_t peripherals_ambient_to_brightness(int raw_adc)
{
    return peripherals_ambient_to_brightness_range(
        raw_adc,
        (uint8_t)CONFIG_CS_HUB75_MIN_BRIGHTNESS,
        (uint8_t)CONFIG_CS_HUB75_MAX_BRIGHTNESS);
}
