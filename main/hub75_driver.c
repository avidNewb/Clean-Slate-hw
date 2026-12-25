#include "hub75_driver.h"

#include <inttypes.h>
#include <math.h>
#include <string.h>
#include "sdkconfig.h"
#include "board_pins.h"
#include "gfx_font.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/gpio.h"

#if CONFIG_IDF_TARGET_ESP32S31
#include "driver/parlio_tx.h"
#elif CONFIG_IDF_TARGET_ESP32S3
#include "esp_clk_tree.h"
#include "esp_rom_gpio.h"
#include "esp_private/gdma.h"
#include "esp_private/gdma_link.h"
#include "esp_private/periph_ctrl.h"
#include "hal/lcd_hal.h"
#include "hal/lcd_ll.h"
#include "hal/lcd_periph.h"
#include "hal/lcd_types.h"
#include "soc/soc_caps.h"
#else
#error "hub75_driver.c supports ESP32-S31 (PARLIO TX) and ESP32-S3 (LCD_CAM I80)"
#endif

static const char *TAG = "hub75";

// ---------------------------------------------------------------------------
// 16-bit DMA word bit assignments (bits 0..12 active, bits 13..15 unused)
// ---------------------------------------------------------------------------
#define BIT_R1   (1U << 0)
#define BIT_G1   (1U << 1)
#define BIT_B1   (1U << 2)
#define BIT_R2   (1U << 3)
#define BIT_G2   (1U << 4)
#define BIT_B2   (1U << 5)
#define BIT_A    (1U << 6)
#define BIT_B    (1U << 7)
#define BIT_C    (1U << 8)
#define BIT_D    (1U << 9)
#define BIT_E    (1U << 10)
#define BIT_LAT  (1U << 11)
#define BIT_OE   (1U << 12) // Active LOW: 0 = LEDs on, 1 = blanked

// 8-bit pipelined BCM timing per row (LSB weight = 2 clocks: 2..256 = 510 display clocks):
// Each step displays the previously latched bit-plane while shifting the next bit-plane
// (61 active-capable shift slots + 3 blanked pre-latch clocks, with LAT on col 63 only)
// plus 1 blanked post-latch settle clock and any remaining hold clocks for bits 5..7.
// Total per row = 8 * (1 + 64) + (3 + 67 + 195) = 785 words (16 rows = 12560 words = 25120 bytes).
#define BCM_BIT_DEPTH          8
#define SETTLE_WORDS           1U
#define SHIFT_ACTIVE_SLOTS     (CS_HUB75_WIDTH - 3U) // 61
#define TOTAL_HOLD_WORDS       (3U + 67U + 195U)     // 265
#define WORDS_PER_ROW          ((BCM_BIT_DEPTH * (SETTLE_WORDS + CS_HUB75_WIDTH)) + TOTAL_HOLD_WORDS)
#define FRAME_TOTAL_WORDS      (CS_HUB75_SCAN_ROWS * WORDS_PER_ROW)
#define FRAME_TOTAL_BYTES      (FRAME_TOTAL_WORDS * sizeof(uint16_t))

static const gpio_num_t s_data_gpios[13] = {
    CS_PIN_HUB75_R1,
    CS_PIN_HUB75_G1,
    CS_PIN_HUB75_B1,
    CS_PIN_HUB75_R2,
    CS_PIN_HUB75_G2,
    CS_PIN_HUB75_B2,
    CS_PIN_HUB75_A,
    CS_PIN_HUB75_B,
    CS_PIN_HUB75_C,
    CS_PIN_HUB75_D,
    CS_PIN_HUB75_E,
    CS_PIN_HUB75_LAT,
    CS_PIN_HUB75_OE,
};

// CIE-like gamma 1.5 LUT (0..255 -> 0..255)
static uint8_t s_gamma_lut[256];

static uint16_t *s_dma_buf[2] = {NULL, NULL};
static int s_front_idx = 0;

