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

#include "adb_usb_connection.h"

#include "adb_trace.h"

int AdbUsbConnection::ReadMessage(amessage* msg) {
    DLOG(USB) << "UsbReadMessage";
    return native_->Read(msg, sizeof(*msg));
}

int AdbUsbConnection::ReadPayload(apacket* p) {
    DLOG(USB) << "UsbReadPayload(" << p->msg.data_length << ")";

    if (p->msg.data_length > MAX_PAYLOAD) {
        return -1;
    }

    p->payload.resize(p->msg.data_length);
    return native_->Read(&p->payload[0], p->payload.size());
}

bool AdbUsbConnection::Read(apacket* p) {
    int n = ReadMessage(&p->msg);
    if (n < 0) {
        DLOG(USB) << "AdbUsbConnection: read terminated (message)";
        return false;
    }
    if (static_cast<size_t>(n) != sizeof(p->msg)) {
        DLOG(USB) << "AdbUsbConnection: read received unexpected header length " << n;
        return false;
    }

    // We have a header. Now read the payload
    if (p->msg.data_length) {
        n = ReadPayload(p);
        if (n < 0) {
            PLOG(ERROR) << "AdbUsbConnection: terminated (data)";
            return false;
        }
        if (static_cast<uint32_t>(n) != p->msg.data_length) {
            PLOG(ERROR) << "AdbUsbConnection: read payload failed (need " << p->msg.data_length
                        << " bytes, got " << n << " bytes), skip it";
            return false;
        }
    }
    return true;
}

bool AdbUsbConnection::Write(apacket* packet) {
    int size = packet->msg.data_length;

    if (native_->Write(&packet->msg, sizeof(packet->msg)) != sizeof(packet->msg)) {
        PLOG(ERROR) << "AdbUsbConnection: 1 - write terminated";
        return false;
    }

    if (packet->msg.data_length != 0 && native_->Write(packet->payload.data(), size) != size) {
        PLOG(ERROR) << "AdbUsbConnection: 2 - write terminated";
        return false;
    }

    return true;
}

bool AdbUsbConnection::DoTlsHandshake(RSA* key, std::string* auth_key) {
    LOG(FATAL) << "TLS is not supported for USB!";
    return false;
}

void AdbUsbConnection::Close() {
    native_->Kick();
}

void AdbUsbConnection::Reset() {
    native_->Reset();
    native_->Kick();
}

uint64_t AdbUsbConnection::NegotiatedSpeedMbps() {
    return native_->NegotiatedSpeedMbps();
}

uint64_t AdbUsbConnection::MaxSpeedMbps() {
    return native_->MaxSpeedMbps();
}

namespace libadbusbconnection {

void cleanup() {
    DLOG(USB) << "libadbusbconnection::cleanup";
    close_usb_devices();
}

// The OS can send multiple discovery events for the exact same USB interface during
// complex hardware enumerations. If we don't deduplicate them here, we will enqueue multiple
// identical atransport objects onto the fdevent loop, causing transient duplicate device
// errors.
bool is_known_device(const std::string& serial) {
    bool already_exists = false;
    iterate_transports([&](const atransport* t) {
        if (t->serial_name() == serial) {
            already_exists = true;
            return false;
        }
        return true;
    });
    return already_exists;
}

bool is_enabled() {
#if !defined(__linux__)
    const char* legacy_env = getenv("ADB_USB_LEGACY");
    if (legacy_env && strcmp(legacy_env, "1") == 0) {
        return false;
    }
    return true;
#else
    return false;
#endif
}

}  // namespace libadbusbconnection
