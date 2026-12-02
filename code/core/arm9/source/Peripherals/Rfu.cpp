// BPRJ00 RFU command adapter. The desktop transport copies whole messages
// between instances. It never accesses the game's STWI buffers or registers.
#pragma GCC optimize("Os")
#include "common.h"
#include "cp15.h"
#include "GbaHeader.h"
#include "MemoryEmulator/RomDefs.h"
#include "SdCache/SdCache.h"
#include "VirtualMachine/VMDtcm.h"
#include "Rfu.h"
#include "RfuMailbox.h"
#include "RfuDiag.h"

extern "C" unsigned char __rfu_diag_start[];
unsigned int gRfuDiagAddr;
#include "IpcChannels.h"
#include <libtwl/ipc/ipcFifo.h>
#include <libtwl/ipc/ipcFifoSystem.h>

namespace {
static void ldiagWindow(unsigned what, u32 value);
constexpr unsigned kPeerLife = 180;
constexpr unsigned kChildWait = 32;
constexpr unsigned kParentWait = 8;
constexpr unsigned kLeaveGrace = 60;
constexpr u32 kSerialIrqInstruction = 0xef980000;

struct Stwi {
    u32 state;
    u8 reqLength, reqNext, reqCommand, ackLength, ackNext, ackCommand;
    u16 timerSelect;
    u32 timerState;
    u8 timerActive, unused11;
    u16 error;
    u8 master, recovery, unused16, unused17;
    u32 reqCallback, mscCallback, idCallback;
    u32* tx;
    u32* rx;
    u8 busy;
};
static_assert(offsetof(Stwi, master) == 0x14 && offsetof(Stwi, busy) == 0x2c);

struct Endpoint {
    unsigned tick, generation, advertisementAt, waitAt, joinAt, peerLeftAt;
    u32 id, peer, candidate, joining, lastPeer;
    bool hosting, scanning, parent, waiting, lost, emptyReply, peerLeft, disconnected;
    u8 event, eventLength;
    u32 eventData;
    unsigned payloadRead, payloadWrite;
    u32 advertisement[6], candidateAdvertisement[6];
    Message payloads[kQueueSize], lastTx;
};

[[gnu::section(".ewram.bss")]] Endpoint state;
[[gnu::section(".ewram.bss")]] bool enabled;
[[gnu::section(".ewram.bss")]] u32 activeStwiPtr;

extern "C" {
[[gnu::section(".ewram.bss")]] Mailbox gRfuMailbox;
[[gnu::section(".ewram.bss"), gnu::aligned(8)]] u32 gRfuSvcStack[128];
}

static bool gameRam(u32 address, unsigned length)
{
    return (address & 3) == 0 &&
        ((address >= 0x02000000 && address <= 0x02040000 - length) ||
         (address >= 0x03000000 && address <= 0x03008000 - length));
}

static Stwi* stwi()
{
    const u32 ptr = *reinterpret_cast<volatile u32*>(activeStwiPtr);
    if (!gameRam(ptr, sizeof(Stwi)))
        return nullptr;
    auto* status = reinterpret_cast<Stwi*>(ptr);
    if (!gameRam(reinterpret_cast<u32>(status->tx), 29 * 4)
        || !gameRam(reinterpret_cast<u32>(status->rx), 29 * 4))
        return nullptr;
    return status;
}

static bool callbackValid(u32 address)
{
    const u32 pc = address & ~1u;
    return (address & 1) && ((pc >= 0x080000C0 && pc < 0x0A000000) ||
        (pc >= 0x022000C0 && pc < 0x02400000));
}

static u32 toDsCodeAddr(u32 address)
{
    if (address >= ROM_LINEAR_GBA_ADDRESS && address < ROM_LINEAR_END_GBA_ADDRESS)
        return address - ROM_LINEAR_GBA_ADDRESS + ROM_LINEAR_DS_ADDRESS;
    return address;
}

static bool send(u32 type, u32 recipient, const u32* words = nullptr, unsigned count = 0)
{
    auto& box = gRfuMailbox;
    dc_invalidateRange(&box.outTail, sizeof(Index));
    const u32 head = box.outHead.value;
    if (head - box.outTail.value >= kQueueSize)
        return false;

    auto& msg = box.out[head % kQueueSize];
    msg.type = type;
    msg.sender = state.id;
    msg.recipient = recipient;
    msg.length = count;
    for (unsigned i = 0; i < count; ++i)
        msg.words[i] = words[i];
    dc_flushRange(&msg, sizeof(msg));
    box.outHead.value = head + 1;
    dc_flushRange(&box.outHead, sizeof(Index));
    if (type == Leave)
        ldiagWindow(2, 0);
    else if (recipient && recipient == state.peer)
        ldiagWindow(5, 0);
    {
        RfuDiag* d = rfuDiagBlock();
        d->a9.cntTxEnq++;
    }
    return true;
}

static void ldiagLatch(u32 stage)
{
    RfuDiag* d = rfuDiagBlock();
    const u32 cur = (d->a9.scanInfo >> 16) & 0xFu;
    if (stage <= cur)
        return;
    dc_invalidateRange(&d->a7, sizeof(d->a7));
    if (d->a7.magic != RFU_DIAG_MAGIC)
        return;
    d->a9.scanInfo = (d->a9.scanInfo & ~(0xFu << 16)) | ((stage & 0xFu) << 16);
    d->a9.snapEvHead = d->a7.evHead;
    for (unsigned i = 0; i < RFU_DIAG_EVENTS; ++i)
        d->a9.snapEv[i] = d->a7.ev[i];
    dc_flushRange(&d->a9, sizeof(d->a9));
    dc_drainWriteBuffer();
}

static void ldiagDown(u32 reason)
{
    RfuDiag* d = rfuDiagBlock();
    if (d->a9.downReason)
        return;
    d->a9.downReason = reason;
    d->a9.downDelta = state.peer ? state.tick - state.lastPeer : 0;
    d->a9.downTick = state.tick;
    dc_flushRange(&d->a9, sizeof(d->a9));
    dc_drainWriteBuffer();
    ldiagLatch(1);
}

static void ldiagWindow(unsigned what, u32 value)
{
    RfuDiag* d = rfuDiagBlock();
    switch (what)
    {
    case 0: // peer appeared
        if (!d->a9.joinTick)
        {
            d->a9.joinTick = state.tick;
            d->a9.scanInfo = (d->a9.scanInfo & ~(0xFu << 12)) | (1u << 12);
        }
        break;
    case 1: // Leave received
        if (!d->a9.rxLeaveTick) d->a9.rxLeaveTick = state.tick;
        d->a9.scanInfo = (d->a9.scanInfo & ~(0xFu << 12)) | (2u << 12);
        ldiagLatch(1);
        break;
    case 2: // Leave sent
        if (!d->a9.txLeaveTick) d->a9.txLeaveTick = state.tick;
        ldiagLatch(1);
        break;
    case 3: // first 0x1D after join
        if (d->a9.joinTick && !d->a9.scanTick)
        {
            const u32 host = state.hosting ? 1u : (state.scanning ? 2u : 0u);
            d->a9.scanTick = state.tick;
            d->a9.scanInfo = (d->a9.scanInfo & ~0xFFFFu) | (value & 0xFFu) | (host << 8) | (3u << 12);
            ldiagLatch(2);
        }
        break;
    case 4: d->a9.joinRx++; break;
    case 5: d->a9.joinTx++; break;
    }
}

static void disconnect(u32 reason)
{
    ldiagDown(reason);
    state.peer = 0;
    state.lost = true;
    state.disconnected = true;
    state.emptyReply = false;
    state.peerLeft = false;
    state.payloadRead = state.payloadWrite = 0;
    state.lastTx.length = 0;
}

static void reset()
{
    if (state.peer)
        send(Leave, state.peer);
    // The high bits encode this console; the low nibble rotates on reset.
    dc_invalidateLine(&gRfuMailbox);
    state.id = gRfuMailbox.endpoint | (++state.generation & 15);
    state.peer = state.candidate = state.joining = 0;
    state.hosting = state.scanning = state.parent = state.waiting = state.lost = state.emptyReply = state.peerLeft = state.disconnected = false;
    state.event = 0;
    state.payloadRead = state.payloadWrite = 0;
    state.lastTx.length = 0;
    state.advertisement[0] = 0;
}

static void receive(const Message& msg)
{
    if (!msg.sender || msg.sender == state.id || msg.length > kWords ||
        (msg.recipient && msg.recipient != state.id))
        return;
    if (state.peer && msg.sender == state.peer)
        state.lastPeer = state.tick;
    switch (msg.type)
    {
    case Advertisement:
        if (msg.length == 6) {
            state.candidate = msg.sender;
            state.advertisementAt = state.tick;
            for (unsigned i = 0; i < 6; ++i)
                state.candidateAdvertisement[i] = msg.words[i];
        }
        break;
    case Join:
        if (msg.recipient == state.id && state.hosting &&
            (!state.peer || (state.parent && state.peer == msg.sender)) &&
            send(Joined, msg.sender))
        {
            state.peer = msg.sender;
            state.parent = true;
            state.disconnected = false;
            state.lastPeer = state.tick;
            ldiagWindow(0, 0);
        }
        break;
    case Joined:
        if (msg.recipient == state.id && state.joining == msg.sender)
        {
            state.peer = msg.sender;
            state.joining = 0;
            state.parent = false;
            state.disconnected = false;
            state.lastPeer = state.tick;
            ldiagWindow(0, 0);
        }
        break;
    case Payload:
        if (msg.recipient == state.id && state.peer == msg.sender)
        {
            if (!msg.length)
            {
                if (state.parent && state.waiting)
                    state.emptyReply = true;
            }
            else if (state.payloadWrite - state.payloadRead < kQueueSize)
            {
                state.payloads[state.payloadWrite % kQueueSize] = msg;
                ++state.payloadWrite;
                ldiagWindow(4, 0);
                // A parent null frame still proves the link is active in both
                // directions. A zero-length reply completes the parent's wait
                // immediately instead of stalling for kParentWait.
                if (!state.parent && msg.length == 2 && msg.words[0] == 1 && msg.words[1] == 0xff)
                    send(Payload, state.peer);
            }
        }
        break;
    case Leave:
        if (msg.recipient == state.id && state.peer == msg.sender)
        {
            ldiagWindow(1, 0);
            if (!state.peerLeft)
            {
                state.peerLeft = true;
                state.peerLeftAt = state.tick;
            }
        }
        break;
    }
}

static void pump()
{
    auto& box = gRfuMailbox;
    dc_invalidateRange(&box.inHead, sizeof(Index));
    const u32 end = box.inHead.value;
    u32 tail = box.inTail.value;
    if (end == tail || end - tail > kQueueSize)
        return;
    for (; tail != end; ++tail)
    {
        auto& msg = box.in[tail % kQueueSize];
        dc_invalidateRange(&msg, sizeof(msg));
        receive(msg);
    }
    box.inTail.value = end;
    dc_flushRange(&box.inTail, sizeof(Index));
}

static unsigned submit(Stwi& status)
{
    const u32 command = status.reqCommand;
    const unsigned count = status.reqLength;
    const u32* args = status.tx + 1;
    u32* result = status.rx + 1;
    unsigned length = 0;
    bool changed = false;
    bool ok = true;
    switch (command)
    {
    case 0x10:
    case 0x3D:
        reset();
        break;
    case 0x11:
        result[length++] = state.peer ? 255 : 0;
        break;
    case 0x13:
        result[length++] = state.id | (state.hosting || (state.peer && state.parent)
            ? 0x01000000 : state.peer ? 0x05010000 : 0);
        break;
    case 0x14:
        result[length++] = state.id;
        if (state.peer)
            result[length++] = state.peer;
        break;
    case 0x16:
        ok = count == 6;
        if (ok)
            for (unsigned i = 0; i < 6; ++i) state.advertisement[i] = args[i];
        break;
    case 0x17:
        ok = count == 1;
        break;
    case 0x19:
        state.hosting = true;
        break;
    case 0x1A:
    case 0x1B:
        if (state.peer && state.parent)
            result[length++] = state.peer;
        if (command == 0x1B)
            state.hosting = false;
        break;
    case 0x1C:
        state.scanning = true;
        break;
    case 0x1D:
    case 0x1E:
        if (state.scanning && state.candidate && state.tick - state.advertisementAt <= kPeerLife)
        {
            result[length++] = state.candidate;
            for (unsigned i = 0; i < 6; ++i) result[length++] = state.candidateAdvertisement[i];
        }
        if (command == 0x1E)
            state.scanning = false;
        if (command == 0x1D)
            ldiagWindow(3, length);
        break;
    case 0x1F:
        ok = count == 1 && !state.peer && (args[0] & 0xffff) == state.candidate;
        if (ok)
        {
            state.hosting = false;
            state.joining = state.candidate;
            state.joinAt = state.tick;
            send(Join, state.joining);
        }
        break;
    case 0x20:
    case 0x21:
        result[length++] = state.peer ? state.id : (state.joining || command == 0x21)
            ? 0x01000000 : 0x02000000;
        if (command == 0x21)
            state.joining = 0;
        break;
    case 0x24:
    case 0x25:
    {
        ok = (state.peer || state.disconnected) && count && count <= kWords;
        if (!ok)
            break;
        const unsigned shift = state.parent ? 0 : 8;
        const unsigned bytes = (args[0] >> shift) & (state.parent ? 0x7F : 0x1F);
        const bool nullFrame = state.parent && count == 1 && args[0] == 1;
        ok = bytes <= (state.parent ? 90 : 16) && (nullFrame || 1 + (bytes + 3) / 4 == count);
        if (!ok)
            break;
        auto& packet = state.lastTx;
        packet.length = nullFrame ? 2 : count;
        packet.words[0] = bytes << shift;
        for (unsigned i = 1; i < count; ++i) packet.words[i] = args[i];
        if (nullFrame)
            packet.words[1] = 0xff;
        if (state.peer && bytes)
            ok = send(Payload, state.peer, packet.words, packet.length);
        changed = command == 0x25;
        break;
    }
    case 0x26:
        ok = true;
        if (state.payloadRead == state.payloadWrite)
            result[length++] = 0;
        else
        {
            const auto& packet = state.payloads[state.payloadRead++ % kQueueSize];
            for (; length < packet.length; ++length) result[length] = packet.words[length];
            RfuDiag* d = rfuDiagBlock();
            if (((d->a9.scanInfo >> 16) & 0xFu) < 2 && length > 0)
                d->a9.lastRx26W0 = result[0];
        }
        break;
    case 0x27:
        changed = ok = state.peer != 0 || state.disconnected;
        break;
    case 0x30:
        if (count == 1 && (args[0] & 1) && state.peer)
        {
            send(Leave, state.peer);
            disconnect(RFUD_DOWN_LOCAL);
            state.lost = false;
            state.disconnected = false;
            state.waiting = false;
        }
        break;
    case 0x37:
        ok = (state.peer && state.lastTx.length) || state.disconnected;
        if (state.peer && state.lastTx.length)
            ok = send(Payload, state.peer, state.lastTx.words, state.lastTx.length);
        changed = true;
        break;
    default:
        ok = false;
        break;
    }
    if (ok && changed)
    {
        state.waiting = true;
        state.emptyReply = false;
        state.waitAt = state.tick;
    }
    const u32 ack = ok ? command | 0x80 : 0xee;
    status.rx[0] = 0x99660000 | (length << 8) | ack;
    status.ackLength = length;
    status.ackNext = length + 1;
    status.ackCommand = ack;
    status.error = ok ? 0 : 3;
    status.master = !(ok && changed);
    status.state = status.master ? 4 : 5;
    status.busy = 0;
    {
        RfuDiag* d = rfuDiagBlock();
        if (((d->a9.scanInfo >> 16) & 0xFu) == 0)
            d->a9.reserved9 = (d->a9.reserved9 << 8) | ((command & 0x7Fu) | (ok ? 0x80u : 0u));
    }
    return status.reqCallback;
}
} // namespace

