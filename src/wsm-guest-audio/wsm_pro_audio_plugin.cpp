// WSM Pro Audio — macOS User-Space CoreAudio HAL AudioServerPlugIn
//
// Exposes the "WSM Pro Audio" virtual audio device (48 kHz / 96 kHz, 64–256 frame buffers,
// stereo IEEE float32 full-duplex) to macOS CoreAudio (Logic Pro, GarageBand, Safari, etc.).
//
// Real-time I/O path (`DoIOOperation`):
//   - Strictly lock-free, allocation-free, zero-syscall, zero-VM-exit reads/writes directly into
//     the 2 MiB shared-memory ring buffer (`wsm::proto::ProAudioRingView`) mapped from the VMM's
//     shared memory region (ivshmem-plain BAR 2 under QEMU or direct GPA region under wsm-vmm).
//
// Build on macOS: see Makefile in this directory -> installs /Library/Audio/Plug-Ins/HAL/WSMProAudio.driver

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>

#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "wsm/pro_audio_shm.hpp"

namespace {

// Object IDs inside the AudioServerPlugIn hierarchy.
enum : AudioObjectID {
    kObjPlugIn       = kAudioObjectPlugInObject, // 1
    kObjDevice       = 2,
    kObjStreamOut    = 3,
    kObjStreamIn     = 4,
    kObjVolumeOut    = 5,
    kObjMuteOut      = 6,
};

constexpr const char* kDefaultShmPath = "/var/run/wsm-pro-audio.shm";

struct WsmProAudioState {
    AudioServerPlugInHostRef host = nullptr;
    pthread_mutex_t state_mu = PTHREAD_MUTEX_INITIALIZER;

    // Shared memory mapping (2 MiB ProAudioShmHeader + SPSC rings).
    int shm_fd = -1;
    void* shm_ptr = nullptr;
    wsm::proto::ProAudioRingView ring{nullptr};

    // Device parameters (48 kHz / 96 kHz, 64–256 frames, stereo f32).
    Float64 sample_rate = 48000.0;
    UInt32 buffer_frames = 128;
    UInt32 channels = 2;
    Float32 volume_scalar = 1.0f;
    bool muted = false;

    // Real-time clock anchor (updated only while IO is active).
    std::atomic<uint32_t> io_client_count{0};
    mach_timebase_info_data_t timebase{};
    uint64_t anchor_host_time = 0;
    Float64 host_ticks_per_frame = 0.0;
    UInt64 number_time_stamps = 0;
    UInt64 timestamp_seed = 1;

    void recompute_clock_rate() {
        if (timebase.denom == 0) mach_timebase_info(&timebase);
        const double ns_per_tick = static_cast<double>(timebase.numer) / static_cast<double>(timebase.denom);
        const double ticks_per_sec = 1e9 / ns_per_tick;
        host_ticks_per_frame = ticks_per_sec / sample_rate;
    }

