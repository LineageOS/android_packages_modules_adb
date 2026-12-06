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

#include <CoreFoundation/CoreFoundation.h>

#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/usb/IOUSBLib.h>
#include <mach/mach_port.h>

#include <inttypes.h>
#include <stdio.h>

#include <atomic>
#include <chrono>
#include <format>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

#include <android-base/logging.h>
#include <android-base/thread_annotations.h>

#include "adb.h"
#include "adb_trace.h"
#include "adb_usb_descriptors.h"
#include "client/adbusb/adb_usb_connection.h"
#include "client/usb.h"
#include "sysdeps.h"
#include "transport.h"
#include "types.h"

using namespace std::chrono_literals;

// Constants for speeds
static constexpr uint64_t kSpeedLowMbps = 1;
static constexpr uint64_t kSpeedFullMbps = 12;

static constexpr uint64_t kSpeedSuperPlusBy2Mbps = 20000;

// Constants for BOS Descriptor
static constexpr uint8_t kUsbBOSDescriptorType = 15;

// USB 2.0 Spec Section 9.6.7: A string index of 0 means no string is present.
// It is also used to query the string descriptor for the array of supported LANGIDs.
static constexpr UInt8 kNoStringPresent = 0;

static uint64_t GetSpeedMbps(UInt8 devSpeed) {
    switch (devSpeed) {
        case 0:  // kUSBDeviceSpeedLow
            return kSpeedLowMbps;
        case 1:  // kUSBDeviceSpeedFull
            return kSpeedFullMbps;
        case 2:  // kUSBDeviceSpeedHigh
            return libadbusbconnection::kSpeedHighMbps;
#if defined(kUSBDeviceSpeedSuper)
        case kUSBDeviceSpeedSuper:
            return libadbusbconnection::kSpeedSuperMbps;
#elif MAC_OS_X_VERSION_MAX_ALLOWED >= 1080
        case 3:  // kUSBDeviceSpeedSuper
            return libadbusbconnection::kSpeedSuperMbps;
#endif
#if defined(kUSBDeviceSpeedSuperPlus)
        case kUSBDeviceSpeedSuperPlus:
            return libadbusbconnection::kSpeedSuperPlusMbps;
#elif MAC_OS_X_VERSION_MAX_ALLOWED >= 101200
        case 4:  // kUSBDeviceSpeedSuperPlus
            return libadbusbconnection::kSpeedSuperPlusMbps;
#endif
#if defined(kUSBDeviceSpeedSuperPlusBy2)
        case kUSBDeviceSpeedSuperPlusBy2:
            return kSpeedSuperPlusBy2Mbps;
#elif MAC_OS_X_VERSION_MAX_ALLOWED >= 101500
        case 5:  // kUSBDeviceSpeedSuperPlusBy2
            return kSpeedSuperPlusBy2Mbps;
#endif
        default:
            return libadbusbconnection::kSpeedHighMbps;
    }
}

// Helper to make IOKit C-style COM calls cleaner in C++
#define IOKIT_CALL(obj, method, ...) (*(obj))->method((obj), ##__VA_ARGS__)

class MacosAdbUsbConnection;

class MacosAdbUsbConnection : public AdbUsbNative {
  public:
    MacosAdbUsbConnection(IOUSBInterfaceInterface550** interface, UInt8 bulk_in, UInt8 bulk_out,
                          unsigned int zero_mask, uint64_t max_speed, uint64_t negotiated_speed)
        : interface_(interface),
          bulk_in_(bulk_in),
          bulk_out_(bulk_out),
          zero_mask_(zero_mask),
          max_speed_(max_speed),
          negotiated_speed_(negotiated_speed),
          dead_(false) {}

    ~MacosAdbUsbConnection() override {
        DLOG(USB) << "~MacosAdbUsbConnection()";
        Kick();
        // Release the interface here to prevent use-after-free if another thread
        // was blocked in Read/Write when Kick() was called.
        if (interface_ != nullptr) {
            IOKIT_CALL(interface_, Release);
            interface_ = nullptr;
        }
    }

