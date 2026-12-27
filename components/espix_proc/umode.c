/*
 * U-mode apps on the S31 (M1): the boot hook, the trap hooks the patched IDF
 * vectors call (tools/patch-umode.py), the first syscalls, and exec.
 * docs/USER-MODE.md has the design.
 */
#include "sdkconfig.h"

#if CONFIG_ESPIX_UMODE

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_attr.h"
#include "esp_cache.h"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_ipc_isr.h"
#include "esp_random.h"
#include "esp_private/startup_internal.h"
#include "esp_rom_crc.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hal/assist_debug_ll.h"
#include "riscv/csr.h"
#include "riscv/encoding.h"
#include "riscv/rvruntime-frames.h"
#include "soc/bus_monitor_reg.h"
#include "soc/cpu_apm_reg.h"

#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_shell.h"
#include "espix_umode.h"

#define TAG "umode"

#define PG          4096u
#define UVA_MIN     0x00010000u
#define UVA_MAX     0x70000000u
#define USTACK_TOP  ESPIX_UM_STACK_TOP
#define USTACK_MAX  ESPIX_UM_STACK_MAX
#define ARGS_MAX    (64u * 1024u)
#define UM_KICK_PC  0x00000ffcu                 /* below the image, never mapped; ESPIX_UM_SIGRET_PC is too */

/* Each core's current U-mode thread and its kernel tp; the patched vectors read them on entry from U. */
espix_um_thread_t *espix_um_cur[portNUM_PROCESSORS];
uint32_t espix_um_ktp[portNUM_PROCESSORS];
/* The satp each core last returned to U with, for espix_um_asid_shoot(). */
static uint32_t s_cur_satp[portNUM_PROCESSORS];

static uint32_t s_boot_mscratch[portNUM_PROCESSORS];


/* ASIDs: one per live process; a freed one is flushed on each core before its next use there. */
#define ASIDS 512
static uint32_t    s_asid_used[ASIDS / 32] = { 1 };
static uint32_t    s_asid_stale[portNUM_PROCESSORS][ASIDS / 32];
static portMUX_TYPE s_asid_lock = portMUX_INITIALIZER_UNLOCKED;

/* The images' shared text (load_segments), and vfork's handshake. */
static SemaphoreHandle_t s_texts_lock;
static SemaphoreHandle_t s_vfork_lock;

static uint32_t asid_alloc(void)
{
    uint32_t asid = 0;
    taskENTER_CRITICAL(&s_asid_lock);
    for (uint32_t i = 1; i < ASIDS; i++) {
        if (!(s_asid_used[i / 32] & (1u << (i % 32)))) {
            s_asid_used[i / 32] |= 1u << (i % 32);
            asid = i;
            break;
        }
    }
    taskEXIT_CRITICAL(&s_asid_lock);
    return asid;
}

static void asid_free(uint32_t asid)
{
    taskENTER_CRITICAL(&s_asid_lock);
    s_asid_used[asid / 32] &= ~(1u << (asid % 32));
    for (int c = 0; c < portNUM_PROCESSORS; c++) {
        __atomic_fetch_or(&s_asid_stale[c][asid / 32], 1u << (asid % 32), __ATOMIC_SEQ_CST);
    }
    taskEXIT_CRITICAL(&s_asid_lock);
}

uint32_t espix_um_asid_alloc(void)
{
    return asid_alloc();
}

void espix_um_asid_free(uint32_t asid)
{
    asid_free(asid);
}

void espix_um_enter(uint32_t pc, uint32_t usp, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t utp);
void espix_um_return(void *frame);
void espix_um_return_to(RvExcFrame *frame, espix_um_thread_t *t);
void espix_um_fpu_irq_save(void);
void espix_um_resume(RvExcFrame *u, uint32_t ms, espix_um_thread_t *t) __attribute__((noreturn));

extern StaticTask_t *port_uxCoprocOwner[portNUM_PROCESSORS][SOC_CPU_COPROC_NUM];
RvCoprocSaveArea *pxPortUpdateCoprocOwner(int coreid, int coproc, StaticTask_t *owner);

/* Each core's lockup monitor at boot: its last two traps, the second taken inside the first's handler on a lockup. */
static uint32_t s_lockup[portNUM_PROCESSORS][2][4];

/* mscratch says which side of the boundary a trap came from, so it must start at 0. */
ESP_SYSTEM_INIT_FN(espix_um_core_init, SECONDARY, ESP_SYSTEM_INIT_ALL_CORES, 100)
{
    const uint32_t core = esp_cpu_get_core_id();
    for (int i = 0; i < 2; i++) {
        s_lockup[core][i][0] = assist_debug_ll_lockup_get_cause(core, i);
        s_lockup[core][i][1] = assist_debug_ll_lockup_get_tval(core, i);
        s_lockup[core][i][2] = assist_debug_ll_lockup_get_iaddr(core, i);
        s_lockup[core][i][3] = assist_debug_ll_lockup_get_priv(core, i);
    }
    assist_debug_ll_lockup_monitor_enable(core, true);
    s_boot_mscratch[core] = RV_SWAP_CSR(mscratch, 0);
    RV_WRITE_CSR(mcounteren, 0x7);
    RV_WRITE_CSR(scounteren, 0x7);
    return ESP_OK;
}

void espix_um_init(void)
{
    const esp_reset_reason_t why = esp_reset_reason();
    if (why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT || why == ESP_RST_WDT) {
        for (int c = 0; c < portNUM_PROCESSORS; c++) {
            for (int i = 0; i < 2; i++) {
                espix_klog(ESPIX_KLOG_WARN, TAG, "core %d's trap %d before the reset: cause 0x%x, tval 0x%08x at 0x%08x, priv %u",
                           c, i, (unsigned)s_lockup[c][i][0], (unsigned)s_lockup[c][i][1],
                           (unsigned)s_lockup[c][i][2], (unsigned)s_lockup[c][i][3]);
            }
        }
    }
    espix_um_frames_init();
    espix_um_dl_init();
    s_texts_lock = xSemaphoreCreateMutex();
    s_vfork_lock = xSemaphoreCreateMutex();
    /* cpu_apm region 0 (flash and PSRAM) is TEE-only, and U-mode is REE: the page tables isolate instead. */
    REG_SET_BIT(CPU_APM_REGION0_ATTR_REG, 0x0777);
    espix_klog(ESPIX_KLOG_INFO, TAG, "user mode on; mscratch at boot 0x%08x 0x%08x",
               (unsigned)s_boot_mscratch[0], (unsigned)s_boot_mscratch[portNUM_PROCESSORS - 1]);
}


IRAM_ATTR void espix_um_fpu_save(void *area)
{
    uint32_t fcsr;
    asm volatile (
        "fsw f0, 0(%0)\n"
        "fsw f1, 4(%0)\n"
        "fsw f2, 8(%0)\n"
        "fsw f3, 12(%0)\n"
        "fsw f4, 16(%0)\n"
        "fsw f5, 20(%0)\n"
        "fsw f6, 24(%0)\n"
        "fsw f7, 28(%0)\n"
        "fsw f8, 32(%0)\n"
        "fsw f9, 36(%0)\n"
        "fsw f10, 40(%0)\n"
        "fsw f11, 44(%0)\n"
        "fsw f12, 48(%0)\n"
        "fsw f13, 52(%0)\n"
        "fsw f14, 56(%0)\n"
        "fsw f15, 60(%0)\n"
        "fsw f16, 64(%0)\n"
        "fsw f17, 68(%0)\n"
        "fsw f18, 72(%0)\n"
        "fsw f19, 76(%0)\n"
        "fsw f20, 80(%0)\n"
        "fsw f21, 84(%0)\n"
        "fsw f22, 88(%0)\n"
        "fsw f23, 92(%0)\n"
        "fsw f24, 96(%0)\n"
        "fsw f25, 100(%0)\n"
        "fsw f26, 104(%0)\n"
        "fsw f27, 108(%0)\n"
        "fsw f28, 112(%0)\n"
        "fsw f29, 116(%0)\n"
        "fsw f30, 120(%0)\n"
        "fsw f31, 124(%0)\n"
        : : "r"(area) : "memory");
    asm volatile ("csrr %0, fcsr" : "=r"(fcsr));
    ((uint32_t *)area)[32] = fcsr;
}

