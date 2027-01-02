// NT01AudioHAL — minimal standards-compliant AudioServerPlugIn (HAL) plug-in
// for nubia Pad Pro (NT01) macOS 27.3 bring-up.
//
// Publishes one virtual loopback-capable audio device with:
//   - 1 stereo 48 kHz Float32 output stream (volume + mute settable)
//   - 1 stereo 48 kHz Float32 input stream (zero-filled virtual mic)
//   - monotonic mach-time-derived clock via GetZeroTimeStamp
//
// Hot-deployable to /Library/Audio/Plug-Ins/HAL/ without touching boot_b.

#include <CoreAudio/CoreAudio.h>
#include <CoreAudio/AudioHardware.h>
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreFoundation/CFPlugIn.h>
#include <CoreFoundation/CFPlugInCOM.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include "Nt01AudioAbi.h"
#include "Nt01HalTiming.h"
#include "Nt01HalCadence.h"
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>


static void TraceWrite(const char *msg) {
    int fd = open("/tmp/nt01hal_trace.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        ssize_t n = (ssize_t)strlen(msg);
        (void)!write(fd, msg, n);
        close(fd);
    }
}

static void TraceFmt(const char *tag, unsigned obj, unsigned sel, unsigned scope, int extra, unsigned extra2) {
    char buf[256];
    char s1[5] = {'0','0','0','0',0}, s2[5] = {0};
    unsigned char *b = (unsigned char *)&sel;
    s1[0]=b[3]; s1[1]=b[2]; s1[2]=b[1]; s1[3]=b[0];
    (void)s2;
    snprintf(buf, sizeof(buf), "%s obj=%u sel=%s(0x%x) sc=0x%x e1=%d e2=%u\n", tag, obj, s1, sel, scope, extra, extra2);
    TraceWrite(buf);
}

static void TraceCap3(const char *tag, unsigned obj, unsigned sel, int rc, unsigned cap, unsigned sz, unsigned qsz) {
    char buf[256];
    char s1[5] = {'0','0','0','0',0};
    unsigned char *b = (unsigned char *)&sel;
    s1[0]=b[3]; s1[1]=b[2]; s1[2]=b[1]; s1[3]=b[0];
    snprintf(buf, sizeof(buf), "%s obj=%u sel=%s rc=0x%x cap=%u sz=%u qsz=%u\n", tag, obj, s1, (unsigned)rc, cap, sz, qsz);
    TraceWrite(buf);
}

#define kObjDevice       2
#define kObjStreamOut    3
#define kObjStreamIn     4
#define kObjVolCtrl      5
#define kObjMuteCtrl     6

#define kErrNoObject     ((OSStatus)'BObj')
#define kErrBadSize      ((OSStatus)'!siz')
#define kErrNoSupport    ((OSStatus)'nope')
#define kErrUnknown      ((OSStatus)'wht?')

static const Float64 kSampleRate = 48000.0;
static const UInt32  kChannels   = 2;

static AudioServerPlugInHostRef gHost = NULL;
static uint32_t gBufferFrameSize = 512;
static float    gVolume = 1.0f;
static uint32_t gMute = 0;
static atomic_uint gIOClientCount = 0;
static atomic_ullong gOutputFramesProcessed = 0;
static atomic_ullong gBridgeFramesWritten = 0;
static atomic_uint gOutputOperation = 0;
static atomic_ullong gInputCallbacks = 0;

static _Atomic uint64_t gStartHostTicks = 0;
static uint64_t gMachNum = 1, gMachDen = 1;
static Nt01HalCadence gCadence;
static _Atomic uint64_t gFallbackFrames = 0, gDroppedFrames = 0;
static _Atomic uint64_t gTimerHzAtomic = 24000000ULL;

// Kernel bridge state (Nt01Audio IOService). Lock-free in DoIOOperation/GetZeroTimeStamp.
static pthread_mutex_t gBridgeLock = PTHREAD_MUTEX_INITIALIZER;
static io_connect_t gConnect = 0;
static Nt01AudioControl *gCtl = NULL;
static int16_t *gOutRing = NULL;
static int16_t *gInRing = NULL;
static _Atomic int gBridgeActive = 0;
static uint32_t gIoUsers = 0;

typedef struct {
    AudioServerPlugInDriverInterface *mInterface;
} DriverInstance;

static AudioServerPlugInDriverInterface gInterface;
static DriverInstance gInstance = { &gInterface };
static uint32_t gRefCount = 1;

static void NotifyChanged(AudioObjectID objID, const AudioObjectPropertyAddress *addr) {
    if (gHost && addr) {
        gHost->PropertiesChanged(gHost, objID, 1, addr);
    }
}

static AudioStreamBasicDescription MakeASBD(void) {
    AudioStreamBasicDescription d;
    memset(&d, 0, sizeof(d));
    d.mSampleRate = kSampleRate;
    d.mFormatID = kAudioFormatLinearPCM;
    d.mFormatFlags = kAudioFormatFlagsNativeFloatPacked;
    d.mBytesPerPacket = sizeof(Float32) * kChannels;
    d.mFramesPerPacket = 1;
    d.mBytesPerFrame = sizeof(Float32) * kChannels;
    d.mChannelsPerFrame = kChannels;
    d.mBitsPerChannel = sizeof(Float32) * 8;
    d.mReserved = 0;
    return d;
}

typedef struct {
    AudioChannelLayoutTag   mChannelLayoutTag;
    AudioChannelBitmap      mChannelBitmap;
    UInt32                  mNumberChannelDescriptions;
    AudioChannelDescription mChannelDescriptions[2];
} Nt01StereoChannelLayout;

