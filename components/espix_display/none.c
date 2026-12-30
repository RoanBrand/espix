/* A build without a screen (CONFIG_ESPIX_DISPLAY off): what the rest of the kernel tells the display anyway. */
#include "espix_display.h"

void espix_display_task_gone(void *task) { (void)task; }
void espix_display_settle(void)          { }
