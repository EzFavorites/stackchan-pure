#pragma once

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Register POST /mcp (JSON-RPC 2.0) on the main dashboard server.
/// Must be called after app_web_init() succeeded.
esp_err_t app_mcp_init(void);

#ifdef __cplusplus
}
#endif