IRAM_ATTR void espix_um_fpu_restore(const void *area)
{
    asm volatile (
        "flw f0, 0(%0)\n"
        "flw f1, 4(%0)\n"
        "flw f2, 8(%0)\n"
        "flw f3, 12(%0)\n"
        "flw f4, 16(%0)\n"
        "flw f5, 20(%0)\n"
        "flw f6, 24(%0)\n"
        "flw f7, 28(%0)\n"
        "flw f8, 32(%0)\n"
        "flw f9, 36(%0)\n"
        "flw f10, 40(%0)\n"
        "flw f11, 44(%0)\n"
        "flw f12, 48(%0)\n"
        "flw f13, 52(%0)\n"
        "flw f14, 56(%0)\n"
        "flw f15, 60(%0)\n"
        "flw f16, 64(%0)\n"
        "flw f17, 68(%0)\n"
        "flw f18, 72(%0)\n"
        "flw f19, 76(%0)\n"
        "flw f20, 80(%0)\n"
        "flw f21, 84(%0)\n"
        "flw f22, 88(%0)\n"
        "flw f23, 92(%0)\n"
        "flw f24, 96(%0)\n"
        "flw f25, 100(%0)\n"
        "flw f26, 104(%0)\n"
        "flw f27, 108(%0)\n"
        "flw f28, 112(%0)\n"
        "flw f29, 116(%0)\n"
        "flw f30, 120(%0)\n"
        "flw f31, 124(%0)\n"
        : : "r"(area) : "memory");
    asm volatile ("csrw fcsr, %0" :: "r"(((const uint32_t *)area)[32]));
}

/* mstatus.FS: 0 off, 1 initial, 2 clean, 3 dirty. The thread's FP state is part
 * of its context, saved on the trap into the kernel and restored on the way
 * back, as Linux does: a thread that never runs FP code costs nothing. */
#define FS_MASK 0x6000u

static inline uint32_t fs_get(void)
{
    return RV_READ_CSR(mstatus) & FS_MASK;
}

static inline void fs_set(uint32_t v)
{
    RV_WRITE_CSR(mstatus, (RV_READ_CSR(mstatus) & ~FS_MASK) | ((v) << 13));
}

/* The thread's FP state into this core's FPU, after the registers of a kernel task IDF holds there lazily. */
static IRAM_ATTR void um_fpu_load(uint32_t core, const espix_um_thread_t *t)
{
    fs_set(3);
    /* Rarely anyone's: IDF's call is not in IRAM, so the table is read first. */
    if (__atomic_load_n(&port_uxCoprocOwner[core][FPU_COPROC_IDX], __ATOMIC_RELAXED) != NULL) {
        RvCoprocSaveArea *const former = pxPortUpdateCoprocOwner((int)core, FPU_COPROC_IDX, NULL);
        if (former != NULL && former != (void *)-1) {
            espix_um_fpu_save(former->sa_coprocs[FPU_COPROC_IDX]);
        }
    }
    espix_um_fpu_restore(t->fpu);
}

/* An interrupt from U-mode (the patched vector): a written FP state into the thread before any other task runs. */
IRAM_ATTR void espix_um_fpu_irq_save(void)
{
    if (fs_get() == FS_MASK) {
        espix_um_fpu_save(espix_um_cur[esp_cpu_get_core_id()]->fpu);
    }
}

/* The stack guard's two bound checks in one read-modify-write; the HAL takes one each. */
static inline void sp_mon(uint32_t core, bool on)
{
    const uint32_t reg  = BUS_MONITOR_CORE_0_MONTR_ENA_REG +
                          core * (BUS_MONITOR_CORE_1_MONTR_ENA_REG - BUS_MONITOR_CORE_0_MONTR_ENA_REG);
    const uint32_t bits = BUS_MONITOR_CORE_0_SP_SPILL_MIN_ENA | BUS_MONITOR_CORE_0_SP_SPILL_MAX_ENA;
    if (on) {
        REG_SET_BIT(reg, bits);
    } else {
        REG_CLR_BIT(reg, bits);
    }
}

/* On every return to U-mode: the thread's table, the kernel tp for the next entry, no stack guard. */
IRAM_ATTR void espix_um_return(void *frame)
{
    espix_um_return_to(frame, pvTaskGetThreadLocalStoragePointer(NULL, ESPIX_TLS_UM_IDX));
}

IRAM_ATTR void espix_um_return_to(RvExcFrame *frame, espix_um_thread_t *t)
{
    /* A signal, a stop or a kill: the return lands on an unmapped pc instead, and the trap acts on it as
     * task code (espix_um_sig_deliver). The first entry has no frame; its next return will see it. */
    if (frame != NULL && !t->diverted) {
        const espix_proc_slot_t *const s = t->slot;
        if (s->stop_requested || t->proc->exiting || s->sig_stop_req ||
            ((s->sig_pending | t->sig_pending) & ~t->sig_blocked) != 0) {
            t->diverted = true;
            t->sig_pc   = frame->mepc;
            frame->mepc = UM_KICK_PC;
        } else {
            t->sys_intr = false;
            if (t->suspended) {
                t->suspended   = false;
                t->sig_blocked = t->sig_saved;
            }
        }
    }
    const uint32_t core = esp_cpu_get_core_id();
    espix_um_cur[core] = t;
    espix_um_ktp[core] = t->ktp;
    /* Published before the stale check, which espix_um_asid_shoot() does the other way round. */
    __atomic_store_n(&s_cur_satp[core], t->satp, __ATOMIC_SEQ_CST);
    RV_WRITE_CSR(satp, t->satp);
    const uint32_t asid = (t->satp & SATP32_ASID) >> 22;
    const uint32_t bit  = 1u << (asid % 32);
    if (__atomic_load_n(&s_asid_stale[core][asid / 32], __ATOMIC_SEQ_CST) & bit) {
        __atomic_fetch_and(&s_asid_stale[core][asid / 32], ~bit, __ATOMIC_SEQ_CST);
        asm volatile ("sfence.vma zero, %0" :: "r"(asid) : "memory");
    }
    if (t->fpu_used) {
        um_fpu_load(core, t);
        fs_set(2);              /* clean: saved again only once the thread writes them */
    } else {
        fs_set(0);              /* off: its first FP instruction traps, once */
    }
    sp_mon(core, false);
}

static IRAM_ATTR void asid_flush_here(void *arg)
{
    asm volatile ("sfence.vma zero, %0" :: "r"((uint32_t)arg) : "memory");
}

void espix_um_asid_shoot(uint32_t asid)
{
    /* Every core, this one too, flushes before it next runs the process: the caller may have moved since it changed the table. */
    for (uint32_t c = 0; c < portNUM_PROCESSORS; c++) {
        __atomic_fetch_or(&s_asid_stale[c][asid / 32], 1u << (asid % 32), __ATOMIC_SEQ_CST);
    }
    /* One running it now, or about to without having seen the bit, does so at once. Where this is, the kernel runs. */
    for (uint32_t c = 0; c < portNUM_PROCESSORS; c++) {
        if (c != esp_cpu_get_core_id() &&
            ((__atomic_load_n(&s_cur_satp[c], __ATOMIC_SEQ_CST) & SATP32_ASID) >> 22) == asid) {
            esp_ipc_isr_call_blocking(asid_flush_here, (void *)asid);
        }
    }
}

/* A yield request, not an IPC call: only an ordinary interrupt's exit runs espix_um_return(). */
void espix_um_sig_nudge(uint32_t satp)
{
    for (uint32_t c = 0; c < portNUM_PROCESSORS; c++) {
        if (c != esp_cpu_get_core_id() && __atomic_load_n(&s_cur_satp[c], __ATOMIC_SEQ_CST) == satp) {
            vPortYieldOtherCore((BaseType_t)c);
        }
    }
}

/* The most kernel stack any U-mode task has used, to size CONFIG_ESPIX_UM_KSTACK from. */
static uint32_t s_kstack_most;

static void kstack_note(void)
{
    /* Looked at twice: FPU registers parked at the stack's end during one look are not counted by the next. */
    const uint32_t used = CONFIG_ESPIX_UM_KSTACK - MAX(uxTaskGetStackHighWaterMark(NULL), uxTaskGetStackHighWaterMark(NULL));
    if (used > s_kstack_most) {
        s_kstack_most = used;
        espix_klog(ESPIX_KLOG_INFO, TAG, "kernel stack: %u of %u bytes, the most yet",
                   (unsigned)used, (unsigned)CONFIG_ESPIX_UM_KSTACK);
    }
}

/* Every thread of the process is to end, with status (and the signal behind it) unless another already set one. */
static void stop_all(espix_um_thread_t *t, int status, int sig, bool exec)
{
    espix_um_proc_t *const p = t->proc;
    xSemaphoreTake(p->lock, portMAX_DELAY);
    const bool first = !p->exiting;
    if (first) {
        p->exiting     = true;
        p->exit_status = status;
        p->exit_sig    = (uint8_t)sig;
        p->exec        = exec;
    }
    const bool others = p->threads > 1;
    xSemaphoreGive(p->lock);
    if (first && others) {
        espix_proc_stop_tasks(t->slot);
    }
}

