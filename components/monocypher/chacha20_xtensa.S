/*
 * void espix_chacha20_rounds(uint32_t out[16], const uint32_t in[16]): the twenty rounds. Fifteen registers for sixteen
 * words: x0 and x8, which no step needs both of, take turns in one.
 */
#define X0  a0
#define X8  a0
#define X1  a3
#define X2  a4
#define X3  a5
#define X4  a6
#define X5  a7
#define X6  a8
#define X7  a9
#define X9  a10
#define X10 a11
#define X11 a12
#define X12 a13
#define X13 a14
#define X14 a15
#define X15 a2

#define AT_X0   0
#define AT_X8   4
#define AT_LEFT 8
#define AT_OUT  12
#define AT_RET  16

/* a += b, d = (d ^ a) <<< n, for four quarter rounds side by side; the shared register comes last, just after its load */
.macro step n, a0 a1 a2 a3, b0 b1 b2 b3, d0 d1 d2 d3
    add.n   \a1, \a1, \b1
    add.n   \a2, \a2, \b2
    add.n   \a3, \a3, \b3
    add.n   \a0, \a0, \b0
    ssai    32 - \n
    xor     \d1, \d1, \a1
    xor     \d2, \d2, \a2
    xor     \d3, \d3, \a3
    xor     \d0, \d0, \a0
    src     \d1, \d1, \d1
    src     \d2, \d2, \d2
    src     \d3, \d3, \d3
    src     \d0, \d0, \d0
.endm

.macro to_x8
    s32i.n  X0, a1, AT_X0
    l32i.n  X8, a1, AT_X8
.endm

.macro to_x0
    s32i.n  X8, a1, AT_X8
    l32i.n  X0, a1, AT_X0
.endm

    .text
    .globl  espix_chacha20_rounds
    .type   espix_chacha20_rounds, @function
    .align  4
espix_chacha20_rounds:
    entry   a1, 64
    s32i    a0, a1, AT_RET
    s32i    a2, a1, AT_OUT
    movi    a4, 5
    s32i    a4, a1, AT_LEFT
    l32i    a4, a3, 32
    s32i    a4, a1, AT_X8
    l32i    X0, a3, 0
    l32i    X2, a3, 8
    l32i    X3, a3, 12
    l32i    X4, a3, 16
    l32i    X5, a3, 20
    l32i    X6, a3, 24
    l32i    X7, a3, 28
    l32i    X9, a3, 36
    l32i    X10, a3, 40
    l32i    X11, a3, 44
    l32i    X12, a3, 48
    l32i    X13, a3, 52
    l32i    X14, a3, 56
    l32i    X15, a3, 60
    l32i    X1, a3, 4
    s32i.n  X0, a1, AT_X0
1:
    l32i.n  X0, a1, AT_X0
.rept 2
    step    16, X0 X1 X2 X3, X4 X5 X6 X7, X12 X13 X14 X15
    to_x8
    step    12, X8 X9 X10 X11, X12 X13 X14 X15, X4 X5 X6 X7
    to_x0
    step    8, X0 X1 X2 X3, X4 X5 X6 X7, X12 X13 X14 X15
    to_x8
    step    7, X8 X9 X10 X11, X12 X13 X14 X15, X4 X5 X6 X7
    to_x0
    step    16, X0 X1 X2 X3, X5 X6 X7 X4, X15 X12 X13 X14
    to_x8
    step    12, X8 X9 X10 X11, X13 X14 X15 X12, X7 X4 X5 X6
    to_x0
    step    8, X0 X1 X2 X3, X5 X6 X7 X4, X15 X12 X13 X14
    to_x8
    step    7, X8 X9 X10 X11, X13 X14 X15 X12, X7 X4 X5 X6
    to_x0
.endr
    s32i.n  X0, a1, AT_X0
    l32i.n  a0, a1, AT_LEFT
    addi.n  a0, a0, -1
    s32i.n  a0, a1, AT_LEFT
    bnez    a0, 1b
    l32i.n  a0, a1, AT_OUT
    s32i    X15, a0, 60
    l32i.n  X15, a1, AT_X0
    s32i    X15, a0, 0
    l32i.n  X15, a1, AT_X8
    s32i    X15, a0, 32
    s32i    X1, a0, 4
    s32i    X2, a0, 8
    s32i    X3, a0, 12
    s32i    X4, a0, 16
    s32i    X5, a0, 20
    s32i    X6, a0, 24
    s32i    X7, a0, 28
    s32i    X9, a0, 36
    s32i    X10, a0, 40
    s32i    X11, a0, 44
    s32i    X12, a0, 48
    s32i    X13, a0, 52
    s32i    X14, a0, 56
    l32i    a0, a1, AT_RET
    retw
    .size   espix_chacha20_rounds, . - espix_chacha20_rounds
