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

// Windows header needs to be apart from the other windows header. This is to prevent the
// auto-formater to sort them alphabetically. That would put windows.h at the bottom and break
// the build (windows.h needs to be the first header, other api headers depend on it).
#include <windows.h>

#include <cfgmgr32.h>
#include <combaseapi.h>
#include <dbt.h>
#include <initguid.h>
#include <usbioctl.h>
#include <usbiodef.h>
#include <winioctl.h>
#include <winusb.h>

#include <stdio.h>
#include <format>
#include <iostream>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <android-base/errors.h>
#include <android-base/utf8.h>

#include "adb.h"
#include "adb_trace.h"
#include "adb_usb_interface.h"
#include "client/adbusb/adb_usb_connection.h"
#include "client/usb.h"
#include "transport.h"
#include "types.h"
#include "usb_windows_guid.h"

// Setupapi macros conflict with android-base/logging.h. We need to put it at the end.
#include <setupapi.h>

// To emit requests for descriptors (string, device, interface), we use a special "language" value
// of zero.
static constexpr int kDescriptorRequest = 0;

// Returns the Android USB device interface GUID.
static const GUID& GetAndroidUsbGuid() {
    static GUID guid = [] {
        // Convert to wstring.
        std::wstring wide;
        if (!android::base::UTF8ToWide(ADB_WINDOWS_USB_CLASS_ID_STR, &wide)) {
            LOG(FATAL) << "Failed to convert Android USB GUID string to wide";
        }

        // Convert wstring to GUID.
        GUID g{};
        if (HRESULT hr = IIDFromString(wide.c_str(), &g); hr != S_OK) {
            LOG(FATAL) << "IIDFromString failed for Android USB GUID (hr=" << hr << ")";
        }

        return g;
    }();
    return guid;
}

class WindowsAdbUsbConnection : public AdbUsbNative {
  public:
    WindowsAdbUsbConnection(std::string device_path, HANDLE device_handle,
                            WINUSB_INTERFACE_HANDLE parent_handle,
                            WINUSB_INTERFACE_HANDLE adb_handle, uint8_t bulk_in_pipe,
                            uint8_t bulk_out_pipe, uint64_t max_speed, uint64_t negotiated_speed)
        : device_path_(device_path),
          device_handle_(device_handle),
          parent_handle_(parent_handle),
          adb_handle_(adb_handle),
          bulk_in_pipe_(bulk_in_pipe),
          bulk_out_pipe_(bulk_out_pipe),
          max_speed_(max_speed),
          negotiated_speed_(negotiated_speed) {}

    ~WindowsAdbUsbConnection() {
        DLOG(USB) << "~WindowsAdbUsbConnection()";
        Kick();
    }

    int Write(const void* data, int len) override;
    int Read(void* data, int len) override;
    uint64_t MaxSpeedMbps() override;
    uint64_t NegotiatedSpeedMbps() override;
    void Reset() override;
    void Kick() override;

  private:
    std::string device_path_;
    HANDLE device_handle_;

    // We have two handles because WinUSB may bind to the primary interface if no composite
    // driver was loaded and the device was not broken down. In that case, a single WinUSB
    // driver is bound to the whole device. Opening the device handle gives the primary
    // interface, and we must manually switch WinUSB internal state when we iterate over them.
    // Additionally, the parent handle must remain open while the ADB handle is opened.
    WINUSB_INTERFACE_HANDLE parent_handle_;
    WINUSB_INTERFACE_HANDLE adb_handle_;
    unsigned char bulk_in_pipe_;
    unsigned char bulk_out_pipe_;
    uint64_t max_speed_;
    uint64_t negotiated_speed_;
};

static std::ostream& operator<<(std::ostream& os, const USB_INTERFACE_DESCRIPTOR& desc) {
    return os << "bInterfaceNumber=" << (int)desc.bInterfaceNumber
              << ", bAlternateSetting=" << (int)desc.bAlternateSetting
              << ", bNumEndpoints=" << (int)desc.bNumEndpoints
              << ", bInterfaceClass=" << (int)desc.bInterfaceClass
              << ", bInterfaceSubClass=" << (int)desc.bInterfaceSubClass
              << ", bInterfaceProtocol=" << (int)desc.bInterfaceProtocol;
}

// Retrieve the last error and convert it to a string
static std::string GetLastErrorString() {
    DWORD dwErrorCode = GetLastError();
    return std::format("Error [{}]: {}", dwErrorCode,
                       android::base::SystemErrorCodeToString(dwErrorCode));
}

// Convert a wide character string to a UTF-8 string
static std::string WideToUTF8(const wchar_t* wstr, size_t len) {
    if (!wstr || len == 0) {
        return "";
    }
    std::string result;
    android::base::WideToUTF8(wstr, len, &result);
    return result;
}

