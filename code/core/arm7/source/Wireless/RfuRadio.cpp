#include "common.h"
#include <cstring>
#include <libtwl/ipc/ipcFifoSystem.h>
#include <libtwl/ipc/ipcSync.h>
#include "IpcChannels.h"
#include "LinkWifi.h"
#include "RfuMailbox.h"
#include "RfuDiag.h"
#include "RfuRadio.h"

// Diagnostics block address, announced by the ARM9 over IPC.
unsigned int gRfuDiagAddr;

namespace {
constexpr u32 kWireMagic = 0x31524647;
constexpr unsigned kTxBudget = 1;
constexpr unsigned kLocalChannel = 11;
constexpr u32 kRepeatDelayPolls = 8; // ~16 ms at 500 Hz (2 ms) timer polling
constexpr u32 kFastPollHoldVBlanks = 300; // ~5 s hold after last RFU TX/RX

struct Wire {
    u32 magic, sequence;
    Message msg;
};
static_assert(sizeof(Wire) == 120);

struct Remote {
    u32 id;
    u32 sequence;
    u32 lastSeen;
    u16 mac[3];
};

Mailbox* volatile requested;
Mailbox* box;
bool attempted;
u32 txSequence;
u32 vblankTick;
u32 pollTick;
u32 fastPollUntil;
Remote remotes[4];
unsigned nextRemote;
Wire repeatPacket;
u16 repeatMac[3];
u32 repeatBytes;
u32 repeatAt;
bool repeatPending;
constexpr u16 broadcast[3] = {0xffff, 0xffff, 0xffff};

u32 endpoint(const u16* mac)
{
    u32 hash = 2166136261u;
    for (unsigned i = 0; i < 3; ++i)
        hash = (hash ^ mac[i]) * 16777619u;
    return (((hash ^ (hash >> 16)) % 4095) + 1) << 4;
}

Remote* findRemote(u32 id)
{
    for (auto& remote : remotes)
        if (remote.id == id)
            return &remote;
    return nullptr;
}

void received(const u16* mac, const u8* data, u32 bytes)
{
    RfuDiag* diag = rfuDiagBlock();
    const bool diagOn = diag->a7.magic == RFU_DIAG_MAGIC;
    if (diagOn)
        diag->a7.cntRxRfu++;

    // Each early exit records why the RFU layer dropped the frame, so a silent
    // link can be attributed to the radio, the framing, or an id mismatch.
    u32 reject = RFUD_RJ_NONE;
    u32 seq = 0, type = 0;
    if (bytes < offsetof(Wire, msg.words) || bytes > sizeof(Wire))
        reject = RFUD_RJ_WIRE_SIZE;
    Wire packet{};
    if (!reject)
    {
        memcpy(&packet, data, bytes);
        seq = packet.sequence;
        type = packet.msg.type;
        const auto& msg = packet.msg;
        if (packet.magic != kWireMagic)
            reject = RFUD_RJ_WIRE_MAGIC;
        else if (!packet.sequence || msg.type < Advertisement || msg.type > Leave)
            reject = RFUD_RJ_WIRE_TYPE;
        else if (msg.length > kWords || bytes != offsetof(Wire, msg.words) + msg.length * 4)
            reject = RFUD_RJ_WIRE_LEN;
        else if ((msg.sender & ~15u) != endpoint(mac))
            reject = RFUD_RJ_SENDER;
        else if ((msg.sender & ~15u) == box->endpoint)
            reject = RFUD_RJ_SELF;
        else if (msg.recipient && (msg.recipient & ~15u) != box->endpoint)
            reject = RFUD_RJ_RECIPIENT;
    }
    if (reject)
    {
        if (diagOn)
        {
            diag->a7.cntRxReject++;
            rfuDiagEvent(RFUD_RX_REJECT, type, seq, reject | (bytes << 8), diag->a7.arm7Tick);
        }
        return;
    }

    const auto& msg = packet.msg;
    auto* remote = findRemote(msg.sender);
    if (remote && vblankTick - remote->lastSeen < 180 &&
        (memcmp(remote->mac, mac, sizeof(remote->mac)) != 0
        || static_cast<s32>(packet.sequence - remote->sequence) <= 0))
    {
        if (diagOn)
        {
            diag->a7.cntRxReject++;
        }
        return;
    }
    const u32 head = box->inHead.value;
    if (head - box->inTail.value >= kQueueSize)
    {
        if (diagOn)
        {
            diag->a7.cntRxReject++;
            rfuDiagEvent(RFUD_RX_REJECT, type, seq, RFUD_RJ_QUEUE_FULL | (bytes << 8), diag->a7.arm7Tick);
        }
        return;
    }
    if (!remote)
        remote = &remotes[nextRemote++ % 4];
    remote->id = msg.sender;
    remote->sequence = packet.sequence;
    remote->lastSeen = vblankTick;
    memcpy(remote->mac, mac, sizeof(remote->mac));
    if (repeatPending && (msg.type == Payload || msg.type == Joined))
        repeatPending = false;
    box->in[head % kQueueSize] = msg;
    asm volatile("" ::: "memory");
    box->inHead.value = head + 1;
    if (msg.type != Advertisement)
        fastPollUntil = vblankTick + kFastPollHoldVBlanks;
    if (msg.type == Payload || msg.type == Joined || msg.type == Leave)
    {
        // In libtwl7, ipc_triggerArm7Irq() sets IPCSYNC_IRQ_TRIGGER (triggers ARM9 IPC_SYNC IRQ).
        ipc_triggerArm7Irq();
    }
    if (diagOn)
    {
        diag->a7.cntRxAccept++;
        rfuDiagEvent(RFUD_RX_ACCEPT, type, seq,
            (msg.sender & 0xFF) | ((msg.recipient & 0xFF) << 8), diag->a7.arm7Tick);
    }
}

void requestedMailbox(u32, u32 data, void*)
{
    const u32 address = data << 5;
    if (address >= 0x02040000 && address <= 0x02200000 - sizeof(Mailbox) && !requested)
        requested = reinterpret_cast<Mailbox*>(address);
}
}