#if CONFIG_IDF_TARGET_ESP32S31
static parlio_tx_unit_handle_t s_parlio_tx = NULL;
static volatile uint32_t s_buf_switch_count = 0;
#elif CONFIG_IDF_TARGET_ESP32S3
#define LCD_BUS_ID             0
#define LCD_DMA_MAX_NODE_BYTES 4092U
static lcd_hal_context_t s_lcd_hal;
static gdma_channel_handle_t s_dma_chan = NULL;
static gdma_link_list_handle_t s_dma_link[2] = {NULL, NULL};
static volatile uint32_t s_frame_eof_count = 0;
#endif

static uint8_t s_shadow_fb[CS_HUB75_WIDTH * CS_HUB75_HEIGHT * 3];
static uint8_t s_work_fb[CS_HUB75_WIDTH * CS_HUB75_HEIGHT * 3];
static uint8_t s_brightness = CONFIG_CS_HUB75_DEFAULT_BRIGHTNESS;
static hub75_status_indicator_t s_status_indicator = HUB75_STATUS_NONE;
static SemaphoreHandle_t s_lock = NULL;
static bool s_initialized = false;

static void init_gamma_lut(void)
{
    for (int i = 0; i < 256; i++) {
        float norm = (float)i / 255.0f;
        float corrected = powf(norm, 1.5f);
        int val = (int)(corrected * 255.0f + 0.5f);
        if (i > 0 && val == 0) {
            val = 1;
        }
        s_gamma_lut[i] = (uint8_t)(val > 255 ? 255 : val);
    }
}

static inline void dma_write_word(uint16_t *buf, size_t word_idx, uint16_t val)
{
    buf[word_idx] = val;
}

static uint16_t row_addr_bits(int row)
{
    uint16_t bits = 0;
    if (row & 0x01) bits |= BIT_A;
    if (row & 0x02) bits |= BIT_B;
    if (row & 0x04) bits |= BIT_C;
    if (row & 0x08) bits |= BIT_D;
    if (row & 0x10) bits |= BIT_E;
    return bits;
}

static void apply_status_dot(uint8_t *fb)
{
    uint8_t r = 0, g = 0, b = 0;
    switch (s_status_indicator) {
        case HUB75_STATUS_CONNECTING: r = 0;   g = 80;  b = 255; break;
        case HUB75_STATUS_RETRYING:   r = 255; g = 140; b = 0;   break;
        case HUB75_STATUS_ERROR:      r = 255; g = 0;   b = 0;   break;
        case HUB75_STATUS_NONE:
        default:
            return;
    }
    gfx_fill_rect(fb, CS_HUB75_WIDTH, CS_HUB75_HEIGHT,
                  CS_HUB75_WIDTH - 2, CS_HUB75_HEIGHT - 2, 2, 2, r, g, b);
}