// Convenience struct to leverage RAII and automatically free resources.
struct HandleDeleter {
    void operator()(HANDLE h) const {
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
    }
};

// Convenience struct to leverage RAII and automatically free resources.
struct WinUsbHandleDeleter {
    void operator()(WINUSB_INTERFACE_HANDLE h) const { WinUsb_Free(h); }
};

struct DevInfoDeleter {
    void operator()(HDEVINFO h) const {
        if (h != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(h);
    }
};

// Helper function to dynamically retrieve a string descriptor without hardcoding large buffers.
static std::vector<uint8_t> get_string_descriptor_bytes(WINUSB_INTERFACE_HANDLE winusb_handle,
                                                        UCHAR index, USHORT language_id) {
    USB_COMMON_DESCRIPTOR header = {};
    ULONG transferred = 0;

    // Read the first 2 bytes to get the full bLength.
    if (!WinUsb_GetDescriptor(winusb_handle, USB_STRING_DESCRIPTOR_TYPE, index, language_id,
                              (PUCHAR)&header, sizeof(header), &transferred)) {
        DLOG(USB) << "Failed to get string descriptor header (index: " << (int)index
                  << ", language: " << language_id << "): " << GetLastErrorString();
        return {};
    }

    if (transferred < sizeof(header) || header.bLength < 2) {
        DLOG(USB) << "String descriptor header is too small or malformed (index: " << (int)index
                  << ", language: " << language_id << ", length: " << (int)header.bLength << ")";
        return {};
    }

    std::vector<uint8_t> buffer(header.bLength);
    if (!WinUsb_GetDescriptor(winusb_handle, USB_STRING_DESCRIPTOR_TYPE, index, language_id,
                              buffer.data(), (ULONG)buffer.size(), &transferred)) {
        DLOG(USB) << "Failed to get full string descriptor (index: " << (int)index
                  << ", language: " << language_id << "): " << GetLastErrorString();
        return {};
    }

    return buffer;
}

// Return the list of supported languages on that device. This is necessary when querying the
// String Descriptor (we need to specify what language to use). In practice, devices only support
// one language (english).
static std::vector<USHORT> get_supported_languages(WINUSB_INTERFACE_HANDLE winusb_handle) {
    auto buffer = get_string_descriptor_bytes(winusb_handle, 0, kDescriptorRequest);

    if (buffer.size() < 4) {
        DLOG(USB) << "Failed to get supported languages: descriptor too small (size: "
                  << buffer.size() << ")";
        return {};
    }

    PUSB_STRING_DESCRIPTOR string_desc = (PUSB_STRING_DESCRIPTOR)buffer.data();
    constexpr size_t header_size = sizeof(USB_COMMON_DESCRIPTOR);
    int num_langs = (string_desc->bLength - header_size) / sizeof(USHORT);
    USHORT* lang_ptr = (USHORT*)string_desc->bString;
    return std::vector<USHORT>(lang_ptr, lang_ptr + num_langs);
}

// To retrieve the theoretical maximum speed supported by the device, we just rely on the
// BOS descriptors capabilities. If we see SS+, that means 10000. If we see SS, that means 5000.
// We fall back to USB2 speed (480). Zero means we failed to retrieve the speed.
static uint64_t GetMaxSpeed(WINUSB_INTERFACE_HANDLE hInterface) {
    USB_BOS_DESCRIPTOR bosHeader = {0};
    ULONG transferred = 0;

    // Get the BOS header to find out the total length of all capability descriptors
    if (!WinUsb_GetDescriptor(hInterface, USB_BOS_DESCRIPTOR_TYPE, 0, 0, (PUCHAR)&bosHeader,
                              sizeof(bosHeader), &transferred)) {
        DLOG(USB) << "Failed to get BOS header. Error: " << GetLastErrorString();
        return 0;
    }

    // Read the entire BOS block
    std::vector<uint8_t> bosBuffer(bosHeader.wTotalLength);
    if (!WinUsb_GetDescriptor(hInterface, USB_BOS_DESCRIPTOR_TYPE, 0, 0, bosBuffer.data(),
                              (ULONG)bosBuffer.size(), &transferred)) {
        DLOG(USB) << "Failed to get full BOS descriptor. Error: " << GetLastErrorString();
        return 0;
    }

    // TODO: Move this parsing to OS agnostic layer and add unit tests for it. This is not
    // done now to reduce the volume of code to review. This code is also not resilient to
    // malformed BOS descriptors but is enough to get us started.

    // Parse the descriptors
    uint8_t* ptr = bosBuffer.data();
    uint8_t* end = ptr + transferred;

    if (transferred < sizeof(USB_BOS_DESCRIPTOR)) {
        DLOG(USB) << "BOS descriptor too small. Malformed.";
        return 480;
    }

    // Skip the BOS header itself
    ptr += sizeof(USB_BOS_DESCRIPTOR);

    while (ptr < end) {
        size_t remaining_data = static_cast<size_t>(end - ptr);

        if (remaining_data < sizeof(USB_COMMON_DESCRIPTOR)) {
            DLOG(USB) << "BOS descriptor parsing reached end prematurely. Breaking";
            break;
        }

        PUSB_DEVICE_CAPABILITY_DESCRIPTOR cap = (PUSB_DEVICE_CAPABILITY_DESCRIPTOR)ptr;

        if (cap->bLength == 0) {
            DLOG(USB) << "Received BOS capability descriptor with length 0. This is malformed. "
                         "Breaking";
            break;
        }

        if (cap->bLength > remaining_data) {
            DLOG(USB) << "BOS capability descriptor length overflow. This is malformed. Breaking";
            break;
        }

        if (cap->bDescriptorType == USB_DEVICE_CAPABILITY_DESCRIPTOR_TYPE && cap->bLength >= 3) {
            if (cap->bDevCapabilityType == USB_DEVICE_CAPABILITY_SUPERSPEEDPLUS_USB) {
                return 10000;
            } else if (cap->bDevCapabilityType == USB_DEVICE_CAPABILITY_SUPERSPEED_USB) {
                return 5000;
            }
        }
        ptr += cap->bLength;  // Move to next descriptor
    }

    return 0;
}

// Return a string descriptor for the given index. If the index is 0, return an empty string.
// This is how we retrieve the serial number, manufacturer, and product name from the device.
static std::string get_string_descriptor(WINUSB_INTERFACE_HANDLE winusb_handle,
                                         std::vector<USHORT>& supported_langs, UCHAR index) {
    if (index == 0) {
        return "";
    }

    std::vector<uint8_t> buffer;
    for (auto& language : supported_langs) {
        buffer = get_string_descriptor_bytes(winusb_handle, index, language);
        if (!buffer.empty()) {
            break;
        }
    }

    if (buffer.size() <= 2) {
        DLOG(USB) << "Failed to get valid string descriptor for index " << (int)index;
        return "";
    }

    PUSB_STRING_DESCRIPTOR string_desc = (PUSB_STRING_DESCRIPTOR)buffer.data();
    constexpr size_t header_size = sizeof(USB_COMMON_DESCRIPTOR);
    int len = (string_desc->bLength - header_size) / sizeof(WCHAR);
    return WideToUTF8(string_desc->bString, len);
}

int WindowsAdbUsbConnection::Write(const void* data, int len) {
    ULONG bytes_written = 0;
    if (!WinUsb_WritePipe(adb_handle_, bulk_out_pipe_, (PUCHAR)data, len, &bytes_written,
                          nullptr)) {
        DLOG(USB) << "usb_write failed: " << GetLastErrorString();
        return -1;
    }

    // We don't implement zlp packets here (see docs/dev/zero_length_packets.md). Normally we
    // would be sending an empty packet when the size of the payload is a multiple of the
    // endpoint capacity. Instead we ask WinUSB to do it for us with SHORT_PACKET_TERMINATE
    // option on the out pipe.

    DLOG(USB) << "Send " << bytes_written << " bytes";
    return bytes_written;
}

int WindowsAdbUsbConnection::Read(void* data, int len) {
    DLOG(USB) << "Reading...";
    ULONG bytes_read = 0;
    if (!WinUsb_ReadPipe(adb_handle_, bulk_in_pipe_, (PUCHAR)data, len, &bytes_read, nullptr)) {
        DLOG(USB) << "usb_read failed: " << GetLastErrorString();
        return -1;
    }
    DLOG(USB) << "Read " << bytes_read << " bytes";
    return bytes_read;
}

void WindowsAdbUsbConnection::Reset() {
    DLOG(USB) << "Resetting USB device" << device_path_;
    Kick();
}

void WindowsAdbUsbConnection::Kick() {
    DLOG(USB) << "Kicking USB device";
    if (adb_handle_) {
        DLOG(USB) << "Freeing adb handle";
        if (adb_handle_ != parent_handle_) {
            WinUsb_Free(adb_handle_);
        }
        adb_handle_ = nullptr;
    }
    if (parent_handle_) {
        DLOG(USB) << "Freeing parent handle";
        WinUsb_Free(parent_handle_);
        parent_handle_ = nullptr;
    }
    if (device_handle_ != INVALID_HANDLE_VALUE && device_handle_ != nullptr) {
        DLOG(USB) << "Closing device handle";
        CloseHandle(device_handle_);
        device_handle_ = INVALID_HANDLE_VALUE;
    }
}

uint64_t WindowsAdbUsbConnection::MaxSpeedMbps() {
    return max_speed_;
}

uint64_t WindowsAdbUsbConnection::NegotiatedSpeedMbps() {
    return negotiated_speed_;
}

// Some operations require to use the device instance id instead of the device path.
// We should have been able to use Windows 8's PnP Configuration Manager API: with
// (CM_Get_Device_Interface_Property with DEVPKEY_Device_InstanceId). But we can't.
// This is not supported by our version of minGW. We need to go the long setupapi way.
static std::string get_instanceId_from_path(const char* devicePath) {
    std::string instanceId = "";

    // Create an empty Device Information Set
    // DIGCF_DEVICEINTERFACE | DIGCF_ALLCLASSES tells Windows to look at all interfaces
    HDEVINFO hDevInfo = SetupDiGetClassDevsA(nullptr, nullptr, nullptr,
                                             DIGCF_ALLCLASSES | DIGCF_DEVICEINTERFACE);

    if (hDevInfo == INVALID_HANDLE_VALUE) {
        DLOG(USB) << "SetupDiGetClassDevsA failed: " << GetLastErrorString();
        return "";
    }

    SP_DEVICE_INTERFACE_DATA interfaceData;
    interfaceData.cbSize = sizeof(SP_DEVICE_INTERFACE_DATA);

    // Open the specific interface based on the path string
    // This "imports" the device path into our Info Set and links it to a Device Info element
    if (SetupDiOpenDeviceInterfaceA(hDevInfo, devicePath, 0, &interfaceData)) {
        SP_DEVINFO_DATA devInfoData;
        devInfoData.cbSize = sizeof(SP_DEVINFO_DATA);

        // Get the "Interface Detail"
        // We don't actually care about the path again, but this call populates
        // the 'devInfoData' structure, which represents the physical device.
        if (SetupDiGetDeviceInterfaceDetailA(hDevInfo, &interfaceData, nullptr, 0, nullptr,
                                             &devInfoData)) {
            // This call is expected to fail with ERROR_INSUFFICIENT_BUFFER;
            // the devInfoData is still populated.
        }

        // Finally, get the Instance ID string from the devInfoData
        char szInstanceId[MAX_DEVICE_ID_LEN];
        if (SetupDiGetDeviceInstanceIdA(hDevInfo, &devInfoData, szInstanceId, MAX_DEVICE_ID_LEN,
                                        nullptr)) {
            instanceId = szInstanceId;
        }
    }

    SetupDiDestroyDeviceInfoList(hDevInfo);
    return instanceId;
}

// To retrieve the negotiated speed, we start from the device path, retrieve its device instance id.
// get the USB hub connected to that device, get the port number, and finally get the speed of
// that hub/port.
static uint64_t GetNegotiatedSpeed(const char* devicePath) {
    // These API do not work with a device path but with device Instance ID. Retrieve it.
    auto deviceInstanceId = get_instanceId_from_path(devicePath);
    DEVINST devInst;
    CONFIGRET cr;
    if ((cr = CM_Locate_DevNodeA(&devInst, (DEVINSTID_A)deviceInstanceId.c_str(),
                                 CM_LOCATE_DEVNODE_NORMAL)) != CR_SUCCESS) {
        DLOG(USB) << "Could not locate device node. CR: " << cr;
        return 0;
    }

    // Get Port Number (Address)
    ULONG portNumber = 0;
    DWORD propertySize = sizeof(portNumber);
    if ((cr = CM_Get_DevNode_Registry_PropertyA(devInst, CM_DRP_ADDRESS, nullptr, &portNumber,
                                                &propertySize, 0)) != CR_SUCCESS) {
        DLOG(USB) << "Could not get port number. CR: " << cr;
        return 0;
    }

    // Get Parent Hub
    DEVINST parentDevInst;
    if ((cr = CM_Get_Parent(&parentDevInst, devInst, 0)) != CR_SUCCESS) {
        DLOG(USB) << "Could not get parent hub. CR: " << cr;
        return 0;
    }

    char parentId[MAX_DEVICE_ID_LEN];
    if ((cr = CM_Get_Device_IDA(parentDevInst, parentId, MAX_DEVICE_ID_LEN, 0)) != CR_SUCCESS) {
        DLOG(USB) << "Could not get parent ID. CR: " << cr;
        return 0;
    }

    // Open hub Device Info
    std::unique_ptr<void, DevInfoDeleter> hub_device_info(SetupDiGetClassDevsA(
            &GUID_DEVINTERFACE_USB_HUB, parentId, nullptr, DIGCF_DEVICEINTERFACE | DIGCF_PRESENT));

    if (hub_device_info.get() == INVALID_HANDLE_VALUE) {
        DLOG(USB) << "Could not open hub: " << GetLastErrorString();
        return 0;
    }

    // Enumerate Interface
    SP_DEVICE_INTERFACE_DATA interfaceData = {sizeof(SP_DEVICE_INTERFACE_DATA)};
    if (!SetupDiEnumDeviceInterfaces(hub_device_info.get(), nullptr, &GUID_DEVINTERFACE_USB_HUB, 0,
                                     &interfaceData)) {
        DLOG(USB) << "Failed to enum hub interfaces: " << GetLastErrorString();
        return 0;
    }

    // Do a "dry-run" to get the size of data to be returned.
    DWORD requiredSize = 0;
    if (!SetupDiGetDeviceInterfaceDetailA(hub_device_info.get(), &interfaceData, nullptr, 0,
                                          &requiredSize, nullptr)) {
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
            DLOG(USB) << "Error in querying interface detail dry-run: " << GetLastErrorString();
            return 0;
        }
    }