    void map_shm_if_needed() {
        if (shm_ptr) return;
        const char* path = std::getenv("WSM_PRO_AUDIO_SHM_PATH");
        if (!path || !*path) path = kDefaultShmPath;
        shm_fd = ::open(path, O_RDWR);
        if (shm_fd < 0) return;

        void* mem = ::mmap(nullptr, wsm::proto::kProAudioShmSize,
                           PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
        if (mem == MAP_FAILED) {
            ::close(shm_fd);
            shm_fd = -1;
            return;
        }
        shm_ptr = mem;
        ring = wsm::proto::ProAudioRingView(shm_ptr);
        if (ring.valid()) {
            auto* h = ring.header();
            sample_rate = static_cast<Float64>(wsm::proto::clamp_pro_audio_sample_rate(h->config.sample_rate));
            buffer_frames = wsm::proto::clamp_pro_audio_period(h->config.period_frames);
            channels = wsm::proto::clamp_pro_audio_channels(h->config.channels);
            h->config.flags.fetch_or(wsm::proto::kProAudioFlagGuestReady, std::memory_order_release);
            recompute_clock_rate();
        }
    }

    void unmap_shm() {
        if (shm_ptr) {
            if (ring.valid()) {
                ring.header()->pb_prod.guest_io_active.store(0u, std::memory_order_release);
                ring.header()->config.flags.fetch_and(
                    ~(wsm::proto::kProAudioFlagGuestReady | wsm::proto::kProAudioFlagGuestRunning),
                    std::memory_order_release);
            }
            ::munmap(shm_ptr, wsm::proto::kProAudioShmSize);
            shm_ptr = nullptr;
            ring = wsm::proto::ProAudioRingView(nullptr);
        }
        if (shm_fd >= 0) {
            ::close(shm_fd);
            shm_fd = -1;
        }
    }
};

WsmProAudioState g_state;
std::atomic<ULONG> g_ref_count{1};

AudioStreamBasicDescription make_stream_format(Float64 rate, UInt32 ch) {
    AudioStreamBasicDescription asbd{};
    asbd.mSampleRate = rate;
    asbd.mFormatID = kAudioFormatLinearPCM;
    asbd.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    asbd.mBytesPerPacket = ch * sizeof(float);
    asbd.mFramesPerPacket = 1;
    asbd.mBytesPerFrame = ch * sizeof(float);
    asbd.mChannelsPerFrame = ch;
    asbd.mBitsPerChannel = 32;
    return asbd;
}

// ============================================================================
// COM / IUnknown Boilerplate
// ============================================================================
HRESULT Wsm_QueryInterface(void* inDriver, REFIID inUUID, LPVOID* outInterface) {
    if (!outInterface) return E_POINTER;
    CFUUIDRef req = CFUUIDCreateFromUUIDBytes(nullptr, inUUID);
    const bool match = CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(req);
    if (!match) {
        *outInterface = nullptr;
        return E_NOINTERFACE;
    }
    g_ref_count.fetch_add(1u, std::memory_order_relaxed);
    *outInterface = inDriver;
    return S_OK;
}

ULONG Wsm_AddRef(void*) {
    return g_ref_count.fetch_add(1u, std::memory_order_relaxed) + 1u;
}

ULONG Wsm_Release(void*) {
    const ULONG prev = g_ref_count.fetch_sub(1u, std::memory_order_acq_rel);
    if (prev <= 1u) {
        g_state.unmap_shm();
        return 0;
    }
    return prev - 1u;
}

// ============================================================================
// Lifecycle
// ============================================================================
OSStatus Wsm_Initialize(AudioServerPlugInDriverRef, AudioServerPlugInHostRef inHost) {
    pthread_mutex_lock(&g_state.state_mu);
    g_state.host = inHost;
    mach_timebase_info(&g_state.timebase);
    g_state.recompute_clock_rate();
    g_state.map_shm_if_needed();
    pthread_mutex_unlock(&g_state.state_mu);
    return kAudioHardwareNoError;
}

OSStatus Wsm_CreateDevice(AudioServerPlugInDriverRef, CFDictionaryRef, const AudioServerPlugInClientInfo*, AudioObjectID*) {
    return kAudioHardwareUnsupportedOperationError;
}

OSStatus Wsm_DestroyDevice(AudioServerPlugInDriverRef, AudioObjectID) {
    return kAudioHardwareUnsupportedOperationError;
}

OSStatus Wsm_AddDeviceClient(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo*) {
    return kAudioHardwareNoError;
}

OSStatus Wsm_RemoveDeviceClient(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo*) {
    return kAudioHardwareNoError;
}

OSStatus Wsm_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef, AudioObjectID, UInt64 inChangeAction, void*) {
    pthread_mutex_lock(&g_state.state_mu);
    if (inChangeAction == 48000 || inChangeAction == 96000) {
        g_state.sample_rate = static_cast<Float64>(inChangeAction);
        g_state.recompute_clock_rate();
        ++g_state.timestamp_seed;
    }
    pthread_mutex_unlock(&g_state.state_mu);
    return kAudioHardwareNoError;
}

OSStatus Wsm_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void*) {
    return kAudioHardwareNoError;
}