static void emitRfuEvent(bool timedOut)
{
    RfuDiag* d = rfuDiagBlock();
    const u32 qd = state.payloadWrite - state.payloadRead;
    const u32 curQ = (d->a9.scanInfo >> 20) & 0xFFu;
    if (qd > curQ)
        d->a9.scanInfo = (d->a9.scanInfo & ~(0xFFu << 20)) | ((qd & 0xFFu) << 20);
    if (state.event == 0x28 && state.eventLength == 0)
        d->a9.evCounts = (d->a9.evCounts & 0xFFFFu) | (((((d->a9.evCounts >> 16) & 0xFFFFu) + 1u) & 0xFFFFu) << 16);
    else if (timedOut)
        d->a9.evCounts = (d->a9.evCounts & ~0xFFFFu) | (((d->a9.evCounts & 0xFFFFu) + 1u) & 0xFFFFu);
    if (((d->a9.scanInfo >> 16) & 0xFu) < 2)
        d->a9.lastEvInfo = state.event | ((u32)state.eventLength << 8) | ((qd & 0xFFu) << 16);
    vm_emulatedIfImeIe |= 1 << 7;
}

extern "C" void rfu_arm7Irq()
{
    if (!enabled || !state.waiting || state.event)
        return;
    pump();
    if (state.payloadRead != state.payloadWrite)
    {
        state.event = 0x28;
        state.eventLength = 0;
    }
    else if (state.emptyReply)
    {
        state.emptyReply = false;
        state.event = 0x28;
        state.eventLength = 1;
        state.eventData = 0;
    }
    else
        return;
    emitRfuEvent(false);
}