    // Do the "real" call now. Set vector size to what the "dry-run" returned.
    std::vector<char> detailBuffer(requiredSize);
    auto detailData = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_A>(detailBuffer.data());
    detailData->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);

    if (!SetupDiGetDeviceInterfaceDetailA(hub_device_info.get(), &interfaceData, detailData,
                                          requiredSize, nullptr, nullptr)) {
        DLOG(USB) << "Failed to get device interface detail: " << GetLastErrorString();
        return 0;
    }

    // Open the USB Hub
    std::unique_ptr<void, HandleDeleter> hub_handle(
            CreateFileA(detailData->DevicePath, GENERIC_WRITE, FILE_SHARE_WRITE, nullptr,
                        OPEN_EXISTING, 0, nullptr));

    if (hub_handle.get() == INVALID_HANDLE_VALUE) {
        DLOG(USB) << "Failed to open hub handle.";
        return 0;
    }

    // Finally, query the speed of that hub port.
    USB_NODE_CONNECTION_INFORMATION_EX_V2 connInfo = {0};
    connInfo.ConnectionIndex = portNumber;
    connInfo.Length = sizeof(USB_NODE_CONNECTION_INFORMATION_EX_V2);
    connInfo.SupportedUsbProtocols.Usb300 = 1;

    DWORD bytesReturned;
    if (!DeviceIoControl(hub_handle.get(), IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX_V2,
                         &connInfo, sizeof(connInfo), &connInfo, sizeof(connInfo), &bytesReturned,
                         nullptr)) {
        DLOG(USB) << "DeviceIoControl failed: " << GetLastErrorString();
        return 0;
    }

    if (connInfo.Flags.DeviceIsOperatingAtSuperSpeedPlusOrHigher) {
        return 10000;
    }

    if (connInfo.Flags.DeviceIsOperatingAtSuperSpeedOrHigher) {
        return 5000;
    }

    return 480;
}

