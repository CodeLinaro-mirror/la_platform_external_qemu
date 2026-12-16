// Copyright 2021 The Android Open Source Project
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
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "PacketProtocol.h"
#include "PacketStreamTransport.h"
#include "aemu/base/async/Looper.h"
#include "aemu/base/async/ThreadLooper.h"
#include "aemu/base/logging/Log.h"
#include "android/avd/info.h"
#include "android/console.h"
#include "android/utils/debug.h"
#include "android/version.h"
#include "backend/packet_streamer_client.h"
#include "host-common/FeatureControl.h"
#include "host-common/feature_control.h"
#include "netsim.h"

// clang-format off
// IWYU pragma: begin_keep
extern "C" {
#include "qemu/osdep.h"
#include "chardev/char.h"
#include "chardev/char-fe.h"
#include "qapi/error.h"
#include "migration/vmstate.h"
#include "hw/qdev-core.h"
#include "qemu/main-loop.h"
#include "sysemu/sysemu.h"
}
// IWYU pragma: end_keep
// clang-format on

// #define DEBUG 2
/* set  for very verbose debugging */
#ifndef DEBUG
#define DD(...) (void)0
#define DD_BUF(buf, len) (void)0
#else
#define DD(...) dinfo(__VA_ARGS__)
#define DD_BUF(buf, len)                                \
    do {                                                \
        printf("chardev-netsim %s:", __func__);         \
        for (int x = 0; x < len; x++) {                 \
            if (isprint((int)buf[x])) {                 \
                printf("%c", buf[x]);                   \
            } else {                                    \
                printf("[0x%02x]", 0xff & (int)buf[x]); \
            }                                           \
        }                                               \
    } while (0);                                        \
    printf("\n");
#endif

// Global netsim configuration.
static struct {
    std::string controller_properties_file;
    netsim::packet::NetsimdOptions options;
    std::shared_ptr<DeviceInfo> device_info;
    int adb_port = 0;
    bool closed = false;
} gNetsimConfiguration;
static std::mutex gNetsimConfigurationLock;

using android::qemu2::PacketStreamChardev;
using android::qemu2::PacketStreamerTransport;

static std::unordered_set<PacketStreamChardev*> gActiveDevices;
static std::mutex gActiveDevicesLock;

#define TYPE_CHARDEV_NETSIM "chardev-netsim"
#define NETSIM_CHARDEV(obj) \
    OBJECT_CHECK(PacketStreamChardev, (obj), TYPE_CHARDEV_NETSIM)
#define NETSIM_DEVICE_GET_CLASS(obj) \
    OBJECT_GET_CLASS(PacketStreamChardev, obj, TYPE_CHARDEV_NETSIM)

static int netsim_chr_write(Chardev* chr, const uint8_t* buf, int len) {
    DD("Received %d bytes from /dev/vhci", len);
    PacketStreamChardev* netsim = NETSIM_CHARDEV(chr);
    uint64_t consumed = 0;

    std::shared_ptr<PacketStreamerTransport> transport;
    {
        const std::lock_guard<std::mutex> lock(gActiveDevicesLock);
        transport = netsim->impl->transport.lock();
    }
    if (transport) {
        DD("Obtained lock, transporting.");
        consumed = transport->fromQemu(buf, len);
    }

    DD("Consumed: %d", consumed);
    return consumed;
}

namespace android {
namespace qemu2 {
bool set_netsim_device_transport(
        PacketStreamChardev* netsim,
        const std::shared_ptr<PacketStreamerTransport>& transport) {
    const std::scoped_lock lock(gActiveDevicesLock, gNetsimConfigurationLock);
    if (gNetsimConfiguration.closed || !netsim ||
        gActiveDevices.find(netsim) == gActiveDevices.end()) {
        return false;
    }
    netsim->impl->transport = transport;
    return true;
}
}  // namespace qemu2
}  // namespace android

