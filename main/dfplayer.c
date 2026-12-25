#include "dfplayer.h"

#include <stdio.h>
#include <string.h>
#include "sdkconfig.h"
#include "board_pins.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_NO_SIMD
#include "minimp3.h"

/**
 * Stereo Class-D I2S + LittleFS MP3 Audio Player (CleanSlate_S3 PCB)
 *
 * Implements the existing dfplayer_* interface so main.c / web_portal.c work
 * seamlessly without DFPlayer Mini hardware:
 *   - Hardware: Dual MAX98357AETE+T (U5 Left, U6 Right) on Philips stereo I2S
 *   - Shutdown: CS_PIN_AMP_SD_EN HIGH only during active playback, LOW when idle
 *   - Storage:  LittleFS partition "audio" mounted at "/audio"
 *               Files mapped as /audio/<FF>/<TTT>.mp3 (e.g. /audio/01/001.mp3)
 */

static const char *TAG = "audio_i2s";

#define AUDIO_MOUNT_POINT       "/audio"
#define AUDIO_PARTITION_LABEL   "audio"
#define AUDIO_DEFAULT_RATE_HZ   44100U
#define MP3_INBUF_SIZE          (4096U)
#define MP3_MAX_PCM_SAMPLES     (MINIMP3_MAX_SAMPLES_PER_FRAME)

typedef enum {
    AUDIO_CMD_PLAY = 1,
    AUDIO_CMD_STOP,
} audio_cmd_type_t;

typedef struct {
    audio_cmd_type_t type;
    char path[64];
} audio_cmd_t;

static bool s_ready = false;
static bool s_fs_mounted = false;
static i2s_chan_handle_t s_tx_chan = NULL;
static uint32_t s_cur_sample_rate = AUDIO_DEFAULT_RATE_HZ;
static QueueHandle_t s_cmd_queue = NULL;
static TaskHandle_t s_audio_task = NULL;
static volatile uint8_t s_volume = CONFIG_CS_DFPLAYER_DEFAULT_VOLUME;
static volatile bool s_stop_requested = false;
static volatile bool s_track_finished = false;

/* Perceptual volume table (0..30 -> Q15 gain 0..32768) */
static const uint16_t k_vol_q15[31] = {
        0,   116,   152,   199,   261,   342,   448,   587,   769,  1008,
     1321,  1731,  2268,  2972,  3895,  5104,  6688,  8764, 11484, 15048,
    19718, 22400, 24800, 26800, 28500, 29800, 30800, 31600, 32100, 32500,
    32768
};

static void amp_set_enabled(bool enable)
{
    gpio_set_level(CS_PIN_AMP_SD_EN, enable ? 1 : 0);
}

static esp_err_t i2s_set_sample_rate(uint32_t sample_rate_hz)
{
    if (!s_tx_chan || sample_rate_hz == 0 || sample_rate_hz == s_cur_sample_rate) {
        return ESP_OK;
    }
    i2s_std_clk_config_t clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate_hz);
    esp_err_t err = i2s_channel_disable(s_tx_chan);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    err = i2s_channel_reconfig_std_clock(s_tx_chan, &clk_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "i2s reconfig clock %" PRIu32 " Hz failed: %s",
                 sample_rate_hz, esp_err_to_name(err));
        return err;
    }
    s_cur_sample_rate = sample_rate_hz;
    return ESP_OK;
}

static size_t skip_id3v2_header(FILE *fp)
{
    uint8_t hdr[10];
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        fseek(fp, 0, SEEK_SET);
        return 0;
    }
    if (hdr[0] == 'I' && hdr[1] == 'D' && hdr[2] == '3') {
        size_t tag_size = ((size_t)(hdr[6] & 0x7F) << 21) |
                          ((size_t)(hdr[7] & 0x7F) << 14) |
                          ((size_t)(hdr[8] & 0x7F) << 7) |
                          ((size_t)(hdr[9] & 0x7F));
        size_t total = 10U + tag_size;
        if (hdr[5] & 0x10) {
            total += 10U; // ID3v2 footer
        }
        fseek(fp, (long)total, SEEK_SET);
        return total;
    }
    fseek(fp, 0, SEEK_SET);
    return 0;
}