    int Write(const void* data, int len) override;
    int Read(void* data, int len) override;
    uint64_t MaxSpeedMbps() override { return max_speed_; }
    uint64_t NegotiatedSpeedMbps() override { return negotiated_speed_; }
    void Reset() override;
    void Kick() override;

  private:
    IOUSBInterfaceInterface550** interface_;
    UInt8 bulk_in_;
    UInt8 bulk_out_;
    unsigned int zero_mask_;
    uint64_t max_speed_;
    uint64_t negotiated_speed_;
    std::atomic<bool> dead_;
};

static std::string darwinErrorToString(IOReturn result) {
    switch (result) {
        case kIOReturnSuccess:
            return "no error";
        case kIOReturnNotOpen:
            return "device not opened for exclusive access";
        case kIOReturnNoDevice:
            return "no connection to an IOService";
        case kIOUSBNoAsyncPortErr:
            return "no async port has been opened for interface";
        case kIOReturnExclusiveAccess:
            return "another process has device opened for exclusive access";
        case kIOUSBPipeStalled:
#if defined(kUSBHostReturnPipeStalled)
        case kUSBHostReturnPipeStalled:
#endif
            return "pipe is stalled";
        case kIOReturnError:
            return "could not establish a connection to the Darwin kernel";
        case kIOUSBTransactionTimeout:
            return "transaction timed out";
        case kIOReturnBadArgument:
            return "invalid argument";
        case kIOReturnAborted:
            return "transaction aborted";
        case kIOReturnNotResponding:
            return "device not responding";
        case kIOReturnOverrun:
            return "data overrun";
        case kIOReturnCannotWire:
            return "physical memory can not be wired down";
        case kIOReturnNoResources:
            return "out of resources";
        case kIOUSBHighSpeedSplitError:
            return "high speed split error";
        case kIOUSBUnknownPipeErr:
            return "pipe ref not recognized";
        default:
            return std::format("unknown error ({:#x})", result);
    }
}

int MacosAdbUsbConnection::Write(const void* data, int len) {
    IOReturn result;

    if (len == 0) {
        return 0;
    }

    if (dead_) {
        return -1;
    }

    if (interface_ == nullptr) {
        ELOG(USB) << "usb_write interface was null";
        return -1;
    }

    if (bulk_out_ == 0) {
        ELOG(USB) << "bulk_out endpoint not assigned";
        return -1;
    }

    result = IOKIT_CALL(interface_, WritePipe, bulk_out_, (void*)data, len);

    // Send a ZLP (Zero-Length packet) if needed
    if (result == kIOReturnSuccess && zero_mask_ != 0) {
        if (!(len & zero_mask_)) {
            result = IOKIT_CALL(interface_, WritePipe, bulk_out_, (void*)data, 0);
        }
    }

    if (result == kIOReturnSuccess) {
        return len;
    }

    ELOG(USB) << "usb_write failed with status: " << darwinErrorToString(result);
    return -1;
}

int MacosAdbUsbConnection::Read(void* data, int len) {
    IOReturn result;
    UInt32 numBytes = len;

    if (len == 0) {
        return 0;
    }

    if (dead_) {
        return -1;
    }

    if (interface_ == nullptr) {
        ELOG(USB) << "usb_read interface was null";
        return -1;
    }

    if (bulk_in_ == 0) {
        ELOG(USB) << "bulk_in endpoint not assigned";
        return -1;
    }

    result = IOKIT_CALL(interface_, ReadPipe, bulk_in_, data, &numBytes);

    if (result == kIOUSBPipeStalled) {
        ELOG(USB) << "Pipe stalled, clearing stall.\n";
        IOKIT_CALL(interface_, ClearPipeStall, bulk_in_);
        result = IOKIT_CALL(interface_, ReadPipe, bulk_in_, data, &numBytes);
    }

    if (result == kIOReturnSuccess) {
        return numBytes;
    }

    ELOG(USB) << "usb_read failed with status: " << darwinErrorToString(result);
    return -1;
}

