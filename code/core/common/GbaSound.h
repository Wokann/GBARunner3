#pragma once

typedef struct
{
    u32 curPlaySampleCount;
    u32 curPlaySamples;
} gbas_direct_channel7_t;

typedef struct
{
    u32 fifo[8];
    volatile u16 readOffset;
    volatile u16 writeOffset;

    volatile bool dmaRequest;
} gbas_direct_channel_t __attribute__((aligned(4)));

typedef struct
{
    u8 soundCntX; // only enable flags
    u8 masterEnable;
    gbas_direct_channel_t directChannels[2];
    // Own cache line for the ARM7 clock snapshot, separate from audio state.
    // [0..6]: BCD fields. [7]: zero before init, odd while writing, even when stable.
    volatile u8 hostRtcDateTime[8] __attribute__((aligned(32)));
} gbas_shared_t;
