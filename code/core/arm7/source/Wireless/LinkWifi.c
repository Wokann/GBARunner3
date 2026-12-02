// Minimal Wi-Fi transport for the GBA RFU adapter using the NTR radio.
//
// The raw-frame transport approach was inspired by Gericom's GBARunner2
// wifi_link branch. This driver does not incorporate GBARunner2 source code.
//
// Register init sequences (power-up, BB, RF, MAC, channel) are rewritten from
// public NTR hardware docs and adapted from BlocksDS DSWifi MIT sources
// (source/arm7/ntr/{setup,baseband,rf,mac}.c):
//   Copyright (c) 2005-2006 Stephen Stair
//   Copyright (c) 2006-2018 Dave Murphy (WinterMute)
//   Copyright (c) 2021 Max Thomas (ShinyQuagsire)
//   Copyright (c) 2023-2025 Antonio Nino Diaz
// Licensed under the MIT license, see LICENSE_DSWIFI.txt.
// No association, no WEP, no firmware writes. Wifi power is only turned on
// by lwifi_init when the link feature is enabled.

#include "common.h"
#include <string.h>
#include <libtwl/sys/sysPower.h>
#include <libtwl/sys/swi.h>
#include <libtwl/spi/spiFlash.h>
#include "LinkWifiRegs.h"
#include "LinkWifiFlash.h"
#include "LinkWifi.h"
#include "RfuDiag.h"

#define MM3218_CCA                          0x13
#define MM3218_EXT_GAIN                     0x1E
#define MM3218_ENERGY_DETECTION_THRESHOLD   0x35

#define LINK_TXBUF_OFFSET       0x0000
#define LINK_RXBUF_START        0x4C00
#define LINK_RXBUF_END          0x5F60

#define HDR_TX_SIZE             12
#define HDR_RX_SIZE             12

// Fixed locally administered BSSID for RFU traffic.
static const u16 sLinkBssid[3] = { 0x4702, 0x5252, 0x5546 }; // RFU local traffic

u16 gLinkWifiMac[3];
static u8 sFlash[0x200];
static int sChData5;
static enum LwifiInitCode sInitError;
static bool sRestoreWifiMode;
static u16 sPreviousWifiMode;
static lwifi_rx_func_t sRxFunc;
static u16 sRxBuf[(24 + 128) / 2];

static inline u8 flashByte(u32 a) { return a < sizeof(sFlash) ? sFlash[a] : 0; }
static u32 flashBytes(u32 a, int n)
{
    u32 v = 0;
    for (int i = 0; i < n; i++)
        v |= flashByte(a + i) << (i * 8);
    return v;
}
static inline u16 flashHWord(u32 a) { return flashBytes(a, 2); }

static bool waitReady(volatile u16* busy, enum LwifiInitCode code)
{
    for (unsigned retries = 0; retries < 0x2710; ++retries)
        if (!(*busy & 1))
            return true;
    sInitError = code;
    return false;
}

static int bbRead(int addr)
{
    if (sInitError || !waitReady(&W_BB_BUSY, LWIFI_BB_READ_BEFORE))
        return 0;
    W_BB_CNT = addr | 0x6000;
    return waitReady(&W_BB_BUSY, LWIFI_BB_READ_AFTER) ? W_BB_READ : 0;
}

static void bbWrite(int addr, int value)
{
    if (sInitError || !waitReady(&W_BB_BUSY, LWIFI_BB_WRITE_BEFORE))
        return;
    W_BB_WRITE = value;
    W_BB_CNT = addr | 0x5000;
    waitReady(&W_BB_BUSY, LWIFI_BB_WRITE_AFTER);
}

static void rfWrite(u32 data)
{
    if (sInitError || !waitReady(&W_RF_BUSY, LWIFI_RF_WRITE_BEFORE))
        return;
    W_RF_DATA1 = data;
    W_RF_DATA2 = data >> 16;
    waitReady(&W_RF_BUSY, LWIFI_RF_WRITE_AFTER);
}

static void rfWriteType3(int index, int value)
{
    rfWrite((value & 0xFF) | ((index & 0xFF) << 8) | (0x5 << 16));
}