// ============================================================================
// Property Queries
// ============================================================================
Boolean Wsm_HasProperty(AudioServerPlugInDriverRef,
                        AudioObjectID inObjectID,
                        pid_t,
                        const AudioObjectPropertyAddress* inAddress) {
    if (!inAddress) return false;
    const AudioObjectPropertySelector sel = inAddress->mSelector;

    if (inObjectID == kObjPlugIn) {
        switch (sel) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioObjectPropertyManufacturer:
            case kAudioObjectPropertyOwnedObjects:
            case kAudioPlugInPropertyDeviceList:
            case kAudioPlugInPropertyTranslateUIDToDevice:
            case kAudioPlugInPropertyResourceBundle:
                return true;
            default:
                return false;
        }
    }
    if (inObjectID == kObjDevice) {
        switch (sel) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioObjectPropertyName:
            case kAudioObjectPropertyManufacturer:
            case kAudioObjectPropertyOwnedObjects:
            case kAudioDevicePropertyDeviceUID:
            case kAudioDevicePropertyModelUID:
            case kAudioDevicePropertyTransportType:
            case kAudioDevicePropertyRelatedDevices:
            case kAudioDevicePropertyClockDomain:
            case kAudioDevicePropertyDeviceIsAlive:
            case kAudioDevicePropertyDeviceIsRunning:
            case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            case kAudioDevicePropertyLatency:
            case kAudioDevicePropertyStreams:
            case kAudioDevicePropertySafetyOffset:
            case kAudioDevicePropertyNominalSampleRate:
            case kAudioDevicePropertyAvailableNominalSampleRates:
            case kAudioDevicePropertyBufferFrameSize:
            case kAudioDevicePropertyBufferFrameSizeRange:
            case kAudioDevicePropertyZeroTimeStampPeriod:
            case kAudioDevicePropertyPreferredChannelsForStereo:
            case kAudioDevicePropertyPreferredChannelLayout:
                return true;
            default:
                return false;
        }
    }
    if (inObjectID == kObjStreamOut || inObjectID == kObjStreamIn) {
        switch (sel) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioStreamPropertyIsActive:
            case kAudioStreamPropertyDirection:
            case kAudioStreamPropertyTerminalType:
            case kAudioStreamPropertyStartingChannel:
            case kAudioStreamPropertyLatency:
            case kAudioStreamPropertyVirtualFormat:
            case kAudioStreamPropertyPhysicalFormat:
            case kAudioStreamPropertyAvailableVirtualFormats:
            case kAudioStreamPropertyAvailablePhysicalFormats:
                return true;
            default:
                return false;
        }
    }
    return false;
}

OSStatus Wsm_IsPropertySettable(AudioServerPlugInDriverRef,
                                AudioObjectID inObjectID,
                                pid_t,
                                const AudioObjectPropertyAddress* inAddress,
                                Boolean* outIsSettable) {
    if (!inAddress || !outIsSettable) return kAudioHardwareIllegalOperationError;
    *outIsSettable = false;
    if (inObjectID == kObjDevice &&
        (inAddress->mSelector == kAudioDevicePropertyNominalSampleRate ||
         inAddress->mSelector == kAudioDevicePropertyBufferFrameSize)) {
        *outIsSettable = true;
    }
    return kAudioHardwareNoError;
}

