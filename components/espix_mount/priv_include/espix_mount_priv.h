#pragma once

#include "espix_usb.h"

/* Mounts what /etc/fstab says of a disk that was just attached. */
void espix_fstab_apply(const espix_usb_dev_t *disk);
