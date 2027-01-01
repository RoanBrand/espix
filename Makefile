# espix — the idf.py incantations, and the test suite.
#
# Everything here shells out to tools/idf.sh, which finds an ESP-IDF for itself:
# `idf.py` is frequently a *shell function*, and a function is invisible to a
# make recipe's subshell. Nothing needs to be sourced first.
#
#   make menu             target/board/options: the remembered setup
#   make build            firmware
#   make flash            loader and kernel -- leaves the filesystem alone
#   make flash-kernel     just the kernel (ota_1), with bootloader + table
#   make flash-loader     just the loader (ota_0)
#   make flash-monitor    flash, then attach with the only reset (to see the loader)
#   make flash-fs         rootfs image -- REPLACES the filesystem (alias: fs)
#   make flash-all        everything, in the order a first boot needs
#   make flash-ota        firmware over the network (SSH), not the cable
#   make release          tag, build and publish one target's GitHub release
#   make release-all      every target, one release with combined notes
#                         [PRERELEASE=1] no board is offered it   [DRY_RUN=1]
#   make release-promote  offer the pre-release to every board, files unchanged
#   make monitor          attach, without resetting the board
#   make monitor-reset    attach, resetting first (to catch boot output)
#   make coredump         decode the core dump left by the last panic
#   make apps             build apps/ and stage into fsroot/bin
#   make test-app         build the test app into fsroot/home/esp
#   make test             run the test suite       [SUITE=fs] [PORT=...]
#                                                 [J=8] [SERIAL=1] [SEED=n]
#   make test-panic       same, with the UART captured to serial.log --
#                         use when hunting a panic; console suites skip
#   make stress           transport regression check, expects zero failures [N=30]
#   make test-apps        the suites that run apps/ (mosquitto, plasma, doom), one at a time
#   make unit             host unit tests: no board, seconds (tools/unit.sh)
#   make clean            fullclean, firmware and apps
#
# PROFILE=sysview builds the SystemView profiling variant, into its own
# build-<target>-sysview and sdkconfig.<target>-sysview. Never released.
#
# PORT= overrides serial port detection. IDF_PATH= overrides SDK discovery.
# ESPIX_HOST= overrides the board address for network commands (tools/espix host).

# ESPIX_TARGET is what makes `TARGET=` a real override: tools/idf.sh reads
# that variable, not TARGET. Without it the two disagree -- the Makefile would
# flash build-<TARGET>/ while idf.sh rebuilt the active target's tree. Recursive
# on purpose, so it sees a TARGET given later on the command line.
SHELL := /bin/bash
IDF   = ESPIX_TARGET=$(TARGET) ESPIX_BOARD=$(BOARD) ESPIX_PROFILE=$(PROFILE) ./tools/idf.sh

# The target this tree is configured for, and the build directory and sdkconfig
# it implies. tools/espix writes .espix/active and tools/idf.sh reads the same
# file, so the two cannot disagree. Override for one run with TARGET=esp32s31.
TARGET       ?= $(shell cat .espix/active 2>/dev/null || echo esp32s3)

# A PROFILE is a tracked defaults overlay, profiles/<name>.conf, with its own
# sdkconfig and build directory, so a profiling build coexists with the normal
# one instead of reconfiguring it. PROFILE=sysview is the SystemView build; a
# release is always the normal (empty PROFILE) build. See docs/PROFILING.md.
PROFILE      ?=
# A board, boards/<name>.conf, has its own too: tools/espix board chooses it, BOARD= for one run.
BOARD        ?= $(shell cat .espix/board-$(TARGET) 2>/dev/null || echo default)
VARIANT      := $(if $(filter-out default,$(BOARD)),$(BOARD),$(TARGET))$(if $(PROFILE),-$(PROFILE),)
BUILD        := build-$(VARIANT)
SDKCONF      := sdkconfig.$(VARIANT)
LOADER_BUILD := loader/build-$(TARGET)

# Two esptool facts come from the target, not the partition CSV. The S31
# reserves its first two flash sectors, so its bootloader goes at 0x2000
# rather than 0x0, and IDF builds it without the flasher stub
# (CONFIG_ESPTOOLPY_NO_STUB).
BOOT_OFF := $(if $(filter esp32s31,$(TARGET)),0x2000,0x0)
NO_STUB  := $(if $(filter esp32s31,$(TARGET)),--no-stub)

