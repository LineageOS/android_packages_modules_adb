/*
 * Copyright (C) 2012 The Android Open Source Project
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

#include "sysdeps.h"

#include <resolv.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <chrono>
#include <iomanip>
#include <map>
#include <memory>
#include <thread>

#include <adb/crypto/rsa_2048_key.h>
#include <adb/tls/adb_ca_list.h>
#include <adbd_auth.h>
#include <adbd_auth.pb.h>
#include <android-base/file.h>
#include <android-base/strings.h>
#include <crypto_utils/android_pubkey.h>
#include <openssl/obj_mac.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>

#include "adb.h"
#include "adb_auth.h"
#include "adb_io.h"
#include "daemon/adbd_wifi.h"
#include "daemon/mdns.h"
#include "fdevent/fdevent.h"
#include "services.h"
#include "transport.h"
#include "types.h"

using namespace adb::crypto;
using namespace adb::tls;
using namespace std::chrono_literals;

static AdbdAuthContext* auth_ctx;

static RSA* rsa_pkey = nullptr;

static void adb_disconnected(void* unused, atransport* t);
static struct adisconnect adb_disconnect = {adb_disconnected, nullptr};

// A global map used to safely pass atransport objects across asynchronous boundaries.
// This is used for high-latency or long-running tasks (e.g., waiting for user authorization
// popup or performing a background TLS handshake) that must not block the fdevent thread.
//
// The "transport-to-callback" flow works as follows:
// 1. An asynchronous operation (e.g., waiting for user authorization popup or background TLS
//    handshake) needs to maintain a reference to an atransport.
// 2. transport_to_callback_arg() is called on the fdevent thread to generate a unique ID
//    and store a weak_ptr to the transport in this map.
// 3. This unique ID is passed as an opaque 'void*' argument to the asynchronous system.
// 4. When the asynchronous operation completes, it calls back into adbd (e.g.,
//    adbd_auth_key_authorized).
// 5. The callback invokes transport_from_callback_arg() on the fdevent thread with the unique ID.
// 6. If the atransport is still alive, the function returns the raw pointer and removes the
//    entry from this map. If the transport has been destroyed in the meantime (e.g., device
//    unplugged or socket closed), it returns nullptr.
[[clang::no_destroy]] static std::map<uint32_t, weak_ptr<atransport>> transports;
static uint32_t transport_auth_id = 0;

bool auth_required = true;
bool socket_access_allowed = true;

// Safely pass an atransport to an asynchronous callback.
// This function stores a weak pointer to the transport in a global map and returns a unique ID.
// The transport can then be retrieved using transport_from_callback_arg, which will return
// nullptr if the transport has been destroyed in the meantime.
// This function must be called on the fdevent thread.
static void* transport_to_callback_arg(atransport* transport) {
    CHECK_LOOPER_THREAD();
    uint32_t id = transport_auth_id++;
    transports[id] = transport->weak();
    return reinterpret_cast<void*>(id);
}

// Retrieve an atransport from a callback argument.
// This function must be called on the fdevent thread, as weak_ptr::get() requires it.
// Returns the transport if it is still alive, or nullptr if it has been destroyed.
// The entry is removed from the global map upon retrieval.
static atransport* transport_from_callback_arg(void* id) {
    CHECK_LOOPER_THREAD();
    uint64_t id_u64 = reinterpret_cast<uint64_t>(id);
    if (id_u64 > std::numeric_limits<uint32_t>::max()) {
        LOG(FATAL) << "transport_from_callback_arg called on out of range value: " << id_u64;
    }

    uint32_t id_u32 = static_cast<uint32_t>(id_u64);
    auto node = transports.extract(id_u32);
    if (node.empty()) {
        LOG(ERROR) << "transport_from_callback_arg failed to find transport for id " << id_u32;
        return nullptr;
    }

    atransport* t = node.mapped().get();
    if (!t) {
        LOG(WARNING) << "transport_from_callback_arg found already destructed transport";
        return nullptr;
    }

    return t;
}

static void IteratePublicKeys(std::function<bool(std::string_view public_key)> f) {
    adbd_auth_get_public_keys(
            auth_ctx,
            [](void* opaque, const char* public_key, size_t len) {
                return (*static_cast<decltype(f)*>(opaque))(std::string_view(public_key, len));
            },
            &f);
}

bssl::UniquePtr<STACK_OF(X509_NAME)> adbd_tls_client_ca_list() {
    if (!auth_required) {
        return nullptr;
    }

    bssl::UniquePtr<STACK_OF(X509_NAME)> ca_list(sk_X509_NAME_new_null());

    IteratePublicKeys([&](std::string_view public_key) {
        // TODO: do we really have to support both ' ' and '\t'?
        std::vector<std::string> split = android::base::Split(std::string(public_key), " \t");
        uint8_t keybuf[ANDROID_PUBKEY_ENCODED_SIZE + 1];
        const std::string& pubkey = split[0];
        if (b64_pton(pubkey.c_str(), keybuf, sizeof(keybuf)) != ANDROID_PUBKEY_ENCODED_SIZE) {
            LOG(ERROR) << "Invalid base64 key " << pubkey;
            return true;
        }

        RSA* key = nullptr;
        if (!android_pubkey_decode(keybuf, ANDROID_PUBKEY_ENCODED_SIZE, &key)) {
            LOG(ERROR) << "Failed to parse key " << pubkey;
            return true;
        }
        bssl::UniquePtr<RSA> rsa_key(key);

        unsigned char* dkey = nullptr;
        int len = i2d_RSA_PUBKEY(rsa_key.get(), &dkey);
        if (len <= 0 || dkey == nullptr) {
            LOG(ERROR) << "Failed to encode RSA public key";
            return true;
        }

        uint8_t digest[SHA256_DIGEST_LENGTH];
        // Put the encoded key in the commonName attribute of the issuer name.
        // Note that the commonName has a max length of 64 bytes, which is less
        // than the SHA256_DIGEST_LENGTH.
        SHA256(dkey, len, digest);
        OPENSSL_free(dkey);

        auto digest_str = SHA256BitsToHexString(
                std::string_view(reinterpret_cast<const char*>(&digest[0]), sizeof(digest)));
        LOG(INFO) << "fingerprint=[" << digest_str << "]";
        auto issuer = CreateCAIssuerFromEncodedKey(digest_str);
        CHECK(bssl::PushToStack(ca_list.get(), std::move(issuer)));
        return true;
    });

    return ca_list;
}

bool adbd_auth_verify(const char* token, size_t token_size, const std::string& sig,
                      std::string* auth_key) {
    bool authorized = false;
    auth_key->clear();

    IteratePublicKeys([&](std::string_view public_key) {
        // TODO: do we really have to support both ' ' and '\t'?
        std::vector<std::string> split = android::base::Split(std::string(public_key), " \t");
        uint8_t keybuf[ANDROID_PUBKEY_ENCODED_SIZE + 1];
        const std::string& pubkey = split[0];
        if (b64_pton(pubkey.c_str(), keybuf, sizeof(keybuf)) != ANDROID_PUBKEY_ENCODED_SIZE) {
            LOG(ERROR) << "Invalid base64 key " << pubkey;
            return true;
        }

        RSA* key = nullptr;
        if (!android_pubkey_decode(keybuf, ANDROID_PUBKEY_ENCODED_SIZE, &key)) {
            LOG(ERROR) << "Failed to parse key " << pubkey;
            return true;
        }

        bool verified =
                (RSA_verify(NID_sha1, reinterpret_cast<const uint8_t*>(token), token_size,
                            reinterpret_cast<const uint8_t*>(sig.c_str()), sig.size(), key) == 1);
        RSA_free(key);
        if (verified) {
            *auth_key = public_key;
            authorized = true;
            return false;
        }

        return true;
    });

    return authorized;
}

static bool adbd_auth_generate_token(void* token, size_t token_size) {
    FILE* fp = fopen("/dev/urandom", "re");
    if (!fp) return false;
    bool okay = (fread(token, token_size, 1, fp) == 1);
    fclose(fp);
    return okay;
}

void adbd_cloexec_auth_socket() {
    int fd = android_get_control_socket("adbd");
    if (fd == -1) {
        PLOG(ERROR) << "Failed to get adbd socket";
        return;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
}

static void adbd_auth_key_authorized(void* arg, uint64_t id) {
    LOG(INFO) << "adb client " << id << " authorized";
    fdevent_run_on_looper([=]() {
        auto* transport = transport_from_callback_arg(arg);
        if (!transport) {
            LOG(ERROR) << "authorization received for deleted transport (" << id << "), ignoring";
            return;
        }

        if (transport->auth_id.has_value()) {
            if (transport->auth_id.value() != id) {
                LOG(ERROR)
                        << "authorization received, but auth id doesn't match, ignoring (expected "
                        << transport->auth_id.value() << ", got " << id << ")";
                return;
            }
        } else {
            // Older versions (i.e. dogfood/beta builds) of libadbd_auth didn't pass the initial
            // auth id to us, so we'll just have to trust it until R ships and we can retcon this.
            transport->auth_id = id;
        }

        adbd_auth_verified(transport);
    });
}

static void adbd_key_removed(const char* public_key, size_t len) {
    // The framework removed the key from its keystore. We need to disconnect all
    // devices using that key. Search by t->auth_key
    std::string_view auth_key(public_key, len);
    kick_all_transports_by_auth_key(auth_key);
}

void adbd_auth_init() {
    auto adbd_auth_version = adbd_auth_get_max_version();
    auto max_handled_version = 3u;
    LOG(INFO) << std::format("adbd_auth detected v={} (max_handled={})", adbd_auth_version,
                             max_handled_version);
    if (adbd_auth_version >= max_handled_version) {
        AdbdAuthCallbacksV3 cb{};
        cb.version = 3;
        cb.key_authorized = adbd_auth_key_authorized;
        cb.key_removed = adbd_key_removed;
        cb.start_adbd_wifi = enable_wifi_debugging;
        cb.stop_adbd_wifi = disable_wifi_debugging;
        cb.on_framework_connected = on_framework_connected;
        auth_ctx = adbd_auth_new(&cb);
    } else if (adbd_auth_version == 2) {
        AdbdAuthCallbacksV2 cb{};
        cb.version = 2;
        cb.key_authorized = adbd_auth_key_authorized;
        cb.key_removed = adbd_key_removed;
        cb.start_adbd_wifi = enable_wifi_debugging;
        cb.stop_adbd_wifi = disable_wifi_debugging;
        auth_ctx = adbd_auth_new(&cb);
    } else {
        AdbdAuthCallbacksV1 cb{};
        cb.version = 1;
        cb.key_authorized = adbd_auth_key_authorized;
        cb.key_removed = adbd_key_removed;
        auth_ctx = adbd_auth_new(&cb);
    }

    std::thread([]() {
        adb_thread_setname("adbd auth");
        adbd_auth_run(auth_ctx);
        LOG(FATAL) << "auth thread terminated";
    }).detach();

    adbd_wifi_init(auth_ctx);
    adbd_mdns_init(auth_ctx);
}

void send_auth_request(atransport* t) {
    DLOG(AUTH) << "Calling send_auth_request...";

    if (!adbd_auth_generate_token(t->token, sizeof(t->token))) {
        PLOG(ERROR) << "Error generating token";
        return;
    }

    apacket* p = get_apacket();
    p->msg.command = A_AUTH;
    p->msg.arg0 = ADB_AUTH_TOKEN;
    p->msg.data_length = sizeof(t->token);
    p->payload.assign(t->token, t->token + sizeof(t->token));
    send_packet(p, t);
}

void adbd_auth_verified(atransport* t) {
    DLOG(AUTH) << "adb client authorized";
    handle_online(t);
    send_connect(t);
}

static void adb_disconnected(void* unused, atransport* t) {
    DLOG(AUTH) << "ADB disconnect";
    CHECK(t->auth_id.has_value());
    adbd_auth_notify_disconnect(auth_ctx, t->auth_id.value());
}

void adbd_auth_confirm_key(atransport* t) {
    DLOG(AUTH) << "prompting user to authorize key";
    t->AddDisconnect(&adb_disconnect);
    if (adbd_auth_prompt_user_with_id) {
        t->auth_id = adbd_auth_prompt_user_with_id(auth_ctx, t->auth_key.data(), t->auth_key.size(),
                                                   transport_to_callback_arg(t));
    } else {
        adbd_auth_prompt_user(auth_ctx, t->auth_key.data(), t->auth_key.size(),
                              transport_to_callback_arg(t));
    }
}

void adbd_notify_framework_connected_key(atransport* t) {
    t->auth_id = adbd_auth_notify_auth(auth_ctx, t->auth_key.data(), t->auth_key.size());
}

int adbd_tls_verify_cert(X509_STORE_CTX* ctx, std::string* auth_key) {
    if (!auth_required) {
        // Any key will do.
        DLOG(AUTH) << __func__ << ": auth not required";
        return 1;
    }

    bool authorized = false;
    X509* cert = X509_STORE_CTX_get0_cert(ctx);
    if (cert == nullptr) {
        DLOG(AUTH) << "got null x509 certificate";
        return 0;
    }
    bssl::UniquePtr<EVP_PKEY> evp_pkey(X509_get_pubkey(cert));
    if (evp_pkey == nullptr) {
        DLOG(AUTH) << "got null evp_pkey from x509 certificate";
        return 0;
    }

    IteratePublicKeys([&](std::string_view public_key) {
        // TODO: do we really have to support both ' ' and '\t'?
        std::vector<std::string> split = android::base::Split(std::string(public_key), " \t");
        uint8_t keybuf[ANDROID_PUBKEY_ENCODED_SIZE + 1];
        const std::string& pubkey = split[0];
        if (b64_pton(pubkey.c_str(), keybuf, sizeof(keybuf)) != ANDROID_PUBKEY_ENCODED_SIZE) {
            LOG(ERROR) << "Invalid base64 key " << pubkey;
            return true;
        }

        RSA* key = nullptr;
        if (!android_pubkey_decode(keybuf, ANDROID_PUBKEY_ENCODED_SIZE, &key)) {
            LOG(ERROR) << "Failed to parse key " << pubkey;
            return true;
        }

        bool verified = false;
        bssl::UniquePtr<EVP_PKEY> known_evp(EVP_PKEY_new());
        EVP_PKEY_set1_RSA(known_evp.get(), key);
        int cmp_result = EVP_PKEY_cmp(known_evp.get(), evp_pkey.get());
        if (cmp_result == 1) {
            DLOG(AUTH) << "Matched auth_key=" << public_key;
            verified = true;
        } else {
            DLOG(AUTH) << "auth_key doesn't match [" << public_key << "] EVP_PKEY_cmp returned "
                       << cmp_result;
        }
        RSA_free(key);
        if (verified) {
            *auth_key = public_key;
            authorized = true;
            return false;
        }

        return true;
    });

    return authorized ? 1 : 0;
}

void adbd_auth_tls_handshake(atransport* t) {
    if (rsa_pkey == nullptr) {
        // Generate a random RSA key to feed into the X509 certificate
        auto rsa_2048 = CreateRSA2048Key();
        CHECK(rsa_2048.has_value());
        rsa_pkey = EVP_PKEY_get1_RSA(rsa_2048->GetEvpPkey());
        CHECK(rsa_pkey);
    }

    void* arg = transport_to_callback_arg(t);
    auto connection = t->connection();
    std::thread([arg, connection]() {
        std::string auth_key;
        // To avoid blocking the fdevent thread, we run the handshake in a thread.
        bool connected = connection->DoTlsHandshake(rsa_pkey, &auth_key);

        // Move back to the fdevent thread to safely verify the transport's liveness
        // and update its state. All transport state mutations and the
        // transport_from_callback_arg() lookup must be performed on the looper
        // thread to ensure thread-safety and avoid race conditions with
        // transport destruction.
        fdevent_run_on_looper([arg, auth_key = std::move(auth_key), connected]() {
            atransport* t = transport_from_callback_arg(arg);
            if (!t) {
                if (connected) {
                    LOG(ERROR) << "TLS handshake succeeded for deleted transport, ignoring";
                }
                return;
            }

            if (!connected) {
                // Only allow one attempt at the handshake.
                t->Kick();
                return;
            }

            DLOG(AUTH) << "auth_key=" << auth_key;
            if (t->IsTcpDevice()) {
                t->auth_key = auth_key;
                adbd_wifi_secure_connect(t);
            } else {
                // TODO(505788736): This code is most likely dead.
                adbd_auth_verified(t);
                adbd_notify_framework_connected_key(t);
            }
        });
    }).detach();
}

uint64_t send_message_to_framework(adb::proto::AdbdToFrameworkMessage& packet) {
    if (!auth_ctx) {
        LOG(WARNING) << "auth_ctx is null, dropping message passed to framework";
        return 0;
    }

    static std::atomic<uint64_t> next_id(1);
    uint64_t id = next_id.fetch_add(1);
    packet.set_id(id);

    std::string payload;
    if (!packet.SerializeToString(&payload)) {
        LOG(ERROR) << "Failed to serialize AdbdToFrameworkMessage";
        return 0;
    }

    if (__builtin_available(android 38, *)) {
        adbd_auth_send_message(auth_ctx, reinterpret_cast<const uint8_t*>(payload.data()),
                               payload.size());
        return id;
    }
    LOG(WARNING) << "adbd_auth_send_message API not available, dropping message";
    return 0;
}