static void build_dma_buffer(uint16_t *dma_buf, const uint8_t *rgb888, uint8_t brightness)
{
    static const uint16_t k_bcm_weights[BCM_BIT_DEPTH] = { 2, 4, 8, 16, 32, 64, 128, 256 };
    static const uint16_t k_bcm_hold_words[BCM_BIT_DEPTH] = { 0, 0, 0, 0, 0, 3, 67, 195 };
    const int total_steps = CS_HUB75_SCAN_ROWS * BCM_BIT_DEPTH;

    memcpy(s_work_fb, rgb888, sizeof(s_work_fb));
    apply_status_dot(s_work_fb);

    for (size_t i = 0; i < sizeof(s_work_fb); i++) {
        s_work_fb[i] = s_gamma_lut[s_work_fb[i]];
    }

    size_t idx = 0;

    for (int step = 0; step < total_steps; step++) {
        const int row = step / BCM_BIT_DEPTH;
        const int b = step % BCM_BIT_DEPTH;
        const int prev_step = (step + total_steps - 1) % total_steps;
        const int prev_row = prev_step / BCM_BIT_DEPTH;
        const int prev_b = prev_step % BCM_BIT_DEPTH;

        const uint16_t prev_addr = row_addr_bits(prev_row);
        const uint32_t total_ticks = k_bcm_weights[prev_b];
        uint32_t active_ticks = 0;
        if (brightness > 0) {
            active_ticks = (total_ticks * (uint32_t)brightness + 127U) / 255U;
            if (active_ticks > total_ticks) {
                active_ticks = total_ticks;
            }
        }
        const uint32_t hold = k_bcm_hold_words[prev_b];

        // 1. Post-latch settle clock (LAT=0, OE=1): switch row address cleanly while blanked
        dma_write_word(dma_buf, idx++, prev_addr | BIT_OE);

        // 2. Remaining hold clocks for bits 5..7 before overlapping into the next shift phase
        for (uint32_t h = 0; h < hold; h++) {
            const uint16_t oe = (h < active_ticks) ? 0U : BIT_OE;
            dma_write_word(dma_buf, idx++, prev_addr | oe);
        }

        // 3. Shift next bit-plane (row, b) while displaying (prev_row, prev_b) across cols 0..60.
        const uint8_t bit_mask = (uint8_t)(1U << b);
        const uint8_t *upper_row = &s_work_fb[(size_t)row * CS_HUB75_WIDTH * 3];
        const uint8_t *lower_row = &s_work_fb[((size_t)row + CS_HUB75_SCAN_ROWS) * CS_HUB75_WIDTH * 3];

        for (int col = 0; col < CS_HUB75_WIDTH; col++) {
            const size_t px = (size_t)col * 3;
            const uint8_t r1 = upper_row[px + 0];
            const uint8_t g1 = upper_row[px + 1];
            const uint8_t b1 = upper_row[px + 2];
            const uint8_t r2 = lower_row[px + 0];
            const uint8_t g2 = lower_row[px + 1];
            const uint8_t b2 = lower_row[px + 2];

            uint16_t word = prev_addr;
            if (col < (int)SHIFT_ACTIVE_SLOTS) {
                const uint32_t slot = hold + (uint32_t)col;
                if (slot >= active_ticks) {
                    word |= BIT_OE;
                }
            } else {
                word |= BIT_OE;
            }
            if (col == CS_HUB75_WIDTH - 1) {
                word |= BIT_LAT;
            }
            if (r1 & bit_mask) word |= BIT_R1;
            if (g1 & bit_mask) word |= BIT_G1;
            if (b1 & bit_mask) word |= BIT_B1;
            if (r2 & bit_mask) word |= BIT_R2;
            if (g2 & bit_mask) word |= BIT_G2;
            if (b2 & bit_mask) word |= BIT_B2;

            dma_write_word(dma_buf, idx++, word);
        }
    }
}

static void apply_low_emi_drive_cap(void)
{
    for (size_t i = 0; i < sizeof(s_data_gpios) / sizeof(s_data_gpios[0]); i++) {
        gpio_set_drive_capability(s_data_gpios[i], GPIO_DRIVE_CAP_0);
    }
    gpio_set_drive_capability(CS_PIN_HUB75_CLK, GPIO_DRIVE_CAP_0);
}

#if CONFIG_IDF_TARGET_ESP32S31
// ===========================================================================
// ESP32-S31 Backend: PARLIO TX (16-bit parallel + hardware loop transmission)
// ===========================================================================
static bool IRAM_ATTR parlio_buf_switched_cb(parlio_tx_unit_handle_t tx_unit,
                                             const parlio_tx_buffer_switched_event_data_t *edata,
                                             void *user_ctx)
{
    (void)tx_unit;
    (void)edata;
    (void)user_ctx;
    s_buf_switch_count = s_buf_switch_count + 1;
    return false;
}

