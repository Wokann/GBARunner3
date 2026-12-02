#pragma once

// Memory-only RFU layer diagnostics shared by both CPUs (ARM7 radio service
// and ARM9 core). Fits inside the exact 0x280 (640 B) linker-reserved
// .ewram.diag region so GlobalHeap size and all existing symbols stay intact.
//
// Cache-line isolation: ARM7 writes ONLY to `a7` (offset 0x000, 320 B,
// 32-byte aligned), while ARM9 writes ONLY to `a9` (offset 0x140, 320 B,
// 32-byte aligned) after initial boot zeroing.

#define RFU_DIAG_ADDR  0x021FE000u
#define RFU_DIAG_MAGIC 0x52465544u // 'RFUD'
#define RFU_DIAG_EVENTS 16
#define RFU_DIAG_IPC_CHANNEL 19 // free channel used for the address handshake

enum RfuDiagKind {
    RFUD_RX_LINK   = 1, // frame dropped at WiFi RX ring (before RFU checks)
    RFUD_RX_REJECT = 2, // dropped by the RFU layer in RfuRadio::received()
    RFUD_RX_ACCEPT = 3, // queued into the ARM9 mailbox (carries wire seq)
    RFUD_TX_ENQ    = 4, // ARM9 pushed a message into the mailbox out queue
    RFUD_TX_ACCEPT = 5, // lwifi_sendFrame accepted it (driver only, not on air)
    RFUD_TX_DONE   = 6, // TX engine went idle again (carries wire seq & TXSTAT)
    RFUD_TX_BUSY   = 7, // sendFrame refused (TXBUSY), frame stays queued
};

enum RfuDiagReject {
    RFUD_RJ_NONE = 0,
    RFUD_RJ_WIRE_SIZE = 1,
    RFUD_RJ_WIRE_MAGIC = 2,
    RFUD_RJ_WIRE_TYPE = 3,
    RFUD_RJ_WIRE_LEN = 4,
    RFUD_RJ_SENDER = 5,
    RFUD_RJ_SELF = 6,
    RFUD_RJ_RECIPIENT = 7,
    RFUD_RJ_DUPLICATE = 8,
    RFUD_RJ_QUEUE_FULL = 9,
    RFUD_RJ_LINK_LEN = 10,
    RFUD_RJ_LINK_NOTDATA = 11,
    RFUD_RJ_LINK_BSSID = 12,
    RFUD_RJ_LINK_SELF = 13,
};

enum RfuDiagDown {
    RFUD_DOWN_NONE = 0,
    RFUD_DOWN_TIMEOUT = 1, // tick - lastPeer exceeded kPeerLife
    RFUD_DOWN_LEAVE = 2,   // peer sent Leave
    RFUD_DOWN_LOCAL = 3,   // this side tore the link down (command 0x30)
};

typedef struct {
    unsigned short kind;    // RfuDiagKind
    unsigned short type;    // RFU message type, 0 when not applicable
    unsigned int seq;       // Wire sequence assigned by the sender's ARM7
    unsigned int aux;       // reject reason | length<<8, or peer id, or TXSTAT
    unsigned int tick;      // writing CPU's tick (ARM7 poll, ARM9 GBA vblank)
} RfuDiagEvt;               // 16 bytes

typedef struct __attribute__((aligned(32))) {
    unsigned int magic;
    unsigned int arm7Tick;
    unsigned int cntRxLink;    // frames pulled from the WiFi RX ring
    unsigned int cntRxLinkDrop;
    unsigned int cntRxRfu;     // frames that reached the RFU layer
    unsigned int cntRxReject;
    unsigned int cntRxAccept;  // frames queued to the ARM9 mailbox
    unsigned int cntTxAccept;  // driver accepted
    unsigned int cntTxDone;    // hardware finished
    unsigned int cntTxBusy;    // driver refused (TXBUSY)
    unsigned int evHead;
    unsigned int reserved7;
    RfuDiagEvt ev[RFU_DIAG_EVENTS]; // 256 B (ARM7-only writes)
} RfuDiagArm7; // 48 + 256 = 304 -> padded to 320 B (0x140)

typedef struct __attribute__((aligned(32))) {
    unsigned int cntTxEnq;     // ARM9 enqueues
    unsigned int downReason;   // RfuDiagDown, latched on the first link loss
    unsigned int downDelta;    // tick - lastPeer at that moment
    unsigned int downTick;
    unsigned int joinTick;     // peer became non-zero
    unsigned int rxLeaveTick;  // Leave received from the peer
    unsigned int txLeaveTick;  // Leave sent by us
    unsigned int scanTick;     // first 0x1D processed after the join
    // scanInfo: [7:0] scanLen, [11:8] scanHost, [15:12] phase,
    //           [19:16] snapStage, [27:20] maxPayloadQ
    unsigned int scanInfo;
    unsigned int joinRx;       // frames received from the peer in the window
    unsigned int joinTx;       // messages queued to the peer in the window
    // evCounts: [15:0] evTimeoutCnt, [31:16] evDataCnt
    unsigned int evCounts;
    unsigned int lastRx26W0;   // first word returned to GBA by 0x26
    unsigned int lastEvInfo;   // event | (eventLen<<8) | (qDepth<<16)
    unsigned int snapEvHead;   // ARM7 evHead at latch time
    unsigned int reserved9;
    RfuDiagEvt snapEv[RFU_DIAG_EVENTS]; // 256 B latched copy of ARM7 ev[]
} RfuDiagArm9; // 64 + 256 = 320 B (0x140)

typedef struct __attribute__((aligned(32))) {
    RfuDiagArm7 a7;
    RfuDiagArm9 a9;
} RfuDiag; // 640 B == 0x280

extern unsigned int gRfuDiagAddr;

static inline RfuDiag* rfuDiagBlock(void)
{
    return (RfuDiag*)(gRfuDiagAddr ? gRfuDiagAddr : RFU_DIAG_ADDR);
}

static inline void rfuDiagEvent(unsigned int kind, unsigned int type,
    unsigned int seq, unsigned int aux, unsigned int tick)
{
    RfuDiag* d = rfuDiagBlock();
    if (d->a7.magic != RFU_DIAG_MAGIC)
        return;
    RfuDiagEvt* e = &d->a7.ev[d->a7.evHead % RFU_DIAG_EVENTS];
    e->kind = (unsigned short)kind;
    e->type = (unsigned short)type;
    e->seq = seq;
    e->aux = aux;
    e->tick = tick;
    d->a7.evHead++;
}