#define THREADS_GONE_MS 2000

static int threads_left(espix_um_proc_t *p)
{
    xSemaphoreTake(p->lock, portMAX_DELAY);
    const int left = p->threads - 1;
    xSemaphoreGive(p->lock);
    return left;
}

/* The main thread, the others gone: the process ends, or an exec has it load its new image (proc_task()). */
static void __attribute__((noreturn)) main_exit(espix_um_thread_t *t)
{
    kstack_note();
    espix_um_futex_robust(t);
    if (t->proc->exec) {
        espix_longjmp(*t->slot->exit_jmp, ESPIX_PROC_EXEC_JUMP);
    }
    t->slot->term_sig = t->proc->exit_sig;
    espix_proc_exit(t->proc->exit_status);
    __builtin_unreachable();
}

static void __attribute__((noreturn)) exit_group(espix_um_thread_t *t, int status, int sig, bool exec);

void espix_um_exit_group(espix_um_thread_t *t, int status)
{
    exit_group(t, status, 0, false);
}

void espix_um_exit_sig(espix_um_thread_t *t, int sig)
{
    exit_group(t, 128 + sig, sig, false);
}

static void exit_group(espix_um_thread_t *t, int status, int sig, bool exec)
{
    stop_all(t, status, sig, exec);
    if (t->exit_jmp != NULL) {
        espix_um_thread_exit(t, status);
    }
    /*
     * The main thread: the others leave at their next return to U, or when
     * their blocking call sees the stop. One that does not is deleted with the
     * process's other threads.
     */
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(THREADS_GONE_MS);
    int left;
    while ((left = threads_left(t->proc)) > 0) {
        const int32_t wait = (int32_t)(deadline - xTaskGetTickCount());
        if (wait <= 0) {
            espix_klog(ESPIX_KLOG_WARN, TAG, "pid %d: %d threads did not end; deleting them",
                       (int)t->slot->info.pid, left);
            break;
        }
        (void)ulTaskNotifyTakeIndexed(ESPIX_NOTIFY_SIG_IDX, pdTRUE, (TickType_t)wait);
    }
    main_exit(t);
}

void espix_um_thread_exit(espix_um_thread_t *t, int status)
{
    espix_um_as_t *const as = t->proc->as;
    espix_um_futex_robust(t);
    if (t->clear_tid != 0) {
        const uint32_t zero = 0;
        if (espix_um_copyout(as, t->clear_tid, &zero, sizeof(zero)) == 0) {
            (void)espix_um_futex_wake(t->proc, t->clear_tid, 0, INT32_MAX, 0, 0);
        }
    }
    if (t->exit_jmp != NULL) {
        kstack_note();
        espix_longjmp(*t->exit_jmp, 1);
    }
    /* The main thread: as on Linux, the process lives until its last thread ends, and then exits with its status.
     * Its signals go to the threads left; one that ends the process stops this wait too. */
    espix_proc_slot_t *const slot = t->slot;
    t->gone = true;
    for (;;) {
        (void)espix_sigcheck_mask();
        if (slot->stop_requested || t->proc->exiting) {
            espix_um_exit_sig(t, SIGKILL);
        }
        if (threads_left(t->proc) == 0) {
            espix_um_exit_group(t, status);
        }
        (void)ulTaskNotifyTakeIndexed(ESPIX_NOTIFY_SIG_IDX, pdTRUE, portMAX_DELAY);
    }
}

/* Where a new thread enters U, from its creator's registers at the clone. */
typedef struct espix_um_start {
    RvExcFrame frame;
    uint32_t   ptid, ctid;      /* words its tid is written to first, or 0 */
    espix_pid_t *tid;           /* its creator's, which the thread may outrun */
} um_start_t;

/* Into U with f's registers: the frame at the kernel stack top for later traps, two scratch words above it. */
static void __attribute__((noreturn, noinline)) enter_at(espix_um_thread_t *t, const RvExcFrame *f, void *start)
{
    uint32_t area[RV_STK_FRMSZ / 4 + 8] __attribute__((aligned(16)));
    memcpy(area, f, sizeof(*f));
    free(start);
    asm volatile ("mv %0, tp" : "=r"(t->ktp));
    espix_um_resume((RvExcFrame *)area, (uint32_t)area + RV_STK_FRMSZ, t);
}

/* A thread's kernel side: the task enters U where its creator's clone returns, and ends here when it leaves. */
static void thread_main(void *arg)
{
    espix_um_thread_t *const t = arg;
    espix_um_proc_t *const p = t->proc;
    jmp_buf jb;

    t->task     = xTaskGetCurrentTaskHandle();
    t->exit_jmp = &jb;
    vTaskSetThreadLocalStoragePointer(NULL, ESPIX_TLS_UM_IDX, t);
    if (espix_setjmp(jb) == 0) {
        um_start_t *const st = t->start;
        t->start = NULL;
        enter_at(t, &st->frame, st);
    }
    /* Under the lock a tkill holds while it uses t. */
    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    vTaskSetThreadLocalStoragePointer(NULL, ESPIX_TLS_UM_IDX, NULL);
    espix_sig_forget_locked(t->slot, t);
    xSemaphoreGive(g_espix_proc_lock);

    xSemaphoreTake(p->lock, portMAX_DELAY);
    p->threads--;
    xSemaphoreGive(p->lock);
    const TaskHandle_t main_task = t->slot->info.task;
    if (main_task != NULL) {
        xTaskNotifyGiveIndexed(main_task, ESPIX_NOTIFY_SIG_IDX);
    }
    free(t);
}

/* Its tid, before it runs: a join never sees the word before it is set, nor after the thread has zeroed it. */
static void thread_named(void *arg, espix_pid_t tid)
{
    espix_um_thread_t *const t = arg;
    const uint32_t v = (uint32_t)tid;
    t->tid = *t->start->tid = tid;
    if (t->start->ptid != 0) {
        (void)espix_um_copyout(t->proc->as, t->start->ptid, &v, sizeof(v));
    }
    if (t->start->ctid != 0) {
        (void)espix_um_copyout(t->proc->as, t->start->ctid, &v, sizeof(v));
    }
}

int32_t espix_um_thread_create(espix_um_thread_t *self, const RvExcFrame *f, uint32_t stack, const uint32_t *tls,
                               uint32_t ptid, uint32_t ctid, uint32_t clear)
{
    espix_um_proc_t *const p = self->proc;
    espix_um_thread_t *const t = heap_caps_calloc(1, sizeof(*t), MALLOC_CAP_INTERNAL);
    um_start_t *const st = malloc(sizeof(*st));
    if (t == NULL || st == NULL) {
        free(t);
        free(st);
        return -ENOMEM;
    }
    espix_pid_t tid = 0;
    *st = (um_start_t){ .frame = *f, .ptid = ptid, .ctid = ctid, .tid = &tid };
    st->frame.a0 = 0;
    st->frame.sp = (stack != 0) ? stack : f->sp;
    st->frame.tp = (tls != NULL) ? *tls : f->tp;
    *t = (espix_um_thread_t){ .satp = self->satp, .proc = p, .slot = self->slot, .clear_tid = clear, .start = st,
                              .sig_blocked = self->sig_blocked, .fpu_used = self->fpu_used };
    memcpy(t->fpu, self->fpu, sizeof(t->fpu));

    xSemaphoreTake(p->lock, portMAX_DELAY);
    const bool exiting = p->exiting;
    if (!exiting) {
        p->threads++;
    }
    xSemaphoreGive(p->lock);
    if (exiting) {
        free(t);
        free(st);
        return -EAGAIN;
    }

    const espix_kthread_t k = {
        .name = self->slot->info.name, .fn = thread_main, .arg = t, .stack = CONFIG_ESPIX_UM_KSTACK,
        .priority = CONFIG_ESPIX_PROC_PRIORITY, .core = tskNO_AFFINITY,
    };
    if (espix_proc_thread_start(self->slot, &k, NULL, thread_named) != ESP_OK) {
        xSemaphoreTake(p->lock, portMAX_DELAY);
        p->threads--;
        xSemaphoreGive(p->lock);
        free(t);
        free(st);
        return -EAGAIN;
    }
    return (int32_t)tid;
}