# Baud. More than one speed is in play in this tree, and it is not one number.
#
# The S31 goes at 921600, which is what the manual full-flash uses. Note that
# this tree flashes the S31 with --no-stub (above), so the ROM loader rather
# than the flasher stub is driving the UART; the manual flash that worked used
# the stub. If 921600 turns out to be flaky on the ROM path, drop it for one run
# with ESPBAUD=460800 rather than reaching for a cable. The S3 stays at 460800
# -- 921600 has not been dependable on that board's bridge, and the write is
# not the slow half of a build anyway.
#
# ESPBAUD is idf.py's own variable for this, so honouring it keeps
# "ESPBAUD=921600 make flash" behaving the way idf.py would.
#
# Reads are a separate question and are deliberately not raised here:
# tools/coredump.sh stays at 460800 because this link drops bytes reading a
# coredump, which is a read-side problem the write baud does not touch.
BAUD ?= $(if $(ESPBAUD),$(ESPBAUD),$(if $(filter esp32s31,$(TARGET)),921600,460800))

# Serial port. Detected late (only when a target needs one) so that `make
# build` works with no board attached.
PANIC_LOG ?= serial.log

ifeq ($(origin PORT), undefined)
  PORT_ARG = $$(./tools/port.sh)
else
  PORT_ARG = $(PORT)
endif

# Refuse to flash without a port, before the recipe runs.
#
# port.sh deliberately refuses rather than guesses -- this board enumerates both
# a UART and the USB-JTAG bridge, so several ports can match -- and flashing the
# wrong one is worse than being asked. But its exit status is lost inside the
# $$(...) of a recipe, and the empty -p that results makes esptool read the next
# argument as its subcommand: "No such command '460800'". Hence its own target,
# listed ahead of every port-using one.
ifeq ($(origin PORT), undefined)
  PORT_CHECK = ./tools/port.sh >/dev/null
else
  PORT_CHECK = true
endif

.PHONY: port-check
port-check:
	@$(PORT_CHECK)

# A board whose files must stay: .espix/protect names its target, one a line. Its owner edits that file.
.PHONY: protect-check
protect-check:
	@if grep -qxE '$(TARGET)' .espix/protect 2>/dev/null; then \
	    echo "make: this would erase the files of the $(TARGET) board, and .espix/protect forbids it. Nothing was written." >&2; \
	    exit 1; \
	fi

# Sets $csv to the partition table $(SDKCONF) names, or stops; an empty $csv
# would leave the awk below reading stdin forever.
PARTITION_CSV = csv=$$(sed -n 's/^CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="\([^"]*\)"/\1/p' $(SDKCONF) 2>/dev/null); \
	if [ -z "$$csv" ] || [ ! -f "$$csv" ]; then \
	    echo "make: no partition table named in $(SDKCONF) -- is it missing or a dangling symlink?" >&2; \
	    exit 1; \
	fi

.PHONY: all menu build flash flash-kernel flash-loader flash-monitor flash-fs fs flash-all \
        release release-all release-promote monitor monitor-reset coredump apps test-app test test-panic \
        stress test-apps unit clean help

all: build

help:
	@sed -n '3,28p' Makefile | sed 's/^# \{0,1\}//'

menu:
	./tools/espix

# A build directory records the ESP-IDF it was configured against, and CMake
# refuses to reuse one from a different tree with a message about the bootloader
# subproject's sources rather than about the IDF. That happens whenever the
# selection changes -- e.g. from the v6.1 tag to release/v6.1 -- so check first
# and say what to remove.
.PHONY: build-idf-check
build-idf-check:
	@eval "$$(./tools/idf.sh --env)" >/dev/null 2>&1 || true; \
	want="$$IDF_PATH"; \
	for d in "$(BUILD)" "$(LOADER_BUILD)"; do \
	    for c in "$$d/CMakeCache.txt" "$$d/bootloader/CMakeCache.txt"; do \
	        [ -f "$$c" ] || continue; \
	        cached=$$(sed -n 's/^IDF_PATH:UNINITIALIZED=//p' "$$c" | head -1); \
	        [ -n "$$cached" ] || continue; \
	        if [ "$$cached" != "$$want" ]; then \
	            echo "make: $$d was generated with $$cached" >&2; \
	            echo "make: this tree now uses $$want" >&2; \
	            echo "make: remove it and rebuild:  rm -rf $$d" >&2; \
	            exit 1; \
	        fi; \
	    done; \
	done

build: build-idf-check
	$(IDF) build