void MacosAdbUsbConnection::Reset() {
    Kick();
}

void MacosAdbUsbConnection::Kick() {
    if (dead_.exchange(true)) {
        return;
    }
    if (interface_ == nullptr) {
        return;
    }

    DLOG(USB) << "Kicking USB device";

    // Abort pending I/O to unblock any threads stuck in Read/Write.
    if (bulk_in_ != 0) {
        IOKIT_CALL(interface_, AbortPipe, bulk_in_);
    }
    if (bulk_out_ != 0) {
        IOKIT_CALL(interface_, AbortPipe, bulk_out_);
    }
    IOKIT_CALL(interface_, USBInterfaceClose);
}

// Clears a STALL condition and synchronizes data sequence toggles between the host
// and the device. This is critical during initialization to ensure a clean slate,
// as residual state from an abruptly terminated prior connection could cause the
// first I/O operation to fail with kIOUSBPipeStalled.
static bool ClearPipeStallBothEnds(IOUSBInterfaceInterface550** interface, UInt8 bulkEp) {
    IOReturn rc = IOKIT_CALL(interface, ClearPipeStallBothEnds, bulkEp);
    if (rc != kIOReturnSuccess) {
        ELOG(USB) << "Could not clear pipe stall both ends: " << darwinErrorToString(rc);
        return false;
    }
    return true;
}

struct IOKitReleaser {
    template <typename T>
    void operator()(T** obj) const {
        IOKIT_CALL(obj, Release);
    }
};

template <typename T>
using IOKitGuard = std::unique_ptr<T, IOKitReleaser>;

struct IOKitCloser {
    template <typename T>
    void operator()(T** obj) const {
        IOKIT_CALL(obj, USBInterfaceClose);
    }
};

static uint64_t GetNegotiatedSpeed(IOUSBDeviceInterface500** dev) {
    UInt8 devSpeed = 0;
    if (IOKIT_CALL(dev, GetDeviceSpeed, &devSpeed) == kIOReturnSuccess) {
        return GetSpeedMbps(devSpeed);
    }
    return libadbusbconnection::kSpeedHighMbps;
}

static uint64_t GetMaxSpeed(IOUSBDeviceInterface500** dev, uint64_t negotiated_speed) {
    uint64_t max_speed = negotiated_speed;
    libadbusbconnection::BosDescriptor bos_header = {};
    IOUSBDevRequest bos_req = {};
    bos_req.bmRequestType = USBmakebmRequestType(kUSBIn, kUSBStandard, kUSBDevice);
    bos_req.bRequest = kUSBRqGetDescriptor;
    bos_req.wValue = (kUsbBOSDescriptorType << 8) | 0;
    bos_req.wIndex = 0;
    bos_req.pData = &bos_header;
    bos_req.wLength = sizeof(bos_header);

    IOReturn kr = IOKIT_CALL(dev, DeviceRequest, &bos_req);
    if (kr == kIOReturnSuccess && bos_req.wLenDone >= sizeof(bos_header)) {
        std::vector<uint8_t> bos_buffer(bos_header.wTotalLength);
        bos_req.pData = bos_buffer.data();
        bos_req.wLength = bos_buffer.size();
        kr = IOKIT_CALL(dev, DeviceRequest, &bos_req);
        if (kr == kIOReturnSuccess && bos_req.wLenDone >= sizeof(bos_header)) {
            max_speed = libadbusbconnection::CalculateMaxSpeedFromBos(bos_buffer.data(),
                                                                      bos_req.wLenDone);
        }
    }
    return max_speed;
}

// USB descriptors are limited to 255 bytes by the 1-byte bLength field.
// 128 UInt16 words (256 bytes) is exactly enough to hold any string descriptor.
constexpr size_t kUsbStringDescriptorMaxWords = 128;