// In the case where WinUSB was loaded for the whole device (consequence of Microsoft Object
// Descriptor) the primary handle is bound to interface 0. This function allows to get the correct
// handle for the ADB interface.
static WINUSB_INTERFACE_HANDLE GetAssociatedWinUsbHandle(WINUSB_INTERFACE_HANDLE primary_handle,
                                                         uint8_t target_interface_number,
                                                         uint8_t num_interfaces) {
    USB_INTERFACE_DESCRIPTOR interface_descriptor;

    // Check if the primary handle is already bound to the target interface.
    if (WinUsb_QueryInterfaceSettings(primary_handle, 0, &interface_descriptor)) {
        if (interface_descriptor.bInterfaceNumber == target_interface_number) {
            VLOG(USB) << "Primary WinUSB handle already bound to ADB interface.";
            return primary_handle;
        }
    }

    if (num_interfaces <= 1) {
        return nullptr;
    }

    // Otherwise, search through associated interfaces.
    for (UCHAR index = 0; index < num_interfaces - 1; index++) {
        WINUSB_INTERFACE_HANDLE temp_handle;
        if (!WinUsb_GetAssociatedInterface(primary_handle, index, &temp_handle)) {
            break;
        }
        if (WinUsb_QueryInterfaceSettings(temp_handle, 0, &interface_descriptor)) {
            if (interface_descriptor.bInterfaceNumber == target_interface_number) {
                VLOG(USB) << "Found ADB interface in associated interface index " << (int)index;
                return temp_handle;
            }
        }
        WinUsb_Free(temp_handle);
    }

    return nullptr;
}

