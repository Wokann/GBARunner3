#include "common.h"
#include "cp15.h"
#include "Slot2Rtc.h"
#include "Save/SaveSlot2.h"
#include "SdCache/SdCache.h"
#include "Peripherals/Sound/GbaSound9.h"
#include <libtwl/mem/memExtern.h>

// The GBA cart's GPIO/RTC registers (SII S-3511A) live at 0x080000C4-C8.
// On the DS these are the same bus addresses the fork already uses for slot2
// ROM/save access. When a matching cartridge with a healthy RTC is present
// (g_useSlot2Save == true), emulated GBA writes are passed straight through
// to the physical cartridge. When no matching cartridge is present, or when
// the inserted cartridge has a dead battery (POWER=1) or missing/unresponsive
// RTC chip, writes are automatically served by a virtual S-3511A backed by
// the host DS/3DS hardware RTC published from ARM7.
#define SLOT2_GPIO_BASE 0x080000C4u
// Keeps bits 0-24 of the address (same as the memu load/store filters).
#define RIO_ADDRESS_MASK 0xFE000000u

enum class Slot2RtcMode
{
    CartPassthrough,
    DsTimeFallback,
};

[[gnu::section(".ewram.bss")]] static bool sSlot2RtcBusConfigured;
[[gnu::section(".ewram.bss")]] static Slot2RtcMode sRtcMode = Slot2RtcMode::CartPassthrough;
[[gnu::section(".ewram.bss")]] static u8* sRtcOverlayBlock;

// Virtual S-3511A state (all zero-initialized in .ewram.bss).
[[gnu::section(".ewram.bss")]] static u8 sVrtcData;
[[gnu::section(".ewram.bss")]] static u8 sVrtcDir;
[[gnu::section(".ewram.bss")]] static u8 sVrtcCtrl;
[[gnu::section(".ewram.bss")]] static u8 sVrtcStatus;
[[gnu::section(".ewram.bss")]] static u8 sVrtcState;   // 0=Idle, 1=Cmd, 2=ReadData, 3=WriteData
[[gnu::section(".ewram.bss")]] static u8 sVrtcCmd;
[[gnu::section(".ewram.bss")]] static u8 sVrtcBitIdx;
[[gnu::section(".ewram.bss")]] static u8 sVrtcByteIdx;
[[gnu::section(".ewram.bss")]] static u8 sVrtcLen;
[[gnu::section(".ewram.bss")]] static u8 sVrtcSioOut;
[[gnu::section(".ewram.bss")]] static u8 sVrtcBuf[8];

static void cartRtcDelay()
{
    for (volatile u32 i = 0; i < 48; ++i)
        asm volatile("");
}

static void cartRtcReadReg(u8 cmd, u8* out, u32 len)
{
    volatile u16* const gpioData = (volatile u16*)(SLOT2_GPIO_BASE + 0);
    volatile u16* const gpioDir  = (volatile u16*)(SLOT2_GPIO_BASE + 2);

    *gpioDir = 7u;
    *gpioData = 1u; // CS=0, SCK=1
    dc_drainWriteBuffer();
    cartRtcDelay();
    *gpioData = 5u; // CS=1, SCK=1
    dc_drainWriteBuffer();
    cartRtcDelay();

    // Send 8-bit command MSB-first on SCK rising edge.
    for (int i = 7; i >= 0; --i)
    {
        u16 bit = (u16)(((cmd >> i) & 1u) << 1);
        *gpioData = (u16)(4u | bit);
        dc_drainWriteBuffer();
        cartRtcDelay();
        *gpioData = (u16)(5u | bit);
        dc_drainWriteBuffer();
        cartRtcDelay();
    }

    // Read response bytes LSB-first.
    *gpioDir = 5u; // CS=out, SIO=in, SCK=out
    dc_drainWriteBuffer();
    cartRtcDelay();
    for (u32 b = 0; b < len; ++b)
    {
        u8 val = 0;
        for (u32 i = 0; i < 8; ++i)
        {
            *gpioData = 4u;
            dc_drainWriteBuffer();
            cartRtcDelay();
            *gpioData = 5u;
            dc_drainWriteBuffer();
            cartRtcDelay();
            dc_invalidateLine((void*)SLOT2_GPIO_BASE);
            if ((*gpioData) & 2u)
                val |= (u8)(1u << i);
        }
        out[b] = val;
    }

    // End transfer cleanly (CS=0, SCK=1).
    *gpioDir = 7u;
    *gpioData = 1u;
    dc_drainWriteBuffer();
    cartRtcDelay();
}