static int fault_signal(uint32_t code)
{
    switch (code) {
    case 2:  return SIGILL;
    case 3:  return SIGTRAP;
    case 0: case 4: case 6: return SIGBUS;
    default: return SIGSEGV;
    }
}

/* To the app's handler for the fault's signal, or the end of the process. */
static void fault(espix_um_thread_t *t, RvExcFrame *f, uint32_t code, uint32_t need)
{
    espix_proc_slot_t *const slot = t->slot;
    const int sig = fault_signal(code);
    if (espix_um_sig_fault(t, f, sig)) {
        return;
    }
    /*
     * A page the region should have mapped but the frame pool could not fill
     * is not a bad address: the process ran out of memory, and saying so is the
     * difference between a bug report and a hunt.
     */
    const bool oom = (need != 0) && espix_um_va_reserved(t->proc->as, f->mtval, need);
    const char *what = oom ? "Out of memory"
                     : (sig == SIGILL) ? "Illegal instruction" : (sig == SIGBUS) ? "Bus error"
                     : (sig == SIGTRAP) ? "Trace/breakpoint trap" : "Segmentation fault";

    espix_klog(ESPIX_KLOG_WARN, TAG, "pid %d: %s at pc 0x%08x, address 0x%08x (mcause %u)",
               (int)slot->info.pid, what, (unsigned)f->mepc, (unsigned)f->mtval, (unsigned)code);
    /*
     * The registers the trap saved, and where the pc and ra are: without them a
     * crash is a bare address, and with them the host can say which function
     * called which (addr2line on the unstripped library or app).
     */
    espix_klog(ESPIX_KLOG_WARN, TAG, "pid %d: ra 0x%08x sp 0x%08x fp 0x%08x a0 0x%08x a1 0x%08x",
               (int)slot->info.pid, (unsigned)f->ra, (unsigned)f->sp, (unsigned)f->s0,
               (unsigned)f->a0, (unsigned)f->a1);
    espix_eprintf(slot->info.session, "%s: %s (pc 0x%08x, address 0x%08x)\n",
                  slot->info.name, what, (unsigned)f->mepc, (unsigned)f->mtval);
    espix_eprintf(slot->info.session, "%s: ra 0x%08x sp 0x%08x fp 0x%08x\n",
                  slot->info.name, (unsigned)f->ra, (unsigned)f->sp, (unsigned)f->s0);
    char     lib[ESPIX_SYS_PATH_MAX];
    uint32_t libbase;
    if (espix_um_lib_at(f->mepc, lib, sizeof(lib), &libbase)) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "pid %d: pc in %s +0x%x (base 0x%08x)",
                   (int)slot->info.pid, lib, (unsigned)(f->mepc - libbase), (unsigned)libbase);
        espix_eprintf(slot->info.session, "%s: pc in %s +0x%x\n", slot->info.name, lib,
                      (unsigned)(f->mepc - libbase));
    }
    if (espix_um_lib_at(f->ra, lib, sizeof(lib), &libbase)) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "pid %d: ra in %s +0x%x (base 0x%08x)",
                   (int)slot->info.pid, lib, (unsigned)(f->ra - libbase), (unsigned)libbase);
        espix_eprintf(slot->info.session, "%s: ra in %s +0x%x\n", slot->info.name, lib,
                      (unsigned)(f->ra - libbase));
    }
    espix_um_exit_sig(t, oom ? SIGKILL : sig);
}

#if CONFIG_ESPIX_UM_AMO_TRAP
static bool amo_emulate(espix_um_thread_t *t, RvExcFrame *u);
#endif

/*
 * An exception from U-mode, as task code: with interrupts on, once the FPU is saved, it may block, sleep or end the process.
 * espix_um_trap (umode_entry.S) left the exception at once, with the user's registers at u and the stack below them.
 */
IRAM_ATTR void espix_um_kentry(RvExcFrame *u, uint32_t cause, espix_um_thread_t *t)
{
    const uint32_t code = cause & 0xfff;
    const uint32_t need = (code == 12) ? PTE_X : (code == 13) ? PTE_R : (code == 15) ? PTE_W : 0;

    /* The thread's FP state out of the FPU before any other task can run: interrupts are off until then. */
    const uint32_t fs = fs_get();
    if (fs != 0) {
        if (fs == FS_MASK) {
            espix_um_fpu_save(t->fpu);
        }
        fs_set(0);
    }
    sp_mon(esp_cpu_get_core_id(), true);
    /* From here on it may be switched out, and go on on the other core. */
    RV_SET_CSR(mstatus, MSTATUS_MIE);

    if (code == 12 && u->mepc == UM_KICK_PC && t->diverted) {
        t->diverted = false;
        u->mepc     = t->sig_pc;
        espix_um_sig_deliver(t, u);
    } else if ((code == 12 && u->mepc == ESPIX_UM_SIGRET_PC) || (code == 8 && u->a7 == ESPIX_SYS_RT_SIGRETURN)) {
        espix_um_sig_return(t, u);
    } else if (code == 8) {
        t->sys_nr = u->a7;
        t->sys_a0 = u->a0;
        u->mepc += 4;
        u->a0 = (uint32_t)espix_um_syscall(t, u);
        t->sys_intr = (int32_t)u->a0 == -EINTR;
#if CONFIG_ESPIX_UM_AMO_TRAP
    } else if (code == 2 && amo_emulate(t, u)) {
#endif
    } else if (code == 2 && fs == 0 && !t->fpu_used) {
        /* Its first FP instruction, with zeros; one illegal for another reason traps again with FS on, and faults. */
        t->fpu_used = true;
    } else if (need == 0 || !espix_um_fault(t->proc->as, u->mtval, need)) {
        fault(t, u, code, need);
    }
    espix_um_resume(u, (uint32_t)u + RV_STK_FRMSZ, t);
}

typedef struct {
    uint32_t sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size, sh_link, sh_info, sh_addralign, sh_entsize;
} um_shdr_t;

#define ET_EXEC_       2
#define ET_DYN_        3
#define EM_RISCV_      243
#define DT_FLAGS_1_    0x6ffffffb
#define DF_1_PIE_      0x08000000u
#define SHT_PROGBITS_  1
#define SHF_CODE_      0x6      /* SHF_ALLOC | SHF_EXECINSTR */

/* An AMO .w, the funct5 values of the ones the kernel does, and what replaces them: csrrw x0, cycle, x0. */
#define AMO_MASK   0x707fu
#define AMO_W      0x202fu
#define AMO_OPS    0x11111113u      /* add, swap, xor, or, and, min, max, minu, maxu: bit = funct5 */
#define UNIMP      0xc0001073u

typedef struct {
    const uint8_t *p;
    size_t         size;
} um_bytes_t;

typedef bool (*um_read_t)(void *src, uint32_t off, void *buf, uint32_t len);

static bool bytes_read(void *src, uint32_t off, void *buf, uint32_t len)
{
    const um_bytes_t *const b = src;
    if (off > b->size || len > b->size - off) {
        return false;
    }
    memcpy(buf, b->p + off, len);
    return true;
}

static bool file_read(void *src, uint32_t off, void *buf, uint32_t len)
{
    return fseek(src, (long)off, SEEK_SET) == 0 && fread(buf, 1, len, src) == len;
}

/* An executable, or a position-independent one: ET_DYN marked DF_1_PIE, which an M-mode app is not. */
static bool exec_type(const um_ehdr_t *eh, um_read_t rd, void *src)
{
    if (memcmp(eh->e_ident, "\x7f" "ELF", 4) != 0 || eh->e_ident[4] != 1 || eh->e_machine != EM_RISCV_) {
        return false;
    }
    if (eh->e_type == ET_EXEC_) {
        return true;
    }
    if (eh->e_type != ET_DYN_ || eh->e_phentsize != sizeof(um_phdr_t)) {
        return false;
    }
    for (int i = 0; i < eh->e_phnum; i++) {
        um_phdr_t ph;
        if (!rd(src, eh->e_phoff + i * sizeof(ph), &ph, sizeof(ph))) {
            return false;
        }
        for (uint32_t off = 0; ph.p_type == PT_DYNAMIC_ && off + 8 <= ph.p_filesz; off += 8) {
            uint32_t d[2];
            if (!rd(src, ph.p_offset + off, d, sizeof(d)) || d[0] == 0) {
                return false;
            }
            if (d[0] == DT_FLAGS_1_) {
                return (d[1] & DF_1_PIE_) != 0;
            }
        }
    }
    return false;
}

bool espix_um_is_exec(const uint8_t *image, size_t size)
{
    um_bytes_t b = { image, size };
    return size >= sizeof(um_ehdr_t) && exec_type((const um_ehdr_t *)image, bytes_read, &b);
}

