/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once
#include <string>
#include <stdint.h>

// The following functions are used for pre-API 37 devices before NsdManager was introduced.
// TODO: We should delete this logic when adbd is shipped to 37+ devices only.

// Registers the ADB TCP transport service via the legacy mdnsd client.
void register_adb_tcp_pre37(int tcp_port);

// Registers the ADB TLS secure connect service via the legacy mdnsd client.
void register_adb_tls_pre37(const std::string& service_name, uint16_t tls_port);

// Unregisters the ADB TLS secure connect service from the legacy mdnsd client.
void unregister_adb_tls_pre37();

// Initializes legacy ADB wifi configuration.
// Starts a property observer to listen for toggles.
void adb_wifi_init_pre37();

// Sends the TLS server port to the framework via a legacy system property.
void send_tls_server_port_pre37(uint16_t port);