static void slot2RtcCheckCartHealth()
{
    // Step 1: Verify GPIO control register (0x080000C8) is writable/readable.
    volatile u16* const gpioCtrl = (volatile u16*)(SLOT2_GPIO_BASE + 4);
    *gpioCtrl = 1u;
    dc_drainWriteBuffer();
    cartRtcDelay();
    dc_invalidateLine((void*)SLOT2_GPIO_BASE);
    if (((*gpioCtrl) & 1u) == 0)
    {
        sRtcMode = Slot2RtcMode::DsTimeFallback;
        return;
    }

    // Step 2: Read S-3511A status register (0x63).
    // Bit 7 (0x80) = POWER (1 means battery lost power); bits 0,2,4 (0x15) are always 0.
    u8 status = 0xFFu;
    cartRtcReadReg(0x63u, &status, 1);
    if ((status & 0x95u) != 0)
    {
        sRtcMode = Slot2RtcMode::DsTimeFallback;
        return;
    }

    // Step 3: Read 7-byte DateTime (0x65) to detect unpopulated/stuck-low chips
    // (00/00/00) or corrupted BCD fields.
    u8 dt[7] = { 0 };
    cartRtcReadReg(0x65u, dt, 7);
    bool monthOk = (dt[1] & 0x0Fu) <= 9u && dt[1] >= 0x01u && dt[1] <= 0x12u;
    bool dayOk   = (dt[2] & 0x0Fu) <= 9u && dt[2] >= 0x01u && dt[2] <= 0x31u;
    if (!monthOk || !dayOk)
    {
        sRtcMode = Slot2RtcMode::DsTimeFallback;
        return;
    }

    sRtcMode = Slot2RtcMode::CartPassthrough;
}

static void slot2RtcConfigureBus()
{
    if (sSlot2RtcBusConfigured)
        return;

    mem_setGbaCartridgeRomWaits(EXMEMCNT_SLOT2_ROM_WAIT1_10, EXMEMCNT_SLOT2_ROM_WAIT2_6);
    mem_setGbaCartridgePhi(EXMEMCNT_SLOT2_PHI_LOW);
    mem_setGbaCartridgeCpu(EXMEMCNT_SLOT2_CPU_ARM9);
    sSlot2RtcBusConfigured = true;

    slot2RtcCheckCartHealth();
}

static void slot2RtcEnsureOverlay()
{
    if (sRtcOverlayBlock)
        return;
    sRtcOverlayBlock = (u8*)sdc_loadRomBlockForPatching(SLOT2_GPIO_BASE);
}

static u8 reverseByte(u8 v)
{
    u8 r = 0;
    for (u32 i = 0; i < 8; ++i)
    {
        r = (u8)((r << 1) | (v & 1u));
        v >>= 1;
    }
    return r;
}

