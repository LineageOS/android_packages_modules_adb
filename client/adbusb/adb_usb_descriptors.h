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

#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

namespace libadbusbconnection {

// Constants for USB speeds
constexpr uint64_t kSpeedHighMbps = 480;
constexpr uint64_t kSpeedSuperMbps = 5000;
constexpr uint64_t kSpeedSuperPlusMbps = 10000;

// Shared OS-Agnostic USB structs for BOS parsing
// Source: USB 3.2 Specification, Section 9.6.2
struct __attribute__((packed)) BosDescriptor {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint16_t wTotalLength;
    uint8_t bNumDeviceCaps;
};

// Source: USB 3.2 Specification, Section 9.6.2
struct __attribute__((packed)) DeviceCapabilityDescriptor {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint8_t bDevCapabilityType;
};

// Source: USB 2.0 Specification, Section 9.6.7
struct __attribute__((packed)) UsbStringDescriptor {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint16_t bString[];
};

// BOS Capability Constants
enum class UsbDescriptorType : uint8_t {
    Device = 0x01,
    Config = 0x02,
    String = 0x03,
    Interface = 0x04,
    Endpoint = 0x05,
    DeviceQualifier = 0x06,
    OtherSpeedConfig = 0x07,
    InterfacePower = 0x08,
    Otg = 0x09,
    Debug = 0x0a,
    InterfaceAssociation = 0x0b,
    Security = 0x0c,
    Key = 0x0d,
    EncryptionType = 0x0e,
    Bos = 0x0f,
    DeviceCapability = 0x10,
    WirelessEndpointComp = 0x11,
    Eusb2IsocEndpointComp = 0x12,
    WireAdapter = 0x21,
    Rpipe = 0x22,
    CsRadioControl = 0x23,
    PipeUsage = 0x24,
    SsEndpointComp = 0x30,
    SspIsocEndpointComp = 0x31,
};

enum class UsbDeviceCapabilityType : uint8_t {
    WirelessUsb = 0x01,
    Usb20Extension = 0x02,
    SuperSpeedUSB = 0x03,
    ContainerId = 0x04,
    Platform = 0x05,
    PowerDelivery = 0x06,
    BatteryInfo = 0x07,
    PdConsumerPort = 0x08,
    PdProviderPort = 0x09,
    SuperSpeedPlusUSB = 0x0A,
    PrecisionTimeMeasurement = 0x0B,
};

// Parses BOS capability descriptors to determine the maximum theoretical USB speed.
uint64_t CalculateMaxSpeedFromBos(const uint8_t* bos_data, size_t length);

// Extracts the list of supported language IDs from a USB String Descriptor (Index 0).
std::vector<uint16_t> ParseUsbSupportedLanguages(const uint8_t* descriptor_data, size_t length);

// Decodes a UTF-16LE USB String Descriptor into a UTF-8 string.
std::string ParseUsbStringDescriptor(const uint8_t* descriptor_data, size_t length);

}  // namespace libadbusbconnection