static void swap_dma_buffers_locked(void)
{
    const int back_idx = 1 - s_front_idx;
    build_dma_buffer(s_dma_buf[back_idx], s_shadow_fb, s_brightness);

    const uint32_t before = s_buf_switch_count;
    const parlio_transmit_config_t tx_cfg = {
        .idle_value = BIT_OE,
        .flags = {
            .loop_transmission = 1,
        },
    };
    esp_err_t err = parlio_tx_unit_transmit(s_parlio_tx, s_dma_buf[back_idx],
                                            FRAME_TOTAL_BYTES * 8U, &tx_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PARLIO transmit swap failed: %s", esp_err_to_name(err));
        return;
    }

    int64_t deadline_us = esp_timer_get_time() + 50000;
    while ((int32_t)(s_buf_switch_count - before) < 1) {
        if (esp_timer_get_time() > deadline_us) {
            break;
        }
        vTaskDelay(1);
    }
    s_front_idx = back_idx;
}

static esp_err_t backend_init(uint32_t pclk_hz)
{
    parlio_tx_unit_config_t cfg = {
        .clk_src = PARLIO_CLK_SRC_DEFAULT,
        .clk_in_gpio_num = GPIO_NUM_NC,
        .input_clk_src_freq_hz = 0,
        .output_clk_freq_hz = pclk_hz,
        .data_width = 16,
        .clk_out_gpio_num = CS_PIN_HUB75_CLK,
        .valid_gpio_num = GPIO_NUM_NC,
        .trans_queue_depth = 4,
        .max_transfer_size = FRAME_TOTAL_BYTES,
        .dma_burst_size = 64,
#ifdef CONFIG_CS_HUB75_CLK_PHASE_INV
        .shift_edge = PARLIO_SHIFT_EDGE_NEG,
#else
        .shift_edge = PARLIO_SHIFT_EDGE_POS,
#endif
        .bit_pack_order = PARLIO_BIT_PACK_ORDER_LSB,
    };

    for (size_t i = 0; i < 16; i++) {
        cfg.data_gpio_nums[i] = (i < 13) ? s_data_gpios[i] : GPIO_NUM_NC;
    }

    ESP_RETURN_ON_ERROR(parlio_new_tx_unit(&cfg, &s_parlio_tx), TAG, "parlio_new_tx_unit failed");
    apply_low_emi_drive_cap();

    const parlio_tx_event_callbacks_t cbs = {
        .on_buffer_switched = parlio_buf_switched_cb,
    };
    ESP_RETURN_ON_ERROR(parlio_tx_unit_register_event_callbacks(s_parlio_tx, &cbs, NULL),
                        TAG, "parlio callback register failed");
    ESP_RETURN_ON_ERROR(parlio_tx_unit_enable(s_parlio_tx), TAG, "parlio_tx_unit_enable failed");

    s_front_idx = 0;
    const parlio_transmit_config_t tx_cfg = {
        .idle_value = BIT_OE,
        .flags = {
            .loop_transmission = 1,
        },
    };
    ESP_RETURN_ON_ERROR(parlio_tx_unit_transmit(s_parlio_tx, s_dma_buf[0],
                                                FRAME_TOTAL_BYTES * 8U, &tx_cfg),
                        TAG, "initial PARLIO loop transmit failed");

    uint32_t refresh_hz = pclk_hz / FRAME_TOTAL_WORDS;
    ESP_LOGI(TAG, "HUB75 PARLIO TX started (ESP32-S31): PCLK=%" PRIu32 " Hz (~%" PRIu32 " Hz refresh)",
             pclk_hz, refresh_hz);
    return ESP_OK;
}

#elif CONFIG_IDF_TARGET_ESP32S3
// ===========================================================================
// ESP32-S3 Backend: LCD_CAM I80 (16-bit continuous circular GDMA)
// ===========================================================================
static bool IRAM_ATTR lcd_gdma_eof_cb(gdma_channel_handle_t dma_chan,
                                      gdma_event_data_t *event_data,
                                      void *user_data)
{
    (void)dma_chan;
    (void)event_data;
    (void)user_data;
    s_frame_eof_count = s_frame_eof_count + 1;
    return false;
}

