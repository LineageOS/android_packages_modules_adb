/*
 * Copyright (C) 2015 The Android Open Source Project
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

#include "transport.h"

#include <gtest/gtest.h>
#include <chrono>
#include <thread>

#include "adb.h"
#include "fdevent/fdevent_test.h"

TEST(ConnectionStateTest, to_string) {
    ASSERT_EQ("offline", to_string(ConnectionState::kCsOffline));
    ASSERT_EQ("bootloader", to_string(ConnectionState::kCsBootloader));
    ASSERT_EQ("device", to_string(ConnectionState::kCsDevice));
    ASSERT_EQ("host", to_string(ConnectionState::kCsHost));
    ASSERT_EQ("recovery", to_string(ConnectionState::kCsRecovery));
    ASSERT_EQ("rescue", to_string(ConnectionState::kCsRescue));
    ASSERT_EQ("sideload", to_string(ConnectionState::kCsSideload));
    ASSERT_EQ("unauthorized", to_string(ConnectionState::kCsUnauthorized));
    ASSERT_EQ("authorizing", to_string(ConnectionState::kCsAuthorizing));
    ASSERT_EQ("connecting", to_string(ConnectionState::kCsConnecting));
}

struct TransportTest : public FdeventTest {};

static void DisconnectFunc(void* arg, atransport*) {
    int* count = reinterpret_cast<int*>(arg);
    ++*count;
}

TEST_F(TransportTest, RunDisconnects) {
    atransport t{kTransportLocal};
    // RunDisconnects() can be called with an empty atransport.
    t.RunDisconnects();

    int count = 0;
    adisconnect disconnect;
    disconnect.func = DisconnectFunc;
    disconnect.opaque = &count;
    t.AddDisconnect(&disconnect);
    t.RunDisconnects();
    ASSERT_EQ(1, count);

    // disconnect should have been removed automatically.
    t.RunDisconnects();
    ASSERT_EQ(1, count);

    count = 0;
    t.AddDisconnect(&disconnect);
    t.RemoveDisconnect(&disconnect);
    t.RunDisconnects();
    ASSERT_EQ(0, count);
}

TEST_F(TransportTest, SetFeatures) {
    atransport t{kTransportLocal};
    ASSERT_EQ(0U, t.features().size());

    t.SetFeatures(FeatureSetToString(FeatureSet{"foo"}));
    ASSERT_EQ(1U, t.features().size());
    ASSERT_TRUE(t.has_feature("foo"));

    t.SetFeatures(FeatureSetToString(FeatureSet{"foo", "bar"}));
    ASSERT_EQ(2U, t.features().size());
    ASSERT_TRUE(t.has_feature("foo"));
    ASSERT_TRUE(t.has_feature("bar"));

    t.SetFeatures(FeatureSetToString(FeatureSet{"foo", "bar", "foo"}));
    ASSERT_LE(2U, t.features().size());
    ASSERT_TRUE(t.has_feature("foo"));
    ASSERT_TRUE(t.has_feature("bar"));

    t.SetFeatures(FeatureSetToString(FeatureSet{"bar", "baz"}));
    ASSERT_EQ(2U, t.features().size());
    ASSERT_FALSE(t.has_feature("foo"));
    ASSERT_TRUE(t.has_feature("bar"));
    ASSERT_TRUE(t.has_feature("baz"));

    t.SetFeatures("");
    ASSERT_EQ(0U, t.features().size());
}

TEST_F(TransportTest, parse_banner_no_features) {
    atransport t{kTransportLocal};

    parse_banner("host::", &t);

    ASSERT_EQ(0U, t.features().size());
    ASSERT_EQ(kCsHost, t.GetConnectionState());

    ASSERT_EQ(std::string(), t.product);
    ASSERT_EQ(std::string(), t.model);
    ASSERT_EQ(std::string(), t.device);
}

TEST_F(TransportTest, parse_banner_product_features) {
    atransport t{kTransportLocal};

    const char banner[] =
        "host::ro.product.name=foo;ro.product.model=bar;ro.product.device=baz;";
    parse_banner(banner, &t);

    ASSERT_EQ(kCsHost, t.GetConnectionState());

    ASSERT_EQ(0U, t.features().size());

    ASSERT_EQ(std::string("foo"), t.product);
    ASSERT_EQ(std::string("bar"), t.model);
    ASSERT_EQ(std::string("baz"), t.device);
}

TEST_F(TransportTest, parse_banner_features) {
    atransport t{kTransportLocal};
    const char banner[] =
        "host::ro.product.name=foo;ro.product.model=bar;ro.product.device=baz;"
        "features=woodly,doodly";
    parse_banner(banner, &t);

    ASSERT_EQ(kCsHost, t.GetConnectionState());

    ASSERT_EQ(2U, t.features().size());
    ASSERT_TRUE(t.has_feature("woodly"));
    ASSERT_TRUE(t.has_feature("doodly"));

    ASSERT_EQ(std::string("foo"), t.product);
    ASSERT_EQ(std::string("bar"), t.model);
    ASSERT_EQ(std::string("baz"), t.device);
}

#if ADB_HOST
TEST_F(TransportTest, test_matches_target) {
    std::string transport_name = "foo";
    std::string devpath = "/path/to/bar";
    std::string product = "test_product";
    std::string model = "test_model";
    std::string device = "test_device";

    atransport t{kTransportUsb};
    t.name = &transport_name[0];
    t.devpath = &devpath[0];
    t.product = &product[0];
    t.model = &model[0];
    t.device = &device[0];

    // These tests should not be affected by the transport type.
    for (TransportType type : {kTransportAny, kTransportLocal}) {
        t.type = type;

        EXPECT_TRUE(t.MatchesTarget(transport_name));
        EXPECT_TRUE(t.MatchesTarget(devpath));
        EXPECT_TRUE(t.MatchesTarget("product:" + product));
        EXPECT_TRUE(t.MatchesTarget("model:" + model));
        EXPECT_TRUE(t.MatchesTarget("device:" + device));

        // Product, model, and device don't match without the prefix.
        EXPECT_FALSE(t.MatchesTarget(product));
        EXPECT_FALSE(t.MatchesTarget(model));
        EXPECT_FALSE(t.MatchesTarget(device));
    }
}

TEST_F(TransportTest, test_matches_target_local) {
    std::string transport_name = "100.100.100.100:5555";

    atransport t{kTransportLocal};
    t.name = &transport_name[0];

    // Network address matching should only be used for local transports.
    for (TransportType type : {kTransportAny, kTransportLocal}) {
        t.type = type;
        bool should_match = (type == kTransportLocal);

        EXPECT_EQ(should_match, t.MatchesTarget("100.100.100.100"));
        EXPECT_EQ(should_match, t.MatchesTarget("tcp:100.100.100.100"));
        EXPECT_EQ(should_match, t.MatchesTarget("tcp:100.100.100.100:5555"));
        EXPECT_EQ(should_match, t.MatchesTarget("udp:100.100.100.100"));
        EXPECT_EQ(should_match, t.MatchesTarget("udp:100.100.100.100:5555"));

        // Wrong protocol, hostname, or port should never match.
        EXPECT_FALSE(t.MatchesTarget("100.100.100"));
        EXPECT_FALSE(t.MatchesTarget("100.100.100.100:"));
        EXPECT_FALSE(t.MatchesTarget("100.100.100.100:-1"));
        EXPECT_FALSE(t.MatchesTarget("100.100.100.100:5554"));
        EXPECT_FALSE(t.MatchesTarget("abc:100.100.100.100"));
    }
}

TEST_F(TransportTest, register_socket_transport_timeout) {
    PrepareThread();

    // ReconnectHandler needs to be running to handle the connection failure/reconnect attempt.
    fdevent_run_on_looper([]() { init_reconnect_handler(); });
    WaitForFdeventLoop();

    int fds[2];
    ASSERT_EQ(0, adb_socketpair(fds));
    unique_fd local_socket(fds[0]);
    unique_fd remote_socket(fds[1]);

    std::string transport_name = "test_transport";
    int port = 5555;
    bool is_emulator = false;
    auto reconnect = [](atransport*) { return ReconnectResult::Abort; };
    bool use_tls = false;
    int error = 0;

    // Start a thread to close the remote socket after 15 seconds to allow actual timeout to happen.
    std::thread closer_thread([remote_socket = std::move(remote_socket)]() mutable {
        std::this_thread::sleep_for(std::chrono::seconds(15));
        remote_socket.reset();
    });

    bool registered = register_socket_transport(std::move(local_socket), transport_name, port,
                                                is_emulator, reconnect, use_tls, &error);
    EXPECT_FALSE(registered);
    EXPECT_EQ(ETIMEDOUT, error);

    closer_thread.join();

    // Verify that the transport is not in the transport list.
    bool found = false;
    iterate_transports([&](const atransport* t) {
        if (t->name == transport_name) {
            found = true;
            return false;
        }
        return true;
    });
    EXPECT_FALSE(found);

    fdevent_run_on_looper([]() { kick_all_transports(); });
    WaitForFdeventLoop();

    TerminateThread();
}
#endif
