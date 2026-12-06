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

// TODO: We should delete this logic when adbd is shipped to 37+ devices only.
#if defined(__ANDROID__)
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/thread_annotations.h>
#include "adb_mdns.h"
#include "adb_trace.h"
#include "daemon/mdns.h"
#include "mdnsd_client.h"

using namespace std::chrono_literals;

// All mdns operations MUST happen on the mDNS thread. This TU is mono-threaded.
// This is done so operations requested by Frameworks are executed in the order
// they were issued. As a result, there are no mutex to protect the datastructures.

// Bonjour handles for registered services.
static AdbMdnsdService* mdns_refs[kNumADBDNSServices] = {nullptr, nullptr, nullptr};

static std::vector<char> buildTxtRecord() {
    // See https://tools.ietf.org/html/rfc6763 for the format of DNS TXT record.
    std::vector<char> record;
    std::map<std::string, std::string> attributes;
    attributes["v"] = std::to_string(ADB_SECURE_SERVICE_VERSION);
    attributes["name"] = android::base::GetProperty("ro.product.model", "");
    attributes["api"] = android::base::GetProperty("ro.build.version.sdk_full", "");

    for (const auto& [key, val] : attributes) {
        const size_t length = key.length() + val.length() + 1;
        if (length > 255) {
            LOG(INFO) << "DNS TXT Record property " << key << "='" << val << "' is too large.";
            continue;
        }
        record.emplace_back(length);
        std::copy(key.begin(), key.end(), std::back_inserter(record));
        record.emplace_back('=');
        std::copy(val.begin(), val.end(), std::back_inserter(record));
    }
    return record;
}

static void register_mdns_service(int index, int port, const std::string& service_name) {
    if (mdns_refs[index] != nullptr) {
        LOG(ERROR) << "Unable to register mDNS service " << service_name << " (slot occupied)";
        return;
    }
    LOG(INFO) << "Registering mDNS service " << service_name << " via native UDS client";
    auto txtRecord = buildTxtRecord();
    mdns_refs[index] = new AdbMdnsdService();
    auto error = mdns_refs[index]->Register(service_name, kADBDNSServices[index], (uint16_t)port,
                                            (uint16_t)txtRecord.size(),
                                            txtRecord.empty() ? nullptr : txtRecord.data());
    if (error != AdbMdnsdErrorCode::kNoError) {
        LOG(ERROR) << "Could not register mDNS service " << kADBDNSServices[index] << ", error ("
                   << static_cast<int>(error) << ").";
        delete mdns_refs[index];
        mdns_refs[index] = nullptr;
    } else {
        DLOG(MDNS) << "adbd mDNS service " << kADBDNSServices[index] << " registered";
    }
}

static void unregister_mdns_service(int index) {
    DLOG(MDNS) << "Unregistering TLS service";
    if (mdns_refs[index] == nullptr) {
        return;
    }
    mdns_refs[index]->Unregister();
    delete mdns_refs[index];
    mdns_refs[index] = nullptr;
}

/**
 * All mdns operations happen on the same mdns thread.
 * This includes starting mdnsd, registering a service, and unregistering a service.
 * Tasks are pushed onto a FIFO and consumed by the mdns worker thread.
 */
class MdnsWorkerThread {
  public:
    static MdnsWorkerThread& Get() {
        static MdnsWorkerThread* worker = new MdnsWorkerThread();
        return *worker;
    }

    void AddTask(std::function<void()> task) {
        std::lock_guard<std::mutex> lock(worker_lock);
        tasks.push(std::move(task));
        cv.notify_one();
    }

  private:
    MdnsWorkerThread() {
        std::thread(&MdnsWorkerThread::Run, this).detach();

        // TODO Check if this is needed.
        //  If the process exists, all its fds will be closed, mdnsd will detect it and unregister
        //  the services.
        atexit(Teardown);
    }

    static void Teardown() {
        DLOG(MDNS) << "Tearing down mdns";
        MdnsWorkerThread::Get().AddTask([] {
            DLOG(MDNS) << "Unregistering tcp mDNS service";
            unregister_mdns_service(kADBTransportServiceRefIndex);
        });
        MdnsWorkerThread::Get().AddTask([] {
            DLOG(MDNS) << "Unregistering tls mDNS service";
            unregister_mdns_service(kADBSecureConnectServiceRefIndex);
        });
    }

    void EnsureMdnsdStarted() {
        if (android::base::GetProperty("init.svc.mdnsd", "") == "running") {
            return;
        }
        android::base::SetProperty("ctl.start", "mdnsd");
        if (!android::base::WaitForProperty("init.svc.mdnsd", "running", 5s)) {
            LOG(ERROR) << "Could not start mdnsd.";
        }
    }

    void Run() {
        // Make sure the adb wifi guid is generated.
        std::string guid = ReadDeviceGuid();
        CHECK(!guid.empty());

        while (true) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(worker_lock);
                android::base::ScopedLockAssertion assume_locked(worker_lock);
                cv.wait(lock, [this]() REQUIRES(worker_lock) { return !tasks.empty(); });
                task = tasks.front();
                tasks.pop();
            }

            EnsureMdnsdStarted();
            task();
        }
    }

    std::mutex worker_lock;
    std::condition_variable cv GUARDED_BY(worker_lock);
    std::queue<std::function<void()>> tasks GUARDED_BY(worker_lock);
};

void register_adb_tcp_pre37(int tcp_port) {
    MdnsWorkerThread::Get().AddTask([tcp_port] {
        std::string hostname = ReadDeviceGuid();
        DLOG(MDNS) << "Registering tcp service on port: " << tcp_port;
        register_mdns_service(kADBTransportServiceRefIndex, tcp_port, hostname);
    });
}

void register_adb_tls_pre37(const std::string& service_name, uint16_t tls_port) {
    MdnsWorkerThread::Get().AddTask([=] {
        DLOG(MDNS) << "Registering tls service (" << service_name << ") on port: " << tls_port;
        register_mdns_service(kADBSecureConnectServiceRefIndex, tls_port, service_name);
    });
}

void unregister_adb_tls_pre37() {
    MdnsWorkerThread::Get().AddTask([] {
        DLOG(MDNS) << "Unregistering tls service";
        unregister_mdns_service(kADBSecureConnectServiceRefIndex);
    });
}

#else
void register_adb_tcp_pre37(int tcp_port) {}
void register_adb_tls_pre37(const std::string& service_name, uint16_t tls_port) {}
void unregister_adb_tls_pre37() {}

#endif  // defined(__ANDROID__)