static void rfInit(void)
{
    W_CONFIG_146 = flashHWord(F_WIFI_CFG_044);
    W_CONFIG_148 = flashHWord(F_WIFI_CFG_046);
    W_CONFIG_14A = flashHWord(F_WIFI_CFG_048);
    W_CONFIG_14C = flashHWord(F_WIFI_CFG_04A);
    W_CONFIG_120 = flashHWord(F_WIFI_CFG_04C);
    W_CONFIG_122 = flashHWord(F_WIFI_CFG_04E);
    W_CONFIG_154 = flashHWord(F_WIFI_CFG_050);
    W_CONFIG_144 = flashHWord(F_WIFI_CFG_052);
    W_CONFIG_130 = flashHWord(F_WIFI_CFG_054);
    W_CONFIG_132 = flashHWord(F_WIFI_CFG_056);
    W_CONFIG_140 = flashHWord(F_WIFI_CFG_058);
    W_CONFIG_142 = flashHWord(F_WIFI_CFG_05A);
    W_POWER_TX   = flashHWord(F_WIFI_CFG_POWER_TX);
    W_CONFIG_124 = flashHWord(F_WIFI_CFG_05E);
    W_CONFIG_128 = flashHWord(F_WIFI_CFG_060);
    W_CONFIG_150 = flashHWord(F_WIFI_CFG_062);

    int numEntries = flashByte(F_RF_NUM_OF_ENTRIES);
    int entryBits = flashByte(F_RF_BITS_PER_ENTRY);
    int entryBytes = ((entryBits & 0x3F) + 7) / 8;
    if (entryBytes > 4)
        entryBytes = 4;
    W_RF_CNT = ((entryBits >> 7) << 8) | (entryBits & 0x7F);

    int chip = flashByte(F_RF_CHIP_TYPE);
    int j = 0xCE;
    if (chip == 3)
    {
        for (int i = 0; i < numEntries; i++)
            rfWriteType3(i, flashByte(j++));
    }
    else
    {
        for (int i = 0; i < numEntries; i++)
        {
            u32 v = flashBytes(j, entryBytes);
            rfWrite(v);
            j += entryBytes;
            if (chip == 2 && (v >> 18) == 9)
                sChData5 = v & ~0x7C00;
        }
    }
}

static void setChannel(int channel)
{
    switch (flashByte(F_RF_CHIP_TYPE))
    {
        case 2:
        case 5:
        {
            rfWrite(flashBytes(F_T2_RF_CHANNEL_CFG1 + (channel - 1) * 6, 3));
            rfWrite(flashBytes(F_T2_RF_CHANNEL_CFG1 + 3 + (channel - 1) * 6, 3));
            swi_waitByLoop(12583); // 1.5 ms
            if ((sChData5 & (1 << 16)) == 0)
            {
                bbWrite(MM3218_EXT_GAIN, flashByte(F_T2_BB_CHANNEL_CFG + (channel - 1)));
            }
            else if ((sChData5 & (1 << 15)) == 0)
            {
                int n = flashByte(F_T2_RF_CHANNEL_CFG2 + (channel - 1)) & 0x1F;
                rfWrite(sChData5 | (n << 10));
            }
            break;
        }
        case 3:
        {
            int addr = 0xCE + flashByte(F_RF_NUM_OF_ENTRIES);
            int numBb = flashByte(addr);
            int numRf = flashByte(F_UNKNOWN_043);
            addr++;
            for (int i = 0; i < numBb; i++)
            {
                bbWrite(flashByte(addr), flashByte(addr + channel));
                addr += 15;
            }
            for (int i = 0; i < numRf; i++)
            {
                rfWriteType3(flashByte(addr), flashByte(addr + channel));
                addr += 15;
            }
            swi_waitByLoop(12583);
            break;
        }
    }
}

static void macInit(void)
{
    W_MODE_RST      = 0;
    W_TXSTATCNT     = 0;
    W_X_00A         = 0;
    W_IE            = 0;
    W_IF            = 0xFFFF;
    W_CONFIG_254    = 0;
    W_TXBUF_RESET   = 0xFFFF;
    W_TXBUF_BEACON  = 0;
    W_AID_FULL      = 0;
    W_AID_LOW       = 0;
    W_US_COUNTCNT   = 0;
    W_US_COMPARECNT = 0;
    W_CMD_COUNTCNT  = 1;
    W_CONFIG_0EC    = 0x3F03;
    W_X_1A2         = 1;
    W_X_1A0         = 0;
    W_PRE_BEACON    = 0x0800;
    W_PREAMBLE      = 1;
    W_PREAMBLE     &= ~6;
    W_CONFIG_140    = flashHWord(F_WIFI_CFG_058) + 0x202; // 1 Mbit/s, long preamble
    W_CONFIG_0D4    = 3;
    W_CONFIG_0D8    = 4;
    W_RX_LEN_CROP   = 0x0602;
    W_TXBUF_GAPDISP = 0;
}