bool espix_um_file_is_exec(const char *path)
{
    um_ehdr_t eh;
    FILE *f = fopen(path, "rb");
    const bool ok = f != NULL && fread(&eh, 1, sizeof(eh), f) == sizeof(eh) && exec_type(&eh, file_read, f);
    if (f != NULL) {
        fclose(f);
    }
    return ok;
}

#if CONFIG_ESPIX_UM_AMO_TRAP
static int amo_cmp(const void *a, const void *b)
{
    const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

/* Each AMO in the image's code, or every one if table is NULL; recorded and replaced by UNIMP otherwise. */
uint32_t espix_um_amo_scan(uint8_t *image, size_t size, uint32_t *table)
{
    const um_ehdr_t *eh = (const um_ehdr_t *)image;
    if (eh->e_shoff == 0 || eh->e_shentsize != sizeof(um_shdr_t) ||
        eh->e_shoff + (size_t)eh->e_shnum * sizeof(um_shdr_t) > size) {
        return 0;
    }
    uint32_t n = 0;
    for (int i = 0; i < eh->e_shnum; i++) {
        um_shdr_t sh;
        memcpy(&sh, image + eh->e_shoff + i * sizeof(sh), sizeof(sh));
        if (sh.sh_type != SHT_PROGBITS_ || (sh.sh_flags & SHF_CODE_) != SHF_CODE_ ||
            sh.sh_offset > size || sh.sh_size > size - sh.sh_offset) {
            continue;
        }
        for (uint32_t off = 0; off + 2 <= sh.sh_size;) {
            uint8_t *const p = image + sh.sh_offset + off;
            if ((p[0] & 3) != 3) {
                off += 2;
                continue;
            }
            if (off + 4 > sh.sh_size) {
                break;
            }
            const uint32_t insn = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
            if ((insn & AMO_MASK) == AMO_W && ((AMO_OPS >> (insn >> 27)) & 1)) {
                if (table != NULL) {
                    table[2 * n]     = sh.sh_addr + off;
                    table[2 * n + 1] = insn;
                    memcpy(p, &(uint32_t){ UNIMP }, 4);
                }
                n++;
            }
            off += 4;
        }
    }
    return n;
}

/* The image's AMOs become UNIMP, for amo_emulate() to do as LR/SC (docs/USER-MODE.md). */
static bool amo_rewrite(espix_um_proc_t *p, uint8_t *image, size_t size)
{
    const uint32_t n = espix_um_amo_scan(image, size, NULL);
    if (n == 0) {
        return true;
    }
    p->amos = malloc(n * 2 * sizeof(uint32_t));
    if (p->amos == NULL) {
        return false;
    }
    p->amo_count = espix_um_amo_scan(image, size, p->amos);
    qsort(p->amos, p->amo_count, 2 * sizeof(uint32_t), amo_cmp);
    return true;
}

/* An AMO the loader replaced, done on the user's word as LR/SC with the old value into rd. */
static bool amo_emulate(espix_um_thread_t *t, RvExcFrame *u)
{
    espix_um_proc_t *const p = t->proc;
    const uint32_t *const e = bsearch(&u->mepc, p->amos, p->amo_count, 2 * sizeof(uint32_t), amo_cmp);
    uint32_t insn;
    if (e != NULL) {
        insn = e[1];
    } else if (!espix_um_dl_amo(p, u->mepc, &insn)) {
        return false;
    }
    uint32_t *const x = (uint32_t *)u;      /* x1-x31 at their numbers; slot 0 is mepc */
    const uint32_t rd = (insn >> 7) & 31, rs1 = (insn >> 15) & 31, rs2 = (insn >> 20) & 31;
    const uint32_t va = (rs1 != 0) ? x[rs1] : 0, src = (rs2 != 0) ? x[rs2] : 0;
    volatile uint32_t *const k = (va & 3) ? NULL : espix_um_user_pin(p->as, va, PTE_W);
    if (k == NULL) {
        u->mtval = va;
        fault(t, u, (va & 3) ? 6 : 15, PTE_W);
        return true;
    }
    uint32_t old = *k, new;
    do {
        switch (insn >> 27) {
        case 0x00: new = old + src; break;
        case 0x04: new = old ^ src; break;
        case 0x08: new = old | src; break;
        case 0x0c: new = old & src; break;
        case 0x10: new = ((int32_t)old < (int32_t)src) ? old : src; break;
        case 0x14: new = ((int32_t)old > (int32_t)src) ? old : src; break;
        case 0x18: new = (old < src) ? old : src; break;
        case 0x1c: new = (old > src) ? old : src; break;
        default:   new = src; break;      /* 0x01: swap */
        }
    } while (!__atomic_compare_exchange_n(k, &old, new, true, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED));
    espix_um_user_unpin(p->as);
    if (rd != 0) {
        x[rd] = old;
    }
    u->mepc += 4;
    return true;
}
#endif

/*
 * An image's read-only segment, shared by the processes running that image: found by its address,
 * size and CRC, and checked byte for byte. It lives while a process has it, and has a count of its
 * own on each frame: one who found it may map them after the last who had them mapped is gone.
 */
struct espix_um_text {
    struct espix_um_text *next;
    uint32_t              vaddr, filesz, crc, npages;
    int                   users;
    void                 *frames[];
};

static struct espix_um_text *s_texts;

/* Read-only, no zeroed tail, and no page shared with another segment. */
static bool text_shareable(const uint8_t *image, const um_ehdr_t *eh, const um_phdr_t *ph)
{
    if ((ph->p_flags & 2) || ph->p_filesz == 0 || ph->p_filesz != ph->p_memsz) {
        return false;
    }
    const uint32_t lo = ph->p_vaddr & ~(PG - 1), hi = (ph->p_vaddr + ph->p_memsz + PG - 1) & ~(PG - 1);
    for (int i = 0; i < eh->e_phnum; i++) {
        const um_phdr_t *q = (const um_phdr_t *)(image + eh->e_phoff) + i;
        if (q != ph && q->p_type == PT_LOAD_ && q->p_memsz > 0 &&
            (q->p_vaddr & ~(PG - 1)) < hi && q->p_vaddr + q->p_memsz > lo) {
            return false;
        }
    }
    return true;
}

static void text_put(struct espix_um_text *t)
{
    if (t == NULL) {
        return;
    }
    xSemaphoreTake(s_texts_lock, portMAX_DELAY);
    const bool last = --t->users == 0;
    for (struct espix_um_text **pp = &s_texts; last && *pp != NULL; pp = &(*pp)->next) {
        if (*pp == t) {
            *pp = t->next;
            break;
        }
    }
    xSemaphoreGive(s_texts_lock);
    if (last) {
        for (uint32_t i = 0; i < t->npages; i++) {
            espix_um_frame_put(t->frames[i]);
        }
        free(t);
    }
}

/* The cached copy of ph's bytes, its users counted up, or NULL. */
static struct espix_um_text *text_find(const um_phdr_t *ph, const uint8_t *bytes, uint32_t crc)
{
    xSemaphoreTake(s_texts_lock, portMAX_DELAY);
    struct espix_um_text *t = s_texts;
    while (t != NULL && !(t->vaddr == ph->p_vaddr && t->filesz == ph->p_filesz && t->crc == crc)) {
        t = t->next;
    }
    if (t != NULL) {
        t->users++;
    }
    xSemaphoreGive(s_texts_lock);
    const uint32_t lo = ph->p_vaddr & ~(PG - 1);
    for (uint32_t i = 0; t != NULL && i < t->npages; i++) {
        const uint32_t va = lo + i * PG;
        const uint32_t from = MAX(va, ph->p_vaddr), to = MIN(va + PG, ph->p_vaddr + ph->p_filesz);
        if (memcmp((const uint8_t *)t->frames[i] + (from - va), bytes + (from - ph->p_vaddr), to - from) != 0) {
            text_put(t);
            t = NULL;
        }
    }
    return t;
}

static struct espix_um_text *text_add(const um_phdr_t *ph, uint32_t crc, void *const *frames, uint32_t npages)
{
    struct espix_um_text *t = malloc(sizeof(*t) + npages * sizeof(void *));
    if (t == NULL) {
        return NULL;
    }
    *t = (struct espix_um_text){ .vaddr = ph->p_vaddr, .filesz = ph->p_filesz, .crc = crc,
                                 .npages = npages, .users = 1 };
    memcpy(t->frames, frames, npages * sizeof(void *));
    for (uint32_t i = 0; i < npages; i++) {
        (void)espix_um_frame_get(t->frames[i]);      /* new, so far from full */
    }
    xSemaphoreTake(s_texts_lock, portMAX_DELAY);
    t->next = s_texts;
    s_texts = t;
    xSemaphoreGive(s_texts_lock);
    return t;
}

void espix_um_text_sync(void *frame)
{
    esp_cache_msync(frame, PG, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_TYPE_DATA);
    esp_cache_msync(frame, PG, ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_TYPE_INST);
}

/* An app of this kernel's ABI; one linked against the fixed-address libc.so this kernel no longer has is refused. */
static const char *abi_check(espix_proc_slot_t *slot, const uint8_t *image, size_t size)
{
    static const uint8_t none[ESPIX_LIBC_ID_LEN];
    uint8_t id[ESPIX_LIBC_ID_LEN];
    slot->app->abi = (uint8_t)espix_app_abi(image, size, id);
    const char *const refused = espix_abi_refusal(slot->app->abi);
    if (refused != NULL) {
        return refused;
    }
    const um_ehdr_t *const eh = (const um_ehdr_t *)image;
    bool dynamic = false;
    for (int i = 0; i < eh->e_phnum; i++) {
        dynamic |= ((const um_phdr_t *)(image + eh->e_phoff))[i].p_type == PT_DYNAMIC_;
    }
    return (memcmp(id, none, sizeof(id)) != 0 && !dynamic)
         ? "linked against the fixed-address libc.so: rebuild it" : NULL;
}

/* The image's segments mapped; a PIE's moved by *base so its first page is at UVA_MIN. */
static const char *load_segments(espix_um_proc_t *p, const uint8_t *image, size_t size, uint32_t *entry,
                                 uint32_t *base)
{
    espix_um_as_t *const as = p->as;
    const um_ehdr_t *eh = (const um_ehdr_t *)image;
    if (eh->e_phentsize != sizeof(um_phdr_t) ||
        eh->e_phoff + (size_t)eh->e_phnum * sizeof(um_phdr_t) > size) {
        return "bad program headers";
    }
    const um_phdr_t *const phs = (const um_phdr_t *)(image + eh->e_phoff);
    uint32_t bias = 0;
    for (int i = 0; eh->e_type == ET_DYN_ && i < eh->e_phnum; i++) {
        if (phs[i].p_type == PT_LOAD_ && phs[i].p_memsz > 0) {
            if ((phs[i].p_vaddr & ~(PG - 1)) > UVA_MIN) {
                return "a PIE linked above the first user page";
            }
            bias = UVA_MIN - (phs[i].p_vaddr & ~(PG - 1));
            break;
        }
    }
    uint32_t image_end = 0;
    for (int i = 0; i < eh->e_phnum; i++) {
        if (phs[i].p_type != PT_LOAD_ || phs[i].p_memsz == 0) {
            continue;
        }
        um_phdr_t q = phs[i];
        q.p_vaddr += bias;
        const um_phdr_t *const ph = &q;
        if (ph->p_vaddr < UVA_MIN || ph->p_memsz > UVA_MAX - ph->p_vaddr ||
            ph->p_filesz > ph->p_memsz || ph->p_offset + ph->p_filesz > size) {
            return "a segment outside the user range";
        }
        const uint32_t flags = ((ph->p_flags & 4) ? PTE_R : 0) | ((ph->p_flags & 2) ? PTE_W : 0) |
                               ((ph->p_flags & 1) ? PTE_X : 0);
        const uint32_t end = ph->p_vaddr + ph->p_memsz;
        const uint32_t file_end = (ph->p_vaddr + ph->p_filesz + PG - 1) & ~(PG - 1);
        if (!espix_um_region_add(as, ph->p_vaddr, end, flags)) {
            return "overlapping segments";
        }
        image_end = MAX(image_end, end);

        const uint32_t lo = ph->p_vaddr & ~(PG - 1), npages = (file_end - lo) / PG;
        const bool share = p->ntext < ESPIX_UM_TEXTS && text_shareable(image, eh, &phs[i]);
        const uint32_t crc = share ? esp_rom_crc32_le(0, image + ph->p_offset, ph->p_filesz) : 0;
        struct espix_um_text *t = share ? text_find(ph, image + ph->p_offset, crc) : NULL;
        if (t != NULL) {
            p->text[p->ntext++] = t;
            for (uint32_t i = 0; i < npages; i++) {
                if (!espix_um_map_frame(as, lo + i * PG, t->frames[i], flags)) {
                    return "out of memory for the image";
                }
            }
            continue;
        }
        void **frames = share ? malloc(npages * sizeof(void *)) : NULL;
        for (uint32_t va = lo; va < MIN(end, file_end); va += PG) {
            uint8_t *frame = espix_um_map_new(as, va, flags);
            if (frame == NULL) {
                free(frames);
                return "out of memory for the image";
            }
            if (frames != NULL) {
                frames[(va - lo) / PG] = frame;
            }
            const uint32_t lo = MAX(va, ph->p_vaddr);
            const uint32_t hi = MIN(va + PG, ph->p_vaddr + ph->p_filesz);
            if (hi > lo) {
                memcpy(frame + (lo - va), image + ph->p_offset + (lo - ph->p_vaddr), hi - lo);
            }
            if (flags & PTE_X) {
                espix_um_text_sync(frame);
            }
        }
        if (frames != NULL && (t = text_add(ph, crc, frames, npages)) != NULL) {
            p->text[p->ntext++] = t;
        }
        free(frames);
    }
    if (eh->e_entry + bias < UVA_MIN || eh->e_entry + bias >= UVA_MAX) {
        return "an entry point outside the image";
    }
    espix_um_brk_init(as, image_end);
    *entry = eh->e_entry + bias;
    *base  = bias;
    return NULL;
}

static bool put_user(espix_um_as_t *as, uint32_t va, const void *src, size_t n)
{
    const uint8_t *p = src;
    while (n > 0) {
        uint8_t *k = espix_um_user_pin(as, va, PTE_W);
        if (k == NULL) {
            return false;
        }
        const size_t c = MIN(n, PG - (va & (PG - 1)));
        memcpy(k, p, c);
        espix_um_user_unpin(as);
        va += c;
        p  += c;
        n  -= c;
    }
    return true;
}

/* Linux's auxv types the start record carries (ESPIX_AT_DL is espix's own). */
enum { AT_NULL_ = 0, AT_PHDR_ = 3, AT_PHENT_ = 4, AT_PHNUM_ = 5, AT_PAGESZ_ = 6, AT_BASE_ = 7, AT_ENTRY_ = 9,
       AT_UID_ = 11, AT_EUID_ = 12, AT_GID_ = 13, AT_EGID_ = 14, AT_HWCAP_ = 16, AT_CLKTCK_ = 17,
       AT_SECURE_ = 23, AT_RANDOM_ = 25, AT_EXECFN_ = 31 };

/* rv32imafc, as Linux's hwcap spells it: a bit per ISA letter. */
#define HWCAP ((1u << ('I' - 'A')) | (1u << ('M' - 'A')) | (1u << ('A' - 'A')) | (1u << ('F' - 'A')) | \
               (1u << ('C' - 'A')))

