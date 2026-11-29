/* USB storage mode, see tablet_otg.h. */
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_system.h"
#include "mmc.h"
#include "tablet_audio.h"
#include "tablet_otg.h"
#include "tablet_settings.h"

static const char *TAG = "tablet_otg";

/* main.cpp: suspends the ScummVM and audio tasks */
void scummvm_stop_tasks(void);

#if CONFIG_TINYUSB_MSC_ENABLED
#include "tinyusb_msc.h"

bool tablet_otg_available(void)
{
    return sdcard_get_card() != NULL;
}

esp_err_t tablet_otg_enter(void)
{
    ESP_RETURN_ON_FALSE(sdcard_get_card(), ESP_ERR_INVALID_STATE, TAG, "no SD card");
    ESP_LOGI(TAG, "Entering USB storage mode: stopping ScummVM");
    tablet_settings_save();
    tablet_audio_shutdown();
    scummvm_stop_tasks();
    /* Let a running SD access of the block cache task finish. ScummVM's FAT file system stays
     * mounted but is no longer used; the board restarts after the USB storage mode. */
    vTaskDelay(pdMS_TO_TICKS(300));

    /* normally installed at boot with the USB console (tablet_usb_console.c) */
    tinyusb_msc_driver_config_t drv = { 0 };
    drv.user_flags.auto_mount_off = 1;      /* never mount the card for the app on (dis)connect */
    esp_err_t ret = tinyusb_msc_install_driver(&drv);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "MSC driver install failed: %s", esp_err_to_name(ret));
        return ret;
    }
    tinyusb_msc_storage_config_t cfg = { 0 };
    cfg.medium.card = sdcard_get_card();
    cfg.mount_point = TINYUSB_MSC_STORAGE_MOUNT_USB;
    ESP_RETURN_ON_ERROR(tinyusb_msc_new_storage_sdmmc(&cfg, NULL), TAG, "SD card as USB storage failed");
    ESP_LOGI(TAG, "SD card exposed as USB mass storage");
    return ESP_OK;
}

#else

bool tablet_otg_available(void)
{
    return false;
}

esp_err_t tablet_otg_enter(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

#endif

void tablet_otg_leave(void)
{
    ESP_LOGI(TAG, "Leaving USB storage mode: restart");
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_restart();
}