OSStatus Wsm_GetPropertyDataSize(AudioServerPlugInDriverRef,
                                 AudioObjectID inObjectID,
                                 pid_t,
                                 const AudioObjectPropertyAddress* inAddress,
                                 UInt32,
                                 const void*,
                                 UInt32* outDataSize) {
    if (!inAddress || !outDataSize) return kAudioHardwareIllegalOperationError;
    const AudioObjectPropertySelector sel = inAddress->mSelector;

    if (inObjectID == kObjPlugIn) {
        switch (sel) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioPlugInPropertyTranslateUIDToDevice:
                *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioObjectPropertyManufacturer:
            case kAudioPlugInPropertyResourceBundle:
                *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
            case kAudioPlugInPropertyDeviceList:
                *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }
    if (inObjectID == kObjDevice) {
        switch (sel) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioDevicePropertyTransportType:
            case kAudioDevicePropertyClockDomain:
            case kAudioDevicePropertyDeviceIsAlive:
            case kAudioDevicePropertyDeviceIsRunning:
            case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            case kAudioDevicePropertyLatency:
            case kAudioDevicePropertySafetyOffset:
            case kAudioDevicePropertyBufferFrameSize:
            case kAudioDevicePropertyZeroTimeStampPeriod:
                *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioObjectPropertyName:
            case kAudioObjectPropertyManufacturer:
            case kAudioDevicePropertyDeviceUID:
            case kAudioDevicePropertyModelUID:
                *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
            case kAudioDevicePropertyRelatedDevices:
                *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
                *outDataSize = 2 * sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioDevicePropertyStreams:
                if (inAddress->mScope == kAudioObjectPropertyScopeOutput ||
                    inAddress->mScope == kAudioObjectPropertyScopeInput) {
                    *outDataSize = sizeof(AudioObjectID);
                } else {
                    *outDataSize = 2 * sizeof(AudioObjectID);
                }
                return kAudioHardwareNoError;
            case kAudioDevicePropertyNominalSampleRate:
                *outDataSize = sizeof(Float64); return kAudioHardwareNoError;
            case kAudioDevicePropertyAvailableNominalSampleRates:
                *outDataSize = 2 * sizeof(AudioValueRange); return kAudioHardwareNoError;
            case kAudioDevicePropertyBufferFrameSizeRange:
                *outDataSize = sizeof(AudioValueRange); return kAudioHardwareNoError;
            case kAudioDevicePropertyPreferredChannelsForStereo:
                *outDataSize = 2 * sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioDevicePropertyPreferredChannelLayout:
                *outDataSize = offsetof(AudioChannelLayout, mChannelDescriptions) + 2 * sizeof(AudioChannelDescription);
                return kAudioHardwareNoError;
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }
    if (inObjectID == kObjStreamOut || inObjectID == kObjStreamIn) {
        switch (sel) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioStreamPropertyIsActive:
            case kAudioStreamPropertyDirection:
            case kAudioStreamPropertyTerminalType:
            case kAudioStreamPropertyStartingChannel:
            case kAudioStreamPropertyLatency:
                *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioStreamPropertyVirtualFormat:
            case kAudioStreamPropertyPhysicalFormat:
                *outDataSize = sizeof(AudioStreamBasicDescription); return kAudioHardwareNoError;
            case kAudioStreamPropertyAvailableVirtualFormats:
            case kAudioStreamPropertyAvailablePhysicalFormats:
                *outDataSize = 2 * sizeof(AudioStreamRangedDescription); return kAudioHardwareNoError;
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }
    return kAudioHardwareBadObjectError;
}

