/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineVibrator"

#include "vibrator-impl/Vibrator.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parsedouble.h>
#include <android-base/properties.h>
#include <android-base/strings.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

namespace aidl {
namespace android {
namespace hardware {
namespace vibrator {

static constexpr int32_t kComposeDelayMaxMs = 1000;
static constexpr int32_t kComposeSizeMax = 256;

static constexpr int32_t kPwleV2DurationMinMs = 10;
static constexpr int32_t kPwleV2DurationMaxMs = 1000;
static constexpr int32_t kPwleV2CompositionSizeMax = 128;

static constexpr int32_t kRampStepMs = 10;
static constexpr int32_t kHoldMarginMs = 50;
static constexpr auto kRescanInterval = std::chrono::seconds(2);

static constexpr int32_t kErrorInvalidDuration = 1;

static constexpr const char* kPropertyDevice = "vendor.vibrator.device";
static constexpr const char* kPropertyDeviceNames = "vendor.vibrator.device_names";
static constexpr const char* kPropertyFrequencyNode = "vendor.vibrator.frequency_node";
static constexpr const char* kPropertyBandGainNode = "vendor.vibrator.band_gain_node";
static constexpr const char* kPropertyFrequencyMap = "vendor.vibrator.frequency_map";
static constexpr const char* kPropertyClickFrequency = "vendor.vibrator.click_frequency_hz";
static constexpr const char* kPropertyThudFrequency = "vendor.vibrator.thud_frequency_hz";
static constexpr const char* kPropertyResonantFrequency = "vendor.vibrator.resonant_frequency_hz";
static constexpr const char* kPropertyQFactor = "vendor.vibrator.q_factor";

static bool getFloatProperty(const std::string& key, float* out) {
    std::string value = ::android::base::GetProperty(key, "");
    if (value.empty()) {
        return false;
    }
    return ::android::base::ParseFloat(value, out);
}

static bool deviceSupportsRumble(int fd) {
    uint8_t evBits[(EV_MAX + 7) / 8] = {};
    if (ioctl(fd, EVIOCGBIT(0, sizeof(evBits)), evBits) < 0) {
        return false;
    }
    if (!(evBits[EV_FF / 8] & (1 << (EV_FF % 8)))) {
        return false;
    }

    uint8_t ffBits[(FF_MAX + 7) / 8] = {};
    if (ioctl(fd, EVIOCGBIT(EV_FF, sizeof(ffBits)), ffBits) < 0) {
        return false;
    }
    return ffBits[FF_RUMBLE / 8] & (1 << (FF_RUMBLE % 8));
}

static std::string deviceName(int fd) {
    char name[256] = {};
    if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0) {
        return "";
    }
    return name;
}

static bool isDeviceGone(int err) {
    return err == ENODEV || err == ENOENT || err == EBADF;
}

static float lerp(float from, float to, float t) {
    return from + (to - from) * t;
}

Vibrator::Vibrator() = default;

Vibrator::~Vibrator() {
    mGeneration++;
    stopOutput();
}

bool Vibrator::init() {
    loadProperties();

    std::lock_guard lock(mDeviceMutex);
    if (::android::base::GetProperty(kPropertyDevice, "").empty()) {
        mInputWatch.reset(inotify_init1(IN_NONBLOCK | IN_CLOEXEC));
        if (!mInputWatch.ok() ||
            inotify_add_watch(mInputWatch.get(), "/dev/input", IN_CREATE | IN_DELETE | IN_ATTRIB) <
                    0) {
            PLOG(WARNING) << "failed to watch /dev/input, relying on periodic rescans";
            mInputWatch.reset();
        }
    }
    scanDevicesLocked();
    if (mDevices.empty()) {
        LOG(WARNING) << "no FF-capable input device found yet, will rescan on demand";
    }
    return true;
}

void Vibrator::loadProperties() {
    getFloatProperty(kPropertyResonantFrequency, &mCachedResonantFrequency);
    getFloatProperty(kPropertyQFactor, &mCachedQFactor);

    mCachedClickDuration = ::android::base::GetIntProperty<int32_t>(
            "vendor.vibrator.effect.click.duration_ms", 30);
    mCachedDoubleClickDuration = ::android::base::GetIntProperty<int32_t>(
            "vendor.vibrator.effect.double_click.duration_ms", 80);
    mCachedTickDuration =
            ::android::base::GetIntProperty<int32_t>("vendor.vibrator.effect.tick.duration_ms", 15);
    mCachedThudDuration =
            ::android::base::GetIntProperty<int32_t>("vendor.vibrator.effect.thud.duration_ms", 50);
    mCachedPopDuration =
            ::android::base::GetIntProperty<int32_t>("vendor.vibrator.effect.pop.duration_ms", 10);
    mCachedHeavyClickDuration = ::android::base::GetIntProperty<int32_t>(
            "vendor.vibrator.effect.heavy_click.duration_ms", 50);
    mCachedTextureTickDuration = ::android::base::GetIntProperty<int32_t>(
            "vendor.vibrator.effect.texture_tick.duration_ms", 10);
    mCachedRingtoneDuration = ::android::base::GetIntProperty<int32_t>(
            "vendor.vibrator.effect.ringtone.duration_ms", 500);

    for (const auto& name :
         ::android::base::Split(::android::base::GetProperty(kPropertyDeviceNames, ""), ",")) {
        std::string trimmed = ::android::base::Trim(name);
        if (!trimmed.empty()) {
            mDeviceNames.push_back(trimmed);
        }
    }

    mFrequencyNodeName = ::android::base::GetProperty(kPropertyFrequencyNode, "");
    mBandGainNodeName = ::android::base::GetProperty(kPropertyBandGainNode, "");

    for (const auto& entry :
         ::android::base::Split(::android::base::GetProperty(kPropertyFrequencyMap, ""), ",")) {
        std::vector<std::string> pair = ::android::base::Split(::android::base::Trim(entry), ":");
        FrequencyAccelerationMapEntry mapEntry;
        if (pair.size() == 2 && ::android::base::ParseFloat(pair[0], &mapEntry.frequencyHz) &&
            ::android::base::ParseFloat(pair[1], &mapEntry.maxOutputAccelerationGs) &&
            mapEntry.frequencyHz > 0.0f && mapEntry.maxOutputAccelerationGs >= 0.0f) {
            mFrequencyMap.push_back(mapEntry);
        }
    }
    std::sort(mFrequencyMap.begin(), mFrequencyMap.end(),
              [](const auto& a, const auto& b) { return a.frequencyHz < b.frequencyHz; });

    if (!getFloatProperty(kPropertyClickFrequency, &mClickFrequency)) {
        mClickFrequency = mCachedResonantFrequency;
    }
    if (!getFloatProperty(kPropertyThudFrequency, &mThudFrequency)) {
        mThudFrequency = mCachedResonantFrequency;
    }

    LOG(INFO) << "properties - resonant_freq=" << mCachedResonantFrequency
              << " q_factor=" << mCachedQFactor << " device_names=" << mDeviceNames.size()
              << " frequency_node=" << mFrequencyNodeName
              << " frequency_map=" << mFrequencyMap.size() << " entries";
}

bool Vibrator::hasFrequencyControl() const {
    return !mFrequencyNodeName.empty() && mFrequencyMap.size() >= 2 &&
           mCachedResonantFrequency > 0.0f;
}

float Vibrator::frequencyMinimum() const {
    return mFrequencyMap.empty() ? 0.0f : mFrequencyMap.front().frequencyHz;
}

float Vibrator::frequencyMaximum() const {
    return mFrequencyMap.empty() ? 0.0f : mFrequencyMap.back().frequencyHz;
}

void Vibrator::scanDevicesLocked() {
    mLastScan = std::chrono::steady_clock::now();
    mScanned = true;

    std::vector<std::string> paths;
    std::string propDevice = ::android::base::GetProperty(kPropertyDevice, "");
    if (!propDevice.empty()) {
        paths.push_back(propDevice);
    } else {
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator("/dev/input", ec)) {
            if (entry.is_character_file(ec) &&
                entry.path().filename().string().starts_with("event")) {
                paths.push_back(entry.path().string());
            }
        }
        if (ec) {
            LOG(ERROR) << "error scanning /dev/input: " << ec.message();
        }
        std::sort(paths.begin(), paths.end());
    }

