#ifndef _BOARD_CONFIG_H_
#define _BOARD_CONFIG_H_

#include <driver/gpio.h>

// SD card via SDMMC 4-bit interface is always enabled on this board.
// CONFIG_SD_CARD_MMC_INTERFACE is not a Kconfig symbol so it never reaches
// sdkconfig.h; define it here unconditionally.
#ifndef CONFIG_SD_CARD_MMC_INTERFACE
#define CONFIG_SD_CARD_MMC_INTERFACE 1
#endif

#ifdef CONFIG_SD_CARD_MMC_INTERFACE
// Define to use 4-bit SDMMC bus width; comment out to use 1-bit bus width
#define CARD_SDMMC_BUS_WIDTH_4BIT

#ifdef CARD_SDMMC_BUS_WIDTH_4BIT
#define CARD_SDMMC_CLK_GPIO GPIO_NUM_38 // CLK pin
#define CARD_SDMMC_CMD_GPIO GPIO_NUM_40 // MOSI pin or DI
#define CARD_SDMMC_D0_GPIO  GPIO_NUM_39 // MISO pin or DO
#define CARD_SDMMC_D1_GPIO  GPIO_NUM_41
#define CARD_SDMMC_D2_GPIO  GPIO_NUM_48
#define CARD_SDMMC_D3_GPIO  GPIO_NUM_47  // CS pin
#else
#define CARD_SDMMC_CLK_GPIO GPIO_NUM_38
#define CARD_SDMMC_CMD_GPIO GPIO_NUM_40
#define CARD_SDMMC_D0_GPIO GPIO_NUM_39
#endif
#endif // CONFIG_SD_CARD_MMC_INTERFACE

#ifdef CONFIG_SD_CARD_SPI_INTERFACE
#define CARD_SPI_MOSI_GPIO GPIO_NUM_40  // DI
#define CARD_SPI_MISO_GPIO GPIO_NUM_39  // DO
#define CARD_SPI_SCLK_GPIO GPIO_NUM_38  // CLK
#define CARD_SPI_CS_GPIO   GPIO_NUM_47  // CS
#endif // CONFIG_SD_CARD_SPI_INTERFACE

#define AUDIO_INPUT_SAMPLE_RATE  24000
#define AUDIO_OUTPUT_SAMPLE_RATE 24000

// Audio I2S section
#define AUDIO_I2S_GPIO_MCLK      GPIO_NUM_4  //MCLK
#define AUDIO_I2S_GPIO_BCLK      GPIO_NUM_5  //SCK
#define AUDIO_I2S_GPIO_DIN       GPIO_NUM_6  //DIN
#define AUDIO_I2S_GPIO_WS        GPIO_NUM_7  //LRC
#define AUDIO_I2S_GPIO_DOUT      GPIO_NUM_8  //DOUT
#define AUDIO_CODEC_PA_PIN       GPIO_NUM_1  //PA

// Audio I2C section
#define AUDIO_CODEC_I2C_NUM      I2C_NUM_0
#define AUDIO_CODEC_I2C_SCL_PIN  GPIO_NUM_15
#define AUDIO_CODEC_I2C_SDA_PIN  GPIO_NUM_16
#define AUDIO_CODEC_ES8311_ADDR  ES8311_CODEC_DEFAULT_ADDR

// Touch panel is always present on this board
#define CONFIG_TOUCH_PANEL_ENABLE 1

// Touchscreen section (FT6236G)
#define TOUCH_I2C_NUM            I2C_NUM_0  // Shared audio I2C bus
#define TOUCH_I2C_SCL_PIN        GPIO_NUM_15
#define TOUCH_I2C_SDA_PIN        GPIO_NUM_16
#define TOUCH_RST_PIN            GPIO_NUM_18  // Touchscreen reset, active low
#define TOUCH_INT_PIN            GPIO_NUM_17  // Touch interrupt, input low level when touched
#define TOUCH_I2C_ADDR           0x38         // Default address of FT6236G

// ─── Sensor I2C bus (RIÊNG BIỆT — KHÔNG dùng chung với audio/touch) ──────────
//
// Bus I2C riêng cho sensor hub: AHT20, BMP280, VL53L0X, BMI160
//   SCL = IO14  (tự do, không dùng bởi LCD/SD/Audio/Touch)
//   SDA = IO3   (tự do, không dùng bởi LCD/SD/Audio/Touch)
//
// Lý do tạo bus riêng:
//   • AHT20 có địa chỉ 0x38 — TRÙNG với FT6236G touch controller
//   • Nếu dùng chung bus, lệnh init AHT20 sẽ reset touch controller
//   • Bus riêng hoàn toàn cô lập: sensor không thể ảnh hưởng touch/audio
//
// Kiểm tra IO14 và IO3 trên ESP32-S3:
//   IO3  — GPIO thường, không có chức năng đặc biệt (không phải strapping pin)
//   IO14 — GPIO thường, hỗ trợ I2C (không phải strapping pin)
//   Cả 2 đều hỗ trợ internal pull-up (dùng cho I2C open-drain)
//
#define SENSOR_I2C_NUM           I2C_NUM_1   // Bus I2C độc lập cho sensor
#define SENSOR_I2C_SCL_PIN       GPIO_NUM_14
#define SENSOR_I2C_SDA_PIN       GPIO_NUM_3