# The historical "write the firmware": bootloader, partition table, the loader
# (ota_0, which runs first) and the kernel (ota_1). The rootfs is never touched;
# `flash-fs` does that, deliberately, and only when asked.
#
# `idf.py flash` cannot be used here: it writes the app to the first OTA slot,
# which is the loader's. Everything is written by offset instead, from whichever
# partition table sdkconfig selects, and in one esptool invocation so the board
# resets once -- into the loader, which then selects the kernel.
flash: build port-check
	$(IDF) -C loader build
	@$(PARTITION_CSV); \
	tgt=$$(sed -n 's/^CONFIG_IDF_TARGET="\([^"]*\)"/\1/p' $(SDKCONF)); \
	lo=$$(awk -F, '/^ota_0,/ {gsub(/ /,"",$$4); print $$4}' "$$csv"); \
	ko=$$(awk -F, '/^ota_1,/ {gsub(/ /,"",$$4); print $$4}' "$$csv"); \
	od=$$(awk -F, '/^otadata,/ {gsub(/ /,"",$$4); print $$4}' "$$csv"); \
	if [ -z "$$lo" ] || [ -z "$$ko" ] || [ -z "$$od" ]; then \
	    echo "flash: no ota_0/ota_1/otadata in $$csv" >&2; exit 1; \
	fi; \
	eval "$$($(IDF) --env)"; \
	"$$ESPIX_PYTHON" -m esptool --chip "$$tgt" $(NO_STUB) -p $(PORT_ARG) -b $(BAUD) write_flash \
	    $(BOOT_OFF)     $(BUILD)/bootloader/bootloader.bin \
	    0x8000  $(BUILD)/partition_table/partition-table.bin \
	    "$$od"  $(BUILD)/ota_data_initial.bin \
	    "$$lo"  $(LOADER_BUILD)/espix_loader.bin \
	    "$$ko"  $(BUILD)/espix.bin

# Bootloader, table, otadata and the kernel, without touching the loader -- the
# common case while iterating on the kernel.
flash-kernel: build port-check
	@$(PARTITION_CSV); \
	tgt=$$(sed -n 's/^CONFIG_IDF_TARGET="\([^"]*\)"/\1/p' $(SDKCONF)); \
	ko=$$(awk -F, '/^ota_1,/ {gsub(/ /,"",$$4); print $$4}' "$$csv"); \
	od=$$(awk -F, '/^otadata,/ {gsub(/ /,"",$$4); print $$4}' "$$csv"); \
	if [ -z "$$ko" ] || [ -z "$$od" ]; then \
	    echo "flash-kernel: no ota_1/otadata in $$csv" >&2; exit 1; \
	fi; \
	eval "$$($(IDF) --env)"; \
	"$$ESPIX_PYTHON" -m esptool --chip "$$tgt" $(NO_STUB) -p $(PORT_ARG) -b $(BAUD) write_flash \
	    $(BOOT_OFF)     $(BUILD)/bootloader/bootloader.bin \
	    0x8000  $(BUILD)/partition_table/partition-table.bin \
	    "$$od"  $(BUILD)/ota_data_initial.bin \
	    "$$ko"  $(BUILD)/espix.bin

# Flash without resetting, then attach with a reset: the one reset is the
# monitor's, so the loader's first lines are on screen. An extra monitor after
# an ordinary flash is too late -- the loader has already handed over to the
# kernel -- and resetting again would boot the kernel, not the loader.
flash-monitor: build port-check
	$(IDF) -C loader build
	@$(PARTITION_CSV); \
	tgt=$$(sed -n 's/^CONFIG_IDF_TARGET="\([^"]*\)"/\1/p' $(SDKCONF)); \
	lo=$$(awk -F, '/^ota_0,/ {gsub(/ /,"",$$4); print $$4}' "$$csv"); \
	ko=$$(awk -F, '/^ota_1,/ {gsub(/ /,"",$$4); print $$4}' "$$csv"); \
	od=$$(awk -F, '/^otadata,/ {gsub(/ /,"",$$4); print $$4}' "$$csv"); \
	if [ -z "$$lo" ] || [ -z "$$ko" ] || [ -z "$$od" ]; then \
	    echo "flash-monitor: no ota_0/ota_1/otadata in $$csv" >&2; exit 1; \
	fi; \
	eval "$$($(IDF) --env)"; \
	"$$ESPIX_PYTHON" -m esptool --after no-reset --chip "$$tgt" $(NO_STUB) -p $(PORT_ARG) -b $(BAUD) \
	    write_flash \
	    $(BOOT_OFF)     $(BUILD)/bootloader/bootloader.bin \
	    0x8000  $(BUILD)/partition_table/partition-table.bin \
	    "$$od"  $(BUILD)/ota_data_initial.bin \
	    "$$lo"  $(LOADER_BUILD)/espix_loader.bin \
	    "$$ko"  $(BUILD)/espix.bin
	$(IDF) -p $(PORT_ARG) monitor

