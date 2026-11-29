#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include "sdmmc_cmd.h"

// Mounts the SD card (SDMMC slot 0, 4 bit) with FAT at mountpoint. False if there is no card.
bool sdcard_mount_blkcache(const char *mountpoint, int files);

// The initialised SD card (for the USB storage mode), NULL if there is none
sdmmc_card_t *sdcard_get_card(void);

#ifdef __cplusplus
}
#endif