// Buttons
#define BOOT_BUTTON_GPIO        GPIO_NUM_0
#define VOLUME_UP_BUTTON_GPIO   GPIO_NUM_NC
#define VOLUME_DOWN_BUTTON_GPIO GPIO_NUM_NC

#define BUILTIN_LED_GPIO        GPIO_NUM_42
#define CHARGING_DETECTION_GPIO GPIO_NUM_NC

// Shared mount path for SD tools/players
#ifndef SDCARD_MOUNT_POINT
#define SDCARD_MOUNT_POINT      "/sdcard"
#endif

// Robot servo GPIO mapping for LCD 2.8 feature port
#define SERVO_LEFT_FOOT_PIN     GPIO_NUM_2
#define SERVO_LEFT_LEG_PIN      GPIO_NUM_9
#define SERVO_RIGHT_FOOT_PIN    GPIO_NUM_35
#define SERVO_RIGHT_LEG_PIN     GPIO_NUM_36

#define SECONDS_TO_SLEEP_MODE   (60U * 30U)  // 30 minutes
#define SECONDS_TO_SHUTDOWN     (60U * 60U * 2U) // 2 hours

// Screen display section
#define DISPLAY_BACKLIGHT_PIN GPIO_NUM_45

#define DISPLAY_RST_PIN       GPIO_NUM_NC
#define DISPLAY_SCK_PIN       GPIO_NUM_12
#define DISPLAY_DC_PIN        GPIO_NUM_46
#define DISPLAY_CS_PIN        GPIO_NUM_10
#define DISPLAY_MOSI_PIN      GPIO_NUM_11
#define DISPLAY_MIS0_PIN      GPIO_NUM_13
#define DISPLAY_SPI_SCLK_HZ   (40 * 1000 * 1000)
// ILI9341 datasheet max write cycle = 66ns → 15 MHz minimum. In practice
// most modules run stably at 40 MHz on short PCB traces with ESP32-S3 SPI.
// Increasing from 20→40 MHz halves the SPI flush time, which drastically
// reduces the time taskLVGL spends in wait_for_flushing and prevents TWDT.

#define LCD_SPI_HOST          SPI3_HOST

#define LCD_ROTATION_DEGREE   270  // Set to 0, 90, 180, or 270
#if LCD_ROTATION_DEGREE == 0
#define LCD_TYPE_ILI9341_SERIAL
#define DISPLAY_WIDTH         240
#define DISPLAY_HEIGHT        320
#define DISPLAY_MIRROR_X      true
#define DISPLAY_MIRROR_Y      false
#define DISPLAY_SWAP_XY       false
#define DISPLAY_INVERT_COLOR  true
#define DISPLAY_RGB_ORDER     LCD_RGB_ELEMENT_ORDER_BGR
#define DISPLAY_OFFSET_X      0
#define DISPLAY_OFFSET_Y      0
#define DISPLAY_BACKLIGHT_OUTPUT_INVERT false
#define DISPLAY_SPI_MODE      0
#endif

#if LCD_ROTATION_DEGREE == 90
#define LCD_TYPE_ILI9341_SERIAL
#define DISPLAY_WIDTH         320
#define DISPLAY_HEIGHT        240
#define DISPLAY_MIRROR_X      true
#define DISPLAY_MIRROR_Y      true
#define DISPLAY_SWAP_XY       true
#define DISPLAY_INVERT_COLOR  true
#define DISPLAY_RGB_ORDER     LCD_RGB_ELEMENT_ORDER_BGR
#define DISPLAY_OFFSET_X      0
#define DISPLAY_OFFSET_Y      0
#define DISPLAY_BACKLIGHT_OUTPUT_INVERT false
#define DISPLAY_SPI_MODE      0
#endif

#if LCD_ROTATION_DEGREE == 180
#define LCD_TYPE_ILI9341_SERIAL
#define DISPLAY_WIDTH         240
#define DISPLAY_HEIGHT        320
#define DISPLAY_MIRROR_X      false
#define DISPLAY_MIRROR_Y      true
#define DISPLAY_SWAP_XY       false
#define DISPLAY_INVERT_COLOR  true
#define DISPLAY_RGB_ORDER     LCD_RGB_ELEMENT_ORDER_BGR
#define DISPLAY_OFFSET_X      0
#define DISPLAY_OFFSET_Y      0
#define DISPLAY_BACKLIGHT_OUTPUT_INVERT false
#define DISPLAY_SPI_MODE      0
#endif

#if LCD_ROTATION_DEGREE == 270
#define LCD_TYPE_ILI9341_SERIAL
#define DISPLAY_WIDTH         320
#define DISPLAY_HEIGHT        240
#define DISPLAY_MIRROR_X      false
#define DISPLAY_MIRROR_Y      false
#define DISPLAY_SWAP_XY       true
#define DISPLAY_INVERT_COLOR  true
#define DISPLAY_RGB_ORDER     LCD_RGB_ELEMENT_ORDER_BGR
#define DISPLAY_OFFSET_X      0
#define DISPLAY_OFFSET_Y      0
#define DISPLAY_BACKLIGHT_OUTPUT_INVERT false
#define DISPLAY_SPI_MODE      0
#endif

#endif  // _BOARD_CONFIG_H_
