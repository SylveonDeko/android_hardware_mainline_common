/*
 * Copyright 2022 The Android Open Source Project
 * Copyright (C) 2026 SylveonDeko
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

#define LOG_TAG "MainlineBluetooth"

#include "BluetoothHci.h"

#include <android-base/properties.h>
#include <cutils/properties.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <string.h>
#include <sys/uio.h>
#include <termios.h>

#include "log/log.h"

namespace {
int SetTerminalRaw(int fd) {
    termios terminal_settings;
    int rval = tcgetattr(fd, &terminal_settings);
    if (rval < 0) {
        return rval;
    }
    cfmakeraw(&terminal_settings);
    rval = tcsetattr(fd, TCSANOW, &terminal_settings);
    return rval;
}

constexpr uint8_t kCommandComplete = 0x0e;
constexpr uint8_t kCommandStatus = 0x0f;
constexpr uint16_t kReadLocalVersion = 0x1001;
constexpr uint16_t kWriteScanEnable = 0x0c1a;
constexpr uint16_t kTbfcReadParams = 0xfcc3;
constexpr uint16_t kTbfcWriteScanEnable = 0xfcfa;
constexpr uint16_t kManufacturerBroadcom = 0x000f;
constexpr uint16_t kManufacturerCypress = 0x0131;
constexpr uint8_t kScanDisabled = 0x00;
constexpr uint8_t kPageScanOnly = 0x02;
constexpr auto kTbfcProbeTimeout = std::chrono::milliseconds(500);
constexpr char kSleepProperty[] = "vendor.bluetooth.sleep";

uint16_t CommandOpcode(const std::vector<uint8_t>& packet) {
    return packet[0] | (packet[1] << 8);
}

std::optional<uint16_t> CompletedOpcode(const std::vector<uint8_t>& event) {
    if (event.size() >= 6 && event[0] == kCommandComplete) return event[3] | (event[4] << 8);
    if (event.size() >= 6 && event[0] == kCommandStatus) return event[4] | (event[5] << 8);
    return std::nullopt;
}

uint8_t CompletedStatus(const std::vector<uint8_t>& event) {
    return event[0] == kCommandComplete ? event[5] : event[2];
}
}  // namespace

using namespace ::android::hardware::bluetooth::hci;
using namespace ::android::hardware::bluetooth::async;

namespace aidl::android::hardware::bluetooth::impl {

std::optional<std::string> GetSystemProperty(const std::string& property) {
    std::array<char, PROPERTY_VALUE_MAX> value_array{0};
    auto value_len = property_get(property.c_str(), value_array.data(), nullptr);
    if (value_len <= 0) {
        return std::nullopt;
    }
    return std::string(value_array.data(), value_len);
}

bool starts_with(const std::string& str, const std::string& prefix) {
    return str.compare(0, prefix.length(), prefix) == 0;
}

BluetoothHci::BluetoothHci(const std::string& dev_path) {
    char property_bytes[PROPERTY_VALUE_MAX];
    property_get("vendor.ser.bt-uart", property_bytes, dev_path.c_str());
    mDevPath = std::string(property_bytes);
    mDeathRecipient = ndk::ScopedAIBinder_DeathRecipient(AIBinder_DeathRecipient_new(onClientDied));

    std::thread([this]() { watchSleepProperty(); }).detach();
}

void BluetoothHci::onClientDied(void* cookie) {
    ALOGI("Bluetooth stack died, closing");
    static_cast<BluetoothHci*>(cookie)->close();
}

void BluetoothHci::watchSleepProperty() {
    for (;;) {
        ::android::base::WaitForProperty(kSleepProperty, "1");
        setSleeping(true);
        ::android::base::WaitForProperty(kSleepProperty, "0");
        setSleeping(false);
    }
}

bool BluetoothHci::tbfcSupported(std::unique_lock<std::mutex>& lock) {
    if (mTbfcSupported.has_value()) {
        return mTbfcSupported.value();
    }
    if (mManufacturer != kManufacturerBroadcom && mManufacturer != kManufacturerCypress) {
        return false;
    }

    mProbeStatus.reset();
    sendOwnCommand(kTbfcReadParams, {});
    if (!mProbeDone.wait_for(lock, kTbfcProbeTimeout,
                             [this] { return mProbeStatus.has_value(); })) {
        ALOGW("No reply to the TBFC probe");
        return false;
    }

    mTbfcSupported = mProbeStatus.value() == 0;
    ALOGI("Controller %s TBFC", mTbfcSupported.value() ? "supports" : "does not support");
    return mTbfcSupported.value();
}

bool BluetoothHci::isOpen() {
    std::lock_guard<std::mutex> guard(mStateMutex);
    return mState == HalState::ONE_CLIENT;
}

void BluetoothHci::setSleeping(bool sleeping) {
    std::unique_lock<std::mutex> lock(mSleepMutex);
    if (mSleeping == sleeping || !isOpen()) {
        return;
    }
    if (sleeping && (!tbfcSupported(lock) || !isOpen())) {
        return;
    }

    mSleeping = sleeping;
    ALOGI("TBFC sleep %s", sleeping ? "on" : "off");
    if (sleeping) {
        sendOwnCommand(kWriteScanEnable, {kScanDisabled});
        sendOwnCommand(kTbfcWriteScanEnable, {0x01});
    } else {
        sendOwnCommand(kTbfcWriteScanEnable, {0x00});
        sendOwnCommand(kWriteScanEnable, {mScanEnable});
    }
}

void BluetoothHci::sendOwnCommand(uint16_t opcode, const std::vector<uint8_t>& params) {
    std::vector<uint8_t> packet = {static_cast<uint8_t>(opcode & 0xff),
                                   static_cast<uint8_t>(opcode >> 8),
                                   static_cast<uint8_t>(params.size())};
    packet.insert(packet.end(), params.begin(), params.end());

    std::lock_guard<std::mutex> guard(mStateMutex);
    if (mH4 == nullptr) {
        ALOGW("HCI closed, dropping command 0x%04x", opcode);
        return;
    }
    mOwnCommands.insert(opcode);
    mH4->Send(PacketType::COMMAND, packet);
}

bool BluetoothHci::handleEvent(const std::vector<uint8_t>& event) {
    auto opcode = CompletedOpcode(event);
    if (!opcode.has_value()) {
        return false;
    }

    std::lock_guard<std::mutex> guard(mSleepMutex);
    if (opcode == kReadLocalVersion && event[0] == kCommandComplete && event.size() >= 12 &&
        event[5] == 0) {
        mManufacturer = event[10] | (event[11] << 8);
        ALOGI("Controller manufacturer 0x%04x", mManufacturer.value());
    }

    auto it = mOwnCommands.find(opcode.value());
    if (it == mOwnCommands.end()) {
        return false;
    }
    mOwnCommands.erase(it);
    if (opcode == kTbfcReadParams) {
        mProbeStatus = CompletedStatus(event);
        mProbeDone.notify_all();
    }
    return true;
}

int BluetoothHci::getFdFromDevPath() {
    int fd = open(mDevPath.c_str(), O_RDWR);
    if (fd < 0) {
        ALOGE("Could not connect to bt: %s (%s)", mDevPath.c_str(), strerror(errno));
        return fd;
    }
    if (int ret = SetTerminalRaw(fd) < 0) {
        ALOGI("Could not make %s a raw terminal %d(%s)", mDevPath.c_str(), ret, strerror(errno));
    }
    return fd;
}

void BluetoothHci::reset() {
    // Send a reset command and wait until the command complete comes back.

    std::vector<uint8_t> reset = {0x03, 0x0c, 0x00};

    auto resetPromise = std::make_shared<std::promise<void>>();
    auto resetFuture = resetPromise->get_future();

    mH4 = std::make_shared<H4Protocol>(
            mFd,
            [](const std::vector<uint8_t>& raw_command) {
                ALOGI("Discarding %d bytes with command type",
                      static_cast<int>(raw_command.size()));
            },
            [](const std::vector<uint8_t>& raw_acl) {
                ALOGI("Discarding %d bytes with acl type", static_cast<int>(raw_acl.size()));
            },
            [](const std::vector<uint8_t>& raw_sco) {
                ALOGI("Discarding %d bytes with sco type", static_cast<int>(raw_sco.size()));
            },
            [resetPromise](const std::vector<uint8_t>& raw_event) {
                std::vector<uint8_t> reset_complete = {0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00};
                bool valid = raw_event.size() == 6 && raw_event[0] == reset_complete[0] &&
                             raw_event[1] == reset_complete[1] &&
                             // Don't compare the number of packets field.
                             raw_event[3] == reset_complete[3] &&
                             raw_event[4] == reset_complete[4] && raw_event[5] == reset_complete[5];
                if (valid) {
                    resetPromise->set_value();
                } else {
                    ALOGI("Discarding %d bytes with event type",
                          static_cast<int>(raw_event.size()));
                }
            },
            [](const std::vector<uint8_t>& raw_iso) {
                ALOGI("Discarding %d bytes with iso type", static_cast<int>(raw_iso.size()));
            },
            [this]() {
                ALOGI("HCI socket device disconnected while waiting for reset");
                mFdWatcher.StopWatchingFileDescriptors();
            });
    mFdWatcher.WatchFdForNonBlockingReads(mFd, [this](int) { mH4->OnDataReady(); });

    send(PacketType::COMMAND, reset);
    auto status = resetFuture.wait_for(std::chrono::seconds(1));
    mFdWatcher.StopWatchingFileDescriptors();
    if (status == std::future_status::ready) {
        ALOGI("HCI Reset successful");
    } else {
        ALOGE("HCI Reset Response not received in one second");
    }

    resetPromise.reset();
}

ndk::ScopedAStatus BluetoothHci::initialize(const std::shared_ptr<IBluetoothHciCallbacks>& cb) {
    ALOGI(__func__);

    if (cb == nullptr) {
        ALOGE("cb == nullptr! -> Unable to call initializationComplete(ERR)");
        abort();
    }

    HalState old_state = HalState::READY;
    {
        std::lock_guard<std::mutex> guard(mStateMutex);
        if (mState != HalState::READY) {
            old_state = mState;
        } else {
            mState = HalState::INITIALIZING;
        }
    }

    if (old_state != HalState::READY) {
        ALOGE("initialize: Unexpected State %d", static_cast<int>(old_state));
        close();
        cb->initializationComplete(Status::ALREADY_INITIALIZED);
        return ndk::ScopedAStatus::ok();
    }

    mCb = cb;
    management_.reset(new NetBluetoothMgmt);
    mFd = management_->openHci();
    if (mFd < 0) {
        management_.reset();

        ALOGI("Unable to open Linux interface, trying default path.");
        mFd = getFdFromDevPath();
        if (mFd < 0) {
            mState = HalState::READY;
            cb->initializationComplete(Status::UNABLE_TO_OPEN_INTERFACE);
            return ndk::ScopedAStatus::ok();
        }
    }

    AIBinder_linkToDeath(mCb->asBinder().get(), mDeathRecipient.get(), this);

    // TODO: HCI Reset on emulators since the bluetooth controller
    // cannot be powered on/off during the HAL setup; and the stack
    // might received spurious packets/events during boottime.
    // Proper solution would be to use bt-virtio or vsock to better
    // control the link to rootcanal and the controller lifetime.
    const std::string kBoardProperty = "ro.product.board";
    const std::string kCuttlefishBoard = "cutf";
    auto board_name = GetSystemProperty(kBoardProperty);
    if (board_name.has_value() &&
        (starts_with(board_name.value(), "cutf") || starts_with(board_name.value(), "goldfish"))) {
        reset();
    }

    mH4 = std::make_shared<H4Protocol>(
            mFd,
            [](const std::vector<uint8_t>& /* raw_command */) {
                LOG_ALWAYS_FATAL("Unexpected command!");
            },
            [this](const std::vector<uint8_t>& raw_acl) { mCb->aclDataReceived(raw_acl); },
            [this](const std::vector<uint8_t>& raw_sco) { mCb->scoDataReceived(raw_sco); },
            [this](const std::vector<uint8_t>& raw_event) {
                if (!handleEvent(raw_event)) mCb->hciEventReceived(raw_event);
            },
            [this](const std::vector<uint8_t>& raw_iso) { mCb->isoDataReceived(raw_iso); },
            [this]() {
                ALOGI("HCI socket device disconnected");
                mFdWatcher.StopWatchingFileDescriptors();
            });
    mFdWatcher.WatchFdForNonBlockingReads(mFd, [this](int) { mH4->OnDataReady(); });

    {
        std::lock_guard<std::mutex> guard(mStateMutex);
        mState = HalState::ONE_CLIENT;
    }
    ALOGI("initialization complete");
    mCb->initializationComplete(Status::SUCCESS);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BluetoothHci::close() {
    ALOGI(__func__);
    {
        std::lock_guard<std::mutex> guard(mStateMutex);
        if (mState != HalState::ONE_CLIENT) {
            LOG_ALWAYS_FATAL_IF(mState == HalState::INITIALIZING, "mState is INITIALIZING");
            ALOGI("Already closed");
        }
        mState = HalState::CLOSING;
    }

    mFdWatcher.StopWatchingFileDescriptors();

    if (management_) {
        management_->closeHci();
    } else {
        ::close(mFd);
    }

    if (mCb != nullptr) {
        AIBinder_unlinkToDeath(mCb->asBinder().get(), mDeathRecipient.get(), this);
    }

    {
        std::lock_guard<std::mutex> guard(mStateMutex);
        mState = HalState::READY;
        mH4 = nullptr;
    }

    std::lock_guard<std::mutex> guard(mSleepMutex);
    mSleeping = false;
    mScanEnable = kPageScanOnly;
    mOwnCommands.clear();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BluetoothHci::sendHciCommand(const std::vector<uint8_t>& packet) {
    if (packet.size() >= 4 && CommandOpcode(packet) == kWriteScanEnable) {
        std::lock_guard<std::mutex> guard(mSleepMutex);
        mScanEnable = packet[3];
        if (mSleeping) {
            std::vector<uint8_t> asleep = packet;
            asleep[3] = kScanDisabled;
            send(PacketType::COMMAND, asleep);
            return ndk::ScopedAStatus::ok();
        }
    }
    send(PacketType::COMMAND, packet);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BluetoothHci::sendAclData(const std::vector<uint8_t>& packet) {
    send(PacketType::ACL_DATA, packet);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BluetoothHci::sendScoData(const std::vector<uint8_t>& packet) {
    send(PacketType::SCO_DATA, packet);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BluetoothHci::sendIsoData(const std::vector<uint8_t>& packet) {
    send(PacketType::ISO_DATA, packet);
    return ndk::ScopedAStatus::ok();
}

void BluetoothHci::send(PacketType type, const std::vector<uint8_t>& v) {
    if (v.empty()) {
        ALOGE("Packet is empty, no data was found to be sent");
        abort();
    }

    std::lock_guard<std::mutex> guard(mStateMutex);
    if (mH4 == nullptr) {
        ALOGE("Illegal State");
        abort();
    }

    mH4->Send(type, v);
}

}  // namespace aidl::android::hardware::bluetooth::impl