extern "C" void rfu_vblank()
{
    if (!enabled)
        return;
    dc_invalidateLine(&gRfuMailbox);
    if (!gRfuMailbox.endpoint)
        return;
    if (state.peer || state.hosting || state.scanning || state.joining || state.waiting)
        vm_forcedIrqMask |= 1 << 16;

    ++state.tick;
    pump();
    if (state.peerLeft && state.payloadRead == state.payloadWrite &&
        state.tick - state.peerLeftAt >= (state.parent ? kLeaveGrace : 6u))
        disconnect(RFUD_DOWN_LEAVE);
    if (state.hosting && state.advertisement[0] && (state.tick & 7) == 0)
        send(Advertisement, 0, state.advertisement, 6);
    if (state.joining && state.tick - state.joinAt > kPeerLife)
        state.joining = 0;
    if (state.joining && (state.tick & 3) == 0)
        send(Join, state.joining);
    if (state.peer && state.tick - state.lastPeer > kPeerLife)
        disconnect(RFUD_DOWN_TIMEOUT);
    if (!state.waiting || state.event)
        return;

    bool timedOut = false;
    if (state.lost)
    {
        state.event = 0x29;
        state.eventLength = 1;
        state.eventData = 1;
    }
    else if (state.payloadRead != state.payloadWrite)
    {
        state.event = 0x28;
        state.eventLength = 0;
    }
    else if (state.emptyReply)
    {
        state.emptyReply = false;
        state.event = 0x28;
        state.eventLength = 1;
        state.eventData = 0;
    }
    else if (state.parent && state.peerLeft)
    {
        state.event = 0x28;
        state.eventLength = 0;
    }
    else if (state.tick - state.waitAt >= (state.parent ? kParentWait : kChildWait))
    {
        timedOut = true;
        state.event = state.parent ? 0x28 : 0x27;
        state.eventLength = state.parent ? 1 : 0;
        state.eventData = 0;
    }
    if (state.event)
        emitRfuEvent(timedOut);
}

