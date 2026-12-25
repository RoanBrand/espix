/*
 * The trace encoder of a PROFILE=sysview build. See docs/PROFILING.md.
 *
 * espressif/esp_sysview registers its encoder as "sysview"; Kconfig names an
 * external one "ext" and gives that name no prompt, so IDF's default finds none
 * and aborts at boot. This override names it, and the CPU to trace.
 */

#include "sdkconfig.h"

#include "esp_trace.h"

/* The first field of the encoder's own config, whose type is private to it. */
typedef struct {
    int dest_cpu;
} encoder_cfg_t;

esp_trace_open_params_t esp_trace_get_user_params(void)
{
    static const encoder_cfg_t enc = {
        .dest_cpu = CONFIG_ESPIX_TRACE_CORE,
    };
    return (esp_trace_open_params_t){
        .encoder_name   = "sysview",
        .encoder_cfg    = &enc,
        .transport_name = CONFIG_ESP_TRACE_TRANSPORT_NAME,
    };
}