static void swap_dma_buffers_locked(void)
{
    const int back_idx = 1 - s_front_idx;
    build_dma_buffer(s_dma_buf[back_idx], s_shadow_fb, s_brightness);

    // Ensure back ring loops onto itself once entered
    gdma_link_concat(s_dma_link[back_idx], -1, s_dma_link[back_idx], 0);
    __sync_synchronize();

    // Splice front ring's tail into back ring's head at the frame boundary
    gdma_link_concat(s_dma_link[s_front_idx], -1, s_dma_link[back_idx], 0);

    uint32_t start = s_frame_eof_count;
    int64_t deadline_us = esp_timer_get_time() + 50000;
    while ((int32_t)(s_frame_eof_count - start) < 2) {
        if (esp_timer_get_time() > deadline_us) {
            break;
        }
        vTaskDelay(1);
    }
    s_front_idx = back_idx;
}

static esp_err_t configure_s3_lcd_gpios(void)
{
    for (size_t i = 0; i < sizeof(s_data_gpios) / sizeof(s_data_gpios[0]); i++) {
        gpio_config_t cfg = {
            .pin_bit_mask = (1ULL << s_data_gpios[i]),
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        ESP_RETURN_ON_ERROR(gpio_config(&cfg), TAG, "gpio_config failed for pin %d", s_data_gpios[i]);
        esp_rom_gpio_connect_out_signal(s_data_gpios[i],
                                        soc_lcd_i80_signals[LCD_BUS_ID].data_sigs[i],
                                        false, false);
    }

    gpio_config_t clk_cfg = {
        .pin_bit_mask = (1ULL << CS_PIN_HUB75_CLK),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&clk_cfg), TAG, "gpio_config failed for CLK");

    bool invert_clk = false;
#ifdef CONFIG_CS_HUB75_CLK_PHASE_INV
    invert_clk = true;
#endif
    esp_rom_gpio_connect_out_signal(CS_PIN_HUB75_CLK,
                                    soc_lcd_i80_signals[LCD_BUS_ID].wr_sig,
                                    invert_clk, false);
    apply_low_emi_drive_cap();
    return ESP_OK;
}

