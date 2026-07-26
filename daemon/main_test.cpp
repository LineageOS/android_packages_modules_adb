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

#include <android-base/properties.h>
#include <com_android_adbd_flags.h>
#include <gmock/gmock.h>
#include "adb.h"

using ::testing::IsEmpty;
using ::testing::UnorderedElementsAre;

class ReadListenAddrsTest : public ::testing::Test {
  protected:
    void SetUp() override {
        // Save original property values
        original_listen_addrs_ = android::base::GetProperty("service.adb.listen_addrs", "");
        original_service_tcp_port_ = android::base::GetProperty("service.adb.tcp.port", "");
        original_persist_tcp_port_ = android::base::GetProperty("persist.adb.tcp.port", "");

        // Clear properties for test isolation
        ASSERT_TRUE(android::base::SetProperty("service.adb.listen_addrs", ""));
        ASSERT_TRUE(android::base::SetProperty("service.adb.tcp.port", ""));
        ASSERT_TRUE(android::base::SetProperty("persist.adb.tcp.port", ""));
    }

    void TearDown() override {
        // Restore original property values
        ASSERT_TRUE(android::base::SetProperty("service.adb.listen_addrs", original_listen_addrs_));
        ASSERT_TRUE(android::base::SetProperty("service.adb.tcp.port", original_service_tcp_port_));
        ASSERT_TRUE(android::base::SetProperty("persist.adb.tcp.port", original_persist_tcp_port_));
    }

  private:
    // Member variables to store original property values
    std::string original_listen_addrs_;
    std::string original_service_tcp_port_;
    std::string original_persist_tcp_port_;

  protected:
    // Constants for test assertions
    const std::string default_tcp_ =
            android::base::StringPrintf("tcp:%d", DEFAULT_ADB_LOCAL_TRANSPORT_PORT);
    const std::string default_vsock_ =
            android::base::StringPrintf("vsock:%d", DEFAULT_ADB_LOCAL_TRANSPORT_PORT);
};

TEST_F(ReadListenAddrsTest, ListenAddrsSet) {
    ASSERT_TRUE(android::base::SetProperty("service.adb.listen_addrs", "tcp:1234,vsock:5678"));
    EXPECT_THAT(read_listen_addrs(false), UnorderedElementsAre("tcp:1234", "vsock:5678"));
    EXPECT_THAT(read_listen_addrs(true), UnorderedElementsAre("tcp:1234", "vsock:5678"));
}

TEST_F(ReadListenAddrsTest, ServiceTcpPortSet) {
    ASSERT_TRUE(android::base::SetProperty("service.adb.tcp.port", "6000"));
    EXPECT_THAT(read_listen_addrs(false), UnorderedElementsAre("tcp:6000", "vsock:6000"));
}

TEST_F(ReadListenAddrsTest, PersistTcpPortSet) {
    ASSERT_TRUE(android::base::SetProperty("persist.adb.tcp.port", "7000"));
    EXPECT_THAT(read_listen_addrs(false), UnorderedElementsAre("tcp:7000", "vsock:7000"));
}

TEST_F(ReadListenAddrsTest, ServiceTcpPortSetEdgeCases) {
    ASSERT_TRUE(android::base::SetProperty("service.adb.tcp.port", "1"));
    EXPECT_THAT(read_listen_addrs(false), UnorderedElementsAre("tcp:1", "vsock:1"));

    ASSERT_TRUE(android::base::SetProperty("service.adb.tcp.port", "65535"));
    EXPECT_THAT(read_listen_addrs(false), UnorderedElementsAre("tcp:65535", "vsock:65535"));
}

TEST_F(ReadListenAddrsTest, InvalidOrOutOfRangePortFallbackNotUsb) {
    // Too high
    ASSERT_TRUE(android::base::SetProperty("service.adb.tcp.port", "70000"));
    EXPECT_THAT(read_listen_addrs(false), UnorderedElementsAre(default_tcp_, default_vsock_));

    // Too low
    ASSERT_TRUE(android::base::SetProperty("service.adb.tcp.port", "0"));
    EXPECT_THAT(read_listen_addrs(false), UnorderedElementsAre(default_tcp_, default_vsock_));
}

TEST_F(ReadListenAddrsTest, InvalidOrOutOfRangePortFallbackIsUsb) {
    // Too high
    ASSERT_TRUE(android::base::SetProperty("service.adb.tcp.port", "70000"));
    EXPECT_THAT(read_listen_addrs(true), IsEmpty());

    // Too low
    ASSERT_TRUE(android::base::SetProperty("service.adb.tcp.port", "0"));
    EXPECT_THAT(read_listen_addrs(true), IsEmpty());
}

TEST_F(ReadListenAddrsTest, ValidCustomPorts) {
    // Minimum boundary
    ASSERT_TRUE(android::base::SetProperty("service.adb.tcp.port", "1"));
    EXPECT_THAT(read_listen_addrs(false), UnorderedElementsAre("tcp:1", "vsock:1"));

    // Maximum boundary
    ASSERT_TRUE(android::base::SetProperty("service.adb.tcp.port", "65535"));
    EXPECT_THAT(read_listen_addrs(false), UnorderedElementsAre("tcp:65535", "vsock:65535"));

    // Mid-range
    ASSERT_TRUE(android::base::SetProperty("service.adb.tcp.port", "6000"));
    EXPECT_THAT(read_listen_addrs(false), UnorderedElementsAre("tcp:6000", "vsock:6000"));
}

TEST_F(ReadListenAddrsTest, NoPropsNotUsb) {
    com::android::adbd::flags::adbd_use_both_tcp_port_and_listen_addrs(false);
    EXPECT_THAT(read_listen_addrs(false), UnorderedElementsAre(default_tcp_, default_vsock_));

    com::android::adbd::flags::adbd_use_both_tcp_port_and_listen_addrs(true);
    EXPECT_THAT(read_listen_addrs(false), UnorderedElementsAre(default_tcp_, default_vsock_));
}

TEST_F(ReadListenAddrsTest, NoPropsIsUsb) {
    EXPECT_THAT(read_listen_addrs(true), IsEmpty());
}

TEST_F(ReadListenAddrsTest, ListenAddrsPrecedence) {
    com::android::adbd::flags::adbd_use_both_tcp_port_and_listen_addrs(false);
    ASSERT_TRUE(android::base::SetProperty("service.adb.listen_addrs", "tcp:1111"));
    ASSERT_TRUE(
            android::base::SetProperty("service.adb.tcp.port", "2222"));  // This should be ignored
    EXPECT_THAT(read_listen_addrs(false), UnorderedElementsAre("tcp:1111"));
}

TEST_F(ReadListenAddrsTest, UseBothListenAddrsAndTcpPort) {
    com::android::adbd::flags::adbd_use_both_tcp_port_and_listen_addrs(true);
    ASSERT_TRUE(android::base::SetProperty("service.adb.listen_addrs", "tcp:1111"));
    ASSERT_TRUE(android::base::SetProperty("service.adb.tcp.port",
                                           "2222"));  // This should be used as well
    EXPECT_THAT(read_listen_addrs(false),
                UnorderedElementsAre("tcp:1111", "tcp:2222", "vsock:2222"));
}
