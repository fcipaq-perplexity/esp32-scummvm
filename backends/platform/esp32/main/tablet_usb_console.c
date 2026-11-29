/* CDC-ACM console on the USB OTG high-speed port, see tablet_usb_console.h. */
#include <stdio.h>
#include <sys/reent.h>
#include "sdkconfig.h"
#include "esp_log.h"
#include "tablet_usb_console.h"

#if CONFIG_TINYUSB_CDC_ENABLED
#include "driver/gpio.h"
#include "esp_check.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_cdc_acm.h"
#include "tinyusb_console.h"
#if CONFIG_TINYUSB_MSC_ENABLED
#include "tinyusb_msc.h"
#endif

static const char *TAG = "usb_console";

esp_err_t tablet_usb_console_init(void)
{
    /* The P4 high-speed port needs the GPIO ISR service (see tinyusb.h); fine if already there */
    esp_err_t ret = gpio_install_isr_service(0);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        return ret;
    }
    tinyusb_config_t cfg = TINYUSB_DEFAULT_CONFIG();
    cfg.port = TINYUSB_PORT_HIGH_SPEED_0;
    cfg.task.xCoreID = 0;           /* core 1 is kept for the LCD interrupts */
    ESP_RETURN_ON_ERROR(tinyusb_driver_install(&cfg), TAG, "TinyUSB install failed");
    tinyusb_config_cdcacm_t acm = { .cdc_port = TINYUSB_CDC_ACM_0 };
    ESP_RETURN_ON_ERROR(tinyusb_cdcacm_init(&acm), TAG, "CDC-ACM init failed");
#if CONFIG_TINYUSB_MSC_ENABLED
    /* The MSC class is part of the USB device from the start: its driver must exist before a host
     * enumerates (a host connected before "Enable OTG" crashed the board). No storage yet: the
     * USB storage mode (tablet_otg.c) adds the SD card. Never mount it for the app by itself. */
    tinyusb_msc_driver_config_t msc = { 0 };
    msc.user_flags.auto_mount_off = 1;
    ESP_RETURN_ON_ERROR(tinyusb_msc_install_driver(&msc), TAG, "MSC driver install failed");
#endif
    ESP_LOGI(TAG, "Console moves to USB CDC-ACM (high-speed port)");
    ESP_RETURN_ON_ERROR(tinyusb_console_init(TINYUSB_CDC_ACM_0), TAG, "console redirect failed");
    /* tinyusb_console_init() reopened the streams of this task; tasks created later take theirs
     * from the global ones */
    _GLOBAL_REENT->_stdin = stdin;
    _GLOBAL_REENT->_stdout = stdout;
    _GLOBAL_REENT->_stderr = stderr;
    ESP_LOGI(TAG, "USB CDC-ACM console active");
    return ESP_OK;
}

#else

esp_err_t tablet_usb_console_init(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

#endif
