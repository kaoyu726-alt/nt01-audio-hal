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
}