_Static_assert(sizeof(Nt01StereoChannelLayout) ==
               offsetof(AudioChannelLayout, mChannelDescriptions) + 2u * sizeof(AudioChannelDescription),
               "stereo channel layout size mismatch");

static Nt01StereoChannelLayout MakeStereoChannelLayout(void) {
    Nt01StereoChannelLayout l;
    memset(&l, 0, sizeof(l));
    l.mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
    l.mChannelBitmap = 0;
    l.mNumberChannelDescriptions = 2;
    l.mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
    l.mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
    return l;
}

static bool IsValidObject(AudioObjectID id) {
    return id == kAudioObjectPlugInObject || id == kObjDevice || id == kObjStreamOut || id == kObjStreamIn || id == kObjVolCtrl || id == kObjMuteCtrl;
}

static float VolToDb(float v) { return (v - 1.0f) * 60.0f; }
static float DbToVol(float db) {
    float v = 1.0f + db / 60.0f;
    if (v < 0.0f) v = 0.0f;
    if (v > 1.0f) v = 1.0f;
    return v;
}

static UInt32 StreamIDsForScope(AudioObjectPropertyScope scope, AudioObjectID *out, UInt32 cap) {
    UInt32 ids[2];
    UInt32 n = 0;
    if (scope == kAudioObjectPropertyScopeInput || scope == kAudioObjectPropertyScopeGlobal) {
        ids[n++] = kObjStreamIn;
    }
    if (scope == kAudioObjectPropertyScopeOutput || scope == kAudioObjectPropertyScopeGlobal) {
        ids[n++] = kObjStreamOut;
    }
    if (out && cap >= n && n > 0) {
        memcpy(out, ids, n * sizeof(AudioObjectID));
    }
    return n;
}

static UInt32 OwnedIDsForDevice(AudioObjectPropertyScope scope, AudioObjectID *out, UInt32 cap) {
    AudioObjectID ids[4];
    UInt32 n = 0;
    if (scope == kAudioObjectPropertyScopeInput) {
        ids[n++] = kObjStreamIn;
    } else if (scope == kAudioObjectPropertyScopeOutput) {
        ids[n++] = kObjStreamOut;
        ids[n++] = kObjVolCtrl;
        ids[n++] = kObjMuteCtrl;
    } else if (scope == kAudioObjectPropertyScopeGlobal) {
        ids[n++] = kObjStreamIn;
        ids[n++] = kObjStreamOut;
        ids[n++] = kObjVolCtrl;
        ids[n++] = kObjMuteCtrl;
    }
    if (out && cap >= n && n > 0) {
        memcpy(out, ids, n * sizeof(AudioObjectID));
    }
    return n;
}

static bool HasProp(AudioObjectID obj, const AudioObjectPropertyAddress *a) {
    if (!IsValidObject(obj) || !a) return false;
    const AudioObjectPropertySelector sel = a->mSelector;
    const AudioObjectPropertyScope sc = a->mScope;

    // Common AudioObject properties
    switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyName:
            return true;
        case kAudioObjectPropertyManufacturer:
            return obj == kAudioObjectPlugInObject || obj == kObjDevice;
        default:
            break;
    }

    if (obj == kAudioObjectPlugInObject) {
        return (sel == kAudioPlugInPropertyResourceBundle) ||
               (sel == kAudioHardwarePropertyDevices) ||
               (sel == kAudioObjectPropertyOwnedObjects);
    }

    if (obj == kObjVolCtrl) {
        return (sel == 'cscp' || sel == 'celm' || sel == 'lcsv' || sel == 'lcdv' || sel == 'lcdr');
    }
    if (obj == kObjMuteCtrl) {
        return (sel == 'cscp' || sel == 'celm' || sel == 'bcvl');
    }

    if (obj == kObjDevice) {
        switch (sel) {
            case kAudioObjectPropertyOwnedObjects:
            case kAudioDevicePropertyDeviceUID:
            case kAudioDevicePropertyModelUID:
            case kAudioDevicePropertyTransportType:
            case kAudioDevicePropertyClockDomain:
            case kAudioDevicePropertyStreams:
            case kAudioDevicePropertyStreamConfiguration:
            case kAudioDevicePropertyNominalSampleRate:
            case kAudioDevicePropertyAvailableNominalSampleRates:
            case kAudioDevicePropertyZeroTimeStampPeriod:
            case kAudioDevicePropertyClockAlgorithm:
            case kAudioDevicePropertyClockIsStable:
            case kAudioDevicePropertyBufferFrameSize:
            case kAudioDevicePropertyBufferFrameSizeRange:
            case kAudioDevicePropertyDeviceIsAlive:
            case kAudioDevicePropertyDeviceIsRunning:
            case kAudioDevicePropertyIsHidden:
            case 'ctrl':
                return true;
            case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            case kAudioDevicePropertyPreferredChannelsForStereo:
            case kAudioDevicePropertyPreferredChannelLayout:
            case kAudioDevicePropertyLatency:
            case kAudioDevicePropertySafetyOffset:
                return sc == kAudioObjectPropertyScopeInput || sc == kAudioObjectPropertyScopeOutput || sc == kAudioObjectPropertyScopeGlobal;
            case kAudioDevicePropertyVolumeScalar:
            case kAudioDevicePropertyMute:
                return sc == kAudioObjectPropertyScopeOutput || sc == kAudioObjectPropertyScopeGlobal;
            default:
                return false;
        }
    }

    // Stream objects
    switch (sel) {
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
        case kAudioStreamPropertyAvailablePhysicalFormats:
        case 'svfa':
        case kAudioStreamPropertyAvailableVirtualFormats:
        case 'sfav':
            return true;
        default:
            return false;
    }
}

/* A size query is not a buffer read. Never report success with uninitialized
 * bytes for a short buffer. Available formats contain a range, not just ASBD. */
