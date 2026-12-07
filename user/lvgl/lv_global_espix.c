/* LVGL's state in the S3's liblvgl.so: one lv_global_t per process (LV_ENABLE_GLOBAL_CUSTOM), kept by the kernel in the process's arena. */
#include "lvgl.h"
#include "core/lv_global.h"

void *espix_proc_libdata(const void *key, size_t size);

lv_global_t *lv_global_default(void)
{
    return espix_proc_libdata(lv_global_default, sizeof(lv_global_t));
}