OSStatus Wsm_GetPropertyData(AudioServerPlugInDriverRef,
                             AudioObjectID inObjectID,
                             pid_t,
                             const AudioObjectPropertyAddress* inAddress,
                             UInt32,
                             const void* inQualifierData,
                             UInt32 inDataSize,
                             UInt32* outDataSize,
                             void* outData) {
    if (!inAddress || !outDataSize || !outData) return kAudioHardwareIllegalOperationError;
    const AudioObjectPropertySelector sel = inAddress->mSelector;

    if (inObjectID == kObjPlugIn) {
        switch (sel) {
            case kAudioObjectPropertyBaseClass:
                *static_cast<AudioClassID*>(outData) = kAudioObjectClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyClass:
                *static_cast<AudioClassID*>(outData) = kAudioPlugInClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner:
                *static_cast<AudioObjectID*>(outData) = kAudioObjectUnknown; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioObjectPropertyManufacturer:
                *static_cast<CFStringRef*>(outData) = CFSTR("WSM"); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
            case kAudioPlugInPropertyResourceBundle:
                *static_cast<CFStringRef*>(outData) = CFSTR(""); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
            case kAudioPlugInPropertyDeviceList:
                *static_cast<AudioObjectID*>(outData) = kObjDevice; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioPlugInPropertyTranslateUIDToDevice: {
                AudioObjectID id = kAudioObjectUnknown;
                if (inQualifierData) {
                    CFStringRef uid = *static_cast<const CFStringRef*>(inQualifierData);
                    if (uid && CFStringCompare(uid, CFSTR("com.wsm.proaudio.device"), 0) == kCFCompareEqualTo) {
                        id = kObjDevice;
                    }
                }
                *static_cast<AudioObjectID*>(outData) = id;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjDevice) {
        switch (sel) {
            case kAudioObjectPropertyBaseClass:
                *static_cast<AudioClassID*>(outData) = kAudioObjectClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyClass:
                *static_cast<AudioClassID*>(outData) = kAudioDeviceClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner:
                *static_cast<AudioObjectID*>(outData) = kObjPlugIn; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioObjectPropertyName:
                *static_cast<CFStringRef*>(outData) = CFSTR("WSM Pro Audio"); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
            case kAudioObjectPropertyManufacturer:
                *static_cast<CFStringRef*>(outData) = CFSTR("WSM (Zero-VM-Exit Shared Memory)"); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
            case kAudioDevicePropertyDeviceUID:
                *static_cast<CFStringRef*>(outData) = CFSTR("com.wsm.proaudio.device"); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
            case kAudioDevicePropertyModelUID:
                *static_cast<CFStringRef*>(outData) = CFSTR("com.wsm.proaudio.model.v1"); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
            case kAudioDevicePropertyTransportType:
                *static_cast<UInt32*>(outData) = kAudioDeviceTransportTypeVirtual; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioDevicePropertyRelatedDevices:
                *static_cast<AudioObjectID*>(outData) = kObjDevice; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioDevicePropertyClockDomain:
                *static_cast<UInt32*>(outData) = 0; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioDevicePropertyDeviceIsAlive:
                *static_cast<UInt32*>(outData) = 1; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioDevicePropertyDeviceIsRunning:
                *static_cast<UInt32*>(outData) = (g_state.io_client_count.load(std::memory_order_acquire) > 0) ? 1 : 0;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
                *static_cast<UInt32*>(outData) = 1; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioDevicePropertyLatency:
                // Report exact 1-period shared-memory handoff latency (no virtual hardware jitter).
                *static_cast<UInt32*>(outData) = g_state.buffer_frames;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertySafetyOffset:
                *static_cast<UInt32*>(outData) = 0; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects: {
                auto* ids = static_cast<AudioObjectID*>(outData);
                ids[0] = kObjStreamOut;
                ids[1] = kObjStreamIn;
                *outDataSize = 2 * sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
            case kAudioDevicePropertyStreams: {
                auto* ids = static_cast<AudioObjectID*>(outData);
                if (inAddress->mScope == kAudioObjectPropertyScopeOutput) {
                    ids[0] = kObjStreamOut; *outDataSize = sizeof(AudioObjectID);
                } else if (inAddress->mScope == kAudioObjectPropertyScopeInput) {
                    ids[0] = kObjStreamIn; *outDataSize = sizeof(AudioObjectID);
                } else {
                    ids[0] = kObjStreamOut; ids[1] = kObjStreamIn; *outDataSize = 2 * sizeof(AudioObjectID);
                }
                return kAudioHardwareNoError;
            }
            case kAudioDevicePropertyNominalSampleRate:
                *static_cast<Float64*>(outData) = g_state.sample_rate;
                *outDataSize = sizeof(Float64);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyAvailableNominalSampleRates: {
                auto* ranges = static_cast<AudioValueRange*>(outData);
                ranges[0] = {48000.0, 48000.0};
                ranges[1] = {96000.0, 96000.0};
                *outDataSize = 2 * sizeof(AudioValueRange);
                return kAudioHardwareNoError;
            }
            case kAudioDevicePropertyBufferFrameSize:
                *static_cast<UInt32*>(outData) = g_state.buffer_frames;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyBufferFrameSizeRange: {
                auto* r = static_cast<AudioValueRange*>(outData);
                r->mMinimum = 64.0;
                r->mMaximum = 256.0;
                *outDataSize = sizeof(AudioValueRange);
                return kAudioHardwareNoError;
            }
            case kAudioDevicePropertyZeroTimeStampPeriod:
                *static_cast<UInt32*>(outData) = wsm::proto::kProAudioRingFrames;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyPreferredChannelsForStereo: {
                auto* ch = static_cast<UInt32*>(outData);
                ch[0] = 1; ch[1] = 2;
                *outDataSize = 2 * sizeof(UInt32);
                return kAudioHardwareNoError;
            }
            case kAudioDevicePropertyPreferredChannelLayout: {
                const UInt32 needed = offsetof(AudioChannelLayout, mChannelDescriptions) + 2 * sizeof(AudioChannelDescription);
                if (inDataSize < needed) return kAudioHardwareBadPropertySizeError;
                auto* layout = static_cast<AudioChannelLayout*>(outData);
                std::memset(layout, 0, needed);
                layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
                layout->mNumberChannelDescriptions = 2;
                layout->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
                layout->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
                *outDataSize = needed;
                return kAudioHardwareNoError;
            }
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjStreamOut || inObjectID == kObjStreamIn) {
        const bool is_out = (inObjectID == kObjStreamOut);
        switch (sel) {
            case kAudioObjectPropertyBaseClass:
                *static_cast<AudioClassID*>(outData) = kAudioObjectClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyClass:
                *static_cast<AudioClassID*>(outData) = kAudioStreamClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner:
                *static_cast<AudioObjectID*>(outData) = kObjDevice; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioStreamPropertyIsActive:
                *static_cast<UInt32*>(outData) = 1; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioStreamPropertyDirection:
                *static_cast<UInt32*>(outData) = is_out ? 0 : 1; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioStreamPropertyTerminalType:
                *static_cast<UInt32*>(outData) = is_out ? kAudioStreamTerminalTypeSpeaker : kAudioStreamTerminalTypeMicrophone;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioStreamPropertyStartingChannel:
                *static_cast<UInt32*>(outData) = 1; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioStreamPropertyLatency:
                *static_cast<UInt32*>(outData) = 0; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioStreamPropertyVirtualFormat:
            case kAudioStreamPropertyPhysicalFormat:
                *static_cast<AudioStreamBasicDescription*>(outData) = make_stream_format(g_state.sample_rate, g_state.channels);
                *outDataSize = sizeof(AudioStreamBasicDescription);
                return kAudioHardwareNoError;
            case kAudioStreamPropertyAvailableVirtualFormats:
            case kAudioStreamPropertyAvailablePhysicalFormats: {
                auto* descs = static_cast<AudioStreamRangedDescription*>(outData);
                descs[0].mFormat = make_stream_format(48000.0, g_state.channels);
                descs[0].mSampleRateRange = {48000.0, 48000.0};
                descs[1].mFormat = make_stream_format(96000.0, g_state.channels);
                descs[1].mSampleRateRange = {96000.0, 96000.0};
                *outDataSize = 2 * sizeof(AudioStreamRangedDescription);
                return kAudioHardwareNoError;
            }
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }
    return kAudioHardwareBadObjectError;
}

OSStatus Wsm_SetPropertyData(AudioServerPlugInDriverRef,
                             AudioObjectID inObjectID,
                             pid_t,
                             const AudioObjectPropertyAddress* inAddress,
                             UInt32,
                             const void*,
                             UInt32 inDataSize,
                             const void* inData) {
    if (!inAddress || !inData) return kAudioHardwareIllegalOperationError;
    if (inObjectID == kObjDevice && inAddress->mSelector == kAudioDevicePropertyNominalSampleRate) {
        if (inDataSize != sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        const Float64 rate = *static_cast<const Float64*>(inData);
        if (rate != 48000.0 && rate != 96000.0) return kAudioDeviceUnsupportedFormatError;
        if (g_state.host) {
            g_state.host->RequestDeviceConfigurationChange(g_state.host, kObjDevice, static_cast<UInt64>(rate), nullptr);
        }
        return kAudioHardwareNoError;
    }
    if (inObjectID == kObjDevice && inAddress->mSelector == kAudioDevicePropertyBufferFrameSize) {
        if (inDataSize != sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        const UInt32 frames = *static_cast<const UInt32*>(inData);
        pthread_mutex_lock(&g_state.state_mu);
        g_state.buffer_frames = wsm::proto::clamp_pro_audio_period(frames);
        if (g_state.ring.valid()) {
            g_state.ring.header()->pb_prod.guest_requested_period.store(g_state.buffer_frames, std::memory_order_release);
        }
        pthread_mutex_unlock(&g_state.state_mu);
        return kAudioHardwareNoError;
    }
    return kAudioHardwareUnsupportedOperationError;
}

// ============================================================================
// Real-Time Zero-VM-Exit I/O Cycle
// ============================================================================
OSStatus Wsm_StartIO(AudioServerPlugInDriverRef, AudioObjectID inDeviceObjectID, UInt32) {
    if (inDeviceObjectID != kObjDevice) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&g_state.state_mu);
    g_state.map_shm_if_needed();
    if (g_state.io_client_count.fetch_add(1u, std::memory_order_acq_rel) == 0u) {
        g_state.anchor_host_time = mach_absolute_time();
        g_state.number_time_stamps = 0;
        if (g_state.ring.valid()) {
            g_state.ring.header()->pb_prod.guest_io_active.store(1u, std::memory_order_release);
            g_state.ring.header()->config.flags.fetch_or(wsm::proto::kProAudioFlagGuestRunning, std::memory_order_release);
        }
    }
    pthread_mutex_unlock(&g_state.state_mu);
    return kAudioHardwareNoError;
}

OSStatus Wsm_StopIO(AudioServerPlugInDriverRef, AudioObjectID inDeviceObjectID, UInt32) {
    if (inDeviceObjectID != kObjDevice) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&g_state.state_mu);
    const uint32_t prev = g_state.io_client_count.load(std::memory_order_acquire);
    if (prev > 0 && g_state.io_client_count.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
        if (g_state.ring.valid()) {
            g_state.ring.header()->pb_prod.guest_io_active.store(0u, std::memory_order_release);
            g_state.ring.header()->config.flags.fetch_and(~wsm::proto::kProAudioFlagGuestRunning, std::memory_order_release);
        }
    }
    pthread_mutex_unlock(&g_state.state_mu);
    return kAudioHardwareNoError;
}

OSStatus Wsm_GetZeroTimeStamp(AudioServerPlugInDriverRef,
                              AudioObjectID inDeviceObjectID,
                              UInt32,
                              Float64* outSampleTime,
                              UInt64* outHostTime,
                              UInt64* outSeed) {
    if (inDeviceObjectID != kObjDevice) return kAudioHardwareBadObjectError;
    const uint64_t now = mach_absolute_time();
    const double ticks_per_ring = g_state.host_ticks_per_frame * static_cast<double>(wsm::proto::kProAudioRingFrames);
    const uint64_t elapsed = (now >= g_state.anchor_host_time) ? (now - g_state.anchor_host_time) : 0;
    const uint64_t rings = (ticks_per_ring > 0.0) ? static_cast<uint64_t>(static_cast<double>(elapsed) / ticks_per_ring) : 0;

    *outSampleTime = static_cast<Float64>(rings * wsm::proto::kProAudioRingFrames);
    *outHostTime = g_state.anchor_host_time + static_cast<uint64_t>(static_cast<double>(rings) * ticks_per_ring);
    *outSeed = g_state.timestamp_seed;
    return kAudioHardwareNoError;
}

OSStatus Wsm_WillDoIOOperation(AudioServerPlugInDriverRef,
                               AudioObjectID inDeviceObjectID,
                               UInt32,
                               UInt32 inOperationID,
                               Boolean* outWillDo,
                               Boolean* outWillDoInPlace) {
    if (inDeviceObjectID != kObjDevice || !outWillDo || !outWillDoInPlace) return kAudioHardwareBadObjectError;
    const bool handle = (inOperationID == kAudioServerPlugInIOOperationWriteMix) ||
                        (inOperationID == kAudioServerPlugInIOOperationReadInput);
    *outWillDo = handle;
    *outWillDoInPlace = true;
    return kAudioHardwareNoError;
}

OSStatus Wsm_BeginIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo*) {
    return kAudioHardwareNoError;
}

// HOT PATH: strictly lock-free, allocation-free, zero-VM-exit shared-memory ring transfer.
OSStatus Wsm_DoIOOperation(AudioServerPlugInDriverRef,
                           AudioObjectID inDeviceObjectID,
                           AudioObjectID,
                           UInt32,
                           UInt32 inOperationID,
                           UInt32 inIOBufferFrameSize,
                           const AudioServerPlugInIOCycleInfo*,
                           void* ioMainBuffer,
                           void*) {
    if (inDeviceObjectID != kObjDevice || !ioMainBuffer || inIOBufferFrameSize == 0) {
        return kAudioHardwareNoError;
    }
    if (!g_state.ring.valid()) {
        if (inOperationID == kAudioServerPlugInIOOperationReadInput) {
            std::memset(ioMainBuffer, 0, static_cast<size_t>(inIOBufferFrameSize) * g_state.channels * sizeof(float));
        }
        return kAudioHardwareNoError;
    }

    if (inOperationID == kAudioServerPlugInIOOperationWriteMix) {
        g_state.ring.guest_write_playback(static_cast<const float*>(ioMainBuffer), inIOBufferFrameSize);
    } else if (inOperationID == kAudioServerPlugInIOOperationReadInput) {
        g_state.ring.guest_read_capture(static_cast<float*>(ioMainBuffer), inIOBufferFrameSize);
    }
    return kAudioHardwareNoError;
}

OSStatus Wsm_EndIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo*) {
    return kAudioHardwareNoError;
}

AudioServerPlugInDriverInterface g_driver_interface = {
    nullptr,
    Wsm_QueryInterface,
    Wsm_AddRef,
    Wsm_Release,
    Wsm_Initialize,
    Wsm_CreateDevice,
    Wsm_DestroyDevice,
    Wsm_AddDeviceClient,
    Wsm_RemoveDeviceClient,
    Wsm_PerformDeviceConfigurationChange,
    Wsm_AbortDeviceConfigurationChange,
    Wsm_HasProperty,
    Wsm_IsPropertySettable,
    Wsm_GetPropertyDataSize,
    Wsm_GetPropertyData,
    Wsm_SetPropertyData,
    Wsm_StartIO,
    Wsm_StopIO,
    Wsm_GetZeroTimeStamp,
    Wsm_WillDoIOOperation,
    Wsm_BeginIOOperation,
    Wsm_DoIOOperation,
    Wsm_EndIOOperation,
};

AudioServerPlugInDriverInterface* g_driver_ptr = &g_driver_interface;

} // namespace

extern "C" void* WsmProAudioPlugInFactory(CFAllocatorRef, CFUUIDRef inRequestedTypeUUID) {
    if (CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID)) {
        Wsm_AddRef(&g_driver_ptr);
        return &g_driver_ptr;
    }
    return nullptr;
}
