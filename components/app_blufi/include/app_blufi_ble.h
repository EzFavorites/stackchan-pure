#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* BLE-side BluFi wiring. app_blufi_init registers the GATT RX callback
 * (app_ble_set_blufi_rx_cb) so provisioning frames dispatch to the
 * parser. Call once after app_ble_init. */
void app_blufi_init(void);

#ifdef __cplusplus
}
#endif