# The loader alone, in ota_0.
flash-loader: port-check build-idf-check

	$(IDF) -C loader build
	@$(PARTITION_CSV); \
	tgt=$$(sed -n 's/^CONFIG_IDF_TARGET="\([^"]*\)"/\1/p' $(SDKCONF)); \
	lo=$$(awk -F, '/^ota_0,/ {gsub(/ /,"",$$4); print $$4}' "$$csv"); \
	if [ -z "$$lo" ]; then echo "flash-loader: no ota_0 in $$csv" >&2; exit 1; fi; \
	eval "$$($(IDF) --env)"; \
	"$$ESPIX_PYTHON" -m esptool --chip "$$tgt" $(NO_STUB) -p $(PORT_ARG) -b $(BAUD) \
	    write_flash "$$lo" $(LOADER_BUILD)/espix_loader.bin

# Deliberately separate from `flash`: this replaces the whole rootfs, and
# reflashing firmware should never destroy what is on the device.
#
# The image is sized to its contents and grown to the partition by the kernel on
# first mount, so this is a small write (a few hundred KB) rather than the whole
# partition. It packages the *dev* fsroot, test app and local config included.
flash-fs: protect-check build port-check
	./tools/make-fs-image.sh fsroot $(BUILD)/storage.bin
	@$(PARTITION_CSV); \
	off=$$(awk -F, '/^storage,/ {gsub(/ /,"",$$4); print $$4}' "$$csv"); \
	tgt=$$(sed -n 's/^CONFIG_IDF_TARGET="\([^"]*\)"/\1/p' $(SDKCONF)); \
	if [ -z "$$off" ]; then \
	    echo "flash-fs: no storage partition in $$csv" >&2; exit 1; \
	fi; \
	eval "$$($(IDF) --env)"; \
	"$$ESPIX_PYTHON" -m esptool --chip "$$tgt" $(NO_STUB) -p $(PORT_ARG) -b $(BAUD) \
	    write_flash "$$off" $(BUILD)/storage.bin

fs: flash-fs

flash-all: protect-check flash flash-fs

# Push the firmware over the network instead of the UART cable: copy it to the
# board, put it in /boot, queue it for the loader, reboot and wait for it back,
# over SSH. The address comes from .espix/hosts (tools/espix host); the board
# must be on the network with SSH reachable. See tools/flash-ota.sh.
flash-ota: build
	ESPIX_TARGET=$(TARGET) ESPIX_BOARD=$(BOARD) ESPIX_PROFILE=$(PROFILE) ./tools/flash-ota.sh

# Tag v<version.txt>, build it as a release, and publish the image and manifest
# to GitHub. The tree must be clean; commit first. See tools/release.sh.
# Build every target and publish one release serving all of them, with one
# set of notes covering every board. See tools/release-all.sh.
RELEASE_ARGS = $(if $(DRY_RUN),--dry-run) $(if $(PRERELEASE),--prerelease)

release-all:
	./tools/release-all.sh $(RELEASE_ARGS)

release:
	./tools/release.sh $(RELEASE_ARGS)

release-promote:
	./tools/release.sh --promote $(if $(DRY_RUN),--dry-run)

monitor: port-check
	$(IDF) -p $(PORT_ARG) monitor --no-reset

monitor-reset: port-check
	$(IDF) -p $(PORT_ARG) monitor

# The core dump the last panic left in flash, decoded against build/espix.elf.
#
# Needs the serial port, because reading flash is what the port is for -- and
# that is exactly the problem when the OTG socket is in use, since this board's
# two USB-C sockets cannot both be occupied. `dmesg` and `coredump` on the device
# carry the faulting task and the reason without any of this; come here when the
# backtrace itself is what is wanted.
#
# tools/coredump.sh, not `idf.py coredump-info`: that reads the dump's exact
# length (unaligned, which esptool 5.4 chokes on) at 460800 (where this link
# drops bytes), and decodes while it reads, so one failure loses both halves.
coredump:
	PORT="$(PORT_ARG)" ./tools/coredump.sh $(CORE)

apps:
	./tools/build-apps.sh

test-app:
	./tools/build-test-app.sh

