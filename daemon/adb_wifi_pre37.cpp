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

#include "mdns_pre37.h"
#include "adbd_wifi.h"

// TODO: We should delete this logic when adbd is shipped to 37+ devices only.

#if defined(__ANDROID__)
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <thread>

using namespace android::base;

namespace {

const char kWifiEnabledProp[] = "persist.adb.tls_server.enable";

// Pre API 37 control ADB Wifi TLSServer by toggling kWifiEnabledProp property
static void start_wifi_enabled_observer() {
    LOG(INFO) << "wifi_init: Starting property observer thread";
    std::thread([]() {
        bool wifi_enabled = false;
        while (true) {
            std::string toggled_val = wifi_enabled ? "0" : "1";
            LOG(INFO) << "Waiting for " << kWifiEnabledProp << "=" << toggled_val;

            if (WaitForProperty(kWifiEnabledProp, toggled_val)) {
                wifi_enabled = !wifi_enabled;
                LOG(INFO) << kWifiEnabledProp << " changed to " << toggled_val;
                if (wifi_enabled) {
                    enable_wifi_debugging();
                } else {
                    disable_wifi_debugging();
                }
            }
        }
    }).detach();
}

}  // namespace

void adb_wifi_init_pre37() {
    // Fallback to legacy property observer to detect when start/stop adb wifi is requested
    start_wifi_enabled_observer();
}

void send_tls_server_port_pre37(uint16_t port) {
    // Fallback to legacy system property
    LOG(INFO) << "Sending TLS port to framework via system property '" << port << "'";
    SetProperty("service.adb.tls.port", std::to_string(port));
}

#else
void adb_wifi_init_pre37() {}
void send_tls_server_port_pre37(uint16_t port) {}
#endif  // defined(__ANDROID__)