/*
 * The user stack as Linux starts a process: strings at the top, the start record, then the auxv,
 * envp and argv arrays, and argc where sp points.
 */
static const char *build_stack(espix_proc_slot_t *slot, espix_um_as_t *as, const espix_um_dl_t *dl,
                               uint32_t entry, uint32_t phnum, uint32_t *usp, uint32_t *uargv, uint32_t *uenvp)
{
    espix_proc_app_t *const app = slot->app;
    char **const argv = app->argv, **const envp = app->envp;
    const int argc = app->argc;
    /* The page below the reservation stays unmapped: a guard. */
    if (!espix_um_region_add(as, USTACK_TOP - USTACK_MAX, USTACK_TOP, PTE_R | PTE_W)) {
        return "too many segments";
    }
    int envc = 0;
    while (envp != NULL && envp[envc] != NULL) {
        envc++;
    }
    const int n = argc + envc;
    uint32_t *ptrs = calloc((size_t)n + 2, sizeof(uint32_t));
    if (ptrs == NULL) {
        return "out of memory";
    }
    uint32_t top = USTACK_TOP;
    for (int i = 0; i <= n; i++) {
        const char *s = (i < argc) ? argv[i] : (i < n) ? envp[i - argc] : app->path;
        const size_t len = strlen(s) + 1;
        if (len > ARGS_MAX || top - len < USTACK_TOP - ARGS_MAX) {
            free(ptrs);
            return "arguments too long";
        }
        top -= len;
        if (!put_user(as, top, s, len)) {
            free(ptrs);
            return "out of memory for the stack";
        }
        if (i < n) {
            ptrs[i < argc ? i : i + 1] = top;
        }
    }
    const uint32_t execfn = top;
    uint8_t rnd[16];
    esp_fill_random(rnd, sizeof(rnd));
    top = (top - sizeof(rnd)) & ~15u;
    const uint32_t urnd = top;
    uint32_t phdr = 0;
    const uint32_t rec = put_user(as, urnd, rnd, sizeof(rnd)) ? espix_um_dl_put(as, dl, &top, &phdr) : 0;
    if (rec == 0) {
        free(ptrs);
        return "out of memory for the stack";
    }

    const uint32_t aux[][2] = {
        { AT_PHDR_, phdr }, { AT_PHENT_, sizeof(um_phdr_t) }, { AT_PHNUM_, phnum }, { AT_PAGESZ_, PG },
        { AT_BASE_, 0 }, { AT_ENTRY_, entry }, { AT_UID_, slot->info.uid }, { AT_EUID_, slot->info.uid },
        { AT_GID_, slot->info.gid }, { AT_EGID_, slot->info.gid }, { AT_HWCAP_, HWCAP },
        { AT_CLKTCK_, ESPIX_USER_HZ }, { AT_SECURE_, 0 }, { AT_RANDOM_, urnd }, { AT_EXECFN_, execfn },
        { ESPIX_AT_DL, rec }, { AT_NULL_, 0 },
    };
    /* argc, argv and its NULL, envp and its NULL (the zeros calloc left), then the auxv. */
    const size_t words = 1 + (size_t)n + 2, bytes = words * 4 + sizeof(aux);
    top = (top - (uint32_t)bytes) & ~15u;
    bool put = put_user(as, top, &(uint32_t){ (uint32_t)argc }, 4) &&
               put_user(as, top + 4, ptrs, ((size_t)n + 2) * 4) &&
               put_user(as, top + (uint32_t)words * 4, aux, sizeof(aux));
    free(ptrs);
    if (!put) {
        return "out of memory for the stack";
    }
    *usp   = top;
    *uargv = top + 4;
    *uenvp = top + 4 + ((uint32_t)argc + 1) * 4;
    return NULL;
}