// Windows can send multiple DBT_DEVICEARRIVAL events for the exact same USB interface during
// complex hardware enumerations. If we don't deduplicate them here, we will enqueue multiple
// identical atransport objects onto the fdevent loop, causing transient duplicate device
// errors.
static bool is_known_device(const std::string& serial) {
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

static void process_usb_device(const std::string& device_path) {
    DLOG(USB) << "Processing USB device: " << device_path;

    std::unique_ptr<void, HandleDeleter> device_handle(CreateFileA(
            device_path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));

    if (device_handle.get() == INVALID_HANDLE_VALUE) {
        DLOG(USB) << "Failed to open device handle for " << device_path << ": "
                  << GetLastErrorString();
        return;
    }

    WINUSB_INTERFACE_HANDLE temp_winusb_handle;
    if (!WinUsb_Initialize(device_handle.get(), &temp_winusb_handle)) {
        DLOG(USB) << "WinUsb_Initialize failed for " << device_path << ": " << GetLastErrorString();
        return;
    }
    std::unique_ptr<void, WinUsbHandleDeleter> parent_handle(temp_winusb_handle);

    uint64_t negotiated_speed = GetNegotiatedSpeed(device_path.c_str());
    uint64_t max_speed = GetMaxSpeed(parent_handle.get());
    std::vector<USHORT> supported_langs = get_supported_languages(parent_handle.get());

    // Get the device descriptor to find string indices
    USB_DEVICE_DESCRIPTOR device_desc;
    ULONG length = 0;
    if (!WinUsb_GetDescriptor(parent_handle.get(), USB_DEVICE_DESCRIPTOR_TYPE, 0,
                              kDescriptorRequest, (PUCHAR)&device_desc, sizeof(device_desc),
                              &length)) {
        DLOG(USB) << "Failed to get device descriptor: " << GetLastErrorString();
        return;
    }

    std::string serial =
            get_string_descriptor(parent_handle.get(), supported_langs, device_desc.iSerialNumber);

    if (serial.empty()) {
        WLOG(USB) << "Device with empty serial number is unexpected: " << device_path;
    }

    if (is_known_device(serial)) {
        DLOG(USB) << "Ignoring known device with serial: " << serial;
        return;
    }

    // Get the configuration descriptor header to know how much to allocate.
    USB_CONFIGURATION_DESCRIPTOR config_header;
    ULONG bytes_returned;
    if (!WinUsb_GetDescriptor(parent_handle.get(), USB_CONFIGURATION_DESCRIPTOR_TYPE, 0,
                              kDescriptorRequest, (PUCHAR)&config_header, sizeof(config_header),
                              &bytes_returned)) {
        DLOG(USB) << "Failed to get configuration descriptor header: " << GetLastErrorString();
        return;
    }

    // Allocate and get the full configuration descriptor.
    std::vector<UCHAR> buffer(config_header.wTotalLength);
    PUSB_CONFIGURATION_DESCRIPTOR config_desc = (PUSB_CONFIGURATION_DESCRIPTOR)buffer.data();
    if (!WinUsb_GetDescriptor(parent_handle.get(), USB_CONFIGURATION_DESCRIPTOR_TYPE, 0,
                              kDescriptorRequest, buffer.data(), (ULONG)buffer.size(),
                              &bytes_returned)) {
        DLOG(USB) << "Failed to get full configuration descriptor: " << GetLastErrorString();
        return;
    }

    // TODO: This should be in the OS agnostic layer. This CL is already very large, do it
    // here for now. This code is also not resilient to malformed descriptors. The agnostic
    // layer should be resilient to malformed descriptors.

    // Iterate through interfaces and find ADB
    auto* bufptr = (UCHAR*)config_desc;
    UCHAR* bufend = bufptr + config_desc->wTotalLength;
    while (bufptr < bufend) {
        uint8_t descriptorLength = bufptr[0];
        if (descriptorLength == 0) {
            DLOG(USB) << "Received descriptor with length 0. This is malformed. Breaking";
            break;
        }

        if (descriptorLength > bufend - bufptr) {
            DLOG(USB) << "Descriptor length overflow. This is malformed. Breaking";
            break;
        }

        uint8_t type = bufptr[1];

        if (type != USB_INTERFACE_DESCRIPTOR_TYPE) {
            bufptr += descriptorLength;
            continue;
        }

        PUSB_INTERFACE_DESCRIPTOR interface_desc = (PUSB_INTERFACE_DESCRIPTOR)bufptr;
        if (!is_adb_interface(interface_desc->bInterfaceClass, interface_desc->bInterfaceSubClass,
                              interface_desc->bInterfaceProtocol)) {
            bufptr += descriptorLength;
            continue;
        }

        if (interface_desc->bInterfaceProtocol != ADB_PROTOCOL) {
            DLOG(USB) << "Found ADB interface but wrong protocol: "
                      << (int)interface_desc->bInterfaceProtocol;
            return;
        }

        // If we iterate over interfaces, we must make sure we get the right handle for the current
        // interface.
        WINUSB_INTERFACE_HANDLE adb_handle =
                GetAssociatedWinUsbHandle(parent_handle.get(), interface_desc->bInterfaceNumber,
                                          config_header.bNumInterfaces);
        if (adb_handle == nullptr) {
            DLOG(USB) << "Failed to find WinUSB handle for ADB interface bInterfaceNumber="
                      << (int)interface_desc->bInterfaceNumber;
            return;
        }

        // We have had bugs where we would bind to a WinUSB interface that was not ADB.
        // The connection would remain in OFFLINE forever. Printing the name of the interface
        // and issuing a warning when it's not "ADB Interface" should help catch such bugs in the
        // future.
        std::string interface_name = "Unknown";
        USB_INTERFACE_DESCRIPTOR intf_desc;
        if (WinUsb_QueryInterfaceSettings(adb_handle, 0, &intf_desc)) {
            interface_name =
                    get_string_descriptor(adb_handle, supported_langs, intf_desc.iInterface);
        }
        DLOG(USB) << "Found ADB interface (" << *interface_desc << ", name=\"" << interface_name
                  << "\")";

        if (interface_name != ADB_USB_INTERFACE_NAME) {
            WLOG(USB) << "WinUSB interface name is not '" << ADB_USB_INTERFACE_NAME << "' but '"
                      << interface_name << "' (" << *interface_desc << ")";
        }

        uint8_t bulk_in_pipe = 0;
        uint8_t bulk_out_pipe = 0;
        for (int i = 0; i < interface_desc->bNumEndpoints; ++i) {
            WINUSB_PIPE_INFORMATION pipe_info;
            if (!WinUsb_QueryPipe(adb_handle, 0, i, &pipe_info)) {
                continue;
            }

            if (pipe_info.PipeType != UsbdPipeTypeBulk) {
                continue;
            }

            if (USB_ENDPOINT_DIRECTION_IN(pipe_info.PipeId)) {
                bulk_in_pipe = pipe_info.PipeId;
            } else {
                bulk_out_pipe = pipe_info.PipeId;
                // Android devices need a zero-length packet for bulk out. We set WinUsb
                // SHORT_PACKET_TERMINATE policy so it is done automatically.
                UCHAR enable_zlp = TRUE;  // Set to TRUE (1)
                if (!WinUsb_SetPipePolicy(adb_handle, bulk_out_pipe, SHORT_PACKET_TERMINATE,
                                          sizeof(UCHAR), &enable_zlp)) {
                    DLOG(USB) << "Failed to set ZLP policy: " << GetLastErrorString();
                    if (adb_handle != parent_handle.get()) {
                        WinUsb_Free(adb_handle);
                    }
                    return;
                }
            }
        }

        if (bulk_in_pipe == 0 || bulk_out_pipe == 0) {
            DLOG(USB) << "Could not find bulk in or bulk out pipe.";
            if (adb_handle != parent_handle.get()) {
                WinUsb_Free(adb_handle);
            }
            return;
        }

        DLOG(USB) << "Creating WindowsAdbUsbConnection with the following attributes:";
        DLOG(USB) << "  device_path: " << device_path;
        DLOG(USB) << "  bulk_in_pipe: " << (int)bulk_in_pipe;
        DLOG(USB) << "  bulk_out_pipe: " << (int)bulk_out_pipe;
        DLOG(USB) << "  max_speed: " << max_speed;
        DLOG(USB) << "  negotiated_speed: " << negotiated_speed;

        auto bc = std::make_unique<AdbUsbConnection>(std::make_unique<WindowsAdbUsbConnection>(
                device_path, device_handle.release(), parent_handle.release(), adb_handle,
                bulk_in_pipe, bulk_out_pipe, max_speed, negotiated_speed));
        auto connection(std::make_shared<BlockingConnectionAdapter>(std::move(bc)));
        register_libusb_transport(connection, serial.c_str(), "", 1);
        return;
    }
}

static void scan_usb_devices() {
    ULONG device_interface_list_size = 0;
    if (CM_Get_Device_Interface_List_SizeW(&device_interface_list_size,
                                           (LPGUID)&GetAndroidUsbGuid(), nullptr,
                                           CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS) {
        DLOG(USB) << "Failed to get device interface list size: " << GetLastErrorString();
        return;
    }

    std::vector<wchar_t> device_interface_list(device_interface_list_size);
    if (CM_Get_Device_Interface_ListW((LPGUID)&GetAndroidUsbGuid(), nullptr,
                                      device_interface_list.data(), device_interface_list_size,
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS) {
        DLOG(USB) << "Failed to get device interface list: " << GetLastErrorString();
        return;
    }

    for (wchar_t* device_ptr = device_interface_list.data();
         device_ptr < (device_interface_list.data() + device_interface_list.size()) && *device_ptr;
         device_ptr += wcslen(device_ptr) + 1) {
        process_usb_device(WideToUTF8(device_ptr, wcslen(device_ptr)));
    }
}

// It is 2026, why are we using an invisible window (CreateWindowExA) and
// RegisterDeviceNotificationA instead of using CM_Register_Notification which does not require a
// Handle? Because mingw in our repo is very old (v6) and CM_Register_Notification is not available
// (it is available in v13). Updating to v13 is not doable because it would require updating gcc to
// clang. That is a rabbit hole not worth it at the moment. If we ever update minGW, we can safely
// switch to using CM_Register_Notification.
struct UsbMonitor {
    HDEVNOTIFY device_notify_handle = nullptr;
    HWND windows_handle = nullptr;
    std::thread msg_thread;
};
static UsbMonitor g_usb_monitor [[clang::no_destroy]];

// Called from the message pump thread for each message received by our hidden window.
// We never intercept any message. We just act when we see a device that may be interesting.
static LRESULT CALLBACK messageLoopProcessor(HWND hWnd, UINT message, WPARAM wParam,
                                             LPARAM lParam) {
    // Resuming from sleep or hibernation can leave existing WinUSB handles in a zombie
    // state. Kicking all devices forces a reconnect and prompts the device to re-do the
    // connect/auth handshake. Otherwise, the server would be left waiting on handles
    // that never respond. This can easily be tested with
    // $ powercfg.exe /hibernate on
    // $ shutdown /h
    // Then press the power button to wake up the computer.
    if (message == WM_POWERBROADCAST && wParam == PBT_APMRESUMEAUTOMATIC) {
        DLOG(USB) << "Received (WM_POWERBROADCAST, PBT_APMRESUMEAUTOMATIC) notification, "
                     "so disconnecting all USB devices";
        close_usb_devices();
        scan_usb_devices();
        return TRUE;
    }

    if (message != WM_DEVICECHANGE || lParam == 0) {
        return DefWindowProcA(hWnd, message, wParam, lParam);
    }

    if (wParam != DBT_DEVICEARRIVAL && wParam != DBT_DEVICEREMOVECOMPLETE) {
        return DefWindowProcA(hWnd, message, wParam, lParam);
    }

    auto* pHdr = reinterpret_cast<PDEV_BROADCAST_HDR>(lParam);
    if (pHdr->dbch_devicetype != DBT_DEVTYP_DEVICEINTERFACE) {
        return DefWindowProcA(hWnd, message, wParam, lParam);
    }

    auto* device_info = reinterpret_cast<PDEV_BROADCAST_DEVICEINTERFACE_A>(pHdr);
    std::string device_path = device_info->dbcc_name;

    if (wParam == DBT_DEVICEARRIVAL) {
        DLOG(USB) << "[+] Device Arrival: " << device_path;
        process_usb_device(device_path);
    } else {
        DLOG(USB) << "[-] Device Removed: " << device_path;
    }

    return DefWindowProcA(hWnd, message, wParam, lParam);
}

// Background thread to run the message pump.
static void MessageLoopThread() {
    WNDCLASSEXA wx = {sizeof(WNDCLASSEXA)};
    wx.lpfnWndProc = messageLoopProcessor;
    wx.lpszClassName = "USB_Notification_Class";
    wx.hInstance = GetModuleHandle(nullptr);
    wx.cbSize = sizeof(WNDCLASSEXA);

    if (!RegisterClassExA(&wx)) {
        DLOG(USB) << "RegisterClassExA failed: " << GetLastErrorString();
        return;
    }

    // We cannot use a "message-only window" because we also want to receive power and resume
    // broadcast message. We create a "regular" window that cannot become active.
    g_usb_monitor.windows_handle =
            CreateWindowExA(WS_EX_NOACTIVATE, wx.lpszClassName, "ADB USB Monitor", WS_POPUP, 0, 0,
                            0, 0, nullptr, nullptr, wx.hInstance, nullptr);
    if (g_usb_monitor.windows_handle == nullptr) {
        DLOG(USB) << "CreateWindowExA failed: " << GetLastErrorString();
        return;
    }

    DEV_BROADCAST_DEVICEINTERFACE_A filter = {sizeof(DEV_BROADCAST_DEVICEINTERFACE_A)};
    filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    filter.dbcc_classguid = GetAndroidUsbGuid();

    g_usb_monitor.device_notify_handle = RegisterDeviceNotificationA(
            g_usb_monitor.windows_handle, &filter, DEVICE_NOTIFY_WINDOW_HANDLE);

    if (!g_usb_monitor.device_notify_handle) {
        DLOG(USB) << "RegisterDeviceNotification failed: " << GetLastErrorString();
        return;
    }

    MSG msg;
    while (GetMessage(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }
    DLOG(USB) << "GetMessage failed: " << GetLastErrorString() << ". Breaking hotplug loop";
}

static void start_monitor() {
    // Start the message pump in a separate thread
    g_usb_monitor.msg_thread = std::thread(MessageLoopThread);
    g_usb_monitor.msg_thread.detach();
}

namespace libadbusbconnection {
void init() {
    DLOG(USB) << "Initializing libadbusbconnection";
    scan_usb_devices();
    adb_notify_device_scan_complete();
    start_monitor();
}
}  // namespace libadbusbconnection