static OSStatus CopyFormatProperty(UInt32 cap, UInt32 *outSize, void *outData,
                                   const void *source, UInt32 bytes) {
    *outSize = bytes;
    if (!outData) return 0;
    if (cap < bytes) return kAudioHardwareBadPropertySizeError;
    if (bytes > 0) memcpy(outData, source, bytes);
    return 0;
}

static OSStatus GetProp(AudioObjectID obj, const AudioObjectPropertyAddress *a, UInt32 cap, UInt32 *outSize, void *outData) {
    if (!IsValidObject(obj) || !a || !outSize) return kErrNoObject;
    *outSize = 0;

    const AudioObjectPropertySelector sel = a->mSelector;
    const AudioObjectPropertyScope sc = a->mScope;

    #define PUT_SCALAR(TYPE, VAL) do { \
        TYPE _v = (TYPE)(VAL); \
        UInt32 _sz = (UInt32)sizeof(TYPE); \
        *outSize = _sz; \
        if (outData) { \
            if (cap < _sz) return kAudioHardwareBadPropertySizeError; \
            memcpy(outData, &_v, _sz); \
        } \
        return 0; \
    } while (0)

    #define PUT_CFSTR(STR) do { \
        CFStringRef _s = (STR); \
        UInt32 _sz = (UInt32)sizeof(CFStringRef); \
        *outSize = _sz; \
        if (outData) { \
            if (cap < _sz) return kAudioHardwareBadPropertySizeError; \
            *(CFStringRef *)outData = _s; \
        } \
        return 0; \
    } while (0)

    if (sel == kAudioObjectPropertyBaseClass) {
        PUT_SCALAR(UInt32, (obj == kObjVolCtrl || obj == kObjMuteCtrl) ? (UInt32)'actl' : (UInt32)'aobj');
    }
    if (sel == kAudioObjectPropertyClass) {
        UInt32 cls = 'aplg';
        if (obj == kObjDevice) cls = 'adev';
        else if (obj == kObjStreamOut || obj == kObjStreamIn) cls = 'astr';
        else if (obj == kObjVolCtrl) cls = 'vlme';
        else if (obj == kObjMuteCtrl) cls = 'mute';
        PUT_SCALAR(UInt32, cls);
    }
    if (sel == kAudioObjectPropertyName) {
        if (obj == kAudioObjectPlugInObject) PUT_CFSTR(CFSTR("NT01 Audio HAL"));
        if (obj == kObjDevice) PUT_CFSTR(CFSTR("NT01 SmartPA Speakers"));
        if (obj == kObjStreamOut) PUT_CFSTR(CFSTR("NT01 Speaker"));
        if (obj == kObjVolCtrl) PUT_CFSTR(CFSTR("Master Volume"));
        if (obj == kObjMuteCtrl) PUT_CFSTR(CFSTR("Mute"));
        PUT_CFSTR(CFSTR("NT01 Mic"));
    }
    if (sel == kAudioObjectPropertyManufacturer) {
        PUT_CFSTR(CFSTR("UniXNU"));
    }

    if (obj == kAudioObjectPlugInObject) {
        if (sel == kAudioPlugInPropertyResourceBundle) PUT_CFSTR(CFSTR(""));
        if (sel == kAudioHardwarePropertyDevices || sel == kAudioObjectPropertyOwnedObjects) {
            const AudioObjectID devIds[1] = { kObjDevice };
            return CopyFormatProperty(cap, outSize, outData, devIds, (UInt32)sizeof(devIds));
        }
        *outSize = 0; return 0;
    }

    if (obj == kObjVolCtrl) {
        switch (sel) {
            case 'cscp': PUT_SCALAR(UInt32, kAudioObjectPropertyScopeOutput);
            case 'celm': PUT_SCALAR(UInt32, 0);
            case 'lcsv': PUT_SCALAR(Float32, gVolume);
            case 'lcdv': PUT_SCALAR(Float32, VolToDb(gVolume));
            case 'lcdr': {
                const AudioValueRange r = {-60.0, 0.0};
                return CopyFormatProperty(cap, outSize, outData, &r, (UInt32)sizeof(r));
            }
            default: *outSize = 0; return 0;
        }
    }
    if (obj == kObjMuteCtrl) {
        switch (sel) {
            case 'cscp': PUT_SCALAR(UInt32, kAudioObjectPropertyScopeOutput);
            case 'celm': PUT_SCALAR(UInt32, 0);
            case 'bcvl': PUT_SCALAR(UInt32, gMute);
            default: *outSize = 0; return 0;
        }
    }

    if (obj == kObjDevice) {
        switch (sel) {
            case kAudioObjectPropertyOwnedObjects: {
                AudioObjectID tmp[4];
                UInt32 n = OwnedIDsForDevice(sc, tmp, 4);
                UInt32 sz = n * (UInt32)sizeof(AudioObjectID);
                return CopyFormatProperty(cap, outSize, outData, tmp, sz);
            }
            case kAudioDevicePropertyDeviceUID: PUT_CFSTR(CFSTR("org.unixnu.nt01audiohal.device"));
            case kAudioDevicePropertyModelUID:  PUT_CFSTR(CFSTR("org.unixnu.nt01audiohal.model"));
            case kAudioDevicePropertyTransportType: PUT_SCALAR(UInt32, kAudioDeviceTransportTypeBuiltIn);
            case kAudioDevicePropertyClockDomain: PUT_SCALAR(UInt32, 0);
            case kAudioDevicePropertyZeroTimeStampPeriod: PUT_SCALAR(UInt32, NT01_HAL_STAMP_FRAMES);
            case kAudioDevicePropertyClockAlgorithm: PUT_SCALAR(UInt32, kAudioDeviceClockAlgorithmRaw);
            case kAudioDevicePropertyClockIsStable: PUT_SCALAR(UInt32, 1);
            case kAudioDevicePropertyDeviceIsAlive: PUT_SCALAR(UInt32, 1u);
            case kAudioDevicePropertyDeviceIsRunning:
                PUT_SCALAR(UInt32, atomic_load_explicit(&gIOClientCount, memory_order_relaxed) ? 1u : 0u);
            case kAudioDevicePropertyIsHidden: PUT_SCALAR(UInt32, 0u);
            case kAudioDevicePropertyDeviceCanBeDefaultDevice:
                PUT_SCALAR(UInt32, (sc == kAudioObjectPropertyScopeInput ||
                                    sc == kAudioObjectPropertyScopeOutput ||
                                    sc == kAudioObjectPropertyScopeGlobal) ? 1u : 0u);
            case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
                PUT_SCALAR(UInt32, (sc == kAudioObjectPropertyScopeOutput ||
                                    sc == kAudioObjectPropertyScopeGlobal) ? 1u : 0u);
            case kAudioDevicePropertyPreferredChannelsForStereo: {
                const UInt32 ch[2] = { 1u, 2u };
                return CopyFormatProperty(cap, outSize, outData, ch, (UInt32)sizeof(ch));
            }
            case kAudioDevicePropertyPreferredChannelLayout: {
                const Nt01StereoChannelLayout layout = MakeStereoChannelLayout();
                return CopyFormatProperty(cap, outSize, outData, &layout, (UInt32)sizeof(layout));
            }
            case kAudioDevicePropertyNominalSampleRate: PUT_SCALAR(Float64, kSampleRate);
            case kAudioDevicePropertyAvailableNominalSampleRates: {
                const AudioValueRange rate = { kSampleRate, kSampleRate };
                return CopyFormatProperty(cap, outSize, outData, &rate, sizeof(rate));
            }
            case kAudioDevicePropertyBufferFrameSize: PUT_SCALAR(UInt32, gBufferFrameSize);
            case kAudioDevicePropertyBufferFrameSizeRange: {
                const AudioValueRange r = {64.0, 4096.0};
                return CopyFormatProperty(cap, outSize, outData, &r, (UInt32)sizeof(r));
            }
            case kAudioDevicePropertyLatency: PUT_SCALAR(UInt32, 0);
            case kAudioDevicePropertySafetyOffset: PUT_SCALAR(UInt32, 64);
            case kAudioDevicePropertyVolumeScalar: PUT_SCALAR(Float32, gVolume);
            case kAudioDevicePropertyMute: PUT_SCALAR(UInt32, gMute);
            case 'ctrl': {
                if (sc == kAudioObjectPropertyScopeInput) {
                    *outSize = 0;
                    return 0;
                }
                const AudioObjectID cl[2] = { kObjVolCtrl, kObjMuteCtrl };
                return CopyFormatProperty(cap, outSize, outData, cl, (UInt32)sizeof(cl));
            }
            case kAudioDevicePropertyStreams: {
                AudioObjectID tmp[2];
                UInt32 n = StreamIDsForScope(sc, tmp, 2);
                UInt32 sz = n * (UInt32)sizeof(AudioObjectID);
                return CopyFormatProperty(cap, outSize, outData, tmp, sz);
            }
            case kAudioDevicePropertyStreamConfiguration: {
                AudioObjectID tmp[2];
                UInt32 n = StreamIDsForScope(sc, tmp, 2);
                // One AudioBuffer per stream (each stereo), plus mNumberBuffers header.
                size_t bytes = offsetof(AudioBufferList, mBuffers) + n * sizeof(AudioBuffer);
                UInt32 sz = (UInt32)bytes;
                *outSize = sz;
                if (outData) {
                    if (cap < sz) return kAudioHardwareBadPropertySizeError;
                    memset(outData, 0, sz);
                    AudioBufferList *abl = (AudioBufferList *)outData;
                    abl->mNumberBuffers = n;
                    for (UInt32 i = 0; i < n; i++) {
                        abl->mBuffers[i].mNumberChannels = kChannels;
                        abl->mBuffers[i].mDataByteSize = gBufferFrameSize * kChannels * sizeof(Float32);
                        abl->mBuffers[i].mData = NULL;
                    }
                }
                return 0;
            }
            default:
                *outSize = 0; return 0;
        }
    }

    // Stream objects
    switch (sel) {
        case kAudioStreamPropertyIsActive: PUT_SCALAR(UInt32, 1u);
        case kAudioStreamPropertyDirection: PUT_SCALAR(UInt32, (obj == kObjStreamIn) ? 1u : 0u);
        case kAudioStreamPropertyTerminalType:
            PUT_SCALAR(UInt32, (obj == kObjStreamIn) ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker);
        case kAudioStreamPropertyStartingChannel: PUT_SCALAR(UInt32, 1);
        case kAudioStreamPropertyLatency: PUT_SCALAR(UInt32, 0);
        case kAudioStreamPropertyAvailablePhysicalFormats:
        case kAudioStreamPropertyAvailableVirtualFormats: {
            AudioStreamRangedDescription available = {0};
            available.mFormat = MakeASBD();
            available.mSampleRateRange = (AudioValueRange){ kSampleRate, kSampleRate };
            return CopyFormatProperty(cap, outSize, outData, &available, sizeof(available));
        }
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
        case 'svfa':
        case 'sfav': {
            const AudioStreamBasicDescription current = MakeASBD();
            return CopyFormatProperty(cap, outSize, outData, &current, sizeof(current));
        }
        default:
            *outSize = 0; return 0;
    }
}