static std::vector<UInt16> GetSupportedLanguages(IOUSBDeviceInterface500** dev) {
    std::vector<UInt16> supported_langs;
    UInt16 languages[kUsbStringDescriptorMaxWords] = {};

    IOUSBDevRequest req = {
            .bmRequestType = USBmakebmRequestType(kUSBIn, kUSBStandard, kUSBDevice),
            .bRequest = kUSBRqGetDescriptor,
            .wValue = static_cast<UInt16>((kUSBStringDesc << 8) | kNoStringPresent),
            .wIndex = 0,
            .wLength = sizeof(languages),
            .pData = languages,
    };

    kern_return_t kr = IOKIT_CALL(dev, DeviceRequest, &req);
    if (kr == kIOReturnSuccess && req.wLenDone > 0) {
        return libadbusbconnection::ParseUsbSupportedLanguages(
                reinterpret_cast<const uint8_t*>(languages), req.wLenDone);
    }
    return supported_langs;
}

static std::string GetStringDescriptor(IOUSBDeviceInterface500** dev,
                                       const std::vector<UInt16>& supported_langs, UInt8 index) {
    if (index == 0) {
        return "";
    }

    for (UInt16 lang : supported_langs) {
        UInt16 buffer[kUsbStringDescriptorMaxWords] = {};

        IOUSBDevRequest req = {
                .bmRequestType = USBmakebmRequestType(kUSBIn, kUSBStandard, kUSBDevice),
                .bRequest = kUSBRqGetDescriptor,
                .wValue = static_cast<UInt16>((kUSBStringDesc << 8) | index),
                .wIndex = lang,
                .wLength = sizeof(buffer),
                .pData = buffer,
        };

        kern_return_t kr = IOKIT_CALL(dev, DeviceRequest, &req);
        if (kr == kIOReturnSuccess && req.wLenDone > 0) {
            return libadbusbconnection::ParseUsbStringDescriptor(
                    reinterpret_cast<const uint8_t*>(buffer), req.wLenDone);
        }
    }
    return "";
}