const char *espix_um_exec(espix_proc_slot_t *slot)
{
    espix_proc_app_t *const app = slot->app;
    const uint32_t asid = asid_alloc();
    if (asid == 0) {
        return "out of address-space ids";
    }

    /* After an exec the process keeps its thread, descriptors and signal state; only the image is new. */
    espix_um_as_t *as = espix_um_as_new(asid);
    espix_um_thread_t *t = app->um;
    espix_um_proc_t *p = (t != NULL) ? t->proc : NULL;
    if (t == NULL) {
        t = heap_caps_calloc(1, sizeof(*t), MALLOC_CAP_INTERNAL);
        p = calloc(1, sizeof(*p));
        SemaphoreHandle_t lock = xSemaphoreCreateMutex();
        if (t == NULL || p == NULL || lock == NULL) {
            free(t);
            free(p);
            if (lock != NULL) {
                vSemaphoreDelete(lock);
            }
            t = NULL;
        } else {
            p->lock    = lock;
            p->threads = 1;
            espix_um_fds_init(p);
            espix_um_fds_redirect(p, app);
            t->proc = p;
            t->slot = slot;
            t->tid  = slot->info.pid;
            app->um = t;
        }
    }
    if (as == NULL || t == NULL) {
        espix_um_as_free(as);
        asid_free(asid);
        return "out of memory for an address space";
    }
    p->as   = as;
    espix_um_as_count(as, &slot->um_pages);
    t->task = xTaskGetCurrentTaskHandle();
    t->satp = espix_um_as_satp(as);

    uint32_t entry = 0, usp = 0, uargv = 0, uenvp = 0;
#if CONFIG_ESPIX_UM_AMO_TRAP
    if (!amo_rewrite(p, app->image, slot->info.image_bytes)) {
        return "out of memory for the AMO table";
    }
    if (p->amo_count > 0) {
        espix_klog(ESPIX_KLOG_DEBUG, TAG, "pid %d: %u AMOs done in the kernel", (int)slot->info.pid,
                   (unsigned)p->amo_count);
    }
#endif
    uint32_t base = 0;
    const char *why = load_segments(p, app->image, slot->info.image_bytes, &entry, &base);
    for (uint32_t i = 0; why == NULL && i < p->amo_count; i++) {
        p->amos[2 * i] += base;     /* a PIE's AMOs are where it was moved to */
    }
    if (why == NULL) {
        why = abi_check(slot, app->image, slot->info.image_bytes);
    }
    espix_um_dl_t *dl = NULL;
    if (why == NULL) {
        /* Its libraries are part of the load: read unrooted, as the program was, but not privileged. */
        const bool rooted = app->root_active;
        app->root_active = false;
        why = espix_um_dl_link(p, app->path, app->image, slot->info.image_bytes, base, &dl);
        app->root_active = rooted;
    }
    if (why == NULL) {
        why = build_stack(slot, as, dl, entry, ((const um_ehdr_t *)app->image)->e_phnum, &usp, &uargv, &uenvp);
    }
    espix_um_dl_free(dl);
    if (why != NULL) {
        return why;
    }

    /* The file image has been copied into the address space. */
    free(app->image);
    app->image = NULL;

    asm volatile ("mv %0, tp" : "=r"(t->ktp));
    vTaskSetThreadLocalStoragePointer(NULL, ESPIX_TLS_UM_IDX, t);
    if (pvTaskGetThreadLocalStoragePointer(NULL, ESPIX_TLS_FSPRIV_IDX) != NULL) {
        vTaskSetThreadLocalStoragePointer(NULL, ESPIX_TLS_UM_IDX, NULL);
        return "refusing to enter U-mode with filesystem privilege held";
    }

    espix_klog(ESPIX_KLOG_DEBUG, TAG, "pid %d: %s in U-mode, entry 0x%08x, asid %u",
               (int)slot->info.pid, slot->info.name, (unsigned)entry, (unsigned)asid);
    espix_um_enter(entry, usp, (uint32_t)app->argc, uargv, uenvp, 0);
    __builtin_unreachable();
}

/* ------------------------------------------------------------------ */
/* fork, vfork and exec                                                */
/* ------------------------------------------------------------------ */

/* A vfork's parent waits on this until its child execs or ends. Under s_vfork_lock, which a waker holds across its notify. */
typedef struct espix_um_vfork {
    int          refs;
    bool         done;
    TaskHandle_t waiter;
} vfork_done_t;

static void vfork_put(vfork_done_t *v)
{
    xSemaphoreTake(s_vfork_lock, portMAX_DELAY);
    const bool last = --v->refs == 0;
    xSemaphoreGive(s_vfork_lock);
    if (last) {
        free(v);
    }
}

/* The child lets go of its parent's memory: the parent's vfork returns. */
static void vfork_release(espix_um_proc_t *p)
{
    vfork_done_t *const v = p->vfork;
    if (v == NULL) {
        return;
    }
    p->vfork = NULL;
    xSemaphoreTake(s_vfork_lock, portMAX_DELAY);
    v->done = true;
    if (v->waiter != NULL) {
        xTaskNotifyGiveIndexed(v->waiter, ESPIX_NOTIFY_SIG_IDX);
    }
    xSemaphoreGive(s_vfork_lock);
    vfork_put(v);
}

/* The image's part of a process: its texts, its table (unless another process still borrows it), its libraries and its AMOs. */
static void image_release(espix_um_proc_t *p, uint32_t *pages)
{
    for (int i = 0; i < p->ntext; i++) {
        text_put(p->text[i]);
    }
    p->ntext = 0;
    vfork_release(p);
    if (p->as != NULL) {
        const uint32_t asid = espix_um_as_asid(p->as);
        if (espix_um_as_put(p->as, pages)) {
            asid_free(asid);
        }
        p->as = NULL;
    }
    espix_um_dl_release(p);
    free(p->amos);
    p->amos      = NULL;
    p->amo_count = 0;
}

static void proc_free(espix_um_proc_t *p, uint32_t *pages)
{
    image_release(p, pages);
    free(p->why);
    vSemaphoreDelete(p->lock);
    free(p);
}

/* What a fork's child starts from: the parent's registers at its syscall, and its FPU. */
typedef struct espix_um_fork {
    RvExcFrame       frame;
    uint32_t         fpu[33];
    espix_um_proc_t *proc;
    espix_sigmask_t  sig_blocked;
    struct espix_sigstack altstack;
    bool             vfork;
    bool             fpu_used;
} um_fork_t;

