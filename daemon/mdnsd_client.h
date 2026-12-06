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

#include <stdint.h>

#include <string>

#include "adb_unique_fd.h"

// Error codes returned by mDNS interactions. These precisely map to the legacy
// Apple mDNSResponder (dnssd) error constants to maintain compatibility with
// existing daemon error handling states.
enum class AdbMdnsdErrorCode : int {
    kNoError = 0,
    kUnknown = -65537,
    kBadParam = -65540,
    kServiceNotRunning = -65563,
};

// Registers a new mDNS service against mdnsd.
//
// This is a minimal implementation of an mdnsResponder client
// that synchronously issues a reg_service_request IPC string directly against mdnsd.
class AdbMdnsdService {
  public:
    // Registers a new mDNS service over the local network.
    //
    // Arguments:
    //   name:       The instance name of the service (e.g. adb-serial-1234).
    //   regtype:    The service type (e.g., "_adb._tcp").
    //   port:       The TCP/UDP port mapping for the service (in host byte order).
    //   txtLen:     The total byte capacity of the txtRecord payload.
    //   txtRecord:  A string array of packed key/value attributes.
    //
    // Returns:
    //   AdbMdnsdErrorCode indicating success (0) or the specific failure state if the network
    //   failed.
    AdbMdnsdErrorCode Register(const std::string& name, const std::string& regtype, uint16_t port,
                               uint16_t txtLen, const void* txtRecord);

    // Unregisters the service and closes the socket.
    void Unregister();

  private:
    unique_fd sockfd_;
};
