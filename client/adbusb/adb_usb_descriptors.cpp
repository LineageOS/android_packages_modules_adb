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

#include "adb_usb_descriptors.h"

#include <utils/Unicode.h>
#include <algorithm>

namespace libadbusbconnection {

uint64_t CalculateMaxSpeedFromBos(const uint8_t* data, size_t length) {
    if (length < sizeof(BosDescriptor)) {
        return kSpeedHighMbps;
    }
    const uint8_t* ptr = data + sizeof(BosDescriptor);
    const uint8_t* end = data + length;
    uint64_t max_speed = kSpeedHighMbps;
    while (ptr < end) {
        size_t remaining = end - ptr;
        if (remaining < sizeof(DeviceCapabilityDescriptor)) {
            break;
        }
        const auto* cap = reinterpret_cast<const DeviceCapabilityDescriptor*>(ptr);
        if (cap->bLength == 0 || cap->bLength > remaining) {
            break;
        }
        if (cap->bDescriptorType == static_cast<uint8_t>(UsbDescriptorType::DeviceCapability) &&
            cap->bLength >= 3) {
            if (cap->bDevCapabilityType ==
                static_cast<uint8_t>(UsbDeviceCapabilityType::SuperSpeedPlusUSB)) {
                max_speed = std::max(max_speed, kSpeedSuperPlusMbps);
            } else if (cap->bDevCapabilityType ==
                       static_cast<uint8_t>(UsbDeviceCapabilityType::SuperSpeedUSB)) {
                max_speed = std::max(max_speed, kSpeedSuperMbps);
            }
        }
        ptr += cap->bLength;
    }
    return max_speed;
}

std::vector<uint16_t> ParseUsbSupportedLanguages(const uint8_t* descriptor_data, size_t length) {
    std::vector<uint16_t> supported_langs;
    if (length < sizeof(UsbStringDescriptor)) {
        return supported_langs;
    }

    const auto* desc = reinterpret_cast<const UsbStringDescriptor*>(descriptor_data);
    if (desc->bLength < sizeof(UsbStringDescriptor) || desc->bLength > length) {
        return supported_langs;
    }
    if (desc->bDescriptorType != static_cast<uint8_t>(UsbDescriptorType::String)) {
        return supported_langs;
    }

    int lang_count = (desc->bLength - sizeof(UsbStringDescriptor)) / sizeof(uint16_t);
    for (int i = 0; i < lang_count; i++) {
        supported_langs.push_back(desc->bString[i]);
    }
    return supported_langs;
}

std::string ParseUsbStringDescriptor(const uint8_t* descriptor_data, size_t length) {
    if (length < sizeof(UsbStringDescriptor)) {
        return "";
    }

    const auto* desc = reinterpret_cast<const UsbStringDescriptor*>(descriptor_data);
    if (desc->bLength < sizeof(UsbStringDescriptor) || desc->bLength > length) {
        return "";
    }
    if (desc->bDescriptorType != static_cast<uint8_t>(UsbDescriptorType::String)) {
        return "";
    }

    int count = (desc->bLength - sizeof(UsbStringDescriptor)) / sizeof(uint16_t);
    std::string result;
    ssize_t utf8_length =
            utf16_to_utf8_length(reinterpret_cast<const char16_t*>(desc->bString), count);
    if (utf8_length <= 0) {
        return "";
    }
    result.resize(utf8_length + 1);
    utf16_to_utf8(reinterpret_cast<const char16_t*>(desc->bString), count, &result[0],
                  result.size());
    result.resize(utf8_length);
    return result;
}

}  // namespace libadbusbconnection
