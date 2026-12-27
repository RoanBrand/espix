/* What a SA_SIGINFO handler gets as its third argument on the S31: Linux's for rv32, with musl's names. Changed registers are what the thread goes on with. */
#pragma once

#include <signal.h>
#include <stdint.h>

#if defined(__riscv)
#define REG_PC 0
#define REG_RA 1
#define REG_SP 2
#define REG_TP 4
#define REG_S0 8
#define REG_A0 10

typedef unsigned long __riscv_mc_gp_state[32];

typedef struct {
    __riscv_mc_gp_state __gregs;        /* pc, then x1-x31 */
    uint32_t            __fpregs[132];  /* f0-f31, fcsr, and the room of a wider FPU's */
} __attribute__((aligned(16))) mcontext_t;

typedef struct ucontext_t {
    unsigned long      uc_flags;
    struct ucontext_t *uc_link;
    stack_t            uc_stack;
    uint32_t           uc_sigmask[2];
    uint8_t            __room[120];
    mcontext_t         uc_mcontext;
} ucontext_t;
#endif