    std::vector<FfDevice> devices;
    for (const auto& path : paths) {
        auto existing = std::find_if(mDevices.begin(), mDevices.end(),
                                     [&](const FfDevice& d) { return d.path == path; });
        if (existing != mDevices.end() && existing->fd.ok()) {
            devices.push_back(std::move(*existing));
            continue;
        }

        ::android::base::unique_fd fd(open(path.c_str(), O_RDWR | O_CLOEXEC));
        if (!fd.ok() || !deviceSupportsRumble(fd.get())) {
            continue;
        }

        std::string name = deviceName(fd.get());
        if (!mDeviceNames.empty() &&
            std::none_of(mDeviceNames.begin(), mDeviceNames.end(),
                         [&](const std::string& n) { return name.find(n) != std::string::npos; })) {
            continue;
        }

        FfDevice device;
        device.fd = std::move(fd);
        device.path = path;
        device.name = name;
        if (!mFrequencyNodeName.empty()) {
            std::string node = "/sys/class/input/" +
                               std::filesystem::path(path).filename().string() + "/device/" +
                               mFrequencyNodeName;
            if (access(node.c_str(), W_OK) == 0) {
                device.frequencyNode = node;
            }
        }
        if (!mBandGainNodeName.empty()) {
            std::string node = "/sys/class/input/" +
                               std::filesystem::path(path).filename().string() + "/device/" +
                               mBandGainNodeName;
            if (access(node.c_str(), W_OK) == 0) {
                device.bandGainNode = node;
            }
        }

        LOG(INFO) << "using FF device " << device.path << " (" << device.name << ")"
                  << (device.frequencyNode.empty() ? "" : " with frequency control");
        devices.push_back(std::move(device));

        if (mDeviceNames.empty()) {
            break;
        }
    }