// ── IUnknown & CFPlugIn boilerplate ──────────────────────────────────────────

static HRESULT QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface) {
    if (!outInterface) return (HRESULT)0x80004003L; // E_POINTER
    *outInterface = NULL;

    CFUUIDBytes want = CFUUIDGetUUIDBytes(kAudioServerPlugInDriverInterfaceUUID);
    CFUUIDRef iukRef = CFUUIDGetConstantUUIDWithBytes(NULL, 0,0,0,0, 0,0, 0,0, 0xC0,0,0,0,0,0,0,0x46);
    CFUUIDBytes iuk = CFUUIDGetUUIDBytes(iukRef);
    bool match = (memcmp(&inUUID, &want, sizeof(CFUUIDBytes)) == 0) ||
                 (memcmp(&inUUID, &iuk, sizeof(CFUUIDBytes)) == 0);
    if (match) {
        *outInterface = inDriver;
        gRefCount++;
        return 0;
    }
    return (HRESULT)0x80004002L; // E_NOINTERFACE
}

static ULONG AddRef(void *inDriver) {
    (void)inDriver;
    return ++gRefCount;
}

static ULONG Release(void *inDriver) {
    (void)inDriver;
    return (gRefCount > 0) ? (--gRefCount) : 0;
}


// ── Kernel Nt01Audio bridge (lazy connect, virtual fallback) ─────────────────────────────

