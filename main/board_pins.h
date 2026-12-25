#pragma once

#include "driver/gpio.h"

/**
 * Hardware Pinout — Clean Slate S3 / S31 Custom PCB (64x32 HUB75 Display)
 *
 * Dual-footprint MCU (U1):
 *   - Rev 1 Build:    ESP32-S3-WROOM-1-N16R8  (16 MB QSPI Flash, 8 MB Octal PSRAM)
 *   - Upgrade Build:  ESP32-S31-WROOM-1-N16R16V (16 MB Flash, 16 MB Octal PSRAM)
 *
 * HARDWARE NOTES:
 *   - HUB75 signals are level-shifted via dual SN74AHCT245PWR (U3/U4) + 33 ohm
 *     series arrays (RN1-RN4). R14 (10k pull-up on OE) blanks panel during reset.
 *   - Stereo audio uses dual MAX98357AETE+T I2S Class-D amps (U5 Left, U6 Right)
 *     controlled by a single AMP_SD_EN pin (HIGH = active stereo, LOW = shutdown).
 *   - Ambient light sensor (BH1750) connects via Qwiic I2C header J9 (4.7k pull-ups).
 *   - Rotary encoder + switch (J8) have external 10k pull-ups + 100nF RC debounce.
 *   - Flashing & console logs use Native USB-Serial/JTAG (UART0 RXD0/TXD0 are NC).
 */

// ---------------------------------------------------------------------------
// 64x32 HUB75 RGB LED Matrix (1/16 scan)
// ---------------------------------------------------------------------------
#define CS_HUB75_WIDTH          64
#define CS_HUB75_HEIGHT         32
#define CS_HUB75_SCAN_ROWS      16

#if CONFIG_IDF_TARGET_ESP32S31

// HUB75 RGB + Address + Control (ESP32-S31-WROOM-1)
#define CS_PIN_HUB75_R1         GPIO_NUM_2
#define CS_PIN_HUB75_G1         GPIO_NUM_3
#define CS_PIN_HUB75_B1         GPIO_NUM_4
#define CS_PIN_HUB75_R2         GPIO_NUM_5
#define CS_PIN_HUB75_G2         GPIO_NUM_0
#define CS_PIN_HUB75_B2         GPIO_NUM_1

#define CS_PIN_HUB75_A          GPIO_NUM_6
#define CS_PIN_HUB75_B          GPIO_NUM_7
#define CS_PIN_HUB75_C          GPIO_NUM_35
#define CS_PIN_HUB75_D          GPIO_NUM_22
#define CS_PIN_HUB75_E          GPIO_NUM_23  // R15 DNP for 64x32; bridge for 64x64

#define CS_PIN_HUB75_CLK        GPIO_NUM_24
#define CS_PIN_HUB75_LAT        GPIO_NUM_25
#define CS_PIN_HUB75_OE         GPIO_NUM_36  // R14 10k pull-up blanks panel at boot

// Stereo Class-D I2S Audio (2x MAX98357AETE+T)
#define CS_PIN_AMP_SD_EN        GPIO_NUM_46  // HIGH = stereo active, LOW = shutdown
#define CS_PIN_I2S_BCLK         GPIO_NUM_47
#define CS_PIN_I2S_LRCLK        GPIO_NUM_54
#define CS_PIN_I2S_DOUT         GPIO_NUM_55

// Qwiic I2C Header J9 (BH1750 Ambient Light Sensor)
#define CS_PIN_I2C_SCL          GPIO_NUM_56
#define CS_PIN_I2C_SDA          GPIO_NUM_57

// Rotary Encoder & Push Switch J8 (10k pull-up + 100nF RC debounce)
#define CS_PIN_BUTTON           GPIO_NUM_38
#define CS_PIN_ENCODER_A        GPIO_NUM_39
#define CS_PIN_ENCODER_B        GPIO_NUM_40

#elif CONFIG_IDF_TARGET_ESP32S3

// HUB75 RGB + Address + Control (ESP32-S3-WROOM-1-N16R8)
#define CS_PIN_HUB75_R1         GPIO_NUM_4
#define CS_PIN_HUB75_G1         GPIO_NUM_5
#define CS_PIN_HUB75_B1         GPIO_NUM_6
#define CS_PIN_HUB75_R2         GPIO_NUM_7
#define CS_PIN_HUB75_G2         GPIO_NUM_15
#define CS_PIN_HUB75_B2         GPIO_NUM_16

#define CS_PIN_HUB75_A          GPIO_NUM_17
#define CS_PIN_HUB75_B          GPIO_NUM_18
#define CS_PIN_HUB75_C          GPIO_NUM_8
#define CS_PIN_HUB75_D          GPIO_NUM_9
#define CS_PIN_HUB75_E          GPIO_NUM_10  // R15 DNP for 64x32; bridge for 64x64

#define CS_PIN_HUB75_CLK        GPIO_NUM_11
#define CS_PIN_HUB75_LAT        GPIO_NUM_12
#define CS_PIN_HUB75_OE         GPIO_NUM_13  // R14 10k pull-up blanks panel at boot

// Stereo Class-D I2S Audio (2x MAX98357AETE+T)
#define CS_PIN_AMP_SD_EN        GPIO_NUM_39  // HIGH = stereo active, LOW = shutdown
#define CS_PIN_I2S_BCLK         GPIO_NUM_40
#define CS_PIN_I2S_LRCLK        GPIO_NUM_41
#define CS_PIN_I2S_DOUT         GPIO_NUM_42

// Qwiic I2C Header J9 (BH1750 Ambient Light Sensor)
#define CS_PIN_I2C_SCL          GPIO_NUM_2
#define CS_PIN_I2C_SDA          GPIO_NUM_1

// Rotary Encoder & Push Switch J8 (10k pull-up + 100nF RC debounce)
#define CS_PIN_BUTTON           GPIO_NUM_21
#define CS_PIN_ENCODER_A        GPIO_NUM_47
#define CS_PIN_ENCODER_B        GPIO_NUM_48

#else
#error "Unsupported IDF target for CleanSlate_S3 PCB (expected esp32s3 or esp32s31)"
#endif