// Registers are saved by the SWI entry. A nonzero return is a tail-call
// target. The original guest caller's LR and CPSR are restored by assembly.
extern "C" u32 rfu_swiDispatch(u32 op, u32* regs)
{
    if (op == 0x99)
    {
        // The original DMA read comes from the SD ROM cache, bypassing the
        // in-memory linear ROM patch. Install the IRQ entry in its RAM copy.
        if (gameRam(regs[2], 0x960))
        {
            auto* entry = reinterpret_cast<u32*>(regs[2]);
            *entry = kSerialIrqInstruction;
            dc_flushRange(entry, sizeof(*entry));
            dc_drainWriteBuffer();
#ifdef GBAR3_HICODE_CACHE_MAPPING
            u32 zero = 0;
            asm volatile("mcr p15, 0, %0, c6, c4, 0" :: "r"(zero));
#endif
            ic_invalidateAll();
        }
        // The replaced DMA status read is overwritten before any use of r0.
        return regs[15] | 1;
    }
    if (op == 0x95)
    {
        reset();
        return 0;
    }
    if (op == 0x96)
    {
        dc_invalidateLine(&gRfuMailbox);
        regs[0] = (vm_emulatedIfImeIe & 0x8000) && gRfuMailbox.endpoint ? 0x8001 : 0xffffffff;
        return 0;
    }
    auto* status = stwi();
    if (!status)
        return 0;
    if (op == 0x97)
    {
        if (!status->busy || status->reqLength > 28)
            return 0;
        status->tx[0] = 0x99660000 | (status->reqLength << 8) | status->reqCommand;
        regs[0] = status->reqCommand;
        const u32 callback = submit(*status);
        regs[1] = status->error;
        return callbackValid(callback) ? toDsCodeAddr(callback) : 0;
    }

    if (op == 0x98 && state.waiting && state.event && !status->busy && !status->master)
    {
        const u32 event = (state.eventLength << 8) | state.event;
        status->rx[0] = 0x99660000 | event;
        if (state.eventLength)
            status->rx[1] = state.eventData;
        status->state = 0;
        status->master = 1;
        status->reqCommand = state.event;
        status->reqLength = state.eventLength;
        status->reqNext = state.eventLength + 1;
        if (state.event == 0x29)
            state.lost = false;
        state.event = 0;
        state.waiting = false;
        regs[0] = event;
        return callbackValid(status->mscCallback) ? toDsCodeAddr(status->mscCallback) : 0;
    }
    return 0;
}