static void readRx(u32 base, u16* dst, int length)
{
    u32 end = W_RXBUF_END & 0x1FFE;
    u32 begin = W_RXBUF_BEGIN & 0x1FFE;
    for (int i = 0; i < length; i += 2)
    {
        u32 a = base + i;
        if (a >= end)
            a -= end - begin;
        *dst++ = W_MACMEM(a);
    }
}

// Diagnostics: sequence & message type of the frame currently in flight.
// Latched ONLY after the driver accepts the frame, so a refused send can never
// overwrite the pending tag.
static u32 sTxTag;
static u32 sTxType;
static bool sTxPending;

static void drainRx(void)
{
    u32 end = W_RXBUF_END & 0x1FFE;
    u32 begin = W_RXBUF_BEGIN & 0x1FFE;
    int guard = 8;
    while (W_RXBUF_WRCSR != W_RXBUF_READCSR && guard--)
    {
        u32 base = W_RXBUF_READCSR << 1;
        u16 hdr[HDR_RX_SIZE / 2];
        readRx(base, hdr, HDR_RX_SIZE);
        int frameLength = hdr[4]; // ieee header + body, without fcs
        u32 next = base + HDR_RX_SIZE + ((frameLength + 3) & ~3);
        if (next >= end)
            next -= end - begin;

        RfuDiag* diag = rfuDiagBlock();
        const bool diagOn = diag->a7.magic == RFU_DIAG_MAGIC;
        if (diagOn)
            diag->a7.cntRxLink++;
        u32 rxReason = RFUD_RJ_NONE;
        u32 wireSeq = 0;
        u32 wireType = 0;
        if (frameLength < 24 || frameLength > (int)sizeof(sRxBuf))
            rxReason = RFUD_RJ_LINK_LEN;
        else
        {
            u32 body = base + HDR_RX_SIZE;
            if (body >= end)
                body -= end - begin;
            readRx(body, sRxBuf, frameLength);
            if (frameLength >= 24 + 12)
            {
                const u8* wire = (const u8*)&sRxBuf[12];
                memcpy(&wireSeq, wire + 4, sizeof(u32));
                memcpy(&wireType, wire + 8, sizeof(u32));
            }
            // data frame, own bssid, not from self
            if ((sRxBuf[0] & 0xFC) != 0x08)
                rxReason = RFUD_RJ_LINK_NOTDATA;
            else if (!(sRxBuf[8] == sLinkBssid[0] && sRxBuf[9] == sLinkBssid[1] && sRxBuf[10] == sLinkBssid[2]))
                rxReason = RFUD_RJ_LINK_BSSID;
            else if (sRxBuf[5] == gLinkWifiMac[0] && sRxBuf[6] == gLinkWifiMac[1] && sRxBuf[7] == gLinkWifiMac[2])
                rxReason = RFUD_RJ_LINK_SELF;
            else if (sRxFunc)
                sRxFunc(&sRxBuf[5], (const u8*)&sRxBuf[12], frameLength - 24);
        }
        // Only emit RFUD_RX_LINK event on link-layer drop; accepted/rejected
        // frames already log RFUD_RX_ACCEPT or RFUD_RX_REJECT with wireSeq in
        // RfuRadio::received(), avoiding double-consuming the 16-slot ring.
        if (diagOn && rxReason != RFUD_RJ_NONE)
        {
            diag->a7.cntRxLinkDrop++;
            rfuDiagEvent(RFUD_RX_LINK, wireType & 0xFF, wireSeq,
                rxReason | ((u32)frameLength << 8), diag->a7.arm7Tick);
        }
        W_RXBUF_READCSR = next >> 1;
    }
}

// Process payloads in the ARM7 main thread so the sound IRQ can run.
void lwifi_poll(void)
{
    RfuDiag* diag = rfuDiagBlock();
    // The driver hands the frame to the TX engine; completion is the engine
    // going idle again. Both are recorded so "queued", "driver accepted" and
    // "engine idle (with TXSTAT)" stay distinguishable.
    if (sTxPending && !(W_TXBUSY & (1 << 3)))
    {
        sTxPending = 0;
        if (diag->a7.magic == RFU_DIAG_MAGIC)
        {
            diag->a7.cntTxDone++;
            rfuDiagEvent(RFUD_TX_DONE, sTxType, sTxTag, W_TXSTAT & 0xFFFF, diag->a7.arm7Tick);
        }
    }
    drainRx();
}

