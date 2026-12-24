#pragma once

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/* CoreS3 shared SPI3 bus: LCD (CS=3, DC=35) and SD (CS=4, MISO=35) share
 * SCK=GPIO36 and MOSI=GPIO37. GPIO35 is dual-purpose: LCD DC output while
 * the LCD is active, SD MISO input while the card is selected. All LCD
 * panel transactions and all SD filesystem operations must be serialized
 * through this lock, and SD operations must disable GPIO35's output driver
 * for their duration (see crates/stackchan-firmware/src/sd_spi.rs). */

/// Create the bus mutex and initialise SPI3 with MISO=GPIO35 (idempotent).
void bsp_spi_bus_init(void);

/// Recursive bus lock shared by LCD and SD call paths.
void bsp_spi_bus_lock(void);
void bsp_spi_bus_unlock(void);

/// GPIO35 -> SD MISO mode (output driver off, input buffer live).
void bsp_spi_bus_sd_mode(void);

/// GPIO35 -> LCD DC mode (output driver on, output latch preserved).
void bsp_spi_bus_lcd_mode(void);

#ifdef __cplusplus
}
#endif
