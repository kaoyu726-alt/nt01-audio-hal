// AudioHALProbe — verifies NT01AudioHAL plug-in live in macOS CoreAudio:
// enumerates HAL devices, checks properties/format/streams, exercises
// SetPropertyData (volume/mute round-trip), and runs real IO for 0.5s.

#include <CoreAudio/CoreAudio.h>
#include <CoreAudio/AudioHardware.h>
#include <CoreFoundation/CoreFoundation.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static atomic_uint gIOCallbacks = 0;
static atomic_ullong gOutputSamplesWritten = 0;
static uint64_t gPhase = 0;

static OSStatus IOProc(AudioObjectID dev, const AudioTimeStamp *now,
                       const AudioBufferList *inData, const AudioTimeStamp *inTime,
                       AudioBufferList *outData, const AudioTimeStamp *outTime,
                       void *clientData) {
    (void)dev; (void)now; (void)inData; (void)inTime; (void)outTime; (void)clientData;
    atomic_fetch_add(&gIOCallbacks, 1);
    if (outData) {
        for (UInt32 b = 0; b < outData->mNumberBuffers; b++) {
            Float32 *p = (Float32 *)outData->mBuffers[b].mData;
            UInt32 ch = outData->mBuffers[b].mNumberChannels;
            UInt32 bytes = outData->mBuffers[b].mDataByteSize;
            if (!p || ch == 0) continue;
            UInt32 frames = bytes / (ch * sizeof(Float32));
            for (UInt32 i = 0; i < frames; i++) {
                Float32 s = (Float32)(0.2 * sin(2.0 * M_PI * 440.0 * (double)(gPhase % 48000) / 48000.0));
                for (UInt32 c = 0; c < ch; c++) p[i * ch + c] = s;
                gPhase++;
            }
            atomic_fetch_add(&gOutputSamplesWritten, (unsigned long long)(frames * ch));
        }
    }
    return 0;
}

static OSStatus GetPropData(AudioObjectID id, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope, UInt32 cap, void *out, UInt32 *sz) {
    AudioObjectPropertyAddress a = {sel, scope, 0};
    UInt32 outSz = cap;
    OSStatus st = AudioObjectGetPropertyData(id, &a, 0, NULL, &outSz, out);
    if (st != 0) return st;
    if (cap && outSz > cap) return -1;
    *sz = outSz;
    return 0;
}

