#pragma once

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Start the serial command console task (stdin-based).
esp_err_t app_console_init(void);

#ifdef __cplusplus
}
#endif
