/*
 * Opt-in developer settings capture.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef XEMU_SETTINGS_RUNTIME_H
#define XEMU_SETTINGS_RUNTIME_H

#include <nlohmann/json.hpp>

/* Called by the UI thread with the BQL held. Device queries never wait. */
const nlohmann::json &xemu_settings_log_runtime(bool initialized);

#endif
