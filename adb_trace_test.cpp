/*
 * Copyright (C) 2024 The Android Open Source Project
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

#include "adb_trace.h"

#include <gtest/gtest.h>

void parse_trace_setting(const std::string& trace_setting);

TEST(adb_trace, parse_trace_setting_basic) {
    parse_trace_setting("usb,sync");
    EXPECT_TRUE(ADB_TRACE_IS_ON(USB, android::base::DEBUG));
    EXPECT_TRUE(ADB_TRACE_IS_ON(SYNC, android::base::DEBUG));
    EXPECT_FALSE(ADB_TRACE_IS_ON(USB, android::base::VERBOSE));
    EXPECT_FALSE(ADB_TRACE_IS_ON(ADB, android::base::DEBUG));
}

TEST(adb_trace, parse_trace_setting_severity) {
    parse_trace_setting("usb:i,sync:e,adb:v");

    EXPECT_TRUE(ADB_TRACE_IS_ON(USB, android::base::INFO));
    EXPECT_FALSE(ADB_TRACE_IS_ON(USB, android::base::DEBUG));

    EXPECT_TRUE(ADB_TRACE_IS_ON(SYNC, android::base::ERROR));
    EXPECT_FALSE(ADB_TRACE_IS_ON(SYNC, android::base::WARNING));

    EXPECT_TRUE(ADB_TRACE_IS_ON(ADB, android::base::VERBOSE));
}

TEST(adb_trace, parse_trace_setting_all_with_severity) {
    parse_trace_setting("all:i");
    for (int i = 0; i < NUM_TRACES; ++i) {
        EXPECT_TRUE(ADB_TRACE_IS_ON(static_cast<AdbTrace>(i), android::base::INFO));
        EXPECT_FALSE(ADB_TRACE_IS_ON(static_cast<AdbTrace>(i), android::base::DEBUG));
    }
}

TEST(adb_trace, parse_trace_setting_all) {
    parse_trace_setting("all");
    for (int i = 0; i < NUM_TRACES; ++i) {
        // "all" with no severity should default to DEBUG
        EXPECT_TRUE(ADB_TRACE_IS_ON(static_cast<AdbTrace>(i), android::base::DEBUG));
        EXPECT_FALSE(ADB_TRACE_IS_ON(static_cast<AdbTrace>(i), android::base::VERBOSE));
    }
}

TEST(adb_trace, parse_trace_setting_1) {
    parse_trace_setting("1");
    for (int i = 0; i < NUM_TRACES; ++i) {
        // "1" is a legacy alias for "all" and should also default to DEBUG
        EXPECT_TRUE(ADB_TRACE_IS_ON(static_cast<AdbTrace>(i), android::base::DEBUG));
        EXPECT_FALSE(ADB_TRACE_IS_ON(static_cast<AdbTrace>(i), android::base::VERBOSE));
    }
}

TEST(adb_trace, adb_trace_enable) {
    adb_trace_mask = 0;
    adb_trace_enable(USB);
    EXPECT_TRUE(ADB_TRACE_IS_ON(USB, android::base::DEBUG));
    EXPECT_FALSE(ADB_TRACE_IS_ON(USB, android::base::VERBOSE));
}

TEST(adb_trace, macro_logic) {
    adb_trace_mask = (1 << USB);

    const struct {
        android::base::LogSeverity threshold;
        bool expected_verbose;
        bool expected_debug;
        bool expected_info;
        bool expected_warn;
        bool expected_error;
    } tests[] = {
            {android::base::VERBOSE, true, true, true, true, true},
            {android::base::DEBUG, false, true, true, true, true},
            {android::base::INFO, false, false, true, true, true},
            {android::base::WARNING, false, false, false, true, true},
            {android::base::ERROR, false, false, false, false, true},
    };

    for (const auto& test : tests) {
        adb_trace_severity[USB] = test.threshold;
        EXPECT_EQ(test.expected_verbose, ADB_TRACE_IS_ON(USB, android::base::VERBOSE));
        EXPECT_EQ(test.expected_debug, ADB_TRACE_IS_ON(USB, android::base::DEBUG));
        EXPECT_EQ(test.expected_info, ADB_TRACE_IS_ON(USB, android::base::INFO));
        EXPECT_EQ(test.expected_warn, ADB_TRACE_IS_ON(USB, android::base::WARNING));
        EXPECT_EQ(test.expected_error, ADB_TRACE_IS_ON(USB, android::base::ERROR));
    }
}