static void slot2RtcLoadHostDateTime(u8* dst, bool timeOnly)
{
    static u8 lastDateTime[7] = {0x26, 0x01, 0x01, 0x04, 0x12, 0, 0};
    u8 dt[7];
    auto& snapshot = gGbaSoundShared.hostRtcDateTime;
    for (unsigned attempt = 0; attempt < 2; ++attempt)
    {
        dc_invalidateRange((void*)snapshot, sizeof(snapshot));
        const u8 sequence = snapshot[7];
        if (sequence == 0 || (sequence & 1u))
            continue;
        for (unsigned i = 0; i < 7; ++i)
            dt[i] = snapshot[i];
        dc_invalidateRange((void*)snapshot, sizeof(snapshot));
        if (sequence == snapshot[7] && dt[1] >= 0x01u && dt[1] <= 0x12u &&
            dt[2] >= 0x01u && dt[2] <= 0x31u)
        {
            for (unsigned i = 0; i < 7; ++i)
                lastDateTime[i] = dt[i];
            break;
        }
    }
    for (unsigned i = 0; i < 7; ++i)
        dt[i] = lastDateTime[i];

    // DS RTC stores 24h BCD in bits 0..5 and PM flag in bit 6.
    // GBA S-3511A stores 24h BCD in bits 0..5 and PM flag in bit 7.
    u8 hour = dt[4] & 0x3Fu;
    if (hour >= 0x12u)
        hour |= 0x80u;
    dt[4] = hour;

    if (timeOnly)
    {
        dst[0] = dt[4];
        dst[1] = dt[5];
        dst[2] = dt[6];
    }
    else
    {
        for (u32 i = 0; i < 7; ++i)
            dst[i] = dt[i];
    }
}

static void slot2RtcMirrorVirtualOverlay()
{
    slot2RtcEnsureOverlay();
    if (sVrtcCtrl & 1u)
    {
        u16 dataRead = (u16)((sVrtcData & 5u) |
            ((sVrtcDir & 2u) ? (sVrtcData & 2u) : (u16)(sVrtcSioOut << 1)));
        *(u16*)(sRtcOverlayBlock + 0) = dataRead;
        *(u16*)(sRtcOverlayBlock + 2) = sVrtcDir & 7u;
        *(u16*)(sRtcOverlayBlock + 4) = 1u;
    }
    else
    {
        *(u16*)(sRtcOverlayBlock + 4) = 0u;
    }
    dc_drainWriteBuffer();
}

