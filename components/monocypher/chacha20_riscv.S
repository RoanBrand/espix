/* void espix_chacha20_rounds(uint32_t out[16], const uint32_t in[16]): the twenty rounds, with all sixteen words in registers. Needs Zbb. */
#define X0  a2
#define X1  a3
#define X2  a4
#define X3  a5
#define X4  a6
#define X5  a7
#define X6  t0
#define X7  t1
#define X8  t2
#define X9  t3
#define X10 t4
#define X11 t5
#define X12 s0
#define X13 s1
#define X14 s2
#define X15 s3

/* a += b, d = (d ^ a) <<< n, for four quarter rounds side by side */
.macro step a0 a1 a2 a3, b0 b1 b2 b3, d0 d1 d2 d3, n
    add  \a0, \a0, \b0
    add  \a1, \a1, \b1
    add  \a2, \a2, \b2
    add  \a3, \a3, \b3
    xor  \d0, \d0, \a0
    xor  \d1, \d1, \a1
    xor  \d2, \d2, \a2
    xor  \d3, \d3, \a3
    rori \d0, \d0, 32 - \n
    rori \d1, \d1, 32 - \n
    rori \d2, \d2, 32 - \n
    rori \d3, \d3, 32 - \n
.endm

    .text
    .globl  espix_chacha20_rounds
    .type   espix_chacha20_rounds, @function
    .align  4
espix_chacha20_rounds:
    addi    sp, sp, -16
    sw      s0, 0(sp)
    sw      s1, 4(sp)
    sw      s2, 8(sp)
    sw      s3, 12(sp)
    lw      X0, 0(a1)
    lw      X1, 4(a1)
    lw      X2, 8(a1)
    lw      X3, 12(a1)
    lw      X4, 16(a1)
    lw      X5, 20(a1)
    lw      X6, 24(a1)
    lw      X7, 28(a1)
    lw      X8, 32(a1)
    lw      X9, 36(a1)
    lw      X10, 40(a1)
    lw      X11, 44(a1)
    lw      X12, 48(a1)
    lw      X13, 52(a1)
    lw      X14, 56(a1)
    lw      X15, 60(a1)
    li      t6, 10
1:
    step    X0 X1 X2 X3, X4 X5 X6 X7, X12 X13 X14 X15, 16
    step    X8 X9 X10 X11, X12 X13 X14 X15, X4 X5 X6 X7, 12
    step    X0 X1 X2 X3, X4 X5 X6 X7, X12 X13 X14 X15, 8
    step    X8 X9 X10 X11, X12 X13 X14 X15, X4 X5 X6 X7, 7
    step    X0 X1 X2 X3, X5 X6 X7 X4, X15 X12 X13 X14, 16
    step    X10 X11 X8 X9, X15 X12 X13 X14, X5 X6 X7 X4, 12
    step    X0 X1 X2 X3, X5 X6 X7 X4, X15 X12 X13 X14, 8
    step    X10 X11 X8 X9, X15 X12 X13 X14, X5 X6 X7 X4, 7
    addi    t6, t6, -1
    bnez    t6, 1b
    sw      X0, 0(a0)
    sw      X1, 4(a0)
    sw      X2, 8(a0)
    sw      X3, 12(a0)
    sw      X4, 16(a0)
    sw      X5, 20(a0)
    sw      X6, 24(a0)
    sw      X7, 28(a0)
    sw      X8, 32(a0)
    sw      X9, 36(a0)
    sw      X10, 40(a0)
    sw      X11, 44(a0)
    sw      X12, 48(a0)
    sw      X13, 52(a0)
    sw      X14, 56(a0)
    sw      X15, 60(a0)
    lw      s0, 0(sp)
    lw      s1, 4(sp)
    lw      s2, 8(sp)
    lw      s3, 12(sp)
    addi    sp, sp, 16
    ret
    .size   espix_chacha20_rounds, . - espix_chacha20_rounds