static esp_err_t backend_init(uint32_t pclk_hz)
{
    PERIPH_RCC_ACQUIRE_ATOMIC(soc_lcd_i80_signals[LCD_BUS_ID].module, ref_count) {
        if (ref_count == 0) {
            lcd_ll_enable_bus_clock(LCD_BUS_ID, true);
            lcd_ll_reset_register(LCD_BUS_ID);
        }
    }

    lcd_hal_init(&s_lcd_hal, LCD_BUS_ID);

    uint32_t src_clk_hz = 0;
    ESP_RETURN_ON_ERROR(esp_clk_tree_src_get_freq_hz((soc_module_clk_t)LCD_CLK_SRC_PLL160M,
                                                       ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED,
                                                       &src_clk_hz),
                        TAG, "LCD clk tree query failed");

    // Divide 160 MHz PLL by 2 -> 80 MHz LCD module clock, then integer pixel prescale
    const uint32_t group_div = 2U;
    const uint32_t mod_clk_hz = src_clk_hz / group_div;
    uint32_t pclk_div = (mod_clk_hz + pclk_hz / 2U) / pclk_hz;
    if (pclk_div < 2U) pclk_div = 2U;
    if (pclk_div > 64U) pclk_div = 64U;

    lcd_ll_select_clk_src(LCD_BUS_ID, LCD_CLK_SRC_PLL160M);
    lcd_ll_set_group_clock_coeff(LCD_BUS_ID, (int)group_div, 0, 0);
    lcd_ll_enable_clock(s_lcd_hal.dev, true);
    lcd_ll_reset(s_lcd_hal.dev);
    lcd_ll_fifo_reset(s_lcd_hal.dev);

    lcd_ll_enable_rgb_mode(s_lcd_hal.dev, false);
    lcd_ll_enable_color_convert(s_lcd_hal.dev, false);
    lcd_ll_set_dma_read_stride(s_lcd_hal.dev, 16);
    lcd_ll_set_data_wire_width(s_lcd_hal.dev, 16);
    lcd_ll_set_pixel_clock_prescale(s_lcd_hal.dev, pclk_div);
    lcd_ll_set_pixel_clock_edge(s_lcd_hal.dev, false);
    lcd_ll_set_phase_cycles(s_lcd_hal.dev, 0, 0, 1);
    lcd_ll_enable_output_always_on(s_lcd_hal.dev, true); // Continuous circular DMA

    // Allocate GDMA AHB TX channel connected to LCD0
    gdma_channel_alloc_config_t dma_cfg = {};
    ESP_RETURN_ON_ERROR(gdma_new_ahb_channel(&dma_cfg, &s_dma_chan, NULL), TAG, "gdma_new_ahb_channel failed");
    ESP_RETURN_ON_ERROR(gdma_connect(s_dma_chan, GDMA_MAKE_TRIGGER(GDMA_TRIG_PERIPH_LCD, 0)),
                        TAG, "gdma_connect LCD failed");

    gdma_tx_event_callbacks_t cbs = {
        .on_trans_eof = lcd_gdma_eof_cb,
    };
    ESP_RETURN_ON_ERROR(gdma_register_tx_event_callbacks(s_dma_chan, &cbs, NULL),
                        TAG, "gdma_register_tx_event_callbacks failed");

    const uint32_t num_nodes = (uint32_t)((FRAME_TOTAL_BYTES + LCD_DMA_MAX_NODE_BYTES - 1U) / LCD_DMA_MAX_NODE_BYTES);
    const gdma_link_list_config_t link_cfg = {
        .num_items = num_nodes,
        .item_alignment = 4,
    };
    for (int i = 0; i < 2; i++) {
        ESP_RETURN_ON_ERROR(gdma_new_link_list(&link_cfg, &s_dma_link[i]), TAG, "gdma_new_link_list %d failed", i);
        gdma_buffer_mount_config_t mount_cfg = {
            .buffer = s_dma_buf[i],
            .buffer_alignment = 4,
            .length = FRAME_TOTAL_BYTES,
            .flags = {
                .mark_eof = 1,
                .mark_final = GDMA_FINAL_LINK_TO_HEAD,
            },
        };
        ESP_RETURN_ON_ERROR(gdma_link_mount_buffers(s_dma_link[i], 0, &mount_cfg, 1, NULL),
                            TAG, "gdma_link_mount_buffers %d failed", i);
    }

    ESP_RETURN_ON_ERROR(configure_s3_lcd_gpios(), TAG, "HUB75 S3 GPIO config failed");

    s_front_idx = 0;
    ESP_RETURN_ON_ERROR(gdma_start(s_dma_chan, (intptr_t)gdma_link_get_head_addr(s_dma_link[0])),
                        TAG, "gdma_start failed");
    lcd_ll_start(s_lcd_hal.dev);

    uint32_t actual_pclk = mod_clk_hz / pclk_div;
    uint32_t refresh_hz = actual_pclk / FRAME_TOTAL_WORDS;
    ESP_LOGI(TAG, "HUB75 LCD_CAM I80 started (ESP32-S3): PCLK=%" PRIu32 " Hz (~%" PRIu32 " Hz refresh)",
             actual_pclk, refresh_hz);
    return ESP_OK;
}
#endif

