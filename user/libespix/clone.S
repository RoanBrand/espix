/* clone(2)'s two callers that cannot be C: the child of each comes back on a stack of its own, or its parent's. */

/* vfork: no stack of its own, which the child, returning on its parent's stack, would overwrite. */
    .section .text.vfork, "ax"
    .global vfork
    .type   vfork, @function
vfork:
    li      a7, 220             /* ESPIX_SYS_CLONE */
    li      a0, 0x4111          /* CLONE_VM | CLONE_VFORK | SIGCHLD */
    li      a1, 0
    ecall
    bltz    a0, 1f
    ret
1:  tail    __espix_errno_ret
    .size   vfork, . - vfork

/* int __espix_clone(fn, stack, flags, arg, ptid, tls, ctid): the tid or -errno; the child runs fn(arg) on stack. */
    .section .text.__espix_clone, "ax"
    .global __espix_clone
    .type   __espix_clone, @function
__espix_clone:
    addi    a1, a1, -16
    sw      a0, 0(a1)
    sw      a3, 4(a1)
    mv      a0, a2
    mv      a2, a4
    mv      a3, a5
    mv      a4, a6
    li      a7, 220             /* ESPIX_SYS_CLONE */
    ecall
    beqz    a0, 1f
    ret
1:  lw      t0, 0(sp)
    lw      a0, 4(sp)
    li      ra, 0
    jalr    t0
    li      a7, 93              /* ESPIX_SYS_EXIT */
    ecall
    .size   __espix_clone, . - __espix_clone
