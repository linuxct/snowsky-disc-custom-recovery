# Recovery v18 uses the Ingenic O32/FP64 NaN2008 ABI. Rebuild FiiO's LVGL
# and FreeType sources for that ABI rather than mixing prebuilt SDK objects.
R := .build/recovery
ENG := .build/engine
SDK := .build/fiio-sdk/third_party
DRIVERS := $(SDK)/lv_drivers
STOCK ?= .build/stock-recovery.squashfs
STOCK_SHA := 73b0f8e834d36c0fae9b23f8832df59195bd0f4252a42a1afe4dd15ce0898780
OTA := https://github.com/linuxct/snowsky-disc-firmware-archive/releases/download/2.73/SNOWSKY_DISC_update_20261216_v273.zip
OTA_SHA := cc75c060eb98621f8754c0413e037420b20b49df201f507476dab5ab293640c0
RECOVERY := recovery/recovery-rootfs.squashfs
ABI := -EL -march=mips32r2 -mabi=32 -mhard-float -mfp64 -mnan=2008
RFLAGS := -std=gnu11 -D_FILE_OFFSET_BITS=64 -Wall -Wextra -Werror -Os -ffunction-sections -fdata-sections -Irecovery -I$(ENG) -I$(R)
UIFLAGS := -I$(SDK)/lvgl/include -I$(SDK)/lvgl/include/lvgl/src -I$(SDK)/freetype/include/freetype2 \
           -I$(DRIVERS) -I$(DRIVERS)/display -I$(DRIVERS)/indev -DLV_CONF_INCLUDE_SIMPLE -DLV_LVGL_H_INCLUDE_SIMPLE \
           -DMAKE_SCREEN_RESOLUTION=2 -DMAKE_FBIO_WAITFORVSYNC -DLV_MAKE_BY_MIPS