static int MapKernelMem(uint32_t type, void **out) {
    if (!gConnect || !out) return -1;
    mach_vm_address_t address = 0;
    mach_vm_size_t size = 0;
    kern_return_t kr = IOConnectMapMemory64(gConnect, type, mach_task_self(), &address, &size, kIOMapAnywhere);
    if (kr != kIOReturnSuccess || !address) {
        char b[96];
        snprintf(b, sizeof(b), "BRIDGE mapType(%u) failed kr=0x%x\n", type, (unsigned)kr);
        TraceWrite(b);
        return -1;
    }
    *out = (void *)(uintptr_t)address;
    return 0;
}

static int ConnectKernelBridge(void) {
    if (atomic_load_explicit(&gBridgeActive, memory_order_acquire)) return 0;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(NT01_AUDIO_SERVICE_NAME));
    if (!service) return -1;

    io_connect_t conn = 0;
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &conn);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS || !conn) {
        char b[96];
        snprintf(b, sizeof(b), "BRIDGE IOServiceOpen failed kr=0x%x\n", (unsigned)kr);
        TraceWrite(b);
        return -1;
    }

    gConnect = conn;
    void *ctl = NULL, *out = NULL, *in = NULL;
    int ok = (MapKernelMem(Nt01AudioMemControl, &ctl) == 0) &&
             (MapKernelMem(Nt01AudioMemOutput, &out) == 0);
    Nt01AudioControl *c = (Nt01AudioControl *)ctl;
    if (ok && (c->magic != NT01_AUDIO_MAGIC || c->version != NT01_AUDIO_VERSION ||
               c->ring_frames != NT01_AUDIO_RING_FRAMES)) {
        char b[128];
        snprintf(b, sizeof(b), "BRIDGE ABI mismatch magic=0x%x ver=%u ring=%u\n",
                 (unsigned)c->magic, (unsigned)c->version, (unsigned)c->ring_frames);
        TraceWrite(b);
        ok = 0;
    }
    if (ok) {
        (void)MapKernelMem(Nt01AudioMemInput, &in);
        gCtl = c;
        gOutRing = (int16_t *)out;
        gInRing = (int16_t *)in;
        atomic_store_explicit(&gBridgeActive, 1, memory_order_release);
        TraceWrite("BRIDGE connected to kernel Nt01Audio (ring mapped)\n");
        return 0;
    }

    IOServiceClose(conn);
    gConnect = 0;
    gCtl = NULL;
    gOutRing = NULL;
    gInRing = NULL;
    atomic_store_explicit(&gBridgeActive, 0, memory_order_release);
    return -1;
}

static float GainForVolume(Float32 vol) {
    if (vol <= 0.0f) return 0.0f;
    if (vol > 1.0f) vol = 1.0f;
    const Float32 r = 1.0f - vol;
    const Float32 db = -36.0f * r * r;  // -36 dB quadratic taper (gentle, standard)
    return powf(10.0f, db / 20.0f);
}

static void AtomicMaxU64(volatile uint64_t *dst, uint64_t v) {
    uint64_t cur = __atomic_load_n(dst, __ATOMIC_RELAXED);
    while (v > cur && !__atomic_compare_exchange_n(dst, &cur, v, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

static inline void MixStereoAtomic(int16_t *dstPair, Float32 fl, Float32 fr) {
    Float32 vl = fl * 32767.0f, vr = fr * 32767.0f;
    const int32_t dl = (int32_t)(vl > 32767.0f ? 32767 : vl < -32768.0f ? -32768 : vl);
    const int32_t dr = (int32_t)(vr > 32767.0f ? 32767 : vr < -32768.0f ? -32768 : vr);
    if (dl == 0 && dr == 0) return;
    _Atomic uint32_t *slot = (_Atomic uint32_t *)(void *)dstPair;
    uint32_t oldv = atomic_load_explicit(slot, memory_order_relaxed);
    for (;;) {
        int32_t l = (int32_t)(int16_t)(oldv & 0xFFFFu) + dl;
        int32_t r = (int32_t)(int16_t)(oldv >> 16) + dr;
        if (l > 32767) l = 32767; else if (l < -32768) l = -32768;
        if (r > 32767) r = 32767; else if (r < -32768) r = -32768;
        const uint32_t newv = ((uint32_t)(uint16_t)(int16_t)l) |
                              (((uint32_t)(uint16_t)(int16_t)r) << 16);
        if (atomic_compare_exchange_weak_explicit(slot, &oldv, newv,
                                                  memory_order_acq_rel, memory_order_relaxed)) {
            break;
        }
    }
}

static OSStatus Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
    (void)inDriver;
    gHost = inHost;
    struct mach_timebase_info tb;
    mach_timebase_info(&tb);
    if (tb.denom != 0) { gMachNum = tb.numer; gMachDen = tb.denom; }
    atomic_store_explicit(&gStartHostTicks, mach_absolute_time(), memory_order_release);
    uint64_t thz = (tb.numer && tb.denom) ? (1000000000ULL * (uint64_t)tb.denom) / (uint64_t)tb.numer : 24000000ULL;
    if (thz) atomic_store(&gTimerHzAtomic, thz);
    TraceWrite("INIT called (M1 speaker bridge)\n");
    return 0;
}

static OSStatus UnsupportedCreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc, const AudioServerPlugInClientInfo *ci, AudioObjectID *outID) {
    (void)d; (void)desc; (void)ci; (void)outID; return kErrNoSupport;
}
static OSStatus UnsupportedDestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID id) {
    (void)d; (void)id; return kErrNoSupport;
}
static OSStatus ClientOk(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *ci) {
    (void)d; (void)id; (void)ci; return 0;
}
static OSStatus ConfigOk(AudioServerPlugInDriverRef d, AudioObjectID id, UInt64 action, void *info) {
    (void)d; (void)id; (void)action; (void)info; return 0;
}