static void ProcessUsbInterface(io_service_t usbInterface) {
    io_name_t interfaceName = "Unknown";
    IORegistryEntryGetName(usbInterface, interfaceName);

    IOCFPlugInInterface** plugInInterface = nullptr;
    SInt32 score;
    kern_return_t kr =
            IOCreatePlugInInterfaceForService(usbInterface, kIOUSBInterfaceUserClientTypeID,
                                              kIOCFPlugInInterfaceID, &plugInInterface, &score);
    IOObjectRelease(usbInterface);

    if (kr != kIOReturnSuccess || plugInInterface == nullptr) {
        ELOG(USB) << "Unable to create an interface plug-in (" << std::hex << kr << ")";
        return;
    }

    // Retrieve this interface handle
    IOUSBInterfaceInterface550** iface = nullptr;
    HRESULT result = IOKIT_CALL(plugInInterface, QueryInterface,
                                CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID550), (void**)&iface);
    IOKIT_CALL(plugInInterface, Release);
    if (result != 0 || iface == nullptr) {
        ELOG(USB) << "Couldn't query the interface (" << std::hex << result << ")";
        return;
    }
    IOKitGuard<IOUSBInterfaceInterface550*> iface_guard(iface);

    UInt8 if_class, subclass, protocol;
    kr = IOKIT_CALL(iface, GetInterfaceClass, &if_class);
    kr = IOKIT_CALL(iface, GetInterfaceSubClass, &subclass);
    kr = IOKIT_CALL(iface, GetInterfaceProtocol, &protocol);
    if (!is_adb_interface(if_class, subclass, protocol)) {
        DLOG(USB) << std::format(
                "Interface '{}' is not an ADB interface: class={}, subclass={}, protocol={}",
                interfaceName, if_class, subclass, protocol);
        return;
    }

    io_service_t usbDevice;
    kr = IOKIT_CALL(iface, GetDevice, &usbDevice);
    if (kr != kIOReturnSuccess || usbDevice == 0) {
        ELOG(USB) << "Couldn't grab device from interface (" << std::hex << kr << ")";
        return;
    }

    plugInInterface = nullptr;
    score = 0;
    kr = IOCreatePlugInInterfaceForService(usbDevice, kIOUSBDeviceUserClientTypeID,
                                           kIOCFPlugInInterfaceID, &plugInInterface, &score);
    IOObjectRelease(usbDevice);
    if (kr != kIOReturnSuccess || plugInInterface == nullptr) {
        ELOG(USB) << "Unable to create a device plug-in (" << std::hex << kr << ")";
        return;
    }

    IOUSBDeviceInterface500** dev = nullptr;
    result = IOKIT_CALL(plugInInterface, QueryInterface,
                        CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID500), (void**)&dev);
    IOKIT_CALL(plugInInterface, Release);
    if (result != 0 || dev == nullptr) {
        ELOG(USB) << "Couldn't create a device interface (" << std::hex << result << ")";
        return;
    }
    IOKitGuard<IOUSBDeviceInterface500*> dev_guard(dev);

    UInt16 vendor, product;
    uint32_t locationId;
    kr = IOKIT_CALL(dev, GetDeviceVendor, &vendor);
    kr = IOKIT_CALL(dev, GetDeviceProduct, &product);
    kr = IOKIT_CALL(dev, GetLocationID, &locationId);
    std::string devpath;
    if (kr == kIOReturnSuccess) {
        devpath = std::format("usb:{}X", locationId);
    }

    UInt8 serialIndex = kNoStringPresent;
    kr = IOKIT_CALL(dev, USBGetSerialNumberStringIndex, &serialIndex);

    std::string serial;
    if (kr == kIOReturnSuccess && serialIndex != kNoStringPresent) {
        std::vector<UInt16> supported_langs = GetSupportedLanguages(dev);
        serial = GetStringDescriptor(dev, supported_langs, serialIndex);
    }

    if (serial.empty()) {
        DLOG(USB) << "Device with empty serial is unexpected";
    }

    uint64_t negotiated_speed = GetNegotiatedSpeed(dev);
    uint64_t max_speed = GetMaxSpeed(dev, negotiated_speed);

    DLOG(USB) << std::format("Found interface='{}' vid={:04x} pid={:04x} serial={}", interfaceName,
                             vendor, product, serial);
    if (devpath.empty()) {
        devpath = serial;
    }
    if (libadbusbconnection::is_known_device(serial)) {
        DLOG(USB) << "Ignoring known device with serial: " << serial;
        return;
    }

    if (!transport_server_owns_device(devpath, serial)) {
        DLOG(USB) << std::format(
                "ignoring device: not owned by this server dev_path: '{}', serial: '{}'", devpath,
                serial);
        return;
    }

    IOUSBInterfaceInterface550** interface550 = iface;
    kr = IOKIT_CALL(interface550, USBInterfaceOpen);
    if (kr != kIOReturnSuccess) {
        ELOG(USB) << "Could not open interface: " << std::hex << kr;
        return;
    }
    std::unique_ptr<std::remove_pointer_t<decltype(interface550)>, IOKitCloser> interface550_guard(
            interface550);

    UInt8 interfaceNumEndpoints;
    kr = IOKIT_CALL(interface550, GetNumEndpoints, &interfaceNumEndpoints);
    if (kr != kIOReturnSuccess) {
        ELOG(USB) << "Unable to get number of endpoints: " << std::hex << kr;
        return;
    }

    UInt8 bulkIn = 0;
    UInt8 bulkOut = 0;
    unsigned int zero_mask = 0;

    for (UInt8 endpoint = 1; endpoint <= interfaceNumEndpoints; ++endpoint) {
        IOUSBEndpointProperties properties = {.bVersion = kUSBEndpointPropertiesVersion3};
        kr = IOKIT_CALL(interface550, GetPipePropertiesV3, endpoint, &properties);
        if (kr != kIOReturnSuccess) {
            ELOG(USB) << "GetPipePropertiesV3 error: " << darwinErrorToString(kr);
            continue;
        }

        if (properties.bTransferType != kUSBBulk) {
            continue;
        }

        if (properties.bDirection == kUSBIn) {
            if (!ClearPipeStallBothEnds(interface550, endpoint)) {
                ELOG(USB) << "Failed to clear bulkIn pipe stall";
                continue;
            }
            bulkIn = endpoint;
        } else if (properties.bDirection == kUSBOut) {
            if (!ClearPipeStallBothEnds(interface550, endpoint)) {
                ELOG(USB) << "Failed to clear bulkOut pipe stall";
                continue;
            }
            bulkOut = endpoint;
            zero_mask = properties.wMaxPacketSize - 1;
        }
    }

    if (bulkIn == 0 || bulkOut == 0) {
        ELOG(USB) << "Could not find bulk in or bulk out pipe.";
        return;
    }

    DLOG(USB) << "Creating MacosAdbUsbConnection with attributes:";
    DLOG(USB) << "  devpath: " << devpath;
    DLOG(USB) << "  bulk_in: " << (int)bulkIn;
    DLOG(USB) << "  bulk_out: " << (int)bulkOut;
    DLOG(USB) << "  max_speed: " << max_speed;
    DLOG(USB) << "  negotiated_speed: " << negotiated_speed;

    auto* macos_conn = new MacosAdbUsbConnection(interface550, bulkIn, bulkOut, zero_mask,
                                                 max_speed, negotiated_speed);

    // The interface is now owned by MacosAdbUsbConnection. Disable the scope guards.
    iface_guard.release();
    interface550_guard.release();

    auto bc = std::make_unique<AdbUsbConnection>(std::unique_ptr<AdbUsbNative>(macos_conn));
    auto connection = std::make_shared<BlockingConnectionAdapter>(std::move(bc));
    register_libusb_transport(connection, serial.c_str(), devpath.c_str(), 1);
}

