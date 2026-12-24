#pragma once

#include "app_settings.h"
#include <esp_err.h>

void settings_defaults(app_settings_t *c);
void settings_parse_ron(const char *text, app_settings_t *c);
esp_err_t settings_render_ron(const app_settings_t *c, char *out, size_t cap);