static Boolean DriverHasProperty(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a) {
    (void)d; (void)pid;
    bool r = a ? HasProp(obj, a) : false;
    return r;
}

static OSStatus DriverIsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a, Boolean *outSettable) {
    (void)d; (void)pid;
    if (!outSettable) return kErrUnknown;
    if (!HasProp(obj, a)) return kErrNoObject;
    bool s = false;
    if (obj == kObjVolCtrl) {
        s = (a->mSelector == 'lcsv' || a->mSelector == 'lcdv');
    } else if (obj == kObjMuteCtrl) {
        s = (a->mSelector == 'bcvl');
    } else if (obj == kObjDevice) {
        if (a->mSelector == kAudioDevicePropertyVolumeScalar || a->mSelector == kAudioDevicePropertyMute || a->mSelector == kAudioDevicePropertyBufferFrameSize) {
            s = true;
        }
    }
    *outSettable = s ? true : false;
    return 0;
}

static OSStatus DriverGetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 qsz, const void *q, UInt32 *outSize) {
    (void)d; (void)pid; (void)qsz; (void)q;
    UInt32 sz = 0;
    OSStatus rc = GetProp(obj, a, 0, &sz, NULL);
    if (outSize) *outSize = sz;
    return rc;
}

static OSStatus DriverGetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 qsz, const void *q, UInt32 cap, UInt32 *outSize, void *outData) {
    (void)d; (void)pid; (void)qsz; (void)q;
    UInt32 sz = 0;
    OSStatus rc = GetProp(obj, a, cap, &sz, outData);
    if (outSize) *outSize = sz;
    return rc;
}

static OSStatus DriverSetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 qsz, const void *q, UInt32 cap, const void *data) {
    (void)d; (void)pid; (void)qsz; (void)q;
    if (!IsValidObject(obj) || !a || !data) return kErrUnknown;
    char msg[128];

    if (obj == kObjVolCtrl) {
        if (a->mSelector == 'lcsv' && cap >= sizeof(Float32)) {
            float v = *(const float *)data;
            if (v < 0.0f) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            gVolume = v;
        } else if (a->mSelector == 'lcdv' && cap >= sizeof(Float32)) {
            gVolume = DbToVol(*(const float *)data);
        } else return kErrNoSupport;
        AudioObjectPropertyAddress da = { kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput, 0 };
        NotifyChanged(obj, a);
        NotifyChanged(kObjDevice, &da);
        snprintf(msg, sizeof(msg), "CtrlVolume set -> gVolume=%.3f\n", gVolume); TraceWrite(msg);
        return 0;
    }
    if (obj == kObjMuteCtrl) {
        if (a->mSelector == 'bcvl' && cap >= sizeof(UInt32)) {
            gMute = (*(const UInt32 *)data) ? 1u : 0u;
            AudioObjectPropertyAddress da = { kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput, 0 };
            NotifyChanged(obj, a);
            NotifyChanged(kObjDevice, &da);
            snprintf(msg, sizeof(msg), "CtrlMute set -> gMute=%u\n", gMute); TraceWrite(msg);
            return 0;
        }
        return kErrNoSupport;
    }

    if (obj == kObjDevice) {
        if (a->mSelector == kAudioDevicePropertyVolumeScalar && cap >= sizeof(Float32)) {
            float v = *(const float *)data;
            if (v < 0.0f) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            gVolume = v;
            NotifyChanged(obj, a);
            snprintf(msg, sizeof(msg), "DevVolume set -> gVolume=%.3f\n", gVolume); TraceWrite(msg);
            return 0;
        }
        if (a->mSelector == kAudioDevicePropertyMute && cap >= sizeof(UInt32)) {
            gMute = (*(const UInt32 *)data) ? 1u : 0u;
            NotifyChanged(obj, a);
            snprintf(msg, sizeof(msg), "DevMute set -> gMute=%u\n", gMute); TraceWrite(msg);
            return 0;
        }
        if (a->mSelector == kAudioDevicePropertyBufferFrameSize && cap >= sizeof(UInt32)) {
            UInt32 f = *(const UInt32 *)data;
            if (f < 64 || f > 4096) return kErrUnknown;
            gBufferFrameSize = f;
            NotifyChanged(obj, a);
            return 0;
        }
    }
    return kErrNoSupport;
}

