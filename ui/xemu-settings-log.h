/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef XEMU_SETTINGS_LOG_H
#define XEMU_SETTINGS_LOG_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Optional developer capture. Observe only on the UI thread with the BQL. */
void xemu_settings_log_init(void);
bool xemu_settings_log_enabled(void);
void xemu_settings_log_observe(bool initialized);
void xemu_settings_log_request(const char *key, const char *value);
void xemu_settings_log_shutdown(void);

/* C bridge keeps QEMU timer implementation details out of C++ UI code. */
int64_t xemu_settings_log_timestamp_ns(void);

#ifdef __cplusplus
}

#include <nlohmann/json.hpp>

/* Owned schema snapshot; never updates the settings save/delta tree. */
nlohmann::json xemu_settings_log_capture(bool defaults, bool force = false);
#endif

#endif
