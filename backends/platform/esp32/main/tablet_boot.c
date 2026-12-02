/* Second firmware in the other OTA slot, see tablet_boot.h */
#include <string.h>
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "tablet_boot.h"

static const char *TAG = "tablet_boot";

/* The app slot that is not running (ota_0 <-> ota_1) */
static const esp_partition_t *other_slot(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    return (next && run && next->address != run->address) ? next : NULL;
}

bool tablet_boot_other(char *name, size_t name_size)
{
    const esp_partition_t *p = other_slot();
    if (name && name_size) name[0] = '\0';
    if (!p) return false;
    esp_app_desc_t desc;
    if (name && name_size && esp_ota_get_partition_description(p, &desc) == ESP_OK) {
        strncpy(name, desc.project_name, name_size - 1);
        name[name_size - 1] = '\0';
    }
    return true;
}

esp_err_t tablet_boot_select_other(void)
{
    const esp_partition_t *p = other_slot();
    if (!p) return ESP_ERR_NOT_FOUND;
    /* checks the image (header, segments, hash) before it writes the otadata */
    esp_err_t ret = esp_ota_set_boot_partition(p);
    ESP_LOGI(TAG, "Boot slot %s at 0x%lx: %s", p->label, (unsigned long)p->address, esp_err_to_name(ret));
    return ret;
}
