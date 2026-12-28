/*
 * QNX 6.5 lazy-VFP-safe wrapper for Mesa's internal memcpy/memset/memmove.
 *
 * On QNX 6.5 (procnto-smp-instr), kernel calls and preemption clear FPEXC.EN=0
 * (lazy VFP/NEON context switching). Entering NEON for small/medium struct
 * zeroing or copies (< 512B memset / < 256B memcpy) triggers expensive #UND
 * kernel traps (~1500-3000 cycles each) across Mesa's integer state-tracking
 * hot paths (glthread, submit_queue, fd3_emit_state, st_atom_*).
 *
 * Strategy:
 *  - Handle small/medium ops purely with ARMv7 integer instructions (strictly
 *    4-byte aligned ldmia/stmia + word/byte tails, Strongly-Ordered safe,
 *    zero VFP/NEON instructions).
 *  - Tail-call the 64 B/iter NEON implementation in qnx_neon_mem.S
 *    (__qfd_neon_{memcpy,memset,memmove}) for large buffers (>= 256B memcpy /
 *    >= 512B memset).
 */

    .syntax unified
    .arch armv7-a
    .arm
    .text

/* =========================================================================
 * void *__wrap_memcpy(void *dst, const void *src, size_t n)
 * ========================================================================= */
    .balign 16
    .global __wrap_memcpy
    .type __wrap_memcpy, %function
__wrap_memcpy:
.Lwmc_entry:
    cmp     r2, #0
    bxeq    lr
    cmp     r2, #256
    bhs     __qfd_neon_memcpy

    mov     r3, r0
    cmp     r2, #4
    blo     .Lwmc_byte_loop

    eor     r12, r1, r3
    tst     r12, #3
    bne     .Lwmc_byte_loop

    /* Align both src (r1) and dst (r3) to 4-byte boundary. */
    tst     r3, #3
    beq     .Lwmc_aligned4
.Lwmc_align4:
    ldrb    r12, [r1], #1
    strb    r12, [r3], #1
    subs    r2, r2, #1
    bxeq    lr
    tst     r3, #3
    bne     .Lwmc_align4

.Lwmc_aligned4:
    cmp     r2, #16
    blo     .Lwmc_word_tail
    push    {r4-r7}                 @ 16 bytes (8-byte SP alignment)
.Lwmc_loop16:
    ldmia   r1!, {r4, r5, r6, r7}
    stmia   r3!, {r4, r5, r6, r7}
    sub     r2, r2, #16
    cmp     r2, #16
    bhs     .Lwmc_loop16
    pop     {r4-r7}

.Lwmc_word_tail:
    cmp     r2, #4
    blo     .Lwmc_byte_tail
.Lwmc_word_loop:
    ldr     r12, [r1], #4
    str     r12, [r3], #4
    sub     r2, r2, #4
    cmp     r2, #4
    bhs     .Lwmc_word_loop

.Lwmc_byte_tail:
    cmp     r2, #0
    bxeq    lr
.Lwmc_byte_loop:
    ldrb    r12, [r1], #1
    strb    r12, [r3], #1
    subs    r2, r2, #1
    bne     .Lwmc_byte_loop
    bx      lr
    .size __wrap_memcpy, . - __wrap_memcpy


/* =========================================================================
 * void *__wrap_memset(void *dst, int c, size_t n)
 * ========================================================================= */
    .balign 16
    .global __wrap_memset
    .type __wrap_memset, %function
__wrap_memset:
    cmp     r2, #0
    bxeq    lr
    cmp     r2, #512
    bhs     __qfd_neon_memset

    mov     r3, r0
    and     r1, r1, #0xff
    cmp     r2, #4
    blo     .Lwms_byte_loop

    /* Align dst (r3) to 4-byte boundary. */
    tst     r3, #3
    beq     .Lwms_aligned4
.Lwms_align4:
    strb    r1, [r3], #1
    subs    r2, r2, #1
    bxeq    lr
    tst     r3, #3
    bne     .Lwms_align4

.Lwms_aligned4:
    orr     r12, r1, r1, lsl #8
    orr     r12, r12, r12, lsl #16

    cmp     r2, #16
    blo     .Lwms_word_tail
    push    {r4, r5}                @ 8 bytes (8-byte SP alignment)
    mov     r1, r12
    mov     r4, r12
    mov     r5, r12
