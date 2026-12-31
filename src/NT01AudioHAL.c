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
#include <mach/mach_time.h>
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
static atomic_ullong gInputCallbacks = 0;

static uint64_t gStartHostTicks = 0;
static uint64_t gClockSeed = 1;
static uint64_t gMachNum = 1, gMachDen = 1;
static uint64_t gLastSampleTime = 0;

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
        return (sel == kAudioPlugInPropertyResourceBundle) || (sel == kAudioHardwarePropertyDevices);
    }

    if (obj == kObjVolCtrl) {
        return (sel == 'cscp' || sel == 'celm' || sel == 'lcsv' || sel == 'lcdv' || sel == 'lcdr');
    }
    if (obj == kObjMuteCtrl) {
        return (sel == 'cscp' || sel == 'celm' || sel == 'bcvl');
    }

    if (obj == kObjDevice) {
        switch (sel) {
            case kAudioDevicePropertyDeviceUID:
            case kAudioDevicePropertyModelUID:
            case kAudioDevicePropertyTransportType:
            case kAudioDevicePropertyClockDomain:
            case kAudioDevicePropertyStreams:
            case kAudioDevicePropertyStreamConfiguration:
            case kAudioDevicePropertyNominalSampleRate:
            case kAudioDevicePropertyZeroTimeStampPeriod:
            case kAudioDevicePropertyClockAlgorithm:
            case kAudioDevicePropertyClockIsStable:
            case kAudioDevicePropertyBufferFrameSize:
            case kAudioDevicePropertyBufferFrameSizeRange:
            case 'ctrl':
                return true;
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
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
        case 'pfta':
        case 'svfa':
        case 'sfma':
        case 'sfav':
            return true;
        default:
            return false;
    }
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
            if (cap < _sz) return 0; \
            memcpy(outData, &_v, _sz); \
        } \
        return 0; \
    } while (0)

    #define PUT_CFSTR(STR) do { \
        CFStringRef _s = (STR); \
        UInt32 _sz = (UInt32)sizeof(CFStringRef); \
        *outSize = _sz; \
        if (outData) { \
            if (cap < _sz) return 0; \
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
        if (obj == kObjDevice) PUT_CFSTR(CFSTR("NT01 Virtual SmartPA"));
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
        if (sel == kAudioHardwarePropertyDevices) {
            AudioObjectID devIds[1] = { kObjDevice };
            UInt32 sz = (UInt32)sizeof(devIds);
            *outSize = sz;
            if (outData) {
                if (cap < sz) return 0;
                memcpy(outData, devIds, sz);
            }
            return 0;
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
                AudioValueRange r = {-60.0, 0.0};
                UInt32 sz = (UInt32)sizeof(r);
                *outSize = sz;
                if (outData && cap >= sz) memcpy(outData, &r, sz);
                return 0;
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
            case kAudioDevicePropertyDeviceUID: PUT_CFSTR(CFSTR("org.unixnu.nt01audiohal.device"));
            case kAudioDevicePropertyModelUID:  PUT_CFSTR(CFSTR("org.unixnu.nt01audiohal.model"));
            case kAudioDevicePropertyTransportType: PUT_SCALAR(UInt32, kAudioDeviceTransportTypeBuiltIn);
            case kAudioDevicePropertyClockDomain: PUT_SCALAR(UInt32, 0);
            case kAudioDevicePropertyZeroTimeStampPeriod: PUT_SCALAR(UInt32, gBufferFrameSize);
            case kAudioDevicePropertyClockAlgorithm: PUT_SCALAR(UInt32, kAudioDeviceClockAlgorithmRaw);
            case kAudioDevicePropertyClockIsStable: PUT_SCALAR(UInt32, 1);
            case kAudioDevicePropertyNominalSampleRate: PUT_SCALAR(Float64, kSampleRate);
            case kAudioDevicePropertyBufferFrameSize: PUT_SCALAR(UInt32, gBufferFrameSize);
            case kAudioDevicePropertyBufferFrameSizeRange: {
                AudioValueRange r = {64.0, 4096.0};
                UInt32 sz = (UInt32)sizeof(AudioValueRange);
                *outSize = sz;
                if (outData) {
                    if (cap < sz) return 0;
                    memcpy(outData, &r, sz);
                }
                return 0;
            }
            case kAudioDevicePropertyLatency: PUT_SCALAR(UInt32, 0);
            case kAudioDevicePropertySafetyOffset: PUT_SCALAR(UInt32, 64);
            case kAudioDevicePropertyVolumeScalar: PUT_SCALAR(Float32, gVolume);
            case kAudioDevicePropertyMute: PUT_SCALAR(UInt32, gMute);
            case 'ctrl': {
                AudioObjectID cl[2] = { kObjVolCtrl, kObjMuteCtrl };
                UInt32 sz = (UInt32)sizeof(cl);
                *outSize = sz;
                if (outData && cap >= sz) memcpy(outData, cl, sz);
                return 0;
            }
            case kAudioDevicePropertyStreams: {
                AudioObjectID tmp[2];
                UInt32 n = StreamIDsForScope(sc, tmp, 2);
                UInt32 sz = n * (UInt32)sizeof(AudioObjectID);
                *outSize = sz;
                if (outData && n > 0) {
                    if (cap < sz) return 0;
                    memcpy(outData, tmp, sz);
                }
                return 0;
            }
            case kAudioDevicePropertyStreamConfiguration: {
                AudioObjectID tmp[2];
                UInt32 n = StreamIDsForScope(sc, tmp, 2);
                // One AudioBuffer per stream (each stereo), plus mNumberBuffers header.
                size_t bytes = offsetof(AudioBufferList, mBuffers) + n * sizeof(AudioBuffer);
                UInt32 sz = (UInt32)bytes;
                *outSize = sz;
                if (outData) {
                    if (cap < sz) return 0;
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
        case kAudioStreamPropertyDirection: PUT_SCALAR(UInt32, (obj == kObjStreamIn) ? 1u : 0u);
        case kAudioStreamPropertyTerminalType:
            PUT_SCALAR(UInt32, (obj == kObjStreamIn) ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker);
        case kAudioStreamPropertyStartingChannel: PUT_SCALAR(UInt32, 1);
        case kAudioStreamPropertyLatency: PUT_SCALAR(UInt32, 0);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
        case 'pfta':
        case 'svfa':
        case 'sfma':
        case 'sfav': {
            AudioStreamBasicDescription d = MakeASBD();
            UInt32 sz = (UInt32)sizeof(d);
            *outSize = sz;
            if (outData) {
                if (cap < sz) return 0;
                memcpy(outData, &d, sz);
            }
            return 0;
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

static OSStatus Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
    (void)inDriver;
    gHost = inHost;
    struct mach_timebase_info tb;
    mach_timebase_info(&tb);
    if (tb.denom != 0) { gMachNum = tb.numer; gMachDen = tb.denom; }
    gStartHostTicks = mach_absolute_time();
    TraceWrite("INIT called (trace v2)\n");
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
    (void)d; (void)obj; (void)clientID;
    uint32_t n = atomic_fetch_add(&gIOClientCount, 1) + 1;
    if (n == 1) {
        gStartHostTicks = mach_absolute_time();
        gLastSampleTime = 0;
        gClockSeed++;
    }
    char b[96]; snprintf(b, sizeof(b), "StartIO active_clients=%u\n", n); TraceWrite(b);
    return 0;
}

static OSStatus StopIO(AudioServerPlugInDriverRef d, AudioObjectID obj, UInt32 clientID) {
    (void)d; (void)obj; (void)clientID;
    uint32_t n = atomic_load(&gIOClientCount);
    if (n > 0) n = atomic_fetch_sub(&gIOClientCount, 1) - 1;
    char b[160]; snprintf(b, sizeof(b), "StopIO active_clients=%u out_frames=%llu in_calls=%llu\n", n,
        (unsigned long long)atomic_load(&gOutputFramesProcessed), (unsigned long long)atomic_load(&gInputCallbacks)); TraceWrite(b);
    return 0;
}

static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID obj, UInt32 clientID, Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed) {
    (void)d; (void)obj; (void)clientID;
    if (!outSampleTime || !outHostTime || !outSeed) return kErrUnknown;
    uint64_t now = mach_absolute_time();
    uint64_t elapsedTicks = (now >= gStartHostTicks) ? (now - gStartHostTicks) : 0;
    uint64_t elapsedNs = (uint64_t)((double)elapsedTicks * (double)gMachNum / (double)gMachDen);
    uint64_t samplePos = (elapsedNs * (uint64_t)kSampleRate) / 1000000000ULL;
    if (samplePos < gLastSampleTime) samplePos = gLastSampleTime; // monotonic guard
    gLastSampleTime = samplePos;
    *outSampleTime = (Float64)samplePos;
    *outHostTime = now;
    *outSeed = gClockSeed;
    return 0;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID obj, UInt32 clientID, UInt32 op, Boolean *outWillDo, Boolean *outInPlace) {
    (void)d; (void)obj; (void)clientID;
    if (!outWillDo || !outInPlace) return kErrUnknown;
    bool will = (op == kAudioServerPlugInIOOperationReadInput) ||
                (op == kAudioServerPlugInIOOperationWriteMix) ||
                (op == kAudioServerPlugInIOOperationProcessOutput) ||
                (op == kAudioServerPlugInIOOperationProcessMix) ||
                (op == kAudioServerPlugInIOOperationMixOutput) ||
                (op == kAudioServerPlugInIOOperationProcessInput) ||
                (op == 'pout' || op == 'pmix' || op == 'mixo' || op == 'rite' || op == 'read');
    *outWillDo = will ? true : false;
    *outInPlace = false;
    return 0;
}

static OSStatus BeginEndIOOk(AudioServerPlugInDriverRef d, AudioObjectID obj, UInt32 clientID, UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *info) {
    (void)d; (void)obj; (void)clientID; (void)op; (void)frames; (void)info;
    return 0;
}

static OSStatus DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, AudioObjectID stream, UInt32 clientID, UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *info, void *mainBuf, void *secBuf) {
    (void)d; (void)dev; (void)clientID; (void)info; (void)secBuf;
    if (op == kAudioServerPlugInIOOperationReadInput) {
        atomic_fetch_add(&gInputCallbacks, 1);
        if (mainBuf && frames > 0) {
            memset(mainBuf, 0, (size_t)frames * kChannels * sizeof(Float32));
        }
    } else {
        atomic_fetch_add(&gOutputFramesProcessed, frames);
        static int sLoggedOps = 0;
        if (sLoggedOps < 8) {
            sLoggedOps++;
            char b[160];
            snprintf(b, sizeof(b), "DoIO out op=0x%x stream=%u frames=%u main=%p sec=%p\n", op, stream, frames, mainBuf, secBuf);
            TraceWrite(b);
        }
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
