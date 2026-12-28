/* The one lock on the 2D-DMA (espix_dma2d.h), for the drawing hardware and the JPEG codec. */
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "espix_display.h"
#include "espix_dma2d.h"
#include "espix_kernel.h"

#define TAG "dma2d"

/*
 * Binary semaphores with a holder of their own, not mutexes: only a mutex's holder may give it, and a
 * task deleted holding one leaves later waiters walking its freed TCB.
 *
 * Whoever wants the lock waits for it holding the turn, so an app that draws list after list stands
 * behind the others each time.
 */
typedef struct {
    SemaphoreHandle_t sem;
    TaskHandle_t      holder;
} gate_t;

static gate_t       s_turn, s_lock;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static bool gate_take(gate_t *g, TickType_t wait)
{
    if (g->sem == NULL) {
        SemaphoreHandle_t m = xSemaphoreCreateBinary();
        if (m != NULL) {
            xSemaphoreGive(m);
        }
        portENTER_CRITICAL(&s_mux);
        if (g->sem == NULL) {
            g->sem = m;
            m = NULL;
        }
        portEXIT_CRITICAL(&s_mux);
        if (m != NULL) {
            vSemaphoreDelete(m);
        }
    }
    if (g->sem == NULL || xSemaphoreTake(g->sem, wait) != pdTRUE) {
        return false;
    }
    g->holder = xTaskGetCurrentTaskHandle();
    return true;
}

static void gate_give(gate_t *g)
{
    g->holder = NULL;
    xSemaphoreGive(g->sem);
}

bool espix_dma2d_take(TickType_t wait)
{
    bool ok = false;

    if (gate_take(&s_turn, wait)) {
        ok = gate_take(&s_lock, wait);
        gate_give(&s_turn);
    }
    if (!ok) {
        TaskHandle_t holder = s_lock.holder;
        espix_klog(ESPIX_KLOG_WARN, TAG, "2D-DMA busy for %u ms: held by %s, wanted by %s",
                   (unsigned)pdTICKS_TO_MS(wait), holder ? pcTaskGetName(holder) : "nobody", pcTaskGetName(NULL));
    }
    return ok;
}

void espix_dma2d_give(void)
{
    gate_give(&s_lock);
}

/* True when the task held it, and has not any more: the caller gives it on. */
static bool gate_left(gate_t *g, void *task)
{
    portENTER_CRITICAL(&s_mux);
    const bool held = task != NULL && g->holder == task;
    if (held) {
        g->holder = NULL;
    }
    portEXIT_CRITICAL(&s_mux);
    return held;
}

void espix_display_task_gone(void *task)
{
    if (gate_left(&s_turn, task)) {
        xSemaphoreGive(s_turn.sem);
    }
    if (gate_left(&s_lock, task)) {
        espix_draw_hw_abort();
        xSemaphoreGive(s_lock.sem);
        espix_klog(ESPIX_KLOG_WARN, TAG, "2D-DMA given back for a task deleted holding it");
    }
}