    mDevices = std::move(devices);
}

void Vibrator::readInputWatchLocked() {
    if (!mInputWatch.ok()) {
        return;
    }

    alignas(inotify_event) char buf[4096];
    ssize_t len;
    while ((len = read(mInputWatch.get(), buf, sizeof(buf))) > 0) {
        for (char* p = buf; p < buf + len;) {
            auto* event = reinterpret_cast<inotify_event*>(p);
            p += sizeof(inotify_event) + event->len;
            if (event->len == 0 || !std::string_view(event->name).starts_with("event")) {
                continue;
            }

            std::string path = std::string("/dev/input/") + event->name;
            if (event->mask & IN_DELETE) {
                std::erase_if(mDevices, [&](const FfDevice& d) { return d.path == path; });
            }
            mScanned = false;
        }
    }
}

void Vibrator::ensureDevicesLocked() {
    readInputWatchLocked();
    if (!mScanned || std::chrono::steady_clock::now() - mLastScan >= kRescanInterval) {
        scanDevicesLocked();
    }
}

bool Vibrator::applyOutputLocked(float amplitude, float frequencyHz, int32_t holdMs, Band band) {
    ensureDevicesLocked();

    uint16_t magnitude = amplitudeToMagnitude(amplitude);
    bool removed = false;

    for (auto& device : mDevices) {
        Band deviceBand = device.bandGainNode.empty() ? Band::kBoth : band;

        if (frequencyHz > 0.0f && !device.frequencyNode.empty()) {
            std::string hz = std::to_string(std::lround(frequencyHz));
            std::string frequency;
            switch (deviceBand) {
                case Band::kLow:
                    frequency = hz + " " + std::to_string(std::lround(mClickFrequency));
                    break;
                case Band::kHigh:
                    frequency = std::to_string(std::lround(mThudFrequency)) + " " + hz;
                    break;
                case Band::kBoth:
                    frequency = hz;
                    break;
            }
            if (frequency != device.lastFrequency) {
                if (::android::base::WriteStringToFile(frequency, device.frequencyNode)) {
                    device.lastFrequency = frequency;
                } else {
                    PLOG(ERROR) << "failed to set frequency on " << device.path;
                }
            }
        }

        if (!device.bandGainNode.empty() && device.lastBand != deviceBand) {
            const char* gain = deviceBand == Band::kLow    ? "100 0"
                               : deviceBand == Band::kHigh ? "0 100"
                                                           : "100 100";
            if (::android::base::WriteStringToFile(gain, device.bandGainNode)) {
                device.lastBand = deviceBand;
            } else {
                PLOG(ERROR) << "failed to set band gain on " << device.path;
            }
        }

        if (magnitude == 0) {
            if (device.effectId >= 0) {
                input_event stop = {
                        .type = EV_FF, .code = static_cast<uint16_t>(device.effectId), .value = 0};
                if (write(device.fd.get(), &stop, sizeof(stop)) < 0 && isDeviceGone(errno)) {
                    device.fd.reset();
                    removed = true;
                }
            }
            continue;
        }

        ff_effect effect = {};
        effect.type = FF_RUMBLE;
        effect.id = static_cast<int16_t>(device.effectId);
        effect.u.rumble.strong_magnitude = magnitude;
        effect.u.rumble.weak_magnitude = magnitude;
        effect.replay.length =
                static_cast<uint16_t>(std::clamp(holdMs, 1, static_cast<int32_t>(UINT16_MAX)));

        if (ioctl(device.fd.get(), EVIOCSFF, &effect) < 0) {
            if (isDeviceGone(errno)) {
                device.fd.reset();
                removed = true;
            } else {
                PLOG(ERROR) << "failed to upload FF effect to " << device.path;
            }
            continue;
        }
        device.effectId = effect.id;

        input_event play = {
                .type = EV_FF, .code = static_cast<uint16_t>(device.effectId), .value = 1};
        if (write(device.fd.get(), &play, sizeof(play)) < 0) {
            if (isDeviceGone(errno)) {
                device.fd.reset();
                removed = true;
            } else {
                PLOG(ERROR) << "failed to play FF effect on " << device.path;
            }
        }
    }

    if (removed) {
        std::erase_if(mDevices, [](const FfDevice& d) { return !d.fd.ok(); });
        mScanned = false;
    }

    return !mDevices.empty();
}

void Vibrator::stopOutputLocked() {
    for (auto& device : mDevices) {
        if (device.effectId < 0) {
            continue;
        }
        input_event stop = {
                .type = EV_FF, .code = static_cast<uint16_t>(device.effectId), .value = 0};
        if (write(device.fd.get(), &stop, sizeof(stop)) < 0 && !isDeviceGone(errno)) {
            PLOG(ERROR) << "failed to stop FF effect on " << device.path;
        }
        if (ioctl(device.fd.get(), EVIOCRMFF, device.effectId) < 0 && !isDeviceGone(errno)) {
            PLOG(ERROR) << "failed to erase FF effect on " << device.path;
        }
        device.effectId = -1;
    }
}

void Vibrator::applyOutput(float amplitude, float frequencyHz, int32_t holdMs, Band band) {
    std::lock_guard lock(mDeviceMutex);
    applyOutputLocked(amplitude, frequencyHz, holdMs, band);
}

void Vibrator::stopOutput() {
    std::lock_guard lock(mDeviceMutex);
    stopOutputLocked();
}

uint64_t Vibrator::beginVibration(const std::shared_ptr<IVibratorCallback>& callback, bool onMode) {
    std::shared_ptr<IVibratorCallback> previous;
    uint64_t generation;
    {
        std::lock_guard lock(mMutex);
        generation = ++mGeneration;
        previous = std::move(mVibrationCallback);
        mVibrationCallback = callback;
        mIsVibrating = true;
        mOnActive = onMode;
    }

    if (previous && previous != callback) {
        std::thread([previous] {
            if (!previous->onComplete().isOk()) {
                LOG(ERROR) << "failed to call onComplete";
            }
        }).detach();
    }
    return generation;
}

void Vibrator::finishVibration(uint64_t generation) {
    std::shared_ptr<IVibratorCallback> vibrationCallback, globalCallback;
    {
        std::lock_guard lock(mMutex);
        if (mGeneration != generation) {
            return;
        }
        stopOutput();
        vibrationCallback = std::move(mVibrationCallback);
        globalCallback = std::move(mGlobalVibrationCallback);
        mVibrationCallback = nullptr;
        mGlobalVibrationCallback = nullptr;
        mIsVibrating = false;
        mOnActive = false;
    }

    if (vibrationCallback && !vibrationCallback->onComplete().isOk()) {
        LOG(ERROR) << "failed to call onComplete";
    }
    if (globalCallback && !globalCallback->onComplete().isOk()) {
        LOG(ERROR) << "failed to call onComplete";
    }
}

void Vibrator::runSegments(uint64_t generation, std::vector<Segment> segments) {
    std::thread([this, generation, segments = std::move(segments),
                 sharedThis = this->ref<Vibrator>()] {
        int32_t remainingMs = 0;
        for (const auto& s : segments) {
            remainingMs += s.durationMs;
        }

        for (const auto& s : segments) {
            bool ramp =
                    s.startAmplitude != s.endAmplitude || s.startFrequencyHz != s.endFrequencyHz;
            int32_t elapsedMs = 0;
            do {
                if (mGeneration != generation) {
                    return;
                }
                float t = s.durationMs > 0 ? static_cast<float>(elapsedMs) / s.durationMs : 1.0f;
                applyOutput(lerp(s.startAmplitude, s.endAmplitude, t),
                            lerp(s.startFrequencyHz, s.endFrequencyHz, t),
                            remainingMs - elapsedMs + kHoldMarginMs, s.band);

                int32_t stepMs = ramp ? std::min(kRampStepMs, s.durationMs - elapsedMs)
                                      : s.durationMs - elapsedMs;
                if (stepMs > 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(stepMs));
                }
                elapsedMs += std::max(stepMs, 1);
            } while (elapsedMs < s.durationMs);
            remainingMs -= s.durationMs;
        }

        finishVibration(generation);
    }).detach();
}

uint16_t Vibrator::amplitudeToMagnitude(float amplitude) const {
    if (amplitude <= 0.0f) {
        return 0;
    }
    if (amplitude > 1.0f) {
        amplitude = 1.0f;
    }
    return static_cast<uint16_t>(amplitude * UINT16_MAX);
}

float Vibrator::getAmplitudeForStrength(EffectStrength strength) const {
    switch (strength) {
        case EffectStrength::LIGHT:
            return 0.33f;
        case EffectStrength::MEDIUM:
            return 0.67f;
        case EffectStrength::STRONG:
            return 1.0f;
        default:
            return 0.5f;
    }
}

int32_t Vibrator::getEffectDurationMs(Effect effect) const {
    switch (effect) {
        case Effect::CLICK:
            return mCachedClickDuration;
        case Effect::DOUBLE_CLICK:
            return mCachedDoubleClickDuration;
        case Effect::TICK:
            return mCachedTickDuration;
        case Effect::THUD:
            return mCachedThudDuration;
        case Effect::POP:
            return mCachedPopDuration;
        case Effect::HEAVY_CLICK:
            return mCachedHeavyClickDuration;
        case Effect::TEXTURE_TICK:
            return mCachedTextureTickDuration;
        case Effect::RINGTONE_1:
        case Effect::RINGTONE_2:
        case Effect::RINGTONE_3:
        case Effect::RINGTONE_4:
        case Effect::RINGTONE_5:
        case Effect::RINGTONE_6:
        case Effect::RINGTONE_7:
        case Effect::RINGTONE_8:
        case Effect::RINGTONE_9:
        case Effect::RINGTONE_10:
        case Effect::RINGTONE_11:
        case Effect::RINGTONE_12:
        case Effect::RINGTONE_13:
        case Effect::RINGTONE_14:
        case Effect::RINGTONE_15:
            return mCachedRingtoneDuration;
        default:
            return 0;
    }
}

int32_t Vibrator::getPrimitiveDurationMs(CompositePrimitive primitive) const {
    switch (primitive) {
        case CompositePrimitive::NOOP:
            return 0;
        case CompositePrimitive::CLICK:
            return mCachedClickDuration;
        case CompositePrimitive::THUD:
            return mCachedThudDuration;
        case CompositePrimitive::SPIN:
            return 80;
        case CompositePrimitive::QUICK_RISE:
            return 60;
        case CompositePrimitive::SLOW_RISE:
            return 100;
        case CompositePrimitive::QUICK_FALL:
            return 60;
        case CompositePrimitive::LIGHT_TICK:
            return mCachedTickDuration;
        case CompositePrimitive::LOW_TICK:
            return mCachedTickDuration;
        default:
            return 0;
    }
}

std::vector<Vibrator::Segment> Vibrator::effectSegments(Effect effect, float a) const {
    int32_t d = getEffectDurationMs(effect);
    float click = mClickFrequency;
    float thud = mThudFrequency;

    switch (effect) {
        case Effect::CLICK:
        case Effect::TICK:
        case Effect::POP:
            return {{a, a, click, click, d, Band::kHigh}};
        case Effect::DOUBLE_CLICK:
            return {{a, a, click, click, d / 3, Band::kHigh},
                    {0, 0, click, click, d / 3, Band::kHigh},
                    {a, a, click, click, d / 3, Band::kHigh}};
        case Effect::THUD:
            return {{a, a * 0.3f, thud, thud, d, Band::kLow}};
        case Effect::HEAVY_CLICK:
            return {{a, a, thud, thud, d, Band::kLow}};
        case Effect::TEXTURE_TICK:
            return {{a * 0.5f, a * 0.5f, click, click, d, Band::kHigh}};
        default:
            return {{a, a, click, click, d}};
    }
}

std::vector<Vibrator::Segment> Vibrator::primitiveSegments(CompositePrimitive primitive,
                                                           float a) const {
    int32_t d = getPrimitiveDurationMs(primitive);
    float click = mClickFrequency;
    float thud = mThudFrequency;

    switch (primitive) {
        case CompositePrimitive::CLICK:
            return {{a, a, click, click, d, Band::kHigh}};
        case CompositePrimitive::LIGHT_TICK:
            return {{a * 0.6f, a * 0.6f, click, click, d, Band::kHigh}};
        case CompositePrimitive::LOW_TICK:
            return {{a, a, thud, thud, d, Band::kLow}};
        case CompositePrimitive::THUD:
            return {{a, a * 0.3f, thud, thud, d, Band::kLow}};
        case CompositePrimitive::SPIN:
            return {{0, a, thud, click, d / 2}, {a, 0, click, thud, d - d / 2}};
        case CompositePrimitive::QUICK_RISE:
        case CompositePrimitive::SLOW_RISE:
            return {{0, a, click, click, d}};
        case CompositePrimitive::QUICK_FALL:
            return {{a, 0, click, click, d}};
        default:
            return {};
    }
}

void Vibrator::setGlobalVibrationCallback(const std::shared_ptr<IVibratorCallback>& callback) {
    std::shared_ptr<IVibratorCallback> immediateCallback = nullptr;
    {
        std::lock_guard lock(mMutex);
        if (mIsVibrating) {
            mGlobalVibrationCallback = callback;
        } else {
            immediateCallback = callback;
        }
    }
    if (immediateCallback) {
        std::thread([callback] {
            LOG(VERBOSE) << "notifying global callback onComplete (immediate)";
            if (!callback->onComplete().isOk()) {
                LOG(ERROR) << "failed to call onComplete";
            }
        }).detach();
    }
}

ndk::ScopedAStatus Vibrator::getCapabilities(int32_t* _aidl_return) {
    LOG(VERBOSE) << "getCapabilities";
    std::lock_guard lock(mMutex);
    if (mCapabilities == 0) {
        int32_t version;
        if (!getInterfaceVersion(&version).isOk()) {
            return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_ILLEGAL_STATE));
        }

