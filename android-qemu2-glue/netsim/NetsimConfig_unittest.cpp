// Copyright (C) 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "android-qemu2-glue/netsim/netsim.h"

#include "backend/packet_streamer_client.h"
#include "gtest/gtest.h"

namespace android::qemu2 {
namespace {

class NetsimConfigTest : public ::testing::Test {
protected:
    void SetUp() override {
        close_netsim();
        netsim::packet::SetPacketStreamEndpoint("default");
    }

    void TearDown() override {
        close_netsim();
        netsim::packet::SetPacketStreamEndpoint("default");
    }
};

struct AdbPortCase {
    const char* name;
    int input_port;
    int expected_port;
};

class NetsimAdbPortValidationTest
    : public NetsimConfigTest,
      public ::testing::WithParamInterface<AdbPortCase> {};

TEST_P(NetsimAdbPortValidationTest, NormalizesPortAfterRegister) {
    const auto& param = GetParam();
    register_netsim("default", "Pixel_9", "", "", "", "/avd/pixel.ini");
    set_netsim_adb_port(5555);

    set_netsim_adb_port(param.input_port);

    auto info = get_netsim_device_info();
    ASSERT_NE(info, nullptr);
    EXPECT_EQ(info->adb_port(), param.expected_port);
    EXPECT_EQ(info->name(), "Pixel_9");
}

INSTANTIATE_TEST_SUITE_P(
        Cases,
        NetsimAdbPortValidationTest,
        ::testing::Values(AdbPortCase{"ValidPort", 5557, 5557},
                          AdbPortCase{"MinTcpPort", 1, 1},
                          AdbPortCase{"MaxTcpPort", 65535, 65535},
                          AdbPortCase{"ZeroResets", 0, 0},
                          AdbPortCase{"NegativeResets", -1, 0},
                          AdbPortCase{"OverflowResets", 65536, 0}),
        [](const ::testing::TestParamInfo<AdbPortCase>& info) {
            return info.param.name;
        });

TEST_F(NetsimConfigTest, SetAdbPortDoesNotMutateExistingSnapshot) {
    register_netsim("default", "Pixel_9", "", "", "", "");
    auto before = get_netsim_device_info();
    ASSERT_NE(before, nullptr);

    set_netsim_adb_port(5559);

    EXPECT_EQ(before->adb_port(), 0);
    auto after = get_netsim_device_info();
    ASSERT_NE(after, nullptr);
    EXPECT_EQ(after->adb_port(), 5559);
    EXPECT_EQ(after->name(), "Pixel_9");
}

TEST_F(NetsimConfigTest, SetAdbPortBeforeRegisterPersistsIntoDeviceInfo) {
    set_netsim_adb_port(5561);

    register_netsim("default", "Pixel_9", "", "", "", "");

    auto info = get_netsim_device_info();
    ASSERT_NE(info, nullptr);
    EXPECT_EQ(info->adb_port(), 5561);
}

TEST_F(NetsimConfigTest,
       CloseNetsimResetsConfigurationAndAllowsCleanReregister) {
    register_netsim("default", "Pixel_9", "8.8.8.8", "http://proxy:8080",
                    "--log", "/avd/pixel.ini");
    set_netsim_adb_port(5557);

    close_netsim();

    EXPECT_EQ(get_netsim_device_info(), nullptr);
    auto cleared_options = get_netsim_options();
    EXPECT_TRUE(cleared_options.host_dns.empty());
    EXPECT_TRUE(cleared_options.http_proxy.empty());
    EXPECT_TRUE(cleared_options.netsim_args.empty());

    register_netsim("default", "Pixel_9", "", "", "", "");
    auto info = get_netsim_device_info();
    ASSERT_NE(info, nullptr);
    EXPECT_EQ(info->adb_port(), 0);
}

}  // namespace
}  // namespace android::qemu2
