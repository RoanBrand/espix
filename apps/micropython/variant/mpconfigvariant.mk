FROZEN_MANIFEST ?= $(VARIANT_DIR)/manifest.py

# What needs a library of its own.
MICROPY_PY_BTREE = 0
MICROPY_PY_FFI = 0
MICROPY_PY_SSL = 0
MICROPY_SSL_MBEDTLS = 0

# Filesystems for bare metal: espix mounts disks itself.
MICROPY_VFS_FAT = 0
MICROPY_VFS_LFS1 = 0
MICROPY_VFS_LFS2 = 0

# Its garbage collector stops the other threads with a signal to each, which the S3 has only for a whole process.
# And the interpreter stops a recursion after 40 KB of stack, of which a program there gets 16 unless it asks.
ifeq ($(ESPIX_TARGET),esp32s3)
MICROPY_PY_THREAD = 0
LDFLAGS_EXTRA += -Wl,-z,stack-size=65536
endif

# One thread runs Python at a time, as in CPython: scripts rely on it, and memory is had without a lock.
MICROPY_PY_THREAD_GIL = 1