static void netsim_chr_connect(PacketStreamChardev* netsim,
                               const std::string& label) {
    // TODO(jansene): The controller_properties_file could be defined as
    // properties on the chardev, v.s. injected here.

    netsim::packet::NetsimdOptions options;
    std::shared_ptr<DeviceInfo> device_info;
    {
        const std::lock_guard<std::mutex> lock(gNetsimConfigurationLock);
        if (gNetsimConfiguration.closed || !gNetsimConfiguration.device_info) {
            return;
        }
        options = gNetsimConfiguration.options;
        device_info = gNetsimConfiguration.device_info;
    }

    auto channelFactory = [options = std::move(options)]() {
        return netsim::packet::CreateChannel(options);
    };

    auto protocol = android::qemu2::getPacketProtocol(label, device_info);

    auto channel = channelFactory();
    if (!channel) {
        dwarning(
                "Unable to connect to packet streamer, no %s emulation "
                "available",
                label.c_str());
        return;
    }

    auto transport = PacketStreamerTransport::create(
            netsim, std::move(protocol), channel, std::move(channelFactory));
    if (!android::qemu2::set_netsim_device_transport(netsim, transport)) {
        return;
    }
    transport->start();
    dinfo("Activated packet streamer for %s emulation", label.c_str());
}

static int netsim_chr_machine_done_hook(Chardev* chr);

static void netsim_chr_open(Chardev* chr,
                            ChardevBackend* /*backend*/,
                            bool* be_opened,
                            Error** /*errp*/) {
    // Defer connecting until chr_machine_done so qemu_android_ports_setup()
    // populates DeviceInfo.adb_port before InitialInfo is sent. If opened
    // after machine init has already completed, connect immediately.
    *be_opened = true;
    if (machine_init_done) {
        netsim_chr_machine_done_hook(chr);
    }
}

static void netsim_chr_incoming_bh(void* opaque) {
    PacketStreamChardev* netsim = NETSIM_CHARDEV(opaque);
    std::vector<std::vector<uint8_t>> packets;
    {
        const std::lock_guard<std::mutex> lock(netsim->impl->incoming_mutex);
        packets.swap(netsim->impl->incoming_packets);
    }
    for (auto& packet : packets) {
        qemu_chr_be_write(&netsim->parent, packet.data(), packet.size());
    }
}

static void netsim_chr_cleanup(Object* o) {
    PacketStreamChardev* netsim = NETSIM_CHARDEV(o);
    std::shared_ptr<PacketStreamerTransport> transport;
    {
        const std::lock_guard<std::mutex> lock(gActiveDevicesLock);
        gActiveDevices.erase(netsim);
        transport = netsim->impl->transport.lock();
        netsim->impl->transport.reset();
    }
    if (transport) {
        transport->cancel();
    }

    delete netsim->impl;
    netsim->impl = nullptr;
}

static int netsim_chr_machine_done_hook(Chardev* chr) {
    PacketStreamChardev* netsim = NETSIM_CHARDEV(chr);
    std::string label = netsim->parent.label ? netsim->parent.label : "";

    // Directly opening the channel can take >2 seconds, so assume it succeeds
    // and connect async once ports setup has finished. If this fails we will
    // simply not respond to any hardware requests.
    std::thread connect([netsim, label = std::move(label)]() {
        netsim_chr_connect(netsim, label);
    });
    connect.detach();
    return 0;
}

static void netsim_chr_init(Object* obj) {
    PacketStreamChardev* netsim = NETSIM_CHARDEV(obj);
    netsim->impl = new PacketStreamChardev::Impl(
            qemu_bh_new(netsim_chr_incoming_bh, netsim));

    const std::lock_guard<std::mutex> lock(gActiveDevicesLock);
    gActiveDevices.insert(netsim);
}

static void char_netsim_class_init(ObjectClass* oc, void* data) {
    ChardevClass* cc = CHARDEV_CLASS(oc);
    cc->chr_write = netsim_chr_write;
    cc->open = netsim_chr_open;
    cc->chr_machine_done = netsim_chr_machine_done_hook;
}

static const TypeInfo char_netsim_type_info = {
        .name = TYPE_CHARDEV_NETSIM,
        .parent = TYPE_CHARDEV,
        .instance_size = sizeof(PacketStreamChardev),
        .instance_init = netsim_chr_init,
        .instance_finalize = netsim_chr_cleanup,
        .class_init = char_netsim_class_init,
};

