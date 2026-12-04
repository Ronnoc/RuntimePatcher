// SPDX-License-Identifier: MIT
// FEFW RuntimePatcher — persistent plugin settings (see nx_settings.cpp).
#pragma once

#include <stddef.h>

#include "fefw_foundation/plugin_api.h"

namespace fefw_nx {
int settings_get(const char* key, char* out, size_t out_size);  // FefwApi::settings_get
int settings_set(const char* key, const char* value);           // FefwApi::settings_set
int blob_register(const char* name, size_t max_bytes);          // FefwApi::blob_register
int blob_read(const char* name, void* buf, size_t cap, size_t* out_size);  // FefwApi::blob_read
int blob_write(const char* name, const void* data, size_t size);           // FefwApi::blob_write
void settings_flush();  // frame tick: loads/writes settings and blobs when save mount exists
}  // namespace fefw_nx