RLIBS := $(R)/liblvgl.a $(R)/ft/libfreetype.a
RLINK := -pthread -Wl,--gc-sections,-rpath-link,$(R)/runtime/lib -L$(R)/runtime/usr/lib -l:libcrypto.so.1.1 -lm -ldl
ENGINE_SRC := $(ENG)/nand.c $(ENG)/gpio.c $(ENG)/squash.c
RSRC := recovery/main.c recovery/menu.c recovery/view.c recovery/storage.c recovery/actions.c recovery/boot.c recovery/platform.c
LZO := .build/lzo-2.10
INSPECT := recovery/inspect.c $(LZO)/minilzo/minilzo.c
LZOFLAGS := -I$(LZO)/minilzo -I$(LZO)/include/lzo
RHEAD := $(wildcard recovery/*.h) $(R)/custom-spl.h recovery/recovery.mk
HOSTCC ?= cc

.PHONY: recovery recovery-test
recovery: $(RECOVERY) $(R)/disc-install-recovery

$(R)/inputs: recovery/inputs.sh
	bash $<
	touch $@

# Same encrypted FiiO OTA and pinned extractor as the installer. Never fetch
# into a caller-supplied STOCK path or replace a local stock image.
.build/stock-recovery.squashfs: | $(R)/inputs
	set -e; tmp=$$(mktemp -d .build/ota.XXXXXXXX); trap 'rm -rf "$$tmp"' EXIT; \
	curl -fsSL "$(OTA)" -o "$$tmp/ota.zip"; \
	echo "$(OTA_SHA)  $$tmp/ota.zip" | sha256sum -c -; \
	python3 .build/installer-source/extract_recovery.py "$$tmp/ota.zip" -o "$$tmp/stock"; \
	echo "$(STOCK_SHA)  $$tmp/stock" | sha256sum -c -; \
	mv "$$tmp/stock" "$@"

$(R)/custom-spl.h: $(SPL_DIR)/custom-spl-patch.bin spl/factory.py recovery/selector.py
	mkdir -p $(@D)
	PYTHONPATH=. python3 recovery/selector.py > $@

$(R)/liblvgl.a: $(R)/inputs recovery/recovery.mk
	+$(MAKE) -s -C $(SDK)/lvgl CC="$(abspath $(shell command -v $(CC)))" AR="$(abspath $(shell command -v $(CROSS)ar))" \
		CFLAGS='$(ABI) -Os -ffunction-sections -fdata-sections -DLV_CONF_INCLUDE_SIMPLE -DLV_LVGL_H_INCLUDE_SIMPLE' \
		OBJ_DIR=$(abspath $(R)/lvobj) OUT=$(abspath $@)

$(R)/ft/libfreetype.a: $(R)/inputs recovery/recovery.mk
	cmake -S $(SDK)/freetype/source -B $(R)/ft -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
		-DCMAKE_SYSTEM_NAME=Linux -DCMAKE_C_COMPILER="$(abspath $(shell command -v $(CC)))" -DCMAKE_C_FLAGS='$(ABI)' \
		-DCMAKE_BUILD_TYPE=MinSizeRel -DBUILD_SHARED_LIBS=OFF $(addprefix -DCMAKE_DISABLE_FIND_PACKAGE_,PNG=TRUE ZLIB=TRUE HarfBuzz=TRUE BZip2=TRUE BrotliDec=TRUE)
	+$(MAKE) -s -C $(R)/ft freetype

$(R)/runtime/.ready: $(STOCK) recovery/recovery.mk
	echo '$(STOCK_SHA)  $(STOCK)' | sha256sum -c -
	mkdir -p $(@D)
	unsquashfs -no-progress -f -d $(@D) $< lib usr/lib/libcrypto.so.1.1 >/dev/null
	touch $@

$(R)/evdev.o: $(R)/inputs recovery/recovery.mk
	$(CC) $(ABI) $(UIFLAGS) -Os -c $(DRIVERS)/indev/evdev.c -o $@

$(LZO)/minilzo/minilzo.c:
	mkdir -p .build
	set -e; tmp=$$(mktemp .build/lzo.XXXXXXXX); trap 'rm -f "$$tmp"' EXIT; \
	curl -fsSL https://deb.debian.org/debian/pool/main/l/lzo2/lzo2_2.10.orig.tar.gz -o "$$tmp"; \
	echo "c0f892943208266f9b6543b3ae308fab6284c5c90e627931446fb49b4221a072  $$tmp" | sha256sum -c -; \
	tar -xzf "$$tmp" -C .build lzo-2.10/include lzo-2.10/minilzo lzo-2.10/COPYING

$(R)/recovery-ui: $(RSRC) $(RHEAD) $(RLIBS) $(R)/runtime/.ready $(R)/evdev.o $(INSPECT)
	$(CC) $(ABI) $(RFLAGS) $(UIFLAGS) $(LZOFLAGS) -s $(RSRC) $(INSPECT) $(ENGINE_SRC) $(R)/evdev.o $(RLIBS) $(RLINK) -o $@

$(RECOVERY): $(R)/recovery-ui recovery/S98FIIO_recovery recovery/package.sh
	bash recovery/package.sh $(STOCK) $@

$(R)/package.h: $(RECOVERY)
	digest=$$(sha256sum $<) && printf '#define PACKAGE_SHA "%s"\n' "$${digest%% *}" > $@

$(R)/disc-install-recovery: recovery/offline.c recovery/slot.h $(R)/package.h $(R)/inputs recovery/recovery.mk
	$(CC) $(ABI) $(RFLAGS) -s $< $(ENG)/device.c $(ENG)/gpio.c $(ENG)/squash.c $(RLINK) -o $@

HOST_TESTS := $(addprefix $(R)/test_,input actions storage linux_spl slot nand power image)
HOSTLINK := -Wl,--gc-sections -lcrypto

$(R)/test_input: tests/test_input.c recovery/platform.c $(RHEAD) $(R)/inputs
	$(HOSTCC) $(RFLAGS) $(UIFLAGS) $< $(HOSTLINK) -o $@

$(R)/test_actions: tests/test_actions.c recovery/actions.c $(RHEAD) $(R)/inputs $(INSPECT)
	$(HOSTCC) $(RFLAGS) $(LZOFLAGS) $< $(INSPECT) $(ENG)/squash.c $(HOSTLINK) -o $@

$(R)/test_linux_spl: tests/test_linux_spl.c recovery/boot.c $(RHEAD) $(R)/inputs
	$(HOSTCC) $(RFLAGS) $< $(ENG)/squash.c $(HOSTLINK) -o $@

$(R)/test_storage: tests/test_storage.c recovery/storage.c $(RHEAD) $(R)/inputs $(INSPECT)
	$(HOSTCC) $(RFLAGS) $(LZOFLAGS) $< $(INSPECT) $(ENG)/squash.c $(HOSTLINK) -o $@

$(R)/test_slot: tests/test_slot.c recovery/slot.h $(R)/inputs recovery/recovery.mk
	$(HOSTCC) $(RFLAGS) $< $(ENG)/gpio.c $(ENG)/squash.c $(HOSTLINK) -o $@

$(R)/test_nand: $(R)/inputs
	$(HOSTCC) $(RFLAGS) $(ENG)/tests/test_nand.c $(ENG)/gpio.c $(ENG)/squash.c $(HOSTLINK) -o $@

$(R)/test_power $(R)/test_image: $(R)/inputs
	$(HOSTCC) $(RFLAGS) $(ENG)/tests/$(@F).c $(HOSTLINK) -o $@

$(R)/test_menu: tests/test_menu.c recovery/main.c recovery/menu.c recovery/view.c recovery/platform.c $(RHEAD) $(RLIBS) $(R)/runtime/.ready $(R)/evdev.o
	$(CC) $(ABI) $(RFLAGS) $(UIFLAGS) -s -Wl,--wrap=system,--wrap=reboot,--wrap=sync,--wrap=sleep \
		$< recovery/menu.c recovery/view.c $(ENG)/squash.c $(ENG)/gpio.c $(R)/evdev.o $(RLIBS) $(RLINK) -o $@

$(R)/test_fb.so: tests/test_fb.c recovery/recovery.mk
	mkdir -p $(@D)
	$(CC) $(ABI) $(RFLAGS) -fPIC -shared $< -o $@

.PHONY: recovery-ui-test recovery-menus
recovery-ui-test: $(RECOVERY) $(R)/test_menu $(R)/test_fb.so
	bash tests/test_display.sh $(RECOVERY) $(R) $(if $(filter recovery-menus,$(MAKECMDGOALS)),--review)

recovery-menus: recovery-ui-test
	$(or $(PYTHON),python3) tests/render_menus.py $(R)

# Build the RAM-only hardware test from the files inside the actual image.
# No QEMU shim or test storage implementation is linked into recovery-ui.
$(SPL_DIR)/test.tar: $(RECOVERY) $(R)/test_menu tests/test_ui.sh recovery/recovery.mk
	mkdir -p $(@D)
	set -e; tmp=$$(mktemp -d '$(R)/candidate.XXXXXXXX'); trap 'rm -rf "$$tmp"' EXIT; \
	unsquashfs -no-progress -f -d "$$tmp" $< usr/bin/recovery-ui usr/share/disc-recovery etc/init.d/S98FIIO_recovery >/dev/null; \
	tar -cf $@ --format=ustar --transform='s|^test_ui.sh$$|start.sh|' -C $(abspath tests) test_ui.sh \
	    -C $(abspath $(R)) test_menu -C "$$PWD/$$tmp" usr etc
	test "$$(stat -c %s $@)" -le 3145728

.PHONY: recovery-ram-test
recovery-ram-test: recovery-ui-test $(UI_PROBES)
	@test -n "$$SPL_CAPTURE" || { echo 'Set SPL_CAPTURE to the local 2.73 NAND dump' >&2; exit 1; }
	$(SPL_PYTHON) tests/test_ui_boot.py

$(R)/sample.squashfs $(R)/sample-recovery.squashfs: recovery/recovery.mk
	mkdir -p $(@D)
	set -e; tmp=$$(mktemp -d '$(R)/fixture.XXXXXXXX'); trap 'rm -rf "$$tmp"' EXIT; \
	mkdir -p "$$tmp"/{sbin,etc/init.d}; echo init > "$$tmp/sbin/init"; \
	ln -s sbin/init "$$tmp/linuxrc"; echo init > "$$tmp/etc/inittab"; \
	flags=(); if [[ $(@F) = sample-recovery.squashfs ]]; then touch "$$tmp/etc/init.d/S98FIIO_recovery"; flags=(-noI); fi; \
	mksquashfs "$$tmp" $@ -comp lzo "$${flags[@]}" -noappend -no-progress -quiet -processors 1

# Optional SPL_STOCK points at a private, known factory mtd0 dump for
# whole-partition identity and simulated erase/program fault injection.
recovery-test: $(HOST_TESTS) recovery-ui-test $(R)/sample.squashfs $(R)/sample-recovery.squashfs
	@set -e; for t in $(filter-out $(R)/test_linux_spl,$(HOST_TESTS)); do echo "Running $$t"; "$$t"; done
	$(R)/test_linux_spl $(if $(SPL_STOCK),"$(SPL_STOCK)")

# Build from public inputs only. No user boot dumps, flash tools or test
# binaries belong in the download. The Recovery image embeds the same selector.
.PHONY: release
release: recovery-test spl-test recovery-usb-test
	echo '$(STOCK_SHA)  $(STOCK)' | sha256sum -c -
	readelf -h $(R)/recovery-ui | grep -F 'little endian'
	readelf -h $(R)/recovery-ui | grep -F 'nan2008, o32, mips32r2'
	readelf -l $(R)/recovery-ui | grep -F '/lib/ld-linux-mipsn8.so.1'
	python3 release.py "$(OTA)" "$(OTA_SHA)" "$(STOCK_SHA)"