void close_netsim() {
    std::vector<std::shared_ptr<PacketStreamerTransport>> to_cancel;
    {
        const std::scoped_lock lock(gActiveDevicesLock,
                                    gNetsimConfigurationLock);
        gNetsimConfiguration.closed = true;
        gNetsimConfiguration.options = {};
        gNetsimConfiguration.device_info.reset();
        gNetsimConfiguration.adb_port = 0;
        for (auto device : gActiveDevices) {
            if (auto transport = device->impl->transport.lock()) {
                to_cancel.push_back(std::move(transport));
            }
        }
    }
    for (auto& transport : to_cancel) {
        transport->cancel();
    }
}

netsim::packet::NetsimdOptions get_netsim_options() {
    const std::lock_guard<std::mutex> lock(gNetsimConfigurationLock);
    return gNetsimConfiguration.options;
}

std::shared_ptr<DeviceInfo> get_netsim_device_info() {
    const std::lock_guard<std::mutex> lock(gNetsimConfigurationLock);
    return gNetsimConfiguration.device_info;
}

void set_netsim_adb_port(int adb_port) {
    const int normalized_port =
            (adb_port > 0 && adb_port <= 65535) ? adb_port : 0;
    const std::lock_guard<std::mutex> lock(gNetsimConfigurationLock);
    gNetsimConfiguration.adb_port = normalized_port;
    if (gNetsimConfiguration.device_info) {
        auto updated =
                std::make_shared<DeviceInfo>(*gNetsimConfiguration.device_info);
        updated->set_adb_port(normalized_port);
        gNetsimConfiguration.device_info = std::move(updated);
    }
}

void register_netsim(const std::string address,
                     const std::string name,
                     const std::string dns_server,
                     const std::string http_proxy,
                     const std::string netsim_args,
                     const std::string avd_path) {
    netsim::packet::SetPacketStreamEndpoint(address);
    const bool has_settings =
            agentsAvailable() && getConsoleAgents()->settings != nullptr;
    netsim::packet::NetsimdOptions options = {
            .no_cli_ui =
                    !has_settings || !feature_is_enabled(kFeature_NetsimCliUi),
            .no_web_ui =
                    !has_settings || !feature_is_enabled(kFeature_NetsimWebUi),
            .host_dns = dns_server,
            .http_proxy = http_proxy,
            .netsim_args = netsim_args,
    };
    DD("Producing channel: no_cli_ui: %d, no_web_ui %d, dns_server %s, "
       "netsim_args %s",
       options.no_cli_ui, options.no_web_ui, options.host_dns.c_str(),
       options.netsim_args.c_str());
    auto device_info = std::make_shared<DeviceInfo>();
    device_info->set_name(name);
    device_info->set_kind("EMULATOR");
    if (!avd_path.empty()) {
        device_info->set_avd_path(avd_path);
    }
    const AvdInfo* avd_info =
            has_settings ? getConsoleAgents()->settings->avdInfo() : nullptr;
    device_info->set_version(EMULATOR_VERSION_STRING);
    if (avd_info) {
        if (auto sdk_version = avdInfo_getBuildPropertyString(
                    avd_info, "ro.build.version.sdk")) {
            device_info->set_sdk_version(sdk_version);
        }
        if (auto build_id =
                    avdInfo_getBuildPropertyString(avd_info, "ro.build.id")) {
            device_info->set_build_id(build_id);
        }
        if (auto variant = avdInfo_getBuildPropertyString(avd_info,
                                                          "ro.build.flavor")) {
            device_info->set_variant(variant);
        }
        if (auto arch = avdInfo_getBuildPropertyString(avd_info,
                                                       "ro.product.cpu.abi")) {
            device_info->set_arch(arch);
        }
    }
    const std::lock_guard<std::mutex> lock(gNetsimConfigurationLock);
    gNetsimConfiguration.closed = false;
    gNetsimConfiguration.options = std::move(options);
    if (gNetsimConfiguration.adb_port > 0) {
        device_info->set_adb_port(gNetsimConfiguration.adb_port);
    }
    gNetsimConfiguration.device_info = std::move(device_info);
}

static void register_types(void) {
    type_register_static(&char_netsim_type_info);
}

type_init(register_types);
