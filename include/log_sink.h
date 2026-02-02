// log_sink.h - logcat-style sink for ESP_LOG output

#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Initialize log sink (console + rolling file + optional TCP).
// Fail-fast: returns error if prerequisites are not met.
// Safe to call after filesystem is mounted.
esp_err_t log_sink_init(void);

// Enable/disable TCP streaming of log lines.
void log_sink_set_tcp_enabled(bool enabled);

#ifdef __cplusplus
}
#endif