RfuRadioReport rfu_radioReport()
{
    dc_invalidateLine(&gRfuMailbox);
    const u32 stage = gRfuMailbox.radioStage;
    return {stage, gRfuMailbox.initCode, gRfuMailbox.rfPinsStatus, gRfuMailbox.powerClock};
}

namespace {
struct GameHooks {
    u32 gameCode;
    u32 stwiPtr;
    u32 regionLo, regionHi, expectedSignature;
    u32 svc99, svc95, svc96, svc97, svc98;
};
// FireRed BPRJ00, LeafGreen BPGJ00, and Emerald BPEJ00 (JP & CHS translations
// share the exact librfu/STWI offsets and FNV-1a signature; Emerald's librfu
// sits above 2 MB and is pinned via sdc_loadRomBlockForPatching).
constexpr GameHooks kGames[] = {
    { GAMECODE("BPRJ"), 0x03007488, 0x1c30d0, 0x1c76f0, 0x572aa1ae,
      0x1c30ee, 0x1c31e4, 0x1c73c0, 0x1c3ae0, 0x1c3c0c },
    { GAMECODE("BPGJ"), 0x03007488, 0x1c30ac, 0x1c76cc, 0xb8c578fa,
      0x1c30ca, 0x1c31c0, 0x1c739c, 0x1c3abc, 0x1c3be8 },
    { GAMECODE("BPEJ"), 0x03007608, 0x290fa0, 0x295624, 0x1eda8675,
      0x290fbe, 0x2910b4, 0x2952f4, 0x2919b0, 0x291adc },
    { GAMECODE("BPEE"), 0x03007868, 0x2e2a18, 0x2e709c, 0xdc53d687,
      0x2e2a36, 0x2e2b2c, 0x2e6d6c, 0x2e3428, 0x2e3554 },
    { GAMECODE("BPRE"), 0x03007438, 0x1df114, 0x1e37cc, 0x4d9efd15,
      0x1df132, 0x1df228, 0x1e349c, 0x1dfb24, 0x1dfc50 },
    { GAMECODE("BPGE"), 0x03007438, 0x1df0f0, 0x1e37a8, 0xaf87d2f2,
      0x1df10e, 0x1df204, 0x1e3478, 0x1dfb00, 0x1dfc2c },
};

static void patchRom16(u32 offset, u16 val)
{
    if (offset < ROM_LINEAR_SIZE)
    {
        *reinterpret_cast<u16*>(ROM_LINEAR_DS_ADDRESS + offset) = val;
    }
    else
    {
        auto* dst = reinterpret_cast<u16*>(sdc_loadRomBlockForPatching(0x08000000u + offset));
        *dst = val;
        dc_flushRange(dst, sizeof(val));
    }
}

static void patchRom32(u32 offset, u32 val)
{
    if (offset < ROM_LINEAR_SIZE)
    {
        *reinterpret_cast<u32*>(ROM_LINEAR_DS_ADDRESS + offset) = val;
    }
    else
    {
        auto* dst = reinterpret_cast<u32*>(sdc_loadRomBlockForPatching(0x08000000u + offset));
        *dst = val;
        dc_flushRange(dst, sizeof(val));
    }
}
}

