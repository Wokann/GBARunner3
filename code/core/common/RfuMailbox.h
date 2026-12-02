#pragma once

constexpr u32 kMailboxMagic = 0x31554652;
constexpr unsigned kQueueSize = 8;
constexpr unsigned kWords = 24;

enum MessageType : u32 { Advertisement = 1, Join, Joined, Payload, Leave };

struct Message {
    u32 type, sender, recipient, length;
    u32 words[kWords];
};
struct alignas(32) Index {
    volatile u32 value;
};
struct alignas(32) Mailbox {
    u32 magic;
    volatile u32 endpoint;
    volatile u32 radioStage;
    volatile u32 initCode, rfPinsStatus, powerClock;
    Index outHead, outTail, inHead, inTail;
    Message out[kQueueSize], in[kQueueSize];
};
static_assert(offsetof(Mailbox, out) == 160 && sizeof(Message) == 112);