.Lwms_loop16:
    stmia   r3!, {r1, r4, r5, r12}
    sub     r2, r2, #16
    cmp     r2, #16
    bhs     .Lwms_loop16
    pop     {r4, r5}

.Lwms_word_tail:
    cmp     r2, #4
    blo     .Lwms_byte_tail
.Lwms_word_loop:
    str     r12, [r3], #4
    sub     r2, r2, #4
    cmp     r2, #4
    bhs     .Lwms_word_loop

.Lwms_byte_tail:
    cmp     r2, #0
    bxeq    lr
    and     r1, r12, #0xff
.Lwms_byte_loop:
    strb    r1, [r3], #1
    subs    r2, r2, #1
    bne     .Lwms_byte_loop
    bx      lr
    .size __wrap_memset, . - __wrap_memset


/* =========================================================================
 * void *__wrap_memmove(void *dst, const void *src, size_t n)
 * ========================================================================= */
    .balign 16
    .global __wrap_memmove
    .type __wrap_memmove, %function
__wrap_memmove:
    cmp     r2, #0
    bxeq    lr
    cmp     r0, r1
    bxeq    lr
    sub     r3, r0, r1
    cmp     r3, r2
    bhs     .Lwmc_entry

    cmp     r2, #256
    bhs     __qfd_neon_memmove

    /* Small overlapping backward copy: pure-integer byte loop. */
    add     r3, r0, r2
    add     r1, r1, r2
.Lwmm_back_byte:
    ldrb    r12, [r1, #-1]!
    strb    r12, [r3, #-1]!
    subs    r2, r2, #1
    bne     .Lwmm_back_byte
    bx      lr
    .size __wrap_memmove, . - __wrap_memmove


/* =========================================================================
 * int __wrap_memcmp(const void *s1, const void *s2, size_t n)
 * Pure-integer, strictly 4B-aligned word comparison (replaces QNX libc.so.3's
 * 1-byte/iter scalar memcmp on Mesa state/uniform/cache-key comparisons).
 * ========================================================================= */
    .balign 16
    .global __wrap_memcmp
    .type __wrap_memcmp, %function
__wrap_memcmp:
    cmp     r2, #0
    beq     .Lwcmp_eq
    cmp     r0, r1
    beq     .Lwcmp_eq
    cmp     r2, #4
    blo     .Lwcmp_byte_loop

    eor     r12, r0, r1
    tst     r12, #3
    bne     .Lwcmp_byte_loop

    tst     r0, #3
    beq     .Lwcmp_word_loop
.Lwcmp_align4:
    ldrb    r3, [r0], #1
    ldrb    r12, [r1], #1
    subs    r3, r3, r12
    bne     .Lwcmp_ret_diff
    subs    r2, r2, #1
    beq     .Lwcmp_eq
    tst     r0, #3
    bne     .Lwcmp_align4

    cmp     r2, #4
    blo     .Lwcmp_byte_loop
.Lwcmp_word_loop:
    ldr     r3, [r0], #4
    ldr     r12, [r1], #4
    cmp     r3, r12
    bne     .Lwcmp_word_diff
    sub     r2, r2, #4
    cmp     r2, #4
    bhs     .Lwcmp_word_loop

    cmp     r2, #0
    beq     .Lwcmp_eq
.Lwcmp_byte_loop:
    ldrb    r3, [r0], #1
    ldrb    r12, [r1], #1
    subs    r3, r3, r12
    bne     .Lwcmp_ret_diff
    subs    r2, r2, #1
    bne     .Lwcmp_byte_loop
.Lwcmp_eq:
    mov     r0, #0
    bx      lr
.Lwcmp_word_diff:
    rev     r3, r3
    rev     r12, r12
    cmp     r3, r12
    movhi   r0, #1
    movlo   r0, #-1
    bx      lr
.Lwcmp_ret_diff:
    mov     r0, r3
    bx      lr
    .size __wrap_memcmp, . - __wrap_memcmp

    .section .note.GNU-stack,"",%progbits