esp_err_t hub75_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    init_gamma_lut();
    memset(s_shadow_fb, 0, sizeof(s_shadow_fb));

    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lock != NULL, ESP_ERR_NO_MEM, TAG, "mutex alloc failed");

    ESP_LOGI(TAG, "Allocating double DMA buffers: 2 x %u bytes", (unsigned)FRAME_TOTAL_BYTES);
    for (int i = 0; i < 2; i++) {
        s_dma_buf[i] = heap_caps_aligned_calloc(64, 1, FRAME_TOTAL_BYTES,
                                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT | MALLOC_CAP_DMA);
        ESP_RETURN_ON_FALSE(s_dma_buf[i] != NULL, ESP_ERR_NO_MEM, TAG, "DMA buffer %d alloc failed", i);
    }

    build_dma_buffer(s_dma_buf[0], s_shadow_fb, s_brightness);
    build_dma_buffer(s_dma_buf[1], s_shadow_fb, s_brightness);

    uint32_t pclk_hz = (uint32_t)CONFIG_CS_HUB75_PCLK_MHZ * 1000000U;
    ESP_RETURN_ON_ERROR(backend_init(pclk_hz), TAG, "HUB75 backend init failed");

    s_initialized = true;
    return ESP_OK;
}

esp_err_t hub75_present_rgb888(const uint8_t *rgb888)
{
    ESP_RETURN_ON_FALSE(s_initialized && rgb888, ESP_ERR_INVALID_STATE, TAG, "not ready");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(s_shadow_fb, rgb888, sizeof(s_shadow_fb));
    swap_dma_buffers_locked();
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t hub75_get_frame_rgb888(uint8_t *out_rgb888)
{
    ESP_RETURN_ON_FALSE(out_rgb888 != NULL, ESP_ERR_INVALID_ARG, TAG, "null out");
    if (!s_initialized || !s_lock) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(out_rgb888, s_shadow_fb, sizeof(s_shadow_fb));
    apply_status_dot(out_rgb888);
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t hub75_present_rgb565(const uint16_t *rgb565)
{
    ESP_RETURN_ON_FALSE(s_initialized && rgb565, ESP_ERR_INVALID_STATE, TAG, "not ready");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (size_t i = 0; i < CS_HUB75_WIDTH * CS_HUB75_HEIGHT; i++) {
        uint16_t px = rgb565[i];
        uint8_t r5 = (uint8_t)((px >> 11) & 0x1F);
        uint8_t g6 = (uint8_t)((px >> 5) & 0x3F);
        uint8_t b5 = (uint8_t)(px & 0x1F);
        s_shadow_fb[i * 3 + 0] = (uint8_t)((r5 << 3) | (r5 >> 2));
        s_shadow_fb[i * 3 + 1] = (uint8_t)((g6 << 2) | (g6 >> 4));
        s_shadow_fb[i * 3 + 2] = (uint8_t)((b5 << 3) | (b5 >> 2));
    }
    swap_dma_buffers_locked();
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t hub75_clear(void)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "not ready");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(s_shadow_fb, 0, sizeof(s_shadow_fb));
    swap_dma_buffers_locked();
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t hub75_set_brightness(uint8_t brightness)
{
    if (!s_initialized) {
        s_brightness = brightness;
        return ESP_OK;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_brightness != brightness) {
        s_brightness = brightness;
        swap_dma_buffers_locked();
    }
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

uint8_t hub75_get_brightness(void)
{
    return s_brightness;
}

esp_err_t hub75_set_status_indicator(hub75_status_indicator_t indicator)
{
    if (!s_initialized) {
        s_status_indicator = indicator;
        return ESP_OK;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_status_indicator != indicator) {
        s_status_indicator = indicator;
        swap_dma_buffers_locked();
    }
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t hub75_show_status_screen(const char *line1, const char *line2,
                                   uint8_t r, uint8_t g, uint8_t b)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "not ready");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(s_shadow_fb, 0, sizeof(s_shadow_fb));
    if (line1) {
        gfx_draw_text(s_shadow_fb, CS_HUB75_WIDTH, CS_HUB75_HEIGHT, 2, 6, line1, r, g, b);
    }
    if (line2) {
        gfx_draw_text(s_shadow_fb, CS_HUB75_WIDTH, CS_HUB75_HEIGHT, 2, 18, line2, 180, 180, 180);
    }
    swap_dma_buffers_locked();
    xSemaphoreGive(s_lock);
    return ESP_OK;
}