static void slot2RtcStoreDsFallback(u32 offset, u16 value)
{
    if (offset == 4)
    {
        sVrtcCtrl = (u8)(value & 1u);
        slot2RtcMirrorVirtualOverlay();
        return;
    }
    if (offset == 2)
    {
        sVrtcDir = (u8)(value & 7u);
        slot2RtcMirrorVirtualOverlay();
        return;
    }

    u8 prev = sVrtcData;
    u8 cur = (u8)(value & 7u);
    sVrtcData = cur;

    bool prevCs = (prev & 4u) != 0;
    bool cs = (cur & 4u) != 0;
    bool prevSck = (prev & 1u) != 0;
    bool sck = (cur & 1u) != 0;
    u8 sioIn = (u8)((cur >> 1) & 1u);

    if (!cs)
    {
        sVrtcState = 0;
        sVrtcBitIdx = 0;
        sVrtcByteIdx = 0;
        sVrtcCmd = 0;
        sVrtcSioOut = 0;
    }
    else if (!prevCs)
    {
        sVrtcState = 1;
        sVrtcBitIdx = 0;
        sVrtcByteIdx = 0;
        sVrtcCmd = 0;
        sVrtcSioOut = 0;
    }
    else if (sVrtcState == 1)
    {
        if (!prevSck && sck)
        {
            sVrtcCmd = (u8)((sVrtcCmd << 1) | sioIn);
            sVrtcBitIdx++;
            if (sVrtcBitIdx == 8)
            {
                if ((sVrtcCmd & 0xF0u) != 0x60u && (sVrtcCmd & 0x0Fu) == 0x06u)
                    sVrtcCmd = reverseByte(sVrtcCmd);

                if ((sVrtcCmd & 0xF0u) != 0x60u)
                {
                    sVrtcState = 0;
                }
                else
                {
                    u8 cmdId = (u8)((sVrtcCmd >> 1) & 7u);
                    bool isRead = (sVrtcCmd & 1u) != 0;
                    sVrtcBitIdx = 0;
                    sVrtcByteIdx = 0;
                    sVrtcLen = 0;

                    switch (cmdId)
                    {
                        case 0:
                            sVrtcStatus = 0x40u;
                            sVrtcState = 0;
                            break;
                        case 1:
                            if (isRead)
                            {
                                sVrtcBuf[0] = sVrtcStatus ? sVrtcStatus : 0x40u;
                                sVrtcLen = 1;
                                sVrtcState = 2;
                            }
                            else
                            {
                                sVrtcBuf[0] = 0;
                                sVrtcLen = 1;
                                sVrtcState = 3;
                            }
                            break;
                        case 2:
                            if (isRead)
                            {
                                slot2RtcLoadHostDateTime(sVrtcBuf, false);
                                sVrtcLen = 7;
                                sVrtcState = 2;
                            }
                            else
                            {
                                sVrtcLen = 7;
                                sVrtcState = 3;
                            }
                            break;
                        case 3:
                            if (isRead)
                            {
                                slot2RtcLoadHostDateTime(sVrtcBuf, true);
                                sVrtcLen = 3;
                                sVrtcState = 2;
                            }
                            else
                            {
                                sVrtcLen = 3;
                                sVrtcState = 3;
                            }
                            break;
                        default:
                            sVrtcState = 0;
                            break;
                    }

                    if (sVrtcState == 2 && sVrtcLen > 0)
                        sVrtcSioOut = (u8)(sVrtcBuf[0] & 1u);
                }
            }
        }
    }
    else if (sVrtcState == 2)
    {
        if (prevSck && !sck)
        {
            if (sVrtcByteIdx < sVrtcLen)
                sVrtcSioOut = (u8)((sVrtcBuf[sVrtcByteIdx] >> sVrtcBitIdx) & 1u);
            else
                sVrtcSioOut = 0;
        }
        else if (!prevSck && sck)
        {
            sVrtcBitIdx++;
            if (sVrtcBitIdx >= 8)
            {
                sVrtcBitIdx = 0;
                sVrtcByteIdx++;
                if (sVrtcByteIdx >= sVrtcLen)
                    sVrtcState = 0;
            }
        }
    }
    else if (sVrtcState == 3)
    {
        if (!prevSck && sck)
        {
            if (sVrtcByteIdx < sVrtcLen)
            {
                if (sVrtcBitIdx == 0)
                    sVrtcBuf[sVrtcByteIdx] = 0;
                sVrtcBuf[sVrtcByteIdx] |= (u8)(sioIn << sVrtcBitIdx);
            }
            sVrtcBitIdx++;
            if (sVrtcBitIdx >= 8)
            {
                sVrtcBitIdx = 0;
                sVrtcByteIdx++;
                if (sVrtcByteIdx >= sVrtcLen)
                {
                    if (((sVrtcCmd >> 1) & 7u) == 1u)
                        sVrtcStatus = (u8)((sVrtcBuf[0] & 0x4Au) | 0x40u);
                    sVrtcState = 0;
                }
            }
        }
    }

    slot2RtcMirrorVirtualOverlay();
}

extern "C" void slot2RtcStore16(u32 address, u16 value)
{
    u32 offset = (address & ~RIO_ADDRESS_MASK) - 0xC4;
    if (offset > 4 || (offset & 1))
        return; // Not a GPIO register (0xC4/0xC6/0xC8).

    if (!g_useSlot2Save)
    {
        slot2RtcStoreDsFallback(offset, value);
        return;
    }

    slot2RtcConfigureBus();
    if (sRtcMode == Slot2RtcMode::DsTimeFallback)
    {
        slot2RtcStoreDsFallback(offset, value);
        return;
    }

    slot2RtcEnsureOverlay();

    volatile u16* reg = (volatile u16*)(SLOT2_GPIO_BASE + offset);
    *reg = value;
    dc_drainWriteBuffer();

    u16 mirrored = value;
    if (offset == 0)
    {
        dc_invalidateLine((void*)SLOT2_GPIO_BASE);
        mirrored = *(const volatile u16*)SLOT2_GPIO_BASE;
    }
    *(u16*)(sRtcOverlayBlock + offset) = mirrored;
    dc_drainWriteBuffer();
}