static void play_mp3_file(const char *path,
                          mp3dec_t *dec,
                          uint8_t *inbuf,
                          int16_t *pcm_buf,
                          int16_t *stereo_buf)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        ESP_LOGW(TAG, "Audio clip not found: %s", path);
        s_track_finished = true;
        return;
    }

    skip_id3v2_header(fp);
    mp3dec_init(dec);

    bool i2s_running = false;
    size_t buffered = 0;
    bool eof = false;
    bool completed_naturally = true;

    while (!s_stop_requested) {
        if (!eof && buffered < MP3_INBUF_SIZE / 2U) {
            size_t space = MP3_INBUF_SIZE - buffered;
            size_t got = fread(inbuf + buffered, 1, space, fp);
            if (got == 0) {
                eof = true;
            } else {
                buffered += got;
            }
        }

        if (buffered == 0) {
            break;
        }

        mp3dec_frame_info_t info;
        memset(&info, 0, sizeof(info));
        int samples = mp3dec_decode_frame(dec, inbuf, (int)buffered, pcm_buf, &info);

        if (info.frame_bytes > 0) {
            size_t consumed = (size_t)info.frame_bytes;
            if (consumed >= buffered) {
                buffered = 0;
            } else {
                memmove(inbuf, inbuf + consumed, buffered - consumed);
                buffered -= consumed;
            }
        } else {
            if (eof) {
                break;
            }
            // Discard unrecognized bytes to resync
            buffered = 0;
            continue;
        }

        if (samples <= 0) {
            continue;
        }

        if (!i2s_running) {
            if (info.hz > 0 && (uint32_t)info.hz != s_cur_sample_rate) {
                i2s_set_sample_rate((uint32_t)info.hz);
            }
            if (i2s_channel_enable(s_tx_chan) == ESP_OK) {
                i2s_running = true;
                amp_set_enabled(true);
                vTaskDelay(pdMS_TO_TICKS(15)); // MAX98357A wake-up settle
            } else {
                ESP_LOGW(TAG, "i2s_channel_enable failed");
                completed_naturally = false;
                break;
            }
        }

        uint8_t vol_idx = s_volume;
        if (vol_idx > 30U) vol_idx = 30U;
        const int32_t gain_q15 = (int32_t)k_vol_q15[vol_idx];

        size_t out_samples = 0;
        if (info.channels == 1) {
            for (int i = 0; i < samples; i++) {
                int16_t s = (int16_t)(((int32_t)pcm_buf[i] * gain_q15) >> 15);
                stereo_buf[i * 2 + 0] = s;
                stereo_buf[i * 2 + 1] = s;
            }
            out_samples = (size_t)samples * 2U;
        } else {
            size_t total = (size_t)samples * 2U;
            for (size_t i = 0; i < total; i++) {
                stereo_buf[i] = (int16_t)(((int32_t)pcm_buf[i] * gain_q15) >> 15);
            }
            out_samples = total;
        }

        size_t bytes_written = 0;
        esp_err_t werr = i2s_channel_write(s_tx_chan, stereo_buf,
                                           out_samples * sizeof(int16_t),
                                           &bytes_written, pdMS_TO_TICKS(500));
        if (werr != ESP_OK) {
            ESP_LOGW(TAG, "i2s write err: %s", esp_err_to_name(werr));
            completed_naturally = false;
            break;
        }

        if (uxQueueMessagesWaiting(s_cmd_queue) > 0) {
            completed_naturally = false;
            break;
        }
    }

    if (s_stop_requested) {
        completed_naturally = false;
    }

    fclose(fp);

    if (i2s_running) {
        // Flush a brief silence tail before shutting down amps to prevent pop
        memset(stereo_buf, 0, 512 * sizeof(int16_t));
        size_t bw = 0;
        (void)i2s_channel_write(s_tx_chan, stereo_buf, 512 * sizeof(int16_t), &bw, pdMS_TO_TICKS(100));
        amp_set_enabled(false);
        vTaskDelay(pdMS_TO_TICKS(5));
        (void)i2s_channel_disable(s_tx_chan);
    }

    if (completed_naturally) {
        s_track_finished = true;
    }
}