unsigned rfu_install(u32 gameCode, u8 revision)
{
    {
        static_assert(sizeof(RfuDiag) == 0x280);
        gRfuDiagAddr = reinterpret_cast<u32>(__rfu_diag_start);
        RfuDiag* d = rfuDiagBlock();
        u32* words = reinterpret_cast<u32*>(d);
        for (unsigned i = 0; i < sizeof(RfuDiag) / 4; ++i)
            words[i] = 0;
        d->a7.magic = RFU_DIAG_MAGIC;
        d->a9.reserved9 = 0xC0DE1234u;
        dc_flushRange(d, sizeof(RfuDiag));
        dc_drainWriteBuffer();
        // Announce AFTER zeroing & flushing so ARM7 never sees stale RAM.
        ipc_sendWordDirect(IPC_FIFO_MSG(RFU_DIAG_IPC_CHANNEL, gRfuDiagAddr >> 5));
    }
    if (revision != 0)
    {
        return 1;
    }
    const GameHooks* game = nullptr;
    for (const auto& candidate : kGames)
        if (candidate.gameCode == gameCode)
            game = &candidate;
    if (!game)
    {
        return 1;
    }
    u32 signature = 2166136261;
    if (game->regionHi <= ROM_LINEAR_SIZE)
    {
        const auto* bytes = reinterpret_cast<const u8*>(ROM_LINEAR_DS_ADDRESS);
        for (unsigned i = game->regionLo; i < game->regionHi; ++i)
            signature = (signature ^ bytes[i]) * 16777619;
    }
    else
    {
        for (unsigned pos = game->regionLo; pos < game->regionHi; )
        {
            const auto* blk = reinterpret_cast<const u8*>(sdc_getRomBlock(0x08000000u + pos));
            unsigned off = pos & SDC_BLOCK_MASK;
            unsigned chunk = SDC_BLOCK_SIZE - off;
            if (pos + chunk > game->regionHi)
                chunk = game->regionHi - pos;
            for (unsigned i = 0; i < chunk; ++i)
                signature = (signature ^ blk[off + i]) * 16777619;
            pos += chunk;
        }
    }
    if (signature != game->expectedSignature)
    {
        return 2;
    }

    activeStwiPtr = game->stwiPtr;
    patchRom16(game->svc99, 0xdf99);
    patchRom16(game->svc95, 0xdf95);
    patchRom16(game->svc96, 0xdf96);
    patchRom16(game->svc97, 0xdf97);
    patchRom32(game->svc98, kSerialIrqInstruction);

    auto& box = gRfuMailbox;
    box.magic = kMailboxMagic;
    dc_flushRange(&box, sizeof(box));
    dc_drainWriteBuffer();
    ipc_sendWordDirect(IPC_FIFO_MSG(IPC_CHANNEL_RFU, reinterpret_cast<u32>(&box) >> 5));
    enabled = true;
    return 3;
}
