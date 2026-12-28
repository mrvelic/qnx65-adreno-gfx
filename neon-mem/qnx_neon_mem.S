/*
 * Standalone opt-in ARMv7-A NEON memcpy / memset / memmove for QNX 6.5 (Qualcomm Krait).
 *
 * Designed for LD_PRELOAD interposition over QNX 6.5 libc.so.3
 * (shipped MHI2Q BuildID: cc5d5af494623f643f644fc10150bb9f).
 *
 * Safety invariants (ARMv7 Architecture Reference Manual A3.2.1 & AAPCS):
 *  - Return value: original dst in r0 is never modified.
 *  - Callee-saved registers: q4-q7 (d8-d15) are NEVER touched; r4-r9 are only
 *    pushed/popped (24 bytes, preserving 8-byte SP alignment) on the
 *    byte-misaligned memcpy src path, and r4-r7 (16 bytes) on the 4B-aligned
 *    backward memmove path; r10, r11, lr are never modified.
 *  - Strongly-Ordered / Device memory (e.g. PROT_NOCACHE GPU BOs):
 *      * Every NEON 16-byte / 32-byte access (vld1.8 / vst1.8 {q...}) is
 *        guaranteed 16-byte aligned (:128).
 *      * Every NEON 8-byte access (vld1.8 / vst1.8 {d...}) is guaranteed
 *        8-byte aligned (:64).
 *      * Every scalar word access (ldr / str / ldmia / stmia) is guaranteed
 *        4-byte aligned.
 *      * No bytes are ever read before src or past src + n, and no bytes are
 *        ever written before dst or past dst + n.
 */

    .syntax unified
    .arch armv7-a
    .fpu neon
    .arm
    .text

/* =========================================================================
 * void *memcpy(void *dst, const void *src, size_t n)
 *   r0 = dst (preserved & returned)
 *   r1 = src
 *   r2 = n
 * ========================================================================= */
    .balign 16
    .global memcpy
    .type memcpy, %function
memcpy:
.Lmemcpy_entry:
    cmp     r2, #0
    bxeq    lr
    mov     r3, r0                  @ r3 = working dst pointer

    cmp     r2, #256
    blo     .Lmemcpy_int

    @ Align dst (r3) up to a 16-byte boundary using byte copies.
    @ Copies 0..15 bytes; since initial r2 >= 256, remaining r2 >= 241.
    tst     r3, #15
    beq     .Lmemcpy_dst_aligned16
.Lmemcpy_align_dst:
    ldrb    r12, [r1], #1
    strb    r12, [r3], #1
    sub     r2, r2, #1
    tst     r3, #15
    bne     .Lmemcpy_align_dst

.Lmemcpy_dst_aligned16:
    @ INVARIANT: (r3 & 15) == 0, r2 >= 17.
    ands    r12, r1, #15
    beq     .Lmemcpy_both_aligned16
    cmp     r12, #8
    beq     .Lmemcpy_src_off8
    cmp     r12, #4
    beq     .Lmemcpy_src_off4
    cmp     r12, #12
    beq     .Lmemcpy_src_off12
    b       .Lmemcpy_src_unaligned_byte

    @ ---------------------------------------------------------------------
    @ Fast path 1: both src (r1) and dst (r3) are 16-byte aligned.
    @ 64 bytes/iter NEON loop with :128 aligned loads & stores.
    @ ---------------------------------------------------------------------
.Lmemcpy_both_aligned16:
    cmp     r2, #64
    blo     .Lmemcpy_a16_lt64