unit:
	./tools/unit.sh

# ESPIX_PYTHON comes from the SDK: the serial console driver needs pyserial,
# which the IDF virtualenv always has and the system python usually does not.
# Without it the console suites skip rather than fail.
test: test-app
	@eval "$$(./tools/idf.sh --env)"; \
	ESPIX_PYTHON="$$ESPIX_PYTHON" ./tests/run.sh \
	    $(if $(SUITE),--suite $(SUITE),) \
	    $(if $(J),-j $(J),) \
	    $(if $(SEED),--seed $(SEED),) \
	    $(if $(SERIAL),--serial,) \
	    $$(p="$(PORT)"; [ -n "$$p" ] || p=$$(./tools/port.sh 2>/dev/null || true); \
	       [ -n "$$p" ] && printf -- '--port %s' "$$p")

# The port argument is built in the shell rather than with $(if ...) because
# there may not be one. `--port $$(./tools/port.sh)` passes a bare `--port` with
# nothing after it when no board is attached, and run.sh then dies on an unbound
# $2 -- which is a confusing way to be told "no serial port", and happens
# routinely now that USB-NCM gives a reason to unplug the UART cable.

# The suite with the serial console captured, for hunting a cache-error panic.
#
# A CacheError prints which of seven faults fired to the UART and nowhere else;
# the core dump keeps exccause 71, which is the same for all seven. Catching
# that line is the difference between naming the bug and assuming it.
#
# Deliberately NOT passing --port: macOS cu.* devices are not exclusive, so
# serlog and the console suites would race and split the byte stream between
# them, corrupting the capture this target exists to produce. run.sh sets
# ESPIX_HAVE_SERIAL=no without a port and the console suites skip -- that is the
# trade, and it is why this is a separate target rather than a flag on `test`.
test-panic: test-app
	@eval "$$(./tools/idf.sh --env)"; \
	p="$(PORT)"; [ -n "$$p" ] || p=$$(./tools/port.sh 2>/dev/null || true); \
	if [ -z "$$p" ]; then \
	    echo "make: test-panic needs a serial port; none detected (set PORT=)" >&2; \
	    exit 1; \
	fi; \
	./tools/serlog.sh "$$p" $(PANIC_LOG) || exit 1; \
	trap './tools/serlog.sh stop $(PANIC_LOG) >/dev/null 2>&1' EXIT INT TERM; \
	ESPIX_PYTHON="$$ESPIX_PYTHON" ESPIX_SERLOG=$(PANIC_LOG) ./tests/run.sh \
	    $(if $(SUITE),--suite $(SUITE),) \
	    $(if $(J),-j $(J),) \
	    $(if $(SEED),--seed $(SEED),) \
	    $(if $(SERIAL),--serial,); \
	rc=$$?; \
	echo "serial capture: $(PANIC_LOG)"; \
	exit $$rc

# Measures the known transport failure rate rather than gating on it -- see
# tests/suites/90-stress.sh. Separate from `make test` on purpose: a check that
# fails a few times in thirty would make the default run intermittently red for
# a bug that is already documented and open.
# The screen suites, apart: each takes the one screen and starts VNC, whose eventfd the server
# keeps for the boot. Each runs alone.
test-apps: test-app
	@eval "$$(./tools/idf.sh --env)"; rc=0; \
	for s in desktop vnc-console gfx; do \
	    ESPIX_PYTHON="$$ESPIX_PYTHON" ./tests/run.sh --apps --suite $$s || rc=1; \
	done; exit $$rc

stress: test-app
	@eval "$$(./tools/idf.sh --env)"; \
	ESPIX_PYTHON="$$ESPIX_PYTHON" ./tests/run.sh --suite stress --stress \
	    $(if $(N),--stress-n $(N),)

# `idf.py fullclean` also asks the component manager to remove
# managed_components/, and it refuses to touch a tree it considers modified --
# which this one always is, because the top-level CMakeLists patches littlefs,
# fatfs and the rest from a hook after project() has downloaded them.
# So remove what fullclean removes and leave the components to their hooks,
# which are idempotent. Prepend
#   rm -rf managed_components loader/managed_components external
# when the configure itself, not just the build, should start from nothing.
clean:
	rm -rf $(BUILD) $(LOADER_BUILD) $(SDKCONF) $(SDKCONF).old loader/sdkconfig loader/sdkconfig.old loader/sdkconfig.$(TARGET) apps/*/build apps/*/build-esp32* apps/*/sdkconfig tests/app/testapp
