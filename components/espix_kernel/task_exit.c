/*
 * The task-exit notification. See espix_task.h (R-P7.1).
 */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "espix_task.h"

/* Between a notifier reading the handle and the exiting task clearing it: held for a few instructions. */
static portMUX_TYPE s_exit_mux = portMUX_INITIALIZER_UNLOCKED;

bool espix_task_exit_init(espix_task_exit_t *t)
{
    if (t->done == NULL) {
        t->done = xSemaphoreCreateBinary();
        if (t->done == NULL) {
            return false;
        }
    } else {
        (void)xSemaphoreTake(t->done, 0);
    }

    t->task    = NULL;
    t->exiting = false;
    return true;
}

void espix_task_exit_deinit(espix_task_exit_t *t)
{
    if (t->done != NULL) {
        vSemaphoreDelete(t->done);
        t->done = NULL;
    }
    t->task    = NULL;
    t->exiting = false;
}

void espix_task_exited(espix_task_exit_t *t)
{
    SemaphoreHandle_t done = t->done;

    portENTER_CRITICAL(&s_exit_mux);
    t->exiting = true;
    t->task    = NULL;
    portEXIT_CRITICAL(&s_exit_mux);
    if (done != NULL) {
        (void)xSemaphoreGive(done);
    }
}

bool espix_task_exit_notify(espix_task_exit_t *t)
{
    BaseType_t woken = pdFALSE;
    bool       sent  = false;

    portENTER_CRITICAL(&s_exit_mux);
    if (t->task != NULL) {
        vTaskNotifyGiveFromISR(t->task, &woken);
        sent = true;
    }
    portEXIT_CRITICAL(&s_exit_mux);
    if (woken == pdTRUE) {
        portYIELD();
    }
    return sent;
}

bool espix_task_exit_wait(espix_task_exit_t *t, uint32_t timeout_ms)
{
    if (t->done == NULL) {
        return true;
    }
    portENTER_CRITICAL(&s_exit_mux);
    /* No handle and no give owed: never started, or an earlier wait took its exit. */
    const bool idle = t->task == NULL && !t->exiting;
    portEXIT_CRITICAL(&s_exit_mux);
    if (idle) {
        return true;
    }

    const TickType_t ticks = (timeout_ms == 0) ? portMAX_DELAY
                                               : pdMS_TO_TICKS(timeout_ms);
    if (xSemaphoreTake(t->done, ticks) != pdTRUE) {
        return false;
    }
    t->exiting = false;
    return true;
}