void lwifi_setRxCallback(lwifi_rx_func_t func)
{
    sRxFunc = func;
}

static void writeTxFrame(const u16* dstMac, const void* payload, u32 payloadLength);

bool lwifi_sendFrame(const u16* dstMac, const void* payload, u32 payloadLength, u32 seq, u32 msgType)
{
    RfuDiag* diag = rfuDiagBlock();
    if ((W_TXBUSY & (1 << 3)) || (payloadLength & 1) || payloadLength > 128)
    {
        if (diag->a7.magic == RFU_DIAG_MAGIC)
        {
            diag->a7.cntTxBusy++;
            rfuDiagEvent(RFUD_TX_BUSY, msgType, seq, W_TXSTAT & 0xFFFF, diag->a7.arm7Tick);
        }
        return false;
    }
    writeTxFrame(dstMac, payload, payloadLength);
    sTxTag = seq;
    sTxType = msgType;
    sTxPending = 1;
    if (diag->a7.magic == RFU_DIAG_MAGIC)
        diag->a7.cntTxAccept++;
    return true;
}

static void writeTxFrame(const u16* dstMac, const void* payload, u32 payloadLength)
{
    u32 frameLength = 24 + payloadLength + 4; // + fcs
    u32 a = LINK_TXBUF_OFFSET;
    // tx header
    W_MACMEM(a + 0) = 0;
    W_MACMEM(a + 2) = 0;
    W_MACMEM(a + 4) = 0;
    W_MACMEM(a + 6) = 0;
    W_MACMEM(a + 8) = 0x14; // 2 Mbit/s
    W_MACMEM(a + 10) = frameLength;
    a += HDR_TX_SIZE;
    // ieee 802.11 data frame header
    W_MACMEM(a + 0) = 0x0008;
    W_MACMEM(a + 2) = 0;
    for (int i = 0; i < 3; i++)
    {
        W_MACMEM(a + 4 + i * 2) = dstMac[i];
        W_MACMEM(a + 10 + i * 2) = gLinkWifiMac[i];
        W_MACMEM(a + 16 + i * 2) = sLinkBssid[i];
    }
    W_MACMEM(a + 22) = 0;
    a += 24;
    const u16* src = (const u16*)payload;
    for (u32 i = 0; i < payloadLength; i += 2)
        W_MACMEM(a + i) = *src++;

    W_TX_RETRYLIMIT = 0x0707;
    W_TXBUF_LOC3 = 0x8000 | (LINK_TXBUF_OFFSET >> 1);
    W_TXREQ_SET = 0x000D;
}

// DSWifi's Wifi_NTR_Init switches this GPIO even when the application is
// running in DSi mode. This does not switch the application or SD mode.
#define REG_GPIO_WIFI (*(volatile u16*)0x04004C04)
#define GPIO_WIFI_NTR (1u << 8)

bool lwifi_selectNtrMode(void)
{
    const u16 previous = REG_GPIO_WIFI;
    if (previous & GPIO_WIFI_NTR)
        return true;
    REG_GPIO_WIFI = previous | GPIO_WIFI_NTR;
    swi_waitByLoop(5 * 134056);
    if (!(REG_GPIO_WIFI & GPIO_WIFI_NTR))
        return false;
    sPreviousWifiMode = previous;
    sRestoreWifiMode = true;
    return true;
}

void lwifi_restoreMode(void)
{
    if (!sRestoreWifiMode)
        return;
    REG_GPIO_WIFI = sPreviousWifiMode;
    sRestoreWifiMode = false;
}

enum LwifiInitCode lwifi_init(int channel, u32* rfPinsStatus, u32* powerClock)
{
    sInitError = LWIFI_OK;
    const bool previousPower = REG_POWCNT & POWCNT_WIFI_ENABLE;
    const u16 previousWait = REG_WIFIWAITCNT;
    sys_setWifiPower(true);
    REG_WIFIWAITCNT = WIFI_RAM_N_10_CYCLES | WIFI_RAM_S_6_CYCLES | WIFI_IO_N_6_CYCLES | WIFI_IO_S_4_CYCLES;

    flash_readBytes(0, sFlash, sizeof(sFlash));

    W_MODE_RST = 0xFFFF;
    // stop
    W_IE = 0;
    W_MODE_RST = 0;
    W_US_COMPARECNT = 0;
    W_US_COUNTCNT = 0;
    W_TXSTATCNT = 0;
    W_X_00A = 0;
    W_TXBUF_BEACON = 0;
    W_TXREQ_RESET = 0xFFFF;
    W_TXBUF_RESET = 0xFFFF;

