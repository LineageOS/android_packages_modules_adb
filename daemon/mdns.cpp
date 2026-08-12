/*
 * Copyright (C) 2016 The Android Open Source Project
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

#include "mdns.h"

#if defined(__ANDROID__)
#include "mdns_pre37.h"
#include <thread>

#include "adb_mdns.h"

#include <string.h>
#include <unistd.h>

#include <mutex>
#include <random>
#include <string>

#include <adbd_auth.h>
#include <android-base/logging.h>
#include <android-base/properties.h>

// adbd registers tcp services later when the framework starts (using NsdManager).
// We store the tcp port until we can request a registration.
static uint16_t adb_wifi_tcp_port = 0;

static AdbdAuthContext* auth_ctx;
void adbd_mdns_init(AdbdAuthContext* ctx) {
    auth_ctx = ctx;
}

static constexpr char kAdbWifiGuidProp[] = "persist.adb.wifi.guid";

static std::string RandomAlphaNumString(size_t len) {
    std::string ret;
    std::random_device rd;
    std::mt19937 mt(rd());
    // Generate values starting with zero and then up to enough to cover numeric
    // digits, small letters and capital letters (26 each).
    std::uniform_int_distribution<uint8_t> dist(0, 61);
    for (size_t i = 0; i < len; ++i) {
        uint8_t val = dist(mt);
        if (val < 10) {
            ret += static_cast<char>('0' + val);
        } else if (val < 36) {
            ret += static_cast<char>('A' + (val - 10));
        } else {
            ret += static_cast<char>('a' + (val - 36));
        }
    }
    return ret;
}

static std::string GenerateDeviceGuid() {
    // The format is adb-<serial_no>-<six-random-alphanum>
    std::string guid = "adb-";

    std::string serial = android::base::GetProperty("ro.serialno", "");
    if (serial.empty()) {
        // Generate 16-bytes of random alphanum string
        serial = RandomAlphaNumString(16);
    }
    guid += serial + '-';
    // Random six-char suffix
    guid += RandomAlphaNumString(6);
    return guid;
}

std::string ReadDeviceGuid() {
    static std::mutex guid_mutex [[clang::no_destroy]];
    std::lock_guard<std::mutex> lock(guid_mutex);

    std::string guid = android::base::GetProperty(kAdbWifiGuidProp, "");
    if (guid.empty()) {
        guid = GenerateDeviceGuid();
        CHECK(!guid.empty());
        android::base::SetProperty(kAdbWifiGuidProp, guid);
    }
    return guid;
}

// Public interface/////////////////////////////////////////////////////////////

void register_adb_tcp_service(int tcp_port) {
    // If we register service with framework, we defer registration until framework is started.
    // We will need to "remember" what tcp port was registered. We save it here.
    adb_wifi_tcp_port = tcp_port;

    // Framework registration is only supported on Android 37+.
    // For older SDKs, fallback to mdnsd immediately.
    if (__builtin_available(android 37, *)) {
        return;
    }
    register_adb_tcp_pre37(tcp_port);
}

void register_adb_tls_service(int tls_port) {
    auto service_name = ReadDeviceGuid();
    if (service_name.empty()) {
        LOG(WARNING) << "Unable to register TLS: DeviceGUID is empty";
        return;
    }

    if (__builtin_available(android 37, *)) {
        LOG(INFO) << "Registering TLS with framework '" << service_name << "'";
        adbd_auth_register_service(auth_ctx, service_name.c_str(),
                                   kADBDNSServices[kADBSecureConnectServiceRefIndex], tls_port);
        return;
    }
    // Fallback to registering with mdnsd
    register_adb_tls_pre37(service_name, tls_port);
}

void unregister_adb_tls_service() {
    auto service_name = ReadDeviceGuid();
    if (service_name.empty()) {
        LOG(WARNING) << "Unable to unregister TLS: DeviceGUID is empty";
        return;
    }

    if (__builtin_available(android 37, *)) {
        adbd_auth_unregister_service(auth_ctx, service_name.c_str(),
                                     kADBDNSServices[kADBSecureConnectServiceRefIndex]);
        return;
    }
    // Fallback to unregistering with mdnsd
    unregister_adb_tls_pre37();
}

void on_framework_connected() {
    if (adb_wifi_tcp_port != 0) {
        auto service_name = ReadDeviceGuid();
        if (service_name.empty()) {
            LOG(WARNING) << "Unable to register TCP: DeviceGUID is empty";
            return;
        }
        if (__builtin_available(android 37, *)) {
            // This callback runs on adbd_auth thread. Since we are calling back into it, it is a
            // good idea to run on a separate thread in order to avoid deadlocks.
            std::thread([service_name]() {
                LOG(INFO) << "Registering TCP with framework '" << service_name << "'";
                adbd_auth_register_service(auth_ctx, service_name.c_str(),
                                           kADBDNSServices[kADBTransportServiceRefIndex],
                                           adb_wifi_tcp_port);
            }).detach();
        }
    }
}
#else
void register_adb_tcp_service(int tcp_port) {}
void register_adb_tls_service(int tls_port) {}
void unregister_adb_tls_service() {}
void adbd_mdns_init(AdbdAuthContext* ctx) {}
void on_framework_connected() {}
#endif  // defined(__ANDROID__)