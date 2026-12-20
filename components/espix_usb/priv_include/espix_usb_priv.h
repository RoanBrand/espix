/* Internal to the espix_usb component. */
#pragma once

#include "espix_usb.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * host.c: the whole host role. Declared unconditionally and built only when the
 * role is host -- a declaration nothing calls costs nothing, and guarding it
 * would mean every caller repeating the same #if.
 */
esp_err_t espix_usb_host_init(void);
bool      espix_usb_host_present(void);
size_t    espix_usb_host_devlist(espix_usb_dev_t *out, size_t n);

/* host.c, for the role dispatchers in usb.c. */
void   espix_usb_host_status_query(espix_usb_host_status_t *out);
size_t espix_usb_host_device_list(espix_usb_desc_t *out, size_t n);
esp_err_t espix_usb_host_probe_addr(uint8_t addr);
size_t    espix_usb_host_scan_pool(void);
esp_blockdev_handle_t espix_usb_host_dev_blockdev(const char *name);
void espix_usb_host_dev_blockdev_put(esp_blockdev_handle_t bdl);

/*
 * hid.c: the local keyboard and mouse. Installed by host.c once the host
 * library is up, and non-fatal if it fails -- a board with no keyboard plugged
 * in still has storage, a shell and a screen.
 */
esp_err_t espix_usb_hid_start(void);

/* Fires the hook espix_usb_set_dev_hook() installed; nothing when there is none. */
void espix_usb_dev_hook_fire(const espix_usb_dev_t *dev, bool attached);

#ifdef __cplusplus
}
#endif