void diagAddress(u32, u32 data, void*)
{
    // ARM9 announces the reserved diagnostics block; the ARM7 cannot resolve
    // the ARM9 link script symbols.
    const u32 address = data << 5;
    if (address >= 0x02000000 && address < 0x02200000)
        gRfuDiagAddr = address;
}

void rfu_radioRegister()
{
    ipc_setChannelHandler(IPC_CHANNEL_RFU, requestedMailbox, nullptr);
    ipc_setChannelHandler(RFU_DIAG_IPC_CHANNEL, diagAddress, nullptr);
}

bool rfu_radioIsActive()
{
    return box != nullptr;
}

bool rfu_radioWantsFastPoll()
{
    return box != nullptr && fastPollUntil != 0 && static_cast<s32>(fastPollUntil - vblankTick) > 0;
}

void rfu_radioUpdate(bool isVBlank)
{
    if (!box)
    {
        auto* candidate = requested;
        if (attempted || !candidate || candidate->magic != kMailboxMagic)
            return;
        attempted = true;
        candidate->radioStage = 1;
        if (isDSiMode() && !lwifi_selectNtrMode())
        {
            candidate->radioStage = 4;
            return;
        }
        u32 rfPinsStatus, powerClock;
        const auto initCode = lwifi_init(kLocalChannel, &rfPinsStatus, &powerClock);
        candidate->initCode = initCode;
        candidate->rfPinsStatus = rfPinsStatus;
        candidate->powerClock = powerClock;
        if (initCode != LWIFI_OK)
        {
            lwifi_restoreMode();
            candidate->radioStage = 3;
            return;
        }
        box = candidate;
        lwifi_setRxCallback(received);
        box->endpoint = endpoint(gLinkWifiMac);
        box->radioStage = 2;
    }
    if (isVBlank)
    {
        ++vblankTick;
        RfuDiag* diag = rfuDiagBlock();
        if (diag->a7.magic == RFU_DIAG_MAGIC)
            diag->a7.arm7Tick++;
    }
    ++pollTick;
    lwifi_poll();
    bool sentFresh = false;
    if (box->outTail.value != box->outHead.value)
        fastPollUntil = vblankTick + kFastPollHoldVBlanks;
    for (unsigned i = 0; i < kTxBudget && box->outTail.value != box->outHead.value; ++i)
    {
        const u32 tail = box->outTail.value;
        const auto& msg = box->out[tail % kQueueSize];
        if (msg.length > kWords)
        {
            box->outTail.value = tail + 1;
            continue;
        }
        const auto* remote = msg.recipient ? findRemote(msg.recipient) : nullptr;
        const u16* dst = remote ? remote->mac : broadcast;
        const Wire packet{kWireMagic, txSequence + 1, msg};
        const u32 wireBytes = offsetof(Wire, msg.words) + msg.length * 4;
        if (!lwifi_sendFrame(dst, &packet, wireBytes, packet.sequence, msg.type))
            break;
        txSequence = packet.sequence;
        box->outTail.value = tail + 1;
        sentFresh = true;
        if (msg.type == Payload || msg.type == Joined || msg.type == Leave)
        {
            repeatPacket = packet;
            memcpy(repeatMac, dst, sizeof(repeatMac));
            repeatBytes = wireBytes;
            repeatAt = pollTick + kRepeatDelayPolls;
            repeatPending = true;
        }
        else
        {
            repeatPending = false;
        }
        if (rfuDiagBlock()->a7.magic == RFU_DIAG_MAGIC)
            rfuDiagEvent(RFUD_TX_ACCEPT, msg.type, packet.sequence,
                (msg.recipient & 0xFF) | ((msg.length & 0x3F) << 8), rfuDiagBlock()->a7.arm7Tick);
    }
    if (!sentFresh && repeatPending && static_cast<s32>(pollTick - repeatAt) >= 0)
    {
        if (lwifi_sendFrame(repeatMac, &repeatPacket, repeatBytes,
            repeatPacket.sequence, repeatPacket.msg.type))
            repeatPending = false;
    }
}