int main(void) {
    int pass = 0, total = 0;
    #define CHECK(name, cond, ...) do { \
        total++; \
        if (cond) { pass++; printf("[PASS] %s — ", name); } else { printf("[FAIL] %s — ", name); } \
        printf(__VA_ARGS__); printf("\n"); fflush(stdout); \
    } while (0)

    UInt32 devsBytes = 0;
    AudioObjectPropertyAddress allDevAddr = {kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, 0};
    OSStatus st = AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &allDevAddr, 0, NULL, &devsBytes);
    CHECK("hal_devices_query", st == 0, "AudioObjectGetPropertyDataSize rc=%d bytes=%u", st, devsBytes);

    UInt32 count = devsBytes / sizeof(AudioObjectID);
    AudioObjectID devs[64];
    if (count > 64) count = 64;
    if (devsBytes > 0) {
        AudioObjectGetPropertyData(kAudioObjectSystemObject, &allDevAddr, 0, NULL, &devsBytes, devs);
    }
    printf("Total HAL devices visible to CoreAudio: %u\n", count);

    AudioObjectID target = 0;
    for (UInt32 i = 0; i < count; i++) {
        UInt32 sz = 0;
        CFStringRef uid = NULL, name = NULL;
        AudioObjectPropertyAddress ua = {kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal, 0};
        AudioObjectPropertyAddress na = {kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal, 0};
        UInt32 outSz = sizeof(CFStringRef);
        AudioObjectGetPropertyData(devs[i], &ua, 0, NULL, &outSz, &uid);
        outSz = sizeof(CFStringRef);
        AudioObjectGetPropertyData(devs[i], &na, 0, NULL, &outSz, &name);
        char uidBuf[128] = {0}, nameBuf[128] = {0};
        if (uid) CFStringGetCString(uid, uidBuf, sizeof(uidBuf), kCFStringEncodingUTF8);
        if (name) CFStringGetCString(name, nameBuf, sizeof(nameBuf), kCFStringEncodingUTF8);
        printf("  device ID=%u name='%s' uid='%s'\n", devs[i], nameBuf, uidBuf);
        if (uid) CFRelease(uid);
        if (name) CFRelease(name);
        if (strcmp(uidBuf, "org.unixnu.nt01audiohal.device") == 0) target = devs[i];
    }

    CHECK("virtual_device_published", target != 0, "target object ID = %u", target);
    if (!target) {
        printf("SUMMARY: %d/%d passed\n", pass, total);
        return 1;
    }

    // Sample rate
    Float64 sr = 0;
    UInt32 sz = 0;
    GetPropData(target, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, sizeof(sr), &sr, &sz);
    CHECK("nominal_sample_rate_48k", fabs(sr - 48000.0) < 1.0, "sampleRate=%.1f", sr);

    // Output streams
    AudioObjectPropertyAddress osAddr = {kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput, 0};
    UInt32 streamsBytes = 0;
    AudioObjectGetPropertyDataSize(target, &osAddr, 0, NULL, &streamsBytes);
    AudioObjectID streams[8] = {0};
    if (streamsBytes > sizeof(streams)) streamsBytes = sizeof(streams);
    if (streamsBytes > 0) AudioObjectGetPropertyData(target, &osAddr, 0, NULL, &streamsBytes, streams);
    UInt32 streamCount = streamsBytes / sizeof(AudioObjectID);
    CHECK("output_stream_count", streamCount == 1, "output streams=%u", streamCount);

    if (streamCount >= 1) {
        AudioStreamBasicDescription asbd;
        UInt32 dsz = sizeof(asbd);
        AudioObjectPropertyAddress fa = {kAudioStreamPropertyPhysicalFormat, kAudioObjectPropertyScopeGlobal, 0};
        OSStatus fs = AudioObjectGetPropertyData(streams[0], &fa, 0, NULL, &dsz, &asbd);
        CHECK("output_stream_format", fs == 0 && asbd.mFormatID == kAudioFormatLinearPCM && asbd.mChannelsPerFrame == 2,
              "fmtID=0x%x channels=%u flags=0x%x bytesPerFrame=%u", asbd.mFormatID, asbd.mChannelsPerFrame, asbd.mFormatFlags, asbd.mBytesPerFrame);

        UInt32 isAct = 0, asz = sizeof(isAct);
        AudioObjectPropertyAddress aa = {kAudioStreamPropertyIsActive, kAudioObjectPropertyScopeGlobal, 0};
        OSStatus actRc = AudioObjectGetPropertyData(streams[0], &aa, 0, NULL, &asz, &isAct);
        CHECK("output_stream_is_active", actRc == 0 && isAct == 1u, "rc=%d isActive=%u", actRc, isAct);
    }

    // Standard device properties: preferred stereo channels, layout, owned objects
    {
        UInt32 prefCh[2] = {0, 0}, psz = sizeof(prefCh);
        AudioObjectPropertyAddress pa = {kAudioDevicePropertyPreferredChannelsForStereo, kAudioObjectPropertyScopeOutput, 0};
        OSStatus prc = AudioObjectGetPropertyData(target, &pa, 0, NULL, &psz, prefCh);
        CHECK("preferred_channels_for_stereo", prc == 0 && psz == 8 && prefCh[0] == 1 && prefCh[1] == 2,
              "rc=%d size=%u ch={%u,%u}", prc, psz, prefCh[0], prefCh[1]);

        unsigned char layoutBuf[128] = {0};
        UInt32 lsz = 0;
        AudioObjectPropertyAddress la = {kAudioDevicePropertyPreferredChannelLayout, kAudioObjectPropertyScopeOutput, 0};
        OSStatus lszRc = AudioObjectGetPropertyDataSize(target, &la, 0, NULL, &lsz);
        UInt32 lcap = (lsz <= sizeof(layoutBuf)) ? lsz : sizeof(layoutBuf);
        OSStatus lrc = (lszRc == 0 && lsz > 0) ? AudioObjectGetPropertyData(target, &la, 0, NULL, &lcap, layoutBuf) : -1;
        const AudioChannelLayout *acl = (const AudioChannelLayout *)layoutBuf;
        int okLayout = (lszRc == 0 && lrc == 0 && lsz >= 52 &&
                        acl->mChannelLayoutTag == kAudioChannelLayoutTag_UseChannelDescriptions &&
                        acl->mNumberChannelDescriptions == 2 &&
                        acl->mChannelDescriptions[0].mChannelLabel == kAudioChannelLabel_Left &&
                        acl->mChannelDescriptions[1].mChannelLabel == kAudioChannelLabel_Right);
        CHECK("preferred_channel_layout", okLayout,
              "szRc=%d size=%u rc=%d tag=0x%x n=%u labels={%u,%u}",
              lszRc, lsz, lrc, acl->mChannelLayoutTag, acl->mNumberChannelDescriptions,
              acl->mChannelDescriptions[0].mChannelLabel, acl->mChannelDescriptions[1].mChannelLabel);

        AudioObjectID owned[16] = {0};
        UInt32 osz = 0;
        AudioObjectPropertyAddress oa = {kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, 0};
        OSStatus oszRc = AudioObjectGetPropertyDataSize(target, &oa, 0, NULL, &osz);
        UInt32 ocap = (osz <= sizeof(owned)) ? osz : sizeof(owned);
        OSStatus orc = (oszRc == 0 && osz > 0) ? AudioObjectGetPropertyData(target, &oa, 0, NULL, &ocap, owned) : -1;
        UInt32 nOwned = (orc == 0) ? (ocap / (UInt32)sizeof(AudioObjectID)) : 0;
        CHECK("owned_objects", oszRc == 0 && orc == 0 && nOwned >= 4,
              "szRc=%d rc=%d count=%u", oszRc, orc, nOwned);
    }

    // Volume round-trip
    AudioObjectPropertyAddress volAddr = {kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput, 0};
    Float32 vol = -1.0f;
    UInt32 vsz = sizeof(vol);
    OSStatus vst = AudioObjectGetPropertyData(target, &volAddr, 0, NULL, &vsz, &vol);
    CHECK("volume_read_initial", vst == 0, "initial volume=%.3f rc=%d", vol, vst);

    Float32 half = 0.5f;
    OSStatus vs_set = AudioObjectSetPropertyData(target, &volAddr, 0, NULL, sizeof(half), &half);
    Float32 after = -1.0f;
    UInt32 asz = sizeof(after);
    AudioObjectGetPropertyData(target, &volAddr, 0, NULL, &asz, &after);
    CHECK("volume_set_roundtrip_0_5", vs_set == 0 && fabs(after - 0.5f) < 0.001, "set rc=%d readback=%.3f", vs_set, after);

    AudioObjectPropertyAddress ctrlListAddr = {kAudioObjectPropertyControlList, kAudioObjectPropertyScopeGlobal, 0};
    UInt32 clBytes = 0;
    OSStatus clsz = AudioObjectGetPropertyDataSize(target, &ctrlListAddr, 0, NULL, &clBytes);
    AudioObjectID ctrls[8] = {0};
    if (clBytes <= sizeof(ctrls) && clBytes > 0) {
        UInt32 inCap = clBytes;
        AudioObjectGetPropertyData(target, &ctrlListAddr, 0, NULL, &inCap, ctrls);
    }
    UInt32 nCtrls = (clsz == 0) ? (clBytes / sizeof(AudioObjectID)) : 0;
    printf("Device ControlList count=%u\n", nCtrls);
    AudioObjectID volCtrl = 0, muteCtrl = 0;
    for (UInt32 i = 0; i < nCtrls && i < 8; i++) {
        UInt32 cls = 0; UInt32 csz = sizeof(cls);
        AudioObjectPropertyAddress ca = {kAudioObjectPropertyClass, kAudioObjectPropertyScopeGlobal, 0};
        AudioObjectGetPropertyData(ctrls[i], &ca, 0, NULL, &csz, &cls);
        printf("  control[%u] id=%u class=0x%x\n", i, ctrls[i], cls);
        if (cls == 'vlme') volCtrl = ctrls[i];
        if (cls == 'mute') muteCtrl = ctrls[i];
    }
    CHECK("volume_and_mute_controls_present", volCtrl != 0 && muteCtrl != 0, "volCtrl=%u muteCtrl=%u", volCtrl, muteCtrl);

    const Float32 restoreVol = (vst == 0 && vol >= 0.0f && vol <= 1.0f) ? vol : 0.5f;
    if (volCtrl) {
        AudioObjectPropertyAddress lcsvAddr = {'lcsv', kAudioObjectPropertyScopeOutput, 0};
        Float32 lv = 0.33f;
        OSStatus lset = AudioObjectSetPropertyData(volCtrl, &lcsvAddr, 0, NULL, sizeof(lv), &lv);
        Float32 lread = -1.0f; UInt32 lrsz = sizeof(lread);
        AudioObjectGetPropertyData(volCtrl, &lcsvAddr, 0, NULL, &lrsz, &lread);
        CHECK("volume_control_lcsv_roundtrip", lset == 0 && fabs(lread - 0.33f) < 0.001, "set 0.33 rc=%d readback=%.3f", lset, lread);
        AudioObjectSetPropertyData(volCtrl, &lcsvAddr, 0, NULL, sizeof(restoreVol), &restoreVol);
    }
    if (muteCtrl) {
        AudioObjectPropertyAddress bcvlAddr = {'bcvl', kAudioObjectPropertyScopeOutput, 0};
        UInt32 mv = 1, mread = 0; UInt32 mrsz = sizeof(mread);
        OSStatus mset = AudioObjectSetPropertyData(muteCtrl, &bcvlAddr, 0, NULL, sizeof(mv), &mv);
        AudioObjectGetPropertyData(muteCtrl, &bcvlAddr, 0, NULL, &mrsz, &mread);
        CHECK("mute_control_bcvl_roundtrip", mset == 0 && mread == 1, "mute set rc=%d read=%u", mset, mread);
        UInt32 mzero = 0;
        AudioObjectSetPropertyData(muteCtrl, &bcvlAddr, 0, NULL, sizeof(mzero), &mzero);
    }

    AudioObjectSetPropertyData(target, &volAddr, 0, NULL, sizeof(restoreVol), &restoreVol);

    // IO test (real output IO callbacks over 0.6s)
    atomic_store(&gIOCallbacks, 0);
    atomic_store(&gOutputSamplesWritten, 0);
    AudioDeviceIOProcID ioID = NULL;
    OSStatus cst = AudioDeviceCreateIOProcID(target, IOProc, NULL, &ioID);
    CHECK("create_ioproc", cst == 0 && ioID != NULL, "rc=%d id=%p", cst, (void *)ioID);
    if (ioID) {
        OSStatus sst = AudioDeviceStart(target, ioID);
        usleep(600000);
        OSStatus spt = AudioDeviceStop(target, ioID);
        UInt32 calls = atomic_load(&gIOCallbacks);
        UInt64 samples = (UInt64)atomic_load(&gOutputSamplesWritten);
        CHECK("io_callbacks_running", sst == 0 && spt == 0 && calls > 0,
              "start=%d stop=%d callbacks=%u samplesWritten=%llu", sst, spt, calls, (unsigned long long)samples);
        AudioDeviceDestroyIOProcID(target, ioID);
    }

    printf("SUMMARY: %d/%d passed\n", pass, total);
    return (pass == total) ? 0 : 2;
}
