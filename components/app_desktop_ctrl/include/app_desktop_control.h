#pragma once

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Start the desktop command-surface task (status / owner / name /
/// unpair / time-sync / turn events / folder push). Idempotent.
esp_err_t app_desktop_control_start(void);

#ifdef __cplusplus
}
#endif