        mCapabilities = IVibrator::CAP_ON_CALLBACK | IVibrator::CAP_PERFORM_CALLBACK |
                        IVibrator::CAP_AMPLITUDE_CONTROL | IVibrator::CAP_COMPOSE_EFFECTS |
                        IVibrator::CAP_ALWAYS_ON_CONTROL;

        if (mCachedResonantFrequency > 0.0f) {
            mCapabilities |= IVibrator::CAP_GET_RESONANT_FREQUENCY;
        }

        if (mCachedQFactor > 0.0f) {
            mCapabilities |= IVibrator::CAP_GET_Q_FACTOR;
        }

        if (version >= 3) {
            mCapabilities |= IVibrator::CAP_PERFORM_VENDOR_EFFECTS;
            if (hasFrequencyControl()) {
                mCapabilities |=
                        IVibrator::CAP_FREQUENCY_CONTROL | IVibrator::CAP_COMPOSE_PWLE_EFFECTS_V2;
            }
        }
    }

    *_aidl_return = mCapabilities;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::off() {
    LOG(VERBOSE) << "off";
    std::shared_ptr<IVibratorCallback> callback, globalCallback;
    {
        std::lock_guard lock(mMutex);
        mGeneration++;
        callback = std::move(mVibrationCallback);
        globalCallback = std::move(mGlobalVibrationCallback);
        mIsVibrating = false;
        mOnActive = false;
        mVibrationCallback = nullptr;
        mGlobalVibrationCallback = nullptr;
    }

    stopOutput();

    if (callback || globalCallback) {
        std::thread([callback, globalCallback] {
            if (callback && !callback->onComplete().isOk()) {
                LOG(ERROR) << "failed to call onComplete";
            }
            if (globalCallback && !globalCallback->onComplete().isOk()) {
                LOG(ERROR) << "failed to call onComplete";
            }
        }).detach();
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::on(int32_t timeoutMs,
                                const std::shared_ptr<IVibratorCallback>& callback) {
    LOG(VERBOSE) << "on for " << timeoutMs << "ms";
    if (timeoutMs <= 0) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    mOnDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    uint64_t generation = beginVibration(callback, true);
    applyOutput(mCurrentAmplitude, mCachedResonantFrequency, timeoutMs, Band::kBoth);

    std::thread([this, generation, timeoutMs, sharedThis = this->ref<Vibrator>()] {
        std::this_thread::sleep_for(std::chrono::milliseconds(timeoutMs));
        finishVibration(generation);
    }).detach();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::perform(Effect effect, EffectStrength strength,
                                     const std::shared_ptr<IVibratorCallback>& callback,
                                     int32_t* _aidl_return) {
    LOG(VERBOSE) << "perform effect=" << toString(effect) << " strength=" << toString(strength);

    std::vector<Effect> supported;
    getSupportedEffects(&supported);
    if (std::find(supported.begin(), supported.end(), effect) == supported.end()) {
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
    }
    if (strength != EffectStrength::LIGHT && strength != EffectStrength::MEDIUM &&
        strength != EffectStrength::STRONG) {
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
    }

    uint64_t generation = beginVibration(callback, false);
    runSegments(generation, effectSegments(effect, getAmplitudeForStrength(strength)));

    *_aidl_return = getEffectDurationMs(effect);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::performVendorEffect(
        const VendorEffect& effect, const std::shared_ptr<IVibratorCallback>& callback) {
    LOG(VERBOSE) << "performVendorEffect";

    int32_t capabilities = 0;
    if (!getCapabilities(&capabilities).isOk()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if ((capabilities & IVibrator::CAP_PERFORM_VENDOR_EFFECTS) == 0) {
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
    }

    EffectStrength strength = effect.strength;
    if (strength != EffectStrength::LIGHT && strength != EffectStrength::MEDIUM &&
        strength != EffectStrength::STRONG) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    float scale = effect.scale;
    if (scale < 0) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    float vendorScale = effect.vendorScale;
    if (vendorScale < 0) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    int32_t durationMs = 0;
    if (!effect.vendorData.getInt("DURATION_MS", &durationMs) || durationMs <= 0) {
        return ndk::ScopedAStatus::fromServiceSpecificError(kErrorInvalidDuration);
    }

    float amplitude = getAmplitudeForStrength(strength);
    if (scale > 0) {
        amplitude *= scale;
    }
    if (vendorScale > 0) {
        amplitude *= vendorScale;
    }
    amplitude = std::min(amplitude, 1.0f);

    uint64_t generation = beginVibration(callback, false);
    runSegments(generation, {{amplitude, amplitude, mCachedResonantFrequency,
                              mCachedResonantFrequency, durationMs}});
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedEffects(std::vector<Effect>* _aidl_return) {
    *_aidl_return = {
            Effect::CLICK, Effect::DOUBLE_CLICK, Effect::TICK,         Effect::THUD,
            Effect::POP,   Effect::HEAVY_CLICK,  Effect::TEXTURE_TICK,
    };
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::setAmplitude(float amplitude) {
    LOG(VERBOSE) << "setAmplitude " << amplitude;
    if (amplitude <= 0.0f || amplitude > 1.0f) {
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_ILLEGAL_ARGUMENT));
    }

    int32_t capabilities = 0;
    if (!getCapabilities(&capabilities).isOk()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (mExternalControlEnabled) {
        if (!(capabilities & IVibrator::CAP_EXTERNAL_AMPLITUDE_CONTROL)) {
            return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
        }
    } else {
        if (!(capabilities & IVibrator::CAP_AMPLITUDE_CONTROL)) {
            return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
        }
    }

    mCurrentAmplitude = amplitude;
    if (mOnActive) {
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                mOnDeadline.load() - std::chrono::steady_clock::now());
        if (remaining.count() > 0) {
            applyOutput(amplitude, mCachedResonantFrequency,
                        static_cast<int32_t>(remaining.count()), Band::kBoth);
        }
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::setExternalControl(bool enabled) {
    LOG(VERBOSE) << "setExternalControl " << enabled;

    int32_t capabilities = 0;
    if (!getCapabilities(&capabilities).isOk()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (!(capabilities & IVibrator::CAP_EXTERNAL_CONTROL)) {
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
    }

    if (!enabled) {
        stopOutput();
    }
    mExternalControlEnabled = enabled;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getCompositionDelayMax(int32_t* maxDelayMs) {
    *maxDelayMs = kComposeDelayMaxMs;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getCompositionSizeMax(int32_t* maxSize) {
    *maxSize = kComposeSizeMax;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedPrimitives(std::vector<CompositePrimitive>* supported) {
    *supported = {
            CompositePrimitive::NOOP,       CompositePrimitive::CLICK,
            CompositePrimitive::THUD,       CompositePrimitive::SPIN,
            CompositePrimitive::QUICK_RISE, CompositePrimitive::SLOW_RISE,
            CompositePrimitive::QUICK_FALL, CompositePrimitive::LIGHT_TICK,
            CompositePrimitive::LOW_TICK,
    };
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getPrimitiveDuration(CompositePrimitive primitive,
                                                  int32_t* durationMs) {
    std::vector<CompositePrimitive> supported;
    getSupportedPrimitives(&supported);
    if (std::find(supported.begin(), supported.end(), primitive) == supported.end()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    *durationMs = getPrimitiveDurationMs(primitive);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::compose(const std::vector<CompositeEffect>& composite,
                                     const std::shared_ptr<IVibratorCallback>& callback) {
    if (composite.size() > static_cast<size_t>(kComposeSizeMax)) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    std::vector<CompositePrimitive> supported;
    getSupportedPrimitives(&supported);

    std::vector<Segment> segments;
    for (const auto& e : composite) {
        if (e.delayMs < 0 || e.delayMs > kComposeDelayMaxMs) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        if (e.scale < 0.0f || e.scale > 1.0f) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        if (std::find(supported.begin(), supported.end(), e.primitive) == supported.end()) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }

        if (e.delayMs > 0) {
            segments.push_back({0, 0, mClickFrequency, mClickFrequency, e.delayMs});
        }
        for (const auto& s : primitiveSegments(e.primitive, e.scale)) {
            segments.push_back(s);
        }
    }

    uint64_t generation = beginVibration(callback, false);
    runSegments(generation, std::move(segments));
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedAlwaysOnEffects(std::vector<Effect>* _aidl_return) {
    return getSupportedEffects(_aidl_return);
}

ndk::ScopedAStatus Vibrator::alwaysOnEnable(int32_t id, Effect effect, EffectStrength strength) {
    std::vector<Effect> effects;
    getSupportedAlwaysOnEffects(&effects);

    if (std::find(effects.begin(), effects.end(), effect) == effects.end()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    LOG(VERBOSE) << "enabling always-on ID " << id << " with " << toString(effect) << "/"
                 << toString(strength);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::alwaysOnDisable(int32_t id) {
    LOG(VERBOSE) << "disabling always-on ID " << id;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getResonantFrequency(float* resonantFreqHz) {
    int32_t capabilities = 0;
    if (!getCapabilities(&capabilities).isOk()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (!(capabilities & IVibrator::CAP_GET_RESONANT_FREQUENCY)) {
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
    }

    *resonantFreqHz = mCachedResonantFrequency;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getQFactor(float* qFactor) {
    int32_t capabilities = 0;
    if (!getCapabilities(&capabilities).isOk()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (!(capabilities & IVibrator::CAP_GET_Q_FACTOR)) {
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
    }

    *qFactor = mCachedQFactor;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getFrequencyResolution(float* freqResolutionHz) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

ndk::ScopedAStatus Vibrator::getFrequencyMinimum(float* freqMinimumHz) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

ndk::ScopedAStatus Vibrator::getBandwidthAmplitudeMap(std::vector<float>* _aidl_return) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

ndk::ScopedAStatus Vibrator::getPwlePrimitiveDurationMax(int32_t* durationMs) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

ndk::ScopedAStatus Vibrator::getPwleCompositionSizeMax(int32_t* maxSize) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

ndk::ScopedAStatus Vibrator::getSupportedBraking(std::vector<Braking>* supported) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

ndk::ScopedAStatus Vibrator::composePwle(const std::vector<PrimitivePwle>& composite,
                                         const std::shared_ptr<IVibratorCallback>& callback) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

ndk::ScopedAStatus Vibrator::getFrequencyToOutputAccelerationMap(
        std::vector<FrequencyAccelerationMapEntry>* _aidl_return) {
    if (!hasFrequencyControl()) {
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
    }
    *_aidl_return = mFrequencyMap;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getPwleV2PrimitiveDurationMaxMillis(int32_t* maxDurationMs) {
    if (!hasFrequencyControl()) {
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
    }
    *maxDurationMs = kPwleV2DurationMaxMs;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getPwleV2PrimitiveDurationMinMillis(int32_t* minDurationMs) {
    if (!hasFrequencyControl()) {
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
    }
    *minDurationMs = kPwleV2DurationMinMs;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getPwleV2CompositionSizeMax(int32_t* maxSize) {
    if (!hasFrequencyControl()) {
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
    }
    *maxSize = kPwleV2CompositionSizeMax;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::composePwleV2(const CompositePwleV2& composite,
                                           const std::shared_ptr<IVibratorCallback>& callback) {
    if (!hasFrequencyControl()) {
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
    }

    const auto& points = composite.pwlePrimitives;
    if (points.empty() || points.size() > static_cast<size_t>(kPwleV2CompositionSizeMax)) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    float minHz = frequencyMinimum();
    float maxHz = frequencyMaximum();
    std::vector<Segment> segments;
    float amplitude = 0.0f;
    float frequency = points.front().frequencyHz;

    for (const auto& p : points) {
        if (p.amplitude < 0.0f || p.amplitude > 1.0f || p.frequencyHz < minHz ||
            p.frequencyHz > maxHz || p.timeMillis < 0 || p.timeMillis > kPwleV2DurationMaxMs) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        if (p.timeMillis > 0) {
            segments.push_back({amplitude, p.amplitude, frequency, p.frequencyHz, p.timeMillis});
        }
        amplitude = p.amplitude;
        frequency = p.frequencyHz;
    }

    uint64_t generation = beginVibration(callback, false);
    runSegments(generation, std::move(segments));
    return ndk::ScopedAStatus::ok();
}

}  // namespace vibrator
}  // namespace hardware
}  // namespace android
}  // namespace aidl
