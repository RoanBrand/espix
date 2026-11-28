/*
 * The task-exit notification. See espix_task.h (R-P7.1).
 */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "espix_task.h"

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

    __atomic_store_n(&t->exiting, true, __ATOMIC_RELAXED);
    __atomic_store_n(&t->task, NULL, __ATOMIC_RELEASE);
    if (done != NULL) {
        (void)xSemaphoreGive(done);
    }
}

bool espix_task_exit_wait(espix_task_exit_t *t, uint32_t timeout_ms)
{
    if (t->done == NULL) {
        return true;
    }
    /* No handle and no give owed: never started, or an earlier wait took its exit. */
    if (__atomic_load_n(&t->task, __ATOMIC_ACQUIRE) == NULL &&
        !__atomic_load_n(&t->exiting, __ATOMIC_RELAXED)) {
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