static void AndroidInterfaceAddedCallback(void*, io_iterator_t iterator) {
    io_service_t usbInterface;
    while ((usbInterface = IOIteratorNext(iterator))) {
        ProcessUsbInterface(usbInterface);
    }
}

// Use RAII to guarantee we call device_scan_completed even if we encounter errors
struct ScanCompleteNotifier {
    ~ScanCompleteNotifier() { adb_notify_device_scan_complete(); }
};

static void SetupAndScan() {
    ScanCompleteNotifier notifier;

    IONotificationPortRef notifyPort = IONotificationPortCreate(kIOMainPortDefault);
    if (!notifyPort) {
        ELOG(USB) << "IONotificationPortCreate failed";
        return;
    }

    CFRunLoopSourceRef runLoopSource = IONotificationPortGetRunLoopSource(notifyPort);
    CFRunLoopAddSource(CFRunLoopGetCurrent(), runLoopSource, kCFRunLoopDefaultMode);

    // We want to get all USB connection events
    CFMutableDictionaryRef matchingDict = IOServiceMatching(kIOUSBInterfaceClassName);
    if (matchingDict == nullptr) {
        ELOG(USB) << "couldn't create USB matching dictionary";
        return;
    }

    io_iterator_t iter = 0;
    kern_return_t kr =
            IOServiceAddMatchingNotification(notifyPort, kIOFirstMatchNotification, matchingDict,
                                             AndroidInterfaceAddedCallback, nullptr, &iter);

    if (kr != KERN_SUCCESS) {
        ELOG(USB) << "failed to add matching notification";
        return;
    }

    // IOServiceAddMatchingNotification immediately populates the iterator with already-connected
    // devices. We must manually drain this iterator to process existing devices AND to arm the
    // notification for future hotplug events.
    AndroidInterfaceAddedCallback(nullptr, iter);
}

// The RunLoopThread is here to detect hotplug events
static void RunLoopThread() {
    adb_thread_setname("RunLoop");
    DLOG(USB) << "RunLoopThread started";

    SetupAndScan();

    // Block forever, waiting for device plug events
    DLOG(USB) << "RunLoopThread running";
    CFRunLoopRun();
    DLOG(USB) << "RunLoopThread exited";
}

namespace libadbusbconnection {
void init() {
    DLOG(USB) << "Initializing libadbusbconnection for macOS";
    std::thread(RunLoopThread).detach();
}
}  // namespace libadbusbconnection