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

#include "transport.h"
#include "types.h"

#include <memory>
#include <string>
#include <utility>

class AdbUsbConnection;

class AdbUsbNative {
    friend class AdbUsbConnection;

  public:
    virtual ~AdbUsbNative() = default;

  private:
    // Return number of bytes written on success, -1 on error.
    virtual int Write(const void* data, int len) = 0;

    // Return number of bytes read on success, -1 on error.
    virtual int Read(void* data, int len) = 0;

    // The USB speed negotiated by the device.
    virtual uint64_t NegotiatedSpeedMbps() = 0;

    // The max USB speed the device supports.
    virtual uint64_t MaxSpeedMbps() = 0;

    // Optional to implement. Reset the device. This should make any pending Read or Write operation
    // return with -1. For systems not supporting it, it is fine to implement it with a call to
    // Kick.
    virtual void Reset() { Kick(); }

    // Release resources. This should make any pending Read operation return with -1.
    virtual void Kick() = 0;
};

class AdbUsbConnection : public BlockingConnection {
  public:
    explicit AdbUsbConnection(std::unique_ptr<AdbUsbNative> native) : native_(std::move(native)) {}

    bool Read(apacket* packet) override;
    bool Write(apacket* packet) override;
    bool DoTlsHandshake(RSA* key, std::string* auth_key = nullptr) override;
    void Close() override;
    void Reset() override;
    virtual uint64_t NegotiatedSpeedMbps() override;
    virtual uint64_t MaxSpeedMbps() override;

  private:
    int ReadMessage(amessage* msg);
    int ReadPayload(apacket* p);
    std::unique_ptr<AdbUsbNative> native_;
};

namespace libadbusbconnection {
bool is_enabled();
void init();
void cleanup();
bool is_known_device(const std::string& serial);

}  // namespace libadbusbconnection