static OSStatus StartIO(AudioServerPlugInDriverRef d, AudioObjectID obj, UInt32 clientID) {
    (void)d; (void)obj;
    pthread_mutex_lock(&gBridgeLock);
    uint32_t n = atomic_fetch_add(&gIOClientCount, 1) + 1;
    if (gIoUsers == 0) {
        atomic_store_explicit(&gOutputOperation, 0, memory_order_relaxed);
        uint64_t anchor = mach_absolute_time();
        atomic_store_explicit(&gStartHostTicks, anchor, memory_order_release);
        nt01_cadence_reset(&gCadence);
        atomic_store_explicit(&gFallbackFrames, 0, memory_order_relaxed);
        atomic_store_explicit(&gDroppedFrames, 0, memory_order_relaxed);
        if (gIoUsers == 0 && !atomic_load(&gBridgeActive)) {
            (void)ConnectKernelBridge();
        }
        if (atomic_load(&gBridgeActive) && gConnect) {
            uint64_t inSc[1] = { anchor };
            kern_return_t kr = IOConnectCallScalarMethod(gConnect, Nt01AudioSelStartOutput,
                                                         inSc, 1, NULL, NULL);
            char b[128];
            snprintf(b, sizeof(b), "StartIO bridge=1 StartOutput kr=0x%x users=%u\n",
                     (unsigned)kr, gIoUsers + 1u);
            TraceWrite(b);
        } else {
            TraceWrite("StartIO virtual fallback (kernel bridge not active)\n");
        }
    }
    gIoUsers++;
    char b[96]; snprintf(b, sizeof(b), "StartIO client=%u active_clients=%u\n", clientID, n); TraceWrite(b);
    pthread_mutex_unlock(&gBridgeLock);
    return 0;
}

static OSStatus StopIO(AudioServerPlugInDriverRef d, AudioObjectID obj, UInt32 clientID) {
    (void)d; (void)obj;
    pthread_mutex_lock(&gBridgeLock);
    uint32_t n = atomic_load(&gIOClientCount);
    if (n > 0) n = atomic_fetch_sub(&gIOClientCount, 1) - 1;
    if (gIoUsers > 0) gIoUsers--;
    if (gIoUsers == 0 && atomic_load(&gBridgeActive) && gConnect) {
        (void)IOConnectCallScalarMethod(gConnect, Nt01AudioSelStopOutput, NULL, 0, NULL, NULL);
        char timing[144];
        snprintf(timing, sizeof(timing), "Timing fallback_frames=%llu dropped_frames=%llu\n",
                 (unsigned long long)atomic_load(&gFallbackFrames),
                 (unsigned long long)atomic_load(&gDroppedFrames));
        TraceWrite(timing);
        char cadence[416];
#define COUNT(field) ((unsigned long long)atomic_load_explicit(&gCadence.field, memory_order_relaxed))
        const uint64_t first = COUNT(first_host), last = COUNT(last_host);
        const uint64_t hz = atomic_load_explicit(&gTimerHzAtomic, memory_order_relaxed);
        const uint64_t duration = last > first ? nt01_hal_scale(last-first, 1000000u, hz) : 0;
        snprintf(cadence, sizeof(cadence),
                 "Cadence period=%u calls=%llu frames=%llu other_size=%llu interval_total_us=%llu "
                 "invalid=%llu gaps=%llu gap_frames=%llu overlaps=%llu\n",
                 NT01_HAL_STAMP_FRAMES, COUNT(calls), COUNT(frames), COUNT(other_size),
                 (unsigned long long)duration, COUNT(invalid), COUNT(gaps), COUNT(gap_frames), COUNT(overlaps));
#undef COUNT
        TraceWrite(cadence);
    }
    char b[192];
    snprintf(b, sizeof(b), "StopIO client=%u active_clients=%u out_frames=%llu in_calls=%llu ring_frames=%llu output_op=0x%08x\n",
             clientID, n, (unsigned long long)atomic_load(&gOutputFramesProcessed),
             (unsigned long long)atomic_load(&gInputCallbacks),
             (unsigned long long)atomic_load(&gBridgeFramesWritten),
             atomic_load(&gOutputOperation));
    TraceWrite(b);
    pthread_mutex_unlock(&gBridgeLock);
    return 0;
}

static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID obj, UInt32 clientID, Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed) {
    (void)d; (void)obj; (void)clientID;
    if (!outSampleTime || !outHostTime || !outSeed) return kErrUnknown;
    const uint64_t start = atomic_load_explicit(&gStartHostTicks, memory_order_acquire);
    const uint64_t hz = atomic_load_explicit(&gTimerHzAtomic, memory_order_relaxed);
    const Nt01HalStamp stamp = nt01_hal_stamp(start, mach_absolute_time(), hz);
    *outSampleTime = (Float64)stamp.frame;
    *outHostTime = stamp.ticks;
    // A new StartIO anchor changes both the time line and its seed.
    *outSeed = start ? start : 1u;
    return 0;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID obj, UInt32 clientID, UInt32 op, Boolean *outWillDo, Boolean *outInPlace) {
    (void)d; (void)obj; (void)clientID;
    if (!outWillDo || !outInPlace) return kErrUnknown;
    // NT01 macOS 27.3 can deliver playback through ProcessOutput without WriteMix.
    // Keep the standard WriteMix path available, but choose exactly one output
    // operation per StartIO session so the same audio is never fed twice.
    *outWillDo = (op == kAudioServerPlugInIOOperationProcessOutput ||
                  op == kAudioServerPlugInIOOperationWriteMix ||
                  op == kAudioServerPlugInIOOperationReadInput) ? true : false;
    *outInPlace = (op != kAudioServerPlugInIOOperationProcessOutput);
    return 0;
}

