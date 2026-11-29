/*
 * Runs at the very start of the 2nd stage bootloader (bootloader_before_init hook): holds the
 * board power (see Kconfig.projbuild) long before the 12 MiB ScummVM image is loaded.
 */
#include "sdkconfig.h"
#include "esp_rom_gpio.h"
#include "hal/gpio_ll.h"
#include "soc/gpio_struct.h"

void bootloader_before_init(void)
{
#if CONFIG_TABLET_BOOT_POWER_OFF_GPIO >= 0
    gpio_ll_output_disable(&GPIO, CONFIG_TABLET_BOOT_POWER_OFF_GPIO);
#endif
#if CONFIG_TABLET_BOOT_POWER_HOLD_GPIO >= 0
    esp_rom_gpio_pad_select_gpio(CONFIG_TABLET_BOOT_POWER_HOLD_GPIO);
    gpio_ll_set_level(&GPIO, CONFIG_TABLET_BOOT_POWER_HOLD_GPIO, 1);
    gpio_ll_output_enable(&GPIO, CONFIG_TABLET_BOOT_POWER_HOLD_GPIO);
#endif
}
