/* The one lock on the 2D-DMA (espix_dma2d.h), for the drawing hardware and the JPEG codec. */
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "espix_display.h"
#include "espix_dma2d.h"
#include "espix_kernel.h"

#define TAG "dma2d"

/*
 * A binary semaphore and a holder of its own, not a mutex: only a mutex's holder may give it, and a
 * task deleted holding one leaves later waiters walking its freed TCB.
 */
static SemaphoreHandle_t s_dma2d_lock;
static TaskHandle_t      s_dma2d_holder;
static portMUX_TYPE      s_dma2d_mux = portMUX_INITIALIZER_UNLOCKED;

bool espix_dma2d_take(TickType_t wait)
{
    if (s_dma2d_lock == NULL) {
        SemaphoreHandle_t m = xSemaphoreCreateBinary();
        if (m != NULL) {
            xSemaphoreGive(m);
        }
        portENTER_CRITICAL(&s_dma2d_mux);
        if (s_dma2d_lock == NULL) {
            s_dma2d_lock = m;
            m = NULL;
        }
        portEXIT_CRITICAL(&s_dma2d_mux);
        if (m != NULL) {
            vSemaphoreDelete(m);
        }
        if (s_dma2d_lock == NULL) {
            return false;
        }
    }
    if (xSemaphoreTake(s_dma2d_lock, wait) == pdTRUE) {
        s_dma2d_holder = xTaskGetCurrentTaskHandle();
        return true;
    }
    TaskHandle_t holder = s_dma2d_holder;
    espix_klog(ESPIX_KLOG_WARN, TAG, "2D-DMA busy for %u ms: held by %s, wanted by %s",
               (unsigned)pdTICKS_TO_MS(wait), holder ? pcTaskGetName(holder) : "nobody", pcTaskGetName(NULL));
    return false;
}

void espix_dma2d_give(void)
{
    s_dma2d_holder = NULL;
    xSemaphoreGive(s_dma2d_lock);
}

void espix_display_task_gone(void *task)
{
    portENTER_CRITICAL(&s_dma2d_mux);
    const bool held = task != NULL && s_dma2d_holder == task;
    if (held) {
        s_dma2d_holder = NULL;
    }
    portEXIT_CRITICAL(&s_dma2d_mux);
    if (held) {
        espix_draw_hw_abort();
        xSemaphoreGive(s_dma2d_lock);
        espix_klog(ESPIX_KLOG_WARN, TAG, "2D-DMA given back for a task deleted holding it");
    }
}
