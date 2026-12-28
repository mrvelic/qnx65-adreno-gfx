/* Safe ARMv7 softfp setjmp/longjmp that uses only 104 bytes of the caller's
 * jmp_buf, fitting cleanly inside Android Bionic's 256-byte jmp_buf (unlike
 * QNX 6.5's 272-byte jmp_buf which would overflow Bionic stack frames). */

    .syntax unified
    .arch armv7-a
    .fpu vfpv3
    .arm
    .text

    .global shim_setjmp
    .type shim_setjmp, %function
shim_setjmp:
    stmia   r0!, {r4-r11}
    str     sp, [r0], #4
    str     lr, [r0], #4
    vstmia  r0!, {d8-d15}
    mov     r0, #0
    bx      lr
    .size shim_setjmp, .-shim_setjmp

    .global shim_longjmp
    .type shim_longjmp, %function
shim_longjmp:
    ldmia   r0!, {r4-r11}
    ldr     sp, [r0], #4
    ldr     lr, [r0], #4
    vldmia  r0!, {d8-d15}
    movs    r0, r1
    moveq   r0, #1
    bx      lr
    .size shim_longjmp, .-shim_longjmp

/* Linux ARM32 kuser helper replacements for QNX (patched over 0xffff0fa0/fc0
 * literal pool entries in Android libgcc __sync_* functions). */
    .global qnx_kuser_memory_barrier
    .type qnx_kuser_memory_barrier, %function
qnx_kuser_memory_barrier:
    dmb     sy
    bx      lr
    .size qnx_kuser_memory_barrier, .-qnx_kuser_memory_barrier

/* ABI: r0=oldval, r1=newval, r2=volatile int *ptr
 * Returns r0=0 & C=1 on success, r0=1 & C=0 on failure. Clobbers r3, ip. */
    .global qnx_kuser_cmpxchg
    .type qnx_kuser_cmpxchg, %function
qnx_kuser_cmpxchg:
    dmb     sy
1:  ldrex   r3, [r2]
    subs    r3, r3, r0
    strexeq r3, r1, [r2]
    teqeq   r3, #1
    beq     1b
    rsbs    r0, r3, #0
    movne   r0, #1
    dmb     sy
    bx      lr
    .size qnx_kuser_cmpxchg, .-qnx_kuser_cmpxchg