static void audio_task(void *arg)
{
    (void)arg;
    mp3dec_t *dec = heap_caps_malloc(sizeof(mp3dec_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!dec) dec = malloc(sizeof(mp3dec_t));
    uint8_t *inbuf = heap_caps_malloc(MP3_INBUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!inbuf) inbuf = malloc(MP3_INBUF_SIZE);
    int16_t *pcm_buf = heap_caps_malloc(MP3_MAX_PCM_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pcm_buf) pcm_buf = malloc(MP3_MAX_PCM_SAMPLES * sizeof(int16_t));
    int16_t *stereo_buf = heap_caps_malloc(MP3_MAX_PCM_SAMPLES * 2U * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!stereo_buf) stereo_buf = malloc(MP3_MAX_PCM_SAMPLES * 2U * sizeof(int16_t));

    if (!dec || !inbuf || !pcm_buf || !stereo_buf) {
        ESP_LOGE(TAG, "Audio decoder buffer alloc failed");
        vTaskDelete(NULL);
        return;
    }

    audio_cmd_t cmd;
    while (1) {
        if (xQueueReceive(s_cmd_queue, &cmd, portMAX_DELAY) == pdTRUE) {
            if (cmd.type == AUDIO_CMD_PLAY) {
                s_stop_requested = false;
                play_mp3_file(cmd.path, dec, inbuf, pcm_buf, stereo_buf);
            } else if (cmd.type == AUDIO_CMD_STOP) {
                s_stop_requested = false;
                amp_set_enabled(false);
            }
        }
    }
}

esp_err_t dfplayer_init(void)
{
#ifdef CONFIG_CS_ENABLE_DFPLAYER
    if (s_ready) {
        return ESP_OK;
    }

    // 1. Configure AMP_SD_EN (default LOW = hardware shutdown / zero hiss)
    gpio_config_t amp_cfg = {
        .pin_bit_mask = (1ULL << CS_PIN_AMP_SD_EN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&amp_cfg), TAG, "AMP_SD_EN gpio_config failed");
    amp_set_enabled(false);

    // 2. Mount LittleFS "audio" partition
    const esp_vfs_littlefs_conf_t lfs_cfg = {
        .base_path = AUDIO_MOUNT_POINT,
        .partition_label = AUDIO_PARTITION_LABEL,
        .format_if_mount_failed = true,
        .dont_mount = false,
    };
    esp_err_t fs_err = esp_vfs_littlefs_register(&lfs_cfg);
    if (fs_err == ESP_OK) {
        s_fs_mounted = true;
        size_t total = 0, used = 0;
        if (esp_littlefs_info(AUDIO_PARTITION_LABEL, &total, &used) == ESP_OK) {
            ESP_LOGI(TAG, "LittleFS '%s' mounted at %s (%u / %u KB used)",
                     AUDIO_PARTITION_LABEL, AUDIO_MOUNT_POINT,
                     (unsigned)(used / 1024U), (unsigned)(total / 1024U));
        }
    } else {
        ESP_LOGW(TAG, "LittleFS '%s' mount failed (%s) — audio playback will be silent",
                 AUDIO_PARTITION_LABEL, esp_err_to_name(fs_err));
    }

    // 3. Configure Stereo Philips I2S TX on I2S_NUM_0
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx_chan, NULL), TAG, "i2s_new_channel failed");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_DEFAULT_RATE_HZ),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = CS_PIN_I2S_BCLK,
            .ws = CS_PIN_I2S_LRCLK,
            .dout = CS_PIN_I2S_DOUT,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx_chan, &std_cfg), TAG, "i2s_channel_init_std_mode failed");

    s_cmd_queue = xQueueCreate(4, sizeof(audio_cmd_t));
    ESP_RETURN_ON_FALSE(s_cmd_queue != NULL, ESP_ERR_NO_MEM, TAG, "audio cmd queue alloc failed");

    BaseType_t ok = xTaskCreate(audio_task, "audio_task", 8192, NULL, 6, &s_audio_task);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "audio task create failed");

    s_ready = true;
    ESP_LOGI(TAG, "Stereo I2S MP3 audio ready (BCLK=%d, LRCLK=%d, DOUT=%d, SD_EN=%d)",
             CS_PIN_I2S_BCLK, CS_PIN_I2S_LRCLK, CS_PIN_I2S_DOUT, CS_PIN_AMP_SD_EN);
#else
    ESP_LOGI(TAG, "Audio disabled via Kconfig");
#endif
    return ESP_OK;
}

esp_err_t dfplayer_set_volume(uint8_t volume)
{
    if (volume > 30U) {
        volume = 30U;
    }
    s_volume = volume;
    return ESP_OK;
}

esp_err_t dfplayer_set_eq(uint8_t eq)
{
    (void)eq;
    return ESP_OK;
}

static esp_err_t enqueue_play_path(const char *path)
{
    if (!s_ready || !s_fs_mounted || !s_cmd_queue) {
        return ESP_ERR_INVALID_STATE;
    }
    s_stop_requested = true;
    s_track_finished = false;
    xQueueReset(s_cmd_queue);

    audio_cmd_t cmd = { .type = AUDIO_CMD_PLAY };
    snprintf(cmd.path, sizeof(cmd.path), "%s", path);
    return (xQueueSend(s_cmd_queue, &cmd, pdMS_TO_TICKS(50)) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t dfplayer_play_track(uint16_t track)
{
    if (track == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    char path[64];
    snprintf(path, sizeof(path), AUDIO_MOUNT_POINT "/%04u.mp3", (unsigned)track);
    FILE *probe = fopen(path, "rb");
    if (probe) {
        fclose(probe);
        return enqueue_play_path(path);
    }
    snprintf(path, sizeof(path), AUDIO_MOUNT_POINT "/01/%03u.mp3", (unsigned)track);
    return enqueue_play_path(path);
}

esp_err_t dfplayer_play_folder_track(uint8_t folder, uint8_t track)
{
    if (folder == 0 || track == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    char path[64];
    snprintf(path, sizeof(path), AUDIO_MOUNT_POINT "/%02u/%03u.mp3",
             (unsigned)folder, (unsigned)track);
    return enqueue_play_path(path);
}

esp_err_t dfplayer_stop(void)
{
    if (!s_ready || !s_cmd_queue) {
        return ESP_ERR_INVALID_STATE;
    }
    s_stop_requested = true;
    s_track_finished = false;
    xQueueReset(s_cmd_queue);
    audio_cmd_t cmd = { .type = AUDIO_CMD_STOP };
    (void)xQueueSend(s_cmd_queue, &cmd, 0);
    return ESP_OK;
}

void dfplayer_flush_rx(void)
{
    s_track_finished = false;
}

bool dfplayer_poll_track_finished(void)
{
    if (s_track_finished) {
        s_track_finished = false;
        return true;
    }
    return false;
}