static void fork_drop(um_fork_t *ctx)
{
    uint32_t none = 0;
    espix_um_fds_drop(ctx->proc);
    proc_free(ctx->proc, &none);
    free(ctx);
}

void espix_um_release(espix_proc_slot_t *slot)
{
    if (slot->app == NULL) {
        return;
    }
    if (slot->app->fork != NULL) {
        fork_drop(slot->app->fork);     /* a child that never ran */
        slot->app->fork = NULL;
    }
    if (slot->app->um == NULL) {
        return;
    }
    espix_um_thread_t *t = slot->app->um;
    proc_free(t->proc, &slot->um_pages);
    free(t);
    slot->app->um = NULL;
}

int32_t espix_um_fork(espix_um_thread_t *t, const RvExcFrame *f, uint32_t stack, bool vfork)
{
    espix_um_proc_t *const p = t->proc;
    um_fork_t *const ctx = calloc(1, sizeof(*ctx));
    espix_um_proc_t *const cp = calloc(1, sizeof(*cp));
    SemaphoreHandle_t lock = xSemaphoreCreateMutex();
    vfork_done_t *const vd = vfork ? calloc(1, sizeof(*vd)) : NULL;
    if (ctx == NULL || cp == NULL || lock == NULL || (vfork && vd == NULL)) {
        free(ctx);
        free(cp);
        free(vd);
        if (lock != NULL) {
            vSemaphoreDelete(lock);
        }
        return -ENOMEM;
    }
    if (t->fpu_used) {
        memcpy(ctx->fpu, t->fpu, sizeof(ctx->fpu));
        ctx->fpu_used = true;
    }
    ctx->frame       = *f;
    ctx->frame.a0    = 0;
    ctx->frame.sp    = (stack != 0) ? stack : f->sp;
    ctx->sig_blocked = t->sig_blocked;
    ctx->altstack    = t->altstack;
    ctx->vfork       = vfork;
    ctx->proc        = cp;
    cp->lock    = lock;
    cp->threads = 1;

    uint32_t none = 0;
    int32_t r = espix_um_fds_fork(p, cp);
    if (r == 0 && p->amo_count > 0) {
        cp->amos = malloc(p->amo_count * 2 * sizeof(uint32_t));
        if (cp->amos != NULL) {
            memcpy(cp->amos, p->amos, p->amo_count * 2 * sizeof(uint32_t));
            cp->amo_count = p->amo_count;
        } else {
            r = -ENOMEM;
        }
    }
    if (r == 0 && vfork) {
        cp->as = espix_um_as_get(p->as);
    } else if (r == 0) {
        const uint32_t asid = asid_alloc();
        cp->as = (asid != 0) ? espix_um_as_fork(p->as, asid) : NULL;
        if (cp->as == NULL) {
            if (asid != 0) {
                asid_free(asid);
            }
            r = (asid != 0) ? -ENOMEM : -EAGAIN;
        }
    }
    if (r == 0 && !vfork) {
        xSemaphoreTake(s_texts_lock, portMAX_DELAY);
        for (int i = 0; i < p->ntext; i++) {
            p->text[i]->users++;
            cp->text[i] = p->text[i];
        }
        cp->ntext = p->ntext;
        xSemaphoreGive(s_texts_lock);
        espix_um_dl_fork(p, cp);
    }
    espix_pid_t pid = 0;
    if (r == 0) {
        if (vfork) {
            vd->refs  = 2;
            cp->vfork = vd;
        }
        r = espix_proc_fork(t->slot, ctx, &pid);
    }
    if (r != 0) {
        cp->vfork = NULL;
        espix_um_fds_drop(cp);
        proc_free(cp, &none);
        free(ctx);
        free(vd);
        return r;
    }
    if (!vfork) {
        return (int32_t)pid;
    }

    /* Until the child execs or ends: it runs on this thread's stack. Only an end of the process comes first. */
    espix_proc_slot_t *const slot = t->slot;
    xSemaphoreTake(s_vfork_lock, portMAX_DELAY);
    vd->waiter = xTaskGetCurrentTaskHandle();
    xSemaphoreGive(s_vfork_lock);
    for (;;) {
        xSemaphoreTake(s_vfork_lock, portMAX_DELAY);
        const bool done = vd->done;
        if (done || slot->stop_requested || p->exiting) {
            vd->waiter = NULL;
        }
        xSemaphoreGive(s_vfork_lock);
        if (done) {
            break;
        }
        if (slot->stop_requested || p->exiting) {
            vfork_put(vd);
            espix_um_exit_sig(t, SIGKILL);
        }
        (void)ulTaskNotifyTakeIndexed(ESPIX_NOTIFY_SIG_IDX, pdTRUE, pdMS_TO_TICKS(1000));
    }
    vfork_put(vd);
    return (int32_t)pid;
}

const char *espix_um_fork_run(espix_proc_slot_t *slot)
{
    um_fork_t *const ctx = slot->app->fork;
    espix_um_thread_t *const t = heap_caps_calloc(1, sizeof(*t), MALLOC_CAP_INTERNAL);
    if (t == NULL) {
        return "out of memory for a thread";
    }
    espix_um_proc_t *const p = ctx->proc;
    t->proc        = p;
    t->slot        = slot;
    t->tid         = slot->info.pid;
    t->task        = xTaskGetCurrentTaskHandle();
    t->satp        = espix_um_as_satp(p->as);
    t->sig_blocked = ctx->sig_blocked;
    t->altstack    = ctx->altstack;
    slot->app->um   = t;
    slot->app->fork = NULL;
    if (!ctx->vfork) {
        espix_um_as_count(p->as, &slot->um_pages);
    }

    /* The parent's FP state is this thread's, restored as it first enters U. */
    memcpy(t->fpu, ctx->fpu, sizeof(t->fpu));
    t->fpu_used = ctx->fpu_used;

    vTaskSetThreadLocalStoragePointer(NULL, ESPIX_TLS_UM_IDX, t);
    if (pvTaskGetThreadLocalStoragePointer(NULL, ESPIX_TLS_FSPRIV_IDX) != NULL) {
        vTaskSetThreadLocalStoragePointer(NULL, ESPIX_TLS_UM_IDX, NULL);
        free(ctx);
        return "refusing to enter U-mode with filesystem privilege held";
    }
    enter_at(t, &ctx->frame, ctx);
}

int32_t espix_um_exec_prepare(espix_um_thread_t *t, const char *path, int argc, char **argv, char **envp)
{
    espix_prog_t *g = NULL;
    int32_t r = espix_prog_find(path, argc, argv, &g);
    if (r != 0) {
        return r;
    }
    espix_proc_slot_t *const slot = t->slot;
    if (g->cmd == NULL && !espix_um_file_is_exec(g->abs)) {
        r = -ENOEXEC;       /* an M-mode image needs a task of its own size: not yet from U-mode */
    } else if (slot->stop_requested || t->proc->exiting) {
        r = -EINTR;
    } else {
        r = espix_proc_exec_commit(slot, g, envp);
    }
    espix_prog_free(g);
    return r;
}

void espix_um_exec_go(espix_um_thread_t *t)
{
    /* No way back: every other thread ends, and the main one loads the image in proc_task(). */
    exit_group(t, 0, 0, true);
}

void espix_um_exec_reset(espix_proc_slot_t *slot)
{
    espix_um_thread_t *const t = slot->app->um;
    espix_um_proc_t *const p = t->proc;
    espix_um_objs_release(p);
    /* A vfork's child leaves its parent's mappings alone. */
    if (p->vfork == NULL) {
        espix_um_unmap_files(p->as);
    }
    image_release(p, &slot->um_pages);
    espix_um_fds_cloexec(p);
    espix_proc_sig_exec(slot);
    t->altstack    = (struct espix_sigstack){ 0 };
    p->exiting     = false;
    p->exec        = false;
    p->exit_status = 0;
    p->exit_sig    = 0;
    p->threads     = 1;
    t->diverted    = false;
    t->gone        = false;
    t->suspended   = false;
    t->sys_intr    = false;
    t->clear_tid   = 0;
    t->exit_jmp    = NULL;
    t->fpu_used    = false;
    memset(t->fpu, 0, sizeof(t->fpu));
    vTaskSetThreadLocalStoragePointer(NULL, ESPIX_TLS_UM_IDX, NULL);
    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    slot->stop_requested = false;
    slot->stop_sig       = 0;
    slot->loading        = true;
    xSemaphoreGive(g_espix_proc_lock);
}

#endif /* CONFIG_ESPIX_UMODE */