.Lmemcpy_a16_loop64:
    pld     [r1, #128]
    vld1.8  {q0-q1}, [r1, :128]!
    vld1.8  {q2-q3}, [r1, :128]!
    vst1.8  {q0-q1}, [r3, :128]!
    vst1.8  {q2-q3}, [r3, :128]!
    sub     r2, r2, #64
    cmp     r2, #64
    bhs     .Lmemcpy_a16_loop64

.Lmemcpy_a16_lt64:
    cmp     r2, #32
    blo     .Lmemcpy_a16_lt32
    vld1.8  {q0-q1}, [r1, :128]!
    vst1.8  {q0-q1}, [r3, :128]!
    sub     r2, r2, #32

.Lmemcpy_a16_lt32:
    cmp     r2, #16
    blo     .Lmemcpy_a16_lt16
    vld1.8  {q0}, [r1, :128]!
    vst1.8  {q0}, [r3, :128]!
    sub     r2, r2, #16

.Lmemcpy_a16_lt16:
    cmp     r2, #8
    blo     .Lmemcpy_word_tail
    vld1.8  {d0}, [r1, :64]!
    vst1.8  {d0}, [r3, :64]!
    sub     r2, r2, #8
    b       .Lmemcpy_word_tail

    @ ---------------------------------------------------------------------
    @ Fast path 2: dst 16B-aligned, src 8B-aligned (src % 16 == 8).
    @ Prime 8B (:64) into d1 (upper half of q0), then 32B/iter 16B-aligned
    @ loads + vext.8 #8 + 16B-aligned stores.
    @ ---------------------------------------------------------------------
.Lmemcpy_src_off8:
    cmp     r2, #40
    blo     .Lmemcpy_word_tail
    vld1.8  {d1}, [r1, :64]!
    sub     r2, r2, #8
.Lmemcpy_off8_loop32:
    pld     [r1, #128]
    vld1.8  {q1-q2}, [r1, :128]!
    vext.8  q0, q0, q1, #8
    vext.8  q1, q1, q2, #8
    vst1.8  {q0-q1}, [r3, :128]!
    vmov    d1, d5
    sub     r2, r2, #32
    cmp     r2, #32
    bhs     .Lmemcpy_off8_loop32
    vst1.8  {d1}, [r3, :64]!
    b       .Lmemcpy_word_tail

    @ ---------------------------------------------------------------------
    @ Fast path 3: dst 16B-aligned, src % 16 == 4 (4B-aligned).
    @ Prime 12B (3x aligned ldr) into q0[4..15], then 32B/iter 16B-aligned
    @ loads + vext.8 #4 + 16B-aligned stores.
    @ ---------------------------------------------------------------------
.Lmemcpy_src_off4:
    cmp     r2, #44
    blo     .Lmemcpy_word_tail
    ldr     r12, [r1], #4
    vmov.32 d0[1], r12
    ldr     r12, [r1], #4
    vmov.32 d1[0], r12
    ldr     r12, [r1], #4
    vmov.32 d1[1], r12
    sub     r2, r2, #12
.Lmemcpy_off4_loop32:
    pld     [r1, #128]
    vld1.8  {q1-q2}, [r1, :128]!
    vext.8  q0, q0, q1, #4
    vext.8  q1, q1, q2, #4
    vst1.8  {q0-q1}, [r3, :128]!
    vmov    q0, q2
    sub     r2, r2, #32
    cmp     r2, #32
    bhs     .Lmemcpy_off4_loop32
    vmov.32 r12, d0[1]
    str     r12, [r3], #4
    vmov.32 r12, d1[0]
    str     r12, [r3], #4
    vmov.32 r12, d1[1]
    str     r12, [r3], #4
    b       .Lmemcpy_word_tail

    @ ---------------------------------------------------------------------
    @ Fast path 4: dst 16B-aligned, src % 16 == 12 (4B-aligned).
    @ Prime 4B (aligned ldr) into q0[12..15], then 32B/iter 16B-aligned
    @ loads + vext.8 #12 + 16B-aligned stores.
    @ ---------------------------------------------------------------------
.Lmemcpy_src_off12:
    cmp     r2, #36
    blo     .Lmemcpy_word_tail
    ldr     r12, [r1], #4
    vmov.32 d1[1], r12
    sub     r2, r2, #4
.Lmemcpy_off12_loop32:
    pld     [r1, #128]
    vld1.8  {q1-q2}, [r1, :128]!
    vext.8  q0, q0, q1, #12
    vext.8  q1, q1, q2, #12
    vst1.8  {q0-q1}, [r3, :128]!
    vmov    q0, q2
    sub     r2, r2, #32
    cmp     r2, #32
    bhs     .Lmemcpy_off12_loop32
    vmov.32 r12, d1[1]
    str     r12, [r3], #4
    b       .Lmemcpy_word_tail

    @ ---------------------------------------------------------------------
    @ Path 5: dst 16B-aligned, src not 4B-aligned ((src & 3) != 0).
    @ Aligned 4B ldmia + shift/or + aligned 4B stmia (16B/iter) so even
    @ Strongly-Ordered readbacks never issue an unaligned load.
    @ ---------------------------------------------------------------------
.Lmemcpy_src_unaligned_byte:
    cmp     r2, #20
    blo     .Lmemcpy_byte_loop

    push    {r4-r9}                 @ 24 bytes (8-byte stack alignment)
    and     r12, r1, #3             @ rem in {1, 2, 3}
    cmp     r12, #2
    blo     .Lmemcpy_rem1
    beq     .Lmemcpy_rem2

.Lmemcpy_rem3:
    @ rem == 3 -> k = 1 byte to next 4-byte boundary
    ldrb    r4, [r1], #1
    sub     r2, r2, #1
    mov     r8, #8
    mov     r9, #24
    b       .Lmemcpy_unalign_loop16

.Lmemcpy_rem2:
    @ rem == 2 -> k = 2 bytes to next 4-byte boundary
    ldrb    r4, [r1], #1
    ldrb    r5, [r1], #1
    orr     r4, r4, r5, lsl #8
    sub     r2, r2, #2
    mov     r8, #16
    mov     r9, #16
    b       .Lmemcpy_unalign_loop16

.Lmemcpy_rem1:
    @ rem == 1 -> k = 3 bytes to next 4-byte boundary
    ldrb    r4, [r1], #1
    ldrb    r5, [r1], #1
    ldrb    r6, [r1], #1
    orr     r4, r4, r5, lsl #8
    orr     r4, r4, r6, lsl #16
    sub     r2, r2, #3
    mov     r8, #24
    mov     r9, #8

.Lmemcpy_unalign_loop16:
    pld     [r1, #64]
    ldmia   r1!, {r5, r6, r7, r12}
    orr     r4, r4, r5, lsl r8
    lsr     r5, r5, r9
    orr     r5, r5, r6, lsl r8
    lsr     r6, r6, r9
    orr     r6, r6, r7, lsl r8
    lsr     r7, r7, r9
    orr     r7, r7, r12, lsl r8
    stmia   r3!, {r4, r5, r6, r7}
    lsr     r4, r12, r9
    sub     r2, r2, #16
    cmp     r2, #16
    bhs     .Lmemcpy_unalign_loop16

    lsr     r8, r8, #3              @ k = lshift / 8 in {1, 2, 3}
.Lmemcpy_flush_carry:
    strb    r4, [r3], #1
    lsr     r4, r4, #8
    subs    r8, r8, #1
    bne     .Lmemcpy_flush_carry

    pop     {r4-r9}
    b       .Lmemcpy_byte_tail

    @ ---------------------------------------------------------------------
    @ Aligned 4B word tail & 1B byte tail + small (< 32B) copy path.
    @ ---------------------------------------------------------------------
.Lmemcpy_word_tail:
    @ INVARIANT: (r1 & 3) == 0 and (r3 & 3) == 0.
    cmp     r2, #4
    blo     .Lmemcpy_byte_tail
.Lmemcpy_word_loop:
    ldr     r12, [r1], #4
    str     r12, [r3], #4
    sub     r2, r2, #4
    cmp     r2, #4
    bhs     .Lmemcpy_word_loop

.Lmemcpy_byte_tail:
    cmp     r2, #0
    bxeq    lr
.Lmemcpy_byte_loop:
    ldrb    r12, [r1], #1
    strb    r12, [r3], #1
    subs    r2, r2, #1
    bne     .Lmemcpy_byte_loop
    bx      lr

.Lmemcpy_int:
    @ 1 <= r2 <= 255: pure-integer path (zero VFP/NEON ops to avoid QNX 6.5
    @ lazy-VFP #UND traps on small/medium copies).
    cmp     r2, #4
    blo     .Lmemcpy_byte_loop
    eor     r12, r1, r3
    tst     r12, #3
    bne     .Lmemcpy_int_misaligned

    @ Align both src (r1) and dst (r3) to a 4-byte boundary.
    tst     r3, #3
    beq     .Lmemcpy_int_a4
.Lmemcpy_int_align4:
    ldrb    r12, [r1], #1
    strb    r12, [r3], #1
    subs    r2, r2, #1
    bxeq    lr
    tst     r3, #3
    bne     .Lmemcpy_int_align4

.Lmemcpy_int_a4:
    cmp     r2, #16
    blo     .Lmemcpy_word_tail
    push    {r4-r7}                 @ 16 bytes (8-byte stack alignment)
.Lmemcpy_int_loop16:
    ldmia   r1!, {r4, r5, r6, r7}
    stmia   r3!, {r4, r5, r6, r7}
    sub     r2, r2, #16
    cmp     r2, #16
    bhs     .Lmemcpy_int_loop16
    pop     {r4-r7}
    b       .Lmemcpy_word_tail

.Lmemcpy_int_misaligned:
    @ (src ^ dst) & 3 != 0, 4 <= r2 <= 255. Align dst (r3) to 4B, then reuse
    @ the pure-integer 16B/iter shift/or loop (.Lmemcpy_src_unaligned_byte).
    cmp     r2, #20
    blo     .Lmemcpy_byte_loop
    tst     r3, #3
    beq     .Lmemcpy_src_unaligned_byte
.Lmemcpy_int_mis_align4:
    ldrb    r12, [r1], #1
    strb    r12, [r3], #1
    sub     r2, r2, #1
    tst     r3, #3
    bne     .Lmemcpy_int_mis_align4
    b       .Lmemcpy_src_unaligned_byte
    .size memcpy, . - memcpy


/* =========================================================================
 * void *memset(void *dst, int c, size_t n)
 *   r0 = dst (preserved & returned)
 *   r1 = c (byte value in low 8 bits)
 *   r2 = n
 * ========================================================================= */
    .balign 16
    .global memset
    .type memset, %function
memset:
    cmp     r2, #0
    bxeq    lr
    mov     r3, r0                  @ r3 = working dst pointer
    and     r1, r1, #0xff

    cmp     r2, #512
    blo     .Lmemset_int

    @ Align dst (r3) up to a 16-byte boundary using byte stores.
    tst     r3, #15
    beq     .Lmemset_aligned16
.Lmemset_align_loop:
    strb    r1, [r3], #1
    subs    r2, r2, #1
    bxeq    lr
    tst     r3, #15
    bne     .Lmemset_align_loop

.Lmemset_aligned16:
    @ INVARIANT: (r3 & 15) == 0, r2 >= 1.
    cmp     r2, #16
    blo     .Lmemset_tail_aligned4

    vdup.8  q0, r1
    vmov    q1, q0

    cmp     r2, #64
    blo     .Lmemset_lt64
.Lmemset_loop64:
    vst1.8  {q0-q1}, [r3, :128]!
    vst1.8  {q0-q1}, [r3, :128]!
    sub     r2, r2, #64
    cmp     r2, #64
    bhs     .Lmemset_loop64

.Lmemset_lt64:
    cmp     r2, #32
    blo     .Lmemset_lt32
    vst1.8  {q0-q1}, [r3, :128]!
    sub     r2, r2, #32

.Lmemset_lt32:
    cmp     r2, #16
    blo     .Lmemset_lt16
    vst1.8  {q0}, [r3, :128]!
    sub     r2, r2, #16

.Lmemset_lt16:
    cmp     r2, #8
    blo     .Lmemset_tail_aligned4
    vst1.8  {d0}, [r3, :64]!
    sub     r2, r2, #8

.Lmemset_tail_aligned4:
    @ INVARIANT: (r3 & 3) == 0.
    cmp     r2, #4
    blo     .Lmemset_byte_tail
    orr     r12, r1, r1, lsl #8
    orr     r12, r12, r12, lsl #16
.Lmemset_word_loop:
    str     r12, [r3], #4
    sub     r2, r2, #4
    cmp     r2, #4
    bhs     .Lmemset_word_loop

.Lmemset_byte_tail:
    cmp     r2, #0
    bxeq    lr
.Lmemset_byte_loop:
    strb    r1, [r3], #1
    subs    r2, r2, #1
    bne     .Lmemset_byte_loop
    bx      lr

.Lmemset_int:
    @ 1 <= r2 <= 511: pure-integer path (zero VFP/NEON ops to avoid QNX 6.5
    @ lazy-VFP #UND traps on small/medium fills).
    cmp     r2, #4
    blo     .Lmemset_byte_loop
    tst     r3, #3
    beq     .Lmemset_int_a4
.Lmemset_int_align4:
    strb    r1, [r3], #1
    subs    r2, r2, #1
    bxeq    lr
    tst     r3, #3
    bne     .Lmemset_int_align4

.Lmemset_int_a4:
    orr     r12, r1, r1, lsl #8
    orr     r12, r12, r12, lsl #16
    cmp     r2, #16
    blo     .Lmemset_int_word_tail
    push    {r4, r5}                @ 8 bytes (8-byte stack alignment)
    mov     r1, r12
    mov     r4, r12
    mov     r5, r12
.Lmemset_int_loop16:
    stmia   r3!, {r1, r4, r5, r12}
    sub     r2, r2, #16
    cmp     r2, #16
    bhs     .Lmemset_int_loop16
    pop     {r4, r5}
    and     r1, r12, #0xff

.Lmemset_int_word_tail:
    cmp     r2, #4
    blo     .Lmemset_byte_tail
.Lmemset_int_word_loop:
    str     r12, [r3], #4
    sub     r2, r2, #4
    cmp     r2, #4
    bhs     .Lmemset_int_word_loop
    b       .Lmemset_byte_tail
    .size memset, . - memset


/* =========================================================================
 * void *memmove(void *dst, const void *src, size_t n)
 *   r0 = dst (preserved & returned)
 *   r1 = src
 *   r2 = n
 *
 * Forward-safe cases (dst < src or dst >= src + n) tail-call memcpy for full
 * NEON speed. Overlapping backward cases (0 < dst - src < n) copy from end
 * to start using strictly aligned NEON / word / byte accesses.
 * ========================================================================= */
    .balign 16
    .global memmove
    .type memmove, %function
memmove:
    cmp     r2, #0
    bxeq    lr
    cmp     r0, r1
    bxeq    lr
    sub     r3, r0, r1
    cmp     r3, r2
    bhs     .Lmemcpy_entry

    @ Overlapping backward copy: dst > src and (dst - src) < n.
    add     r3, r0, r2              @ r3 = dst_end
    add     r1, r1, r2              @ r1 = src_end

    cmp     r2, #256
    blo     .Lmemmove_back_int

    @ Align dst_end (r3) down to a 16-byte boundary using byte copies.
    @ Copies 0..15 bytes; since initial r2 >= 256, remaining r2 >= 241.
    tst     r3, #15
    beq     .Lmemmove_back_dst_aligned16
.Lmemmove_back_align_dst:
    ldrb    r12, [r1, #-1]!
    strb    r12, [r3, #-1]!
    sub     r2, r2, #1
    tst     r3, #15
    bne     .Lmemmove_back_align_dst

.Lmemmove_back_dst_aligned16:
    @ INVARIANT: (r3 & 15) == 0, r2 >= 17.
    tst     r1, #15
    bne     .Lmemmove_back_unaligned

    @ Fast path: both src_end (r1) and dst_end (r3) are 16-byte aligned.
    @ Load all 64B into q0-q3 before storing so even 16B overlap is safe.
    cmp     r2, #64
    blo     .Lmemmove_back_a16_lt64
.Lmemmove_back_a16_loop64:
    sub     r1, r1, #64
    sub     r3, r3, #64
    pld     [r1, #-64]
    vld1.8  {q0-q1}, [r1, :128]
    add     r12, r1, #32
    vld1.8  {q2-q3}, [r12, :128]
    add     r12, r3, #32
    vst1.8  {q2-q3}, [r12, :128]
    vst1.8  {q0-q1}, [r3, :128]
    sub     r2, r2, #64
    cmp     r2, #64
    bhs     .Lmemmove_back_a16_loop64

.Lmemmove_back_a16_lt64:
    cmp     r2, #32
    blo     .Lmemmove_back_a16_lt32
    sub     r1, r1, #32
    sub     r3, r3, #32
    vld1.8  {q0-q1}, [r1, :128]
    vst1.8  {q0-q1}, [r3, :128]
    sub     r2, r2, #32

.Lmemmove_back_a16_lt32:
    cmp     r2, #16
    blo     .Lmemmove_back_a16_lt16
    sub     r1, r1, #16
    sub     r3, r3, #16
    vld1.8  {q0}, [r1, :128]
    vst1.8  {q0}, [r3, :128]
    sub     r2, r2, #16

.Lmemmove_back_a16_lt16:
    cmp     r2, #8
    blo     .Lmemmove_back_word_tail
    sub     r1, r1, #8
    sub     r3, r3, #8
    vld1.8  {d0}, [r1, :64]
    vst1.8  {d0}, [r3, :64]
    sub     r2, r2, #8
    b       .Lmemmove_back_word_tail

.Lmemmove_back_unaligned:
    @ (r3 & 15) == 0, (r1 & 15) != 0. If 4B-aligned, use 16B ldmdb/stmdb.
    tst     r1, #3
    bne     .Lmemmove_back_byte_loop
    push    {r4-r7}                 @ 16 bytes (8-byte stack alignment)
.Lmemmove_back_word16_loop:
    ldmdb   r1!, {r4, r5, r6, r7}
    stmdb   r3!, {r4, r5, r6, r7}
    sub     r2, r2, #16
    cmp     r2, #16
    bhs     .Lmemmove_back_word16_loop
    pop     {r4-r7}

.Lmemmove_back_word_tail:
    @ INVARIANT: (r1 & 3) == 0 and (r3 & 3) == 0 (so dst - src >= 4).
    cmp     r2, #4
    blo     .Lmemmove_back_byte_tail
.Lmemmove_back_word_loop:
    ldr     r12, [r1, #-4]!
    str     r12, [r3, #-4]!
    sub     r2, r2, #4
    cmp     r2, #4
    bhs     .Lmemmove_back_word_loop

.Lmemmove_back_byte_tail:
    cmp     r2, #0
    bxeq    lr
.Lmemmove_back_byte_loop:
    ldrb    r12, [r1, #-1]!
    strb    r12, [r3, #-1]!
    subs    r2, r2, #1
    bne     .Lmemmove_back_byte_loop
    bx      lr

.Lmemmove_back_int:
    @ 1 <= r2 <= 255: pure-integer backward copy (zero VFP/NEON ops).
    cmp     r2, #4
    blo     .Lmemmove_back_byte_loop
    eor     r12, r1, r3
    tst     r12, #3
    bne     .Lmemmove_back_byte_loop
    tst     r3, #3
    beq     .Lmemmove_back_int_a4
.Lmemmove_back_int_align4:
    ldrb    r12, [r1, #-1]!
    strb    r12, [r3, #-1]!
    subs    r2, r2, #1
    bxeq    lr
    tst     r3, #3
    bne     .Lmemmove_back_int_align4
.Lmemmove_back_int_a4:
    cmp     r2, #16
    blo     .Lmemmove_back_word_tail
    push    {r4-r7}                 @ 16 bytes (8-byte stack alignment)
.Lmemmove_back_int_loop16:
    ldmdb   r1!, {r4, r5, r6, r7}
    stmdb   r3!, {r4, r5, r6, r7}
    sub     r2, r2, #16
    cmp     r2, #16
    bhs     .Lmemmove_back_int_loop16
    pop     {r4-r7}
    b       .Lmemmove_back_word_tail
    .size memmove, . - memmove

    .section .note.GNU-stack,"",%progbits