    for (int i = 0; i < W_MACMEM_SIZE; i += 2)
        W_MACMEM(i) = 0;

    for (int i = 0; i < 3; i++)
        gLinkWifiMac[i] = flashHWord(F_MAC_ADDRESS + i * 2);

    // wake up
    W_POWER_US = 0;
    swi_waitByLoop(67109); // 8 ms
    W_BB_POWER = 0;
    u32 r1 = bbRead(1);
    bbWrite(1, r1 & 0x7F);
    bbWrite(1, r1);
    swi_waitByLoop(335544); // 40 ms
    rfInit();

    macInit();
    W_BB_MODE = 0x0100;
    for (int i = 0; i < 0x69; i++)
        bbWrite(i, flashByte(F_BB_CFG + i));

    W_MACADDR[0] = gLinkWifiMac[0];
    W_MACADDR[1] = gLinkWifiMac[1];
    W_MACADDR[2] = gLinkWifiMac[2];
    W_TX_RETRYLIMIT = 7;
    W_MODE_WEP = (W_MODE_WEP & ~(MODE_WEP_SLEEP_MASK | MODE_WEP_KEYLEN_MASK)) | MODE_WEP_SLEEP_OFF | MODE_WEP_KEYLEN_64BIT;

    setChannel(channel);
    bbWrite(MM3218_CCA, 0x00);
    bbWrite(MM3218_ENERGY_DETECTION_THRESHOLD, 0x1F);

    // start
    W_WEP_CNT = WEP_CNT_DISABLE;
    W_POST_BEACON = 0xFFFF;
    W_US_COUNTCNT = 1;
    W_POWER_TX = 0;
    W_BSSID[0] = sLinkBssid[0];
    W_BSSID[1] = sLinkBssid[1];
    W_BSSID[2] = sLinkBssid[2];
    W_TXREQ_SET = 0x000D;

    W_RXCNT = RXCNT_ENABLE_RX;
    W_RXBUF_BEGIN = LINK_RXBUF_START;
    W_RXBUF_WR_ADDR = (LINK_RXBUF_START & 0x1FFF) >> 1;
    W_RXBUF_END = LINK_RXBUF_END;
    W_RXBUF_READCSR = (LINK_RXBUF_START & 0x3FFF) >> 1;
    W_RXBUF_GAP = 0;
    W_RXBUF_GAPDISP = 0;
    W_RXCNT = RXCNT_ENABLE_RX | RXCNT_EMPTY_RXBUF;
    W_RXCNT = RXCNT_ENABLE_RX;

    W_IF = 0xFFFF;
    W_IE = 0; // VBlank-driven receive polling
    W_RXSTAT_OVF_IE = 0x1FFF;
    W_RXSTAT_INC_IE = 0;
    W_RXFILTER = 0;
    W_RXFILTER2 = RXFILTER2_IGNORE_DS_DS | RXFILTER2_IGNORE_STA_DS | RXFILTER2_IGNORE_DS_STA;
    W_TXSTATCNT = 0;
    W_X_00A = 0;
    W_MODE_RST = 1;
    W_US_COUNTCNT = 1;
    W_US_COMPARECNT = 1;
    W_POWER_048 = 0;
    W_POWER_TX &= ~2;
    W_POWERSTATE |= 2;
    W_TXREQ_RESET = 0xFFFF;
    // On 3DS, the first sample can show a pending wakeup (POWERSTATE
    // bits 8 and 9 both set). Sample over a bounded time window, keeping
    // the existing requirement that the RF receiver actually turns on.
    const u16 startedAt = W_US_COUNT0;
    u16 pins = W_RF_PINS;
    const unsigned polls = isDSiMode() ? 40 : 4;
    for (unsigned i = 0; !sInitError && !(pins & 0x80) && i < polls; ++i)
    {
        swi_waitByLoop(8389);
        pins = W_RF_PINS;
    }
    if (!sInitError && !(pins & 0x80))
        sInitError = LWIFI_RX_PINS_TIMEOUT;
    *rfPinsStatus = ((u32)pins << 16) | W_RF_STATUS;
    const u16 elapsed = W_US_COUNT0 - startedAt;
    *powerClock = ((u32)W_POWERSTATE << 16) | elapsed;

    if (sInitError)
    {
        W_MODE_RST = 0;
        REG_WIFIWAITCNT = previousWait;
        sys_setWifiPower(previousPower);
    }
    return sInitError;
}