static OSStatus BeginEndIOOk(AudioServerPlugInDriverRef d, AudioObjectID obj, UInt32 clientID, UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *info) {
    (void)d; (void)obj; (void)clientID; (void)op; (void)frames; (void)info;
    return 0;
}

static bool SelectOutputOperation(UInt32 op) {
    unsigned first = 0;
    return atomic_compare_exchange_strong_explicit(&gOutputOperation, &first, op,
                                                    memory_order_relaxed, memory_order_relaxed) ||
           first == op;
}

static OSStatus DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, AudioObjectID stream, UInt32 clientID, UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *info, void *mainBuf, void *secBuf) {
    (void)d; (void)dev; (void)clientID;
    if (op == kAudioServerPlugInIOOperationReadInput) {
        atomic_fetch_add(&gInputCallbacks, 1);
        if (mainBuf && frames > 0) {
            memset(mainBuf, 0, (size_t)frames * kChannels * sizeof(Float32));
        }
        return 0;
    }
    const bool process = op == kAudioServerPlugInIOOperationProcessOutput;
    if (process || op == kAudioServerPlugInIOOperationWriteMix) {
        if (frames == 0 || !mainBuf) return 0;
        // ProcessOutput is an out-of-place passthrough; the host still owns the
        // canonical buffer. The NT01 bridge applies gain only to its own PCM copy.
        if (process && secBuf && secBuf != mainBuf) {
            memmove(secBuf, mainBuf, (size_t)frames * kChannels * sizeof(Float32));
        }
        if (stream != kObjStreamOut && !(process && stream == kAudioObjectUnknown)) return 0;
        if (!SelectOutputOperation(op)) return 0;
        atomic_fetch_add(&gOutputFramesProcessed, frames);

        if (atomic_load_explicit(&gBridgeActive, memory_order_acquire) && gOutRing && gCtl) {
            const uint64_t nowHost = mach_absolute_time();
            const uint64_t start = atomic_load_explicit(&gStartHostTicks, memory_order_acquire);
            const uint64_t hz = atomic_load_explicit(&gTimerHzAtomic, memory_order_relaxed);
            const uint64_t elapsed = nt01_hal_elapsed(start, nowHost, hz);
            const AudioTimeStamp *stamp = info ? &info->mOutputTime : NULL;
            const bool sampleValid = stamp && (stamp->mFlags & kAudioTimeStampSampleTimeValid);
            nt01_cadence_note(&gCadence, nowHost, frames, sampleValid,
                              sampleValid ? stamp->mSampleTime : 0.0);
            const bool hostValid = stamp && (stamp->mFlags & kAudioTimeStampHostTimeValid) &&
                                   stamp->mHostTime >= start;
            const uint64_t hwRead = __atomic_load_n(&gCtl->out_read_frame, __ATOMIC_ACQUIRE);
            const Nt01HalSpan span = nt01_hal_span(elapsed, nt01_hal_read_floor(elapsed, hwRead), frames, sampleValid,
                sampleValid ? stamp->mSampleTime : 0.0,
                hostValid, hostValid ? nt01_hal_elapsed(start, stamp->mHostTime, hz) : 0);
            if (span.clock_fallback) atomic_fetch_add_explicit(&gFallbackFrames, frames, memory_order_relaxed);
            if (span.count != frames) atomic_fetch_add_explicit(&gDroppedFrames, frames - span.count, memory_order_relaxed);

            const Float32 g = (gMute ? 0.0f : GainForVolume(gVolume));
            if (g > 0.0f && span.count) {
                const Float32 *src = (const Float32 *)mainBuf + 2u * span.skip;
                uint64_t t = span.frame;
                for (UInt32 i = 0; i < span.count; ++i, ++t) {
                    MixStereoAtomic(gOutRing + 2u * ((size_t)t % NT01_AUDIO_RING_FRAMES), src[2u * i] * g, src[2u * i + 1u] * g);
                }
                AtomicMaxU64(&gCtl->out_written, t);
                __atomic_store_n(&gCtl->out_written_host, nowHost, __ATOMIC_RELEASE);
                atomic_fetch_add_explicit(&gBridgeFramesWritten, span.count, memory_order_relaxed);
            }
        }
        return 0;
    }
    return 0;
}

static AudioServerPlugInDriverInterface gInterface = {
    ._reserved = NULL,
    .QueryInterface = QueryInterface,
    .AddRef = AddRef,
    .Release = Release,
    .Initialize = Initialize,
    .CreateDevice = UnsupportedCreateDevice,
    .DestroyDevice = UnsupportedDestroyDevice,
    .AddDeviceClient = ClientOk,
    .RemoveDeviceClient = ClientOk,
    .PerformDeviceConfigurationChange = ConfigOk,
    .AbortDeviceConfigurationChange = ConfigOk,
    .HasProperty = DriverHasProperty,
    .IsPropertySettable = DriverIsPropertySettable,
    .GetPropertyDataSize = DriverGetPropertyDataSize,
    .GetPropertyData = DriverGetPropertyData,
    .SetPropertyData = DriverSetPropertyData,
    .StartIO = StartIO,
    .StopIO = StopIO,
    .GetZeroTimeStamp = GetZeroTimeStamp,
    .WillDoIOOperation = WillDoIOOperation,
    .BeginIOOperation = BeginEndIOOk,
    .DoIOOperation = DoIOOperation,
    .EndIOOperation = BeginEndIOOk,
};

__attribute__((visibility("default")))
void *AudioServerPlugIn_Initialize(CFAllocatorRef allocator, CFUUIDRef typeUUID) {
    (void)allocator;
    (void)typeUUID;
    TraceWrite("FACTORY called\n");
    return (void *)(&gInstance.mInterface);
}
