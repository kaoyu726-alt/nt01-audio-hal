/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Compile on macOS with the same CoreAudio / IOKit frameworks as the HAL.
 * Exercises the driver ABI with local buffers only. No host, service or IO. */
#include <assert.h>
#ifdef NDEBUG
#error "HAL format tests require assertions"
#endif
#include "NT01AudioHAL.c"
static void verify(AudioObjectID obj, UInt32 selector, UInt32 scope, const void *expected, UInt32 bytes) {
    AudioObjectPropertyAddress a = {selector, scope, 0};
    UInt32 size=0;
    Boolean writable=true;
    assert(DriverHasProperty(NULL,obj,0,&a));
    assert(!DriverIsPropertySettable(NULL,obj,0,&a,&writable) && !writable);
    assert(!DriverGetPropertyDataSize(NULL,obj,0,&a,0,NULL,&size) && size==bytes);
    unsigned char buf[sizeof(AudioStreamRangedDescription)+8];
    memset(buf,0x5d,sizeof(buf));
    assert(DriverGetPropertyData(NULL,obj,0,&a,0,NULL,bytes-1,&size,buf)==kAudioHardwareBadPropertySizeError);
    for (unsigned i=0;i<sizeof(buf);i++) assert(buf[i]==0x5d);
    assert(!DriverGetPropertyData(NULL,obj,0,&a,0,NULL,sizeof(buf),&size,buf));
    assert(size==bytes && !memcmp(buf,expected,bytes));
    for (unsigned i=bytes;i<sizeof(buf);i++) assert(buf[i]==0x5d);
}
int main(void) {
    const UInt32 scopes[]={kAudioObjectPropertyScopeGlobal,kAudioObjectPropertyScopeInput,kAudioObjectPropertyScopeOutput};
    const AudioValueRange rate={48000.0,48000.0};
    const AudioStreamBasicDescription current=MakeASBD();
    assert(current.mSampleRate==48000 && current.mChannelsPerFrame==2 &&
           current.mBitsPerChannel==32 && current.mBytesPerFrame==8);
    const AudioStreamRangedDescription available={current,rate};
    for(unsigned s=0;s<3;s++) {
        verify(kObjDevice,kAudioDevicePropertyAvailableNominalSampleRates,scopes[s],&rate,sizeof(rate));
        for (unsigned i=0;i<2;i++){
            AudioObjectID st=i?kObjStreamIn:kObjStreamOut;
            verify(st,kAudioStreamPropertyPhysicalFormat,scopes[s],&current,sizeof(current));
            verify(st,kAudioStreamPropertyVirtualFormat,scopes[s],&current,sizeof(current));
            verify(st,kAudioStreamPropertyAvailablePhysicalFormats,scopes[s],&available,sizeof(available));
            verify(st,kAudioStreamPropertyAvailableVirtualFormats,scopes[s],&available,sizeof(available));
        }
    }
    printf("PASS 27 format/scope cases including short buffers; current=%zu available=%zu rates=%zu\n",
           sizeof(current),sizeof(available),sizeof(rate));

    const AudioObjectID pluginOwned[1] = { kObjDevice };
    verify(kAudioObjectPlugInObject, kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal,
           pluginOwned, (UInt32)sizeof(pluginOwned));
    const AudioObjectID devOwnedIn[1] = { kObjStreamIn };
    const AudioObjectID devOwnedOut[3] = { kObjStreamOut, kObjVolCtrl, kObjMuteCtrl };
    const AudioObjectID devOwnedGlob[4] = { kObjStreamIn, kObjStreamOut, kObjVolCtrl, kObjMuteCtrl };
    verify(kObjDevice, kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeInput,
           devOwnedIn, (UInt32)sizeof(devOwnedIn));
    verify(kObjDevice, kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeOutput,
           devOwnedOut, (UInt32)sizeof(devOwnedOut));
    verify(kObjDevice, kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal,
           devOwnedGlob, (UInt32)sizeof(devOwnedGlob));

    const UInt32 one = 1u, zero = 0u;
    const UInt32 stereoPair[2] = { 1u, 2u };
    const Nt01StereoChannelLayout layout = MakeStereoChannelLayout();
    assert(sizeof(layout) == 52u);
    assert(layout.mChannelLayoutTag == kAudioChannelLayoutTag_UseChannelDescriptions);
    assert(layout.mNumberChannelDescriptions == 2u);
    assert(layout.mChannelDescriptions[0].mChannelLabel == kAudioChannelLabel_Left);
    assert(layout.mChannelDescriptions[1].mChannelLabel == kAudioChannelLabel_Right);
    for (unsigned s = 0; s < 3; s++) {
        verify(kObjDevice, kAudioDevicePropertyPreferredChannelsForStereo, scopes[s],
               stereoPair, (UInt32)sizeof(stereoPair));
        verify(kObjDevice, kAudioDevicePropertyPreferredChannelLayout, scopes[s],
               &layout, (UInt32)sizeof(layout));
        verify(kObjDevice, kAudioDevicePropertyDeviceCanBeDefaultDevice, scopes[s],
               &one, (UInt32)sizeof(one));
        const UInt32 expectSys = (scopes[s] == kAudioObjectPropertyScopeInput) ? 0u : 1u;
        verify(kObjDevice, kAudioDevicePropertyDeviceCanBeDefaultSystemDevice, scopes[s],
               &expectSys, (UInt32)sizeof(expectSys));
    }
    verify(kObjDevice, kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal, &one, (UInt32)sizeof(one));
    verify(kObjDevice, kAudioDevicePropertyDeviceIsRunning, kAudioObjectPropertyScopeGlobal, &zero, (UInt32)sizeof(zero));
    verify(kObjDevice, kAudioDevicePropertyIsHidden, kAudioObjectPropertyScopeGlobal, &zero, (UInt32)sizeof(zero));
    verify(kObjStreamOut, kAudioStreamPropertyIsActive, kAudioObjectPropertyScopeGlobal, &one, (UInt32)sizeof(one));
    verify(kObjStreamIn, kAudioStreamPropertyIsActive, kAudioObjectPropertyScopeGlobal, &one, (UInt32)sizeof(one));

    const AudioObjectID ctrlOut[2] = { kObjVolCtrl, kObjMuteCtrl };
    verify(kObjDevice, 'ctrl', kAudioObjectPropertyScopeOutput, ctrlOut, (UInt32)sizeof(ctrlOut));
    verify(kObjDevice, 'ctrl', kAudioObjectPropertyScopeGlobal, ctrlOut, (UInt32)sizeof(ctrlOut));
    {
        AudioObjectPropertyAddress ca = { 'ctrl', kAudioObjectPropertyScopeInput, 0 };
        UInt32 sz = 99u;
        assert(DriverHasProperty(NULL, kObjDevice, 0, &ca));
        assert(!DriverGetPropertyDataSize(NULL, kObjDevice, 0, &ca, 0, NULL, &sz) && sz == 0u);
        UInt32 buf[2] = { 0 };
        assert(!DriverGetPropertyData(NULL, kObjDevice, 0, &ca, 0, NULL, sizeof(buf), &sz, buf) && sz == 0u);
    }
    printf("PASS standard HAL property tests (owned/stereo/layout/alive/running/hidden/default/active/ctrl)\n");
}