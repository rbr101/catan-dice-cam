#pragma once

// Standard AI-Thinker ESP32-CAM pinout (works for both the OV2640 and
// OV3660 sensor variants - the esp32-camera driver auto-detects which
// sensor is fitted over I2C during esp_camera_init()).
#define PWDN_GPIO_NUM 32
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM 0
#define SIOD_GPIO_NUM 26
#define SIOC_GPIO_NUM 27

#define Y9_GPIO_NUM 35
#define Y8_GPIO_NUM 34
#define Y7_GPIO_NUM 39
#define Y6_GPIO_NUM 36
#define Y5_GPIO_NUM 21
#define Y4_GPIO_NUM 19
#define Y3_GPIO_NUM 18
#define Y2_GPIO_NUM 5

#define VSYNC_GPIO_NUM 25
#define HREF_GPIO_NUM 23
#define PCLK_GPIO_NUM 22

// Onboard white flash LED, standard on AI-Thinker boards. Shared with the
// (unused, since we're not touching the SD card) SD_D1 pin.
#define FLASH_LED_GPIO_NUM 4
