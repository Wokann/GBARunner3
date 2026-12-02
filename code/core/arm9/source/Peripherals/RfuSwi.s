// Keep the VM's exception entries in ITCM and place the RFU handlers in
// EWRAM to stay within the 32 KiB ITCM limit.
.section ".ewram", "ax"
.arm
#include "AsmMacros.inc"

arm_func rfu_swi
    // SVC's SP normally holds the decoded opcode in this VM.
    // Reserve a separate stack and keep the guest's SP untouched.
    msr cpsr_c, #0xd3
    str r0, rfuSavedR0
    mov r0, sp
    ldr sp, =gRfuSvcStack + 512
    stmfd sp!, {r0,lr}
    ldr r0, rfuSavedR0
    stmfd sp!, {r0-r12,lr}
    ldr r0, [sp, #56]
    mov r1, sp
    bl rfu_swiDispatch
    cmp r0, #0
    bne tailCall
    // Read guest LR before exception return. The guest was at the entry
    // of a function whose entire body is implemented by this handler.
    add r0, sp, #56
    stmia r0, {lr}^
    nop
    ldr r0, [sp, #56]
tailCall:
    cmp r0, #0x08200000
    bhs skipJit
    stmfd sp!, {r0}
#ifdef GBAR3_HICODE_CACHE_MAPPING
    mov r1, #0
    mcr p15, 0, r1, c6, c4, 0
#endif
    bl jit_ensureBlockJitted
    ldmfd sp!, {r0}
skipJit:
    mrs r1, spsr
    bic r1, r1, #0x20
    tst r0, #1
    orrne r1, r1, #0x20
    msr spsr_cxsf, r1
    bic lr, r0, #1
    ldmfd sp!, {r0-r12}
    add sp, sp, #12
    movs pc, lr

arm_func rfu_vblankEntry
    ldr sp, =dtcmIrqStackEnd
    stmfd sp!, {r0-r3,r12,lr}
    bl rfu_vblank
    ldmfd sp!, {r0-r3,r12,lr}
    b emu_vblankIrq

.align 2
rfuSavedR0:
    .word 0
.pool
