/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared kernel <-> CoreAudio HAL ABI for NT01 speaker output (M1).
 * Keep identical bytes in package/Nt01AudioAbi.h and the nt01-audio-hal repo.
 * Ring format is stereo signed 16-bit (int16_t) at 48 kHz; HAL converts Float32 to S16
 * and mixes atomically; kernel drains stereo pairs with atomic exchange and expands
 * to 4-slot S32 TDM frames into the ADSP shared-memory DMA slots.
 */
#ifndef NT01_AUDIO_ABI_H
#define NT01_AUDIO_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NT01_AUDIO_MAGIC            0x4e543141u  /* 'NT1A' */
#define NT01_AUDIO_VERSION          1u
#define NT01_AUDIO_SERVICE_NAME     "Nt01Audio"
#define NT01_AUDIO_UC_CLASS         "Nt01AudioUserClient"

#define NT01_AUDIO_RATE             48000u
#define NT01_AUDIO_OUT_CHANNELS     2u
#define NT01_AUDIO_IN_CHANNELS      2u
#define NT01_AUDIO_PERIOD_FRAMES    480u         /* 10 ms @ 48 kHz */
#define NT01_AUDIO_RING_FRAMES      65536u       /* 1.365 s shared ring */
#define NT01_AUDIO_TDM_SLOTS        4u
#define NT01_AUDIO_ZTS_PERIOD_FRAMES 512u
#define NT01_AUDIO_READ_LAG_FRAMES  1440u        /* 30 ms read lag */
#define NT01_AUDIO_LATENCY_FRAMES   (NT01_AUDIO_READ_LAG_FRAMES + 4u * NT01_AUDIO_PERIOD_FRAMES) /* 3360 */

/* clientMemoryForType / IOConnectMapMemory64 memory types. */
enum {
    Nt01AudioMemControl = 0,
    Nt01AudioMemOutput  = 1,
    Nt01AudioMemInput   = 2,
};

/* externalMethod scalar selectors (IOConnectCallScalarMethod). */
enum {
    Nt01AudioSelStartOutput = 0,  /* scalarInput[0] = anchor mach_absolute_time tick */
    Nt01AudioSelStopOutput  = 1,
    Nt01AudioSelSetVolume   = 2,  /* scalarInput[0] = (mute ? 1 : 0) in bits 31:16 | milli 0..1000 */
};

/* Nt01AudioControl.state bits. */
enum {
    Nt01AudioStateAmpReady    = 1u << 0,
    Nt01AudioStateGraphOpen   = 1u << 1,
    Nt01AudioStateGraphRun    = 1u << 2,
    Nt01AudioStateOutputRun   = 1u << 3,
    Nt01AudioStateHwFault     = 1u << 31,
};

typedef struct {
    volatile uint32_t magic;
    volatile uint32_t version;
    volatile uint32_t state;
    volatile uint32_t rate;
    volatile uint32_t out_channels;
    volatile uint32_t in_channels;
    volatile uint32_t period_frames;
    volatile uint32_t ring_frames;
    volatile uint32_t tdm_slots;
    volatile uint32_t slot_mask;
    volatile uint32_t lead_frames;
    volatile uint32_t zts_period_frames;
    volatile uint32_t hal_volume_milli;
    volatile uint32_t hal_mute;
    volatile uint32_t starts;
    volatile uint32_t stops;

    volatile uint64_t ticks_per_frame_q32;
    volatile uint64_t out_anchor_host;
    volatile uint64_t out_written;
    volatile uint64_t out_written_host;
    volatile uint64_t out_read_frame;
    volatile uint64_t dma_done_frames;
    volatile uint64_t last_write_done_host;

    volatile uint32_t out_late;
    volatile uint32_t resyncs;
    volatile uint32_t underruns;
    volatile uint32_t mix_peak;
    volatile uint32_t amp_powered_mask;

    uint8_t reserved[2048 - 140];
} Nt01AudioControl;

typedef char nt01_audio_control_size_check[(sizeof(Nt01AudioControl) == 2048u) ? 1 : -1];

#ifdef __cplusplus
}
#endif

#endif  /* NT01_AUDIO_ABI_H */
