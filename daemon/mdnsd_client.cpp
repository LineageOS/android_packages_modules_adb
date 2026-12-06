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

#include "mdnsd_client.h"

#include <android-base/file.h>
#include <android-base/logging.h>

#include <arpa/inet.h>
#include <endian.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>
#include "adb_trace.h"

#include "sysdeps.h"

namespace {

unique_fd ConnectToMdnsd() {
    unique_fd sockfd(socket(AF_LOCAL, SOCK_STREAM, 0));
    if (sockfd.get() < 0) return {};

    // Configure a 3-second read and write timeout.
    // This ensures that if the local mdnsd daemon hangs or fails to respond, the calling thread
    // won't block indefinitely waiting for our Send/Receive IPC operations to resolve.
    struct timeval tv = {.tv_sec = 3, .tv_usec = 0};
    if (adb_setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
        LOG(WARNING) << "Failed to set SO_RCVTIMEO on mDNS client socket";
    }
    if (adb_setsockopt(sockfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0) {
        LOG(WARNING) << "Failed to set SO_SNDTIMEO on mDNS client socket";
    }

    sockaddr_un saddr = {.sun_family = AF_LOCAL};
    strncpy(saddr.sun_path, "/dev/socket/mdnsd", sizeof(saddr.sun_path) - 1);

    if (connect(sockfd.get(), reinterpret_cast<sockaddr*>(&saddr), sizeof(saddr)) < 0) {
        return {};
    }
    return sockfd;
}

struct RegisterServiceMessage {
    std::string name;
    std::string regtype;
    uint16_t port;
    uint16_t txtLen;
    const void* txtRecord;

    std::vector<char> Serialize() const {
        // -----------------------------------------------------------------------
        // Message Layout (UDS IPC via Apple mDNSResponder format):
        //
        // 1. Header (28 bytes):
        //    All integers must be in Network Byte Order.
        //    - [uint32] version (The IPC protocol version. Always 1 for mdnsd)
        //    - [uint32] datalen (The size of the payload bytes immediately following this header)
        //    - [uint32] ipc_flags (Behavioral modifiers, e.g., IPC_FLAGS_NOREPLY = 1)
        //    - [uint32] op (The requested RPC operation. reg_service_request = 5)
        //    - [uint32] client_context_1 (Opaque token looped back in async callbacks)
        //    - [uint32] client_context_2
        //    - [uint32] reg_index (Interface ID. 0 registers on all interfaces)
        //
        // 2. Payload:
        //    - [uint32] flags (0)
        //    - [uint32] interfaceIndex (0)
        //    - [string] service name (null-terminated)
        //    - [string] regtype (null-terminated)
        //    - [string] domain (null-terminated)
        //    - [string] host (null-terminated)
        //    - [uint16] port (network byte order)
        //    - [uint16] txtLen (network byte order)
        //    - [bytes]  txtRecord (raw byte array)
        // -----------------------------------------------------------------------

        size_t name_len = name.length() + 1;
        size_t regtype_len = regtype.length() + 1;

        size_t datalen = sizeof(uint32_t) * 2 +            // flags, interfaceIndex
                         name_len + regtype_len + 1 + 1 +  // domain, host
                         2 * sizeof(uint16_t) +            // port, txtLen
                         txtLen;

        size_t msg_len = 7 * sizeof(uint32_t) + datalen;  // 7 * uint32_t is the fixed header size
        std::vector<char> msg(msg_len, 0);
        char* ptr = msg.data();

        // 1. Write Header
        ptr = put_uint32(ptr, 1);        // version
        ptr = put_uint32(ptr, datalen);  // datalen
        // IPC_FLAGS_NOREPLY (1) instructs the mdnsd daemon not to push asynchronous
        // success/failure callback events back down the socket. This allows us to
        // keep our client lightweight by exclusively making a single blocking call.
        ptr = put_uint32(ptr, 1);  // ipc_flags
        // Operation ID 5 maps explicitly to 'reg_service_request' in the daemon's enum.
        ptr = put_uint32(ptr, 5);  // op
        ptr = put_uint32(ptr, 0);  // client_context_1
        ptr = put_uint32(ptr, 0);  // client_context_2
        ptr = put_uint32(ptr, 0);  // reg_index

        // 2. Write Payload
        ptr = put_uint32(ptr, 0);  // flags
        ptr = put_uint32(ptr, 0);  // interfaceIndex

        ptr = put_string(ptr, name);
        ptr = put_string(ptr, regtype);
        ptr = put_string(ptr, "");  // domain
        ptr = put_string(ptr, "");  // host

        ptr = put_uint16(ptr, port);
        ptr = put_uint16(ptr, txtLen);
        if (txtRecord) {
            memcpy(ptr, txtRecord, txtLen);
        }

        return msg;
    }

  private:
    static char* put_string(char* ptr, const std::string& str) {
        size_t len = str.length() + 1;
        memcpy(ptr, str.c_str(), len);
        return ptr + len;
    }

    static char* put_uint32(char* ptr, uint32_t val) {
        uint32_t network_val = htonl(val);
        memcpy(ptr, &network_val, sizeof(uint32_t));
        return ptr + sizeof(uint32_t);
    }

    static char* put_uint16(char* ptr, uint16_t val) {
        uint16_t network_val = htons(val);
        memcpy(ptr, &network_val, sizeof(uint16_t));
        return ptr + sizeof(uint16_t);
    }
};

bool SendIpcMessage(int sockfd, const std::vector<char>& msg) {
    return android::base::WriteFully(sockfd, msg.data(), msg.size());
}

// When we submit our payload header with 'IPC_FLAGS_NOREPLY', the daemon responds
// synchronously by immediately streaming back exactly 4 bytes (a single 32-bit integer)
// representing its internal error code in network byte order (not a full ipc_msg_hdr).
// Any value other than 0 indicates the registration request failed.
bool ReceiveIpcResponse(int sockfd, uint32_t* out_err) {
    uint32_t err = 0;
    if (!android::base::ReadFully(sockfd, &err, sizeof(err))) {
        return false;
    }
    *out_err = ntohl(err);
    return true;
}

}  // namespace

AdbMdnsdErrorCode AdbMdnsdService::Register(const std::string& name, const std::string& regtype,
                                            uint16_t port, uint16_t txtLen, const void* txtRecord) {
    LOG(INFO) << "AdbMdnsdService::Register called for name='" << name << "', regtype='" << regtype
              << "'";

    if (name.empty() || regtype.empty()) {
        return AdbMdnsdErrorCode::kBadParam;
    }

    unique_fd sockfd = ConnectToMdnsd();
    if (sockfd.get() < 0) {
        return AdbMdnsdErrorCode::kServiceNotRunning;
    }

    RegisterServiceMessage msg_struct = {.name = name,
                                         .regtype = regtype,
                                         .port = port,
                                         .txtLen = txtLen,
                                         .txtRecord = txtRecord};
    std::vector<char> msg = msg_struct.Serialize();

    if (!SendIpcMessage(sockfd.get(), msg)) {
        return AdbMdnsdErrorCode::kUnknown;
    }

    uint32_t err = 0;
    if (!ReceiveIpcResponse(sockfd.get(), &err)) {
        return AdbMdnsdErrorCode::kUnknown;
    }

    if (err != 0) {
        return (AdbMdnsdErrorCode)err;  // Can safely return the daemon's internal error code
    }

    sockfd_ = std::move(sockfd);
    LOG(INFO) << "AdbMdnsdService::Register successfully completed IPC to mdnsd";
    return AdbMdnsdErrorCode::kNoError;
}

void AdbMdnsdService::Unregister() {
    sockfd_.reset();
}
