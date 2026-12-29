# DISC Recovery uses the Ingenic O32/FP64 NaN2008 ABI. Rebuild FiiO's LVGL
# and FreeType sources for that ABI rather than mixing prebuilt SDK objects.
R := .build/recovery
ENG := .build/engine
SDK := .build/fiio-sdk/third_party
DRIVERS := $(SDK)/lv_drivers
STOCK ?= .build/stock-recovery.squashfs
STOCK_KERNEL := .build/stock-recovery-kernel.bin
RECOVERY_KERNEL := recovery/recovery-kernel.bin
OTA_INFO := $(R)/ota.json
OTA_PYTHON := PYTHONPATH=.build/firmware-archive/scripts python3
RECOVERY := recovery/recovery-rootfs.squashfs
ABI := -EL -march=mips32r2 -mabi=32 -mhard-float -mfp64 -mnan=2008
RFLAGS := -std=gnu11 -D_FILE_OFFSET_BITS=64 -Wall -Wextra -Werror -Os -ffunction-sections -fdata-sections -Irecovery -I$(ENG) -I$(R)
UIFLAGS := -I$(SDK)/lvgl/include -I$(SDK)/lvgl/include/lvgl/src -I$(SDK)/freetype/include/freetype2 \
           -I$(DRIVERS) -I$(DRIVERS)/display -I$(DRIVERS)/indev -DLV_CONF_INCLUDE_SIMPLE -DLV_LVGL_H_INCLUDE_SIMPLE \
           -DMAKE_SCREEN_RESOLUTION=2 -DMAKE_FBIO_WAITFORVSYNC -DLV_MAKE_BY_MIPS
RLIBS := $(R)/liblvgl.a $(R)/ft/libfreetype.a
RLINK := -pthread -Wl,--gc-sections,-rpath-link,$(R)/runtime/lib -L$(R)/runtime/usr/lib -l:libcrypto.so.1.1 -lm -ldl
ENGINE_SRC := $(ENG)/gpio.c $(ENG)/squash.c
RSRC := recovery/main.c recovery/menu.c recovery/view.c recovery/storage.c recovery/actions.c recovery/boot.c recovery/platform.c \
        recovery/recovery_image.c recovery/userdata.c recovery/backup.c recovery/rtc.c
LZO := .build/lzo-2.10
INSPECT := recovery/inspect.c $(LZO)/minilzo/minilzo.c
LZOFLAGS := -I$(LZO)/minilzo -I$(LZO)/include/lzo
RHEAD := $(wildcard recovery/*.h) $(R)/custom-spl.h spl/nand_profiles.h recovery/recovery.mk
HOSTCC ?= cc

.PHONY: recovery recovery-test
recovery: $(RECOVERY) $(RECOVERY_KERNEL) $(R)/disc-install-recovery

$(R)/inputs: recovery/inputs.sh
	bash $<
	touch $@

# Resolve once per build, including incremental releases. The verified ZIP
# is cached; unchanged outputs keep their timestamps.
.PHONY: refresh-ota
$(OTA_INFO) .build/stock-recovery.squashfs $(STOCK_KERNEL) .build/stock-main-kernel.bin .build/stock-main.squashfs &: refresh-ota ota.py $(SPL_DIR)/custom-spl-patch.bin | $(R)/inputs
	$(OTA_PYTHON) ota.py
	if [[ "$(STOCK)" != .build/stock-recovery.squashfs ]]; then cmp "$(STOCK)" .build/stock-recovery.squashfs; fi

$(RECOVERY_KERNEL): $(STOCK_KERNEL) $(OTA_INFO) branding.py assets/icon.svg assets/logo.svg
	$(OTA_PYTHON) branding.py

.PHONY: kernel-test
kernel-test: $(RECOVERY_KERNEL)
	$(OTA_PYTHON) -m unittest discover -s tests -p test_kernel.py -v
	$(OTA_PYTHON) -m unittest discover -s tests -p test_nand_profiles.py -v

$(R)/custom-spl.h: $(SPL_DIR)/custom-spl-patch.bin spl/factory.py recovery/selector.py
	mkdir -p $(@D)
	PYTHONPATH=. python3 recovery/selector.py > $@

# The SDK passes find order to ar, which also preserves existing member positions.
# A fresh, sorted archive keeps the installer and standalone SDCR hashes identical.
$(R)/liblvgl.a: $(R)/inputs recovery/recovery.mk
	rm -f $@
	+$(MAKE) -s -C $(SDK)/lvgl CC="$(abspath $(shell command -v $(CC)))" AR="$(abspath $(shell command -v $(CROSS)ar))" \
		SOURCES='$$(sort $$(shell find $$(SRC_DIR)/src -name "*.c"))' \
		CFLAGS='$(ABI) -Os -ffunction-sections -fdata-sections -DLV_CONF_INCLUDE_SIMPLE -DLV_LVGL_H_INCLUDE_SIMPLE' \
		OBJ_DIR=$(abspath $(R)/lvobj) OUT=$(abspath $@)

$(R)/ft/libfreetype.a: $(R)/inputs recovery/recovery.mk
	cmake -S $(SDK)/freetype/source -B $(R)/ft -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
		-DCMAKE_SYSTEM_NAME=Linux -DCMAKE_C_COMPILER="$(abspath $(shell command -v $(CC)))" -DCMAKE_C_FLAGS='$(ABI)' \
		-DCMAKE_BUILD_TYPE=MinSizeRel -DBUILD_SHARED_LIBS=OFF $(addprefix -DCMAKE_DISABLE_FIND_PACKAGE_,PNG=TRUE ZLIB=TRUE HarfBuzz=TRUE BZip2=TRUE BrotliDec=TRUE)
	+$(MAKE) -s -C $(R)/ft freetype

$(R)/runtime/.ready: $(STOCK) $(OTA_INFO) recovery/recovery.mk
	rm -rf $(@D)/lib $(@D)/usr
	mkdir -p $(@D)
	unsquashfs -no-progress -f -d $(@D) "$<" lib usr/lib/libcrypto.so.1.1 >/dev/null
	test -e $(@D)/lib/ld-linux-mipsn8.so.1 && test -f $(@D)/usr/lib/libcrypto.so.1.1
	touch $@

$(R)/evdev.o: $(R)/inputs recovery/recovery.mk
	$(CC) $(ABI) $(UIFLAGS) -Os -c $(DRIVERS)/indev/evdev.c -o $@

$(LZO)/minilzo/minilzo.c:
	mkdir -p .build
	set -e; tmp=$$(mktemp .build/lzo.XXXXXXXX); trap 'rm -f "$$tmp"' EXIT; \
	curl -fsSL https://deb.debian.org/debian/pool/main/l/lzo2/lzo2_2.10.orig.tar.gz -o "$$tmp"; \
	echo "c0f892943208266f9b6543b3ae308fab6284c5c90e627931446fb49b4221a072  $$tmp" | sha256sum -c -; \
	tar -xzf "$$tmp" -C .build lzo-2.10/include lzo-2.10/minilzo lzo-2.10/COPYING

$(R)/stock-id.h: $(STOCK) $(OTA_INFO)
	set -e; sha=$$(sha256sum "$<"); size=$$(stat -Lc %s "$<"); \
	printf '#define RECOVERY_STOCK_SHA "%s"\n#define RECOVERY_STOCK_BYTES %su\n' \
		"$${sha%% *}" "$$size" > $@

$(R)/linuxrc: recovery/linuxrc.c recovery/recovery.mk | $(R)/inputs
	$(CC) $(ABI) $(RFLAGS) -s $< -o $@

$(R)/recovery-ui: $(RSRC) $(RHEAD) $(R)/stock-id.h $(RLIBS) $(R)/runtime/.ready $(R)/evdev.o $(INSPECT)
	$(CC) $(ABI) $(RFLAGS) $(UIFLAGS) $(LZOFLAGS) -s $(RSRC) $(INSPECT) $(ENGINE_SRC) $(R)/evdev.o $(RLIBS) $(RLINK) -o $@

$(RECOVERY): $(R)/recovery-ui $(R)/linuxrc recovery/S21mount_ubifs recovery/S98FIIO_recovery recovery/package.sh $(STOCK) $(OTA_INFO)
	fakeroot -- bash recovery/package.sh "$(STOCK)" $@

$(R)/package.h: $(RECOVERY) $(STOCK)
	set -e; package=$$(sha256sum $<); stock=$$(sha256sum "$(STOCK)"); size=$$(stat -Lc %s "$(STOCK)"); \
	printf '#define PACKAGE_SHA "%s"\n#define STOCK_SHA "%s"\n#define STOCK_SIZE %su\n' \
		"$${package%% *}" "$${stock%% *}" "$$size" > $@

$(R)/disc-install-recovery: recovery/offline.c recovery/slot.h recovery/boot-flag.h recovery/backup.c recovery/backup.h recovery/card.h $(R)/package.h $(R)/inputs recovery/recovery.mk
	$(CC) $(ABI) $(RFLAGS) -s $< recovery/backup.c $(ENG)/device.c $(ENG)/gpio.c $(ENG)/squash.c $(RLINK) -o $@

HOST_TESTS := $(addprefix $(R)/test_,input rtc backup actions storage linux_spl slot nand power image linuxrc recovery_image userdata)
HOSTLINK := -Wl,--gc-sections -lcrypto

$(R)/test_input: tests/test_input.c recovery/platform.c $(RHEAD) $(R)/inputs
	$(HOSTCC) $(RFLAGS) $(UIFLAGS) $< $(HOSTLINK) -o $@

$(R)/test_rtc: tests/test_rtc.c recovery/rtc.c recovery/rtc.h recovery/recovery.mk | $(R)/inputs
	$(HOSTCC) $(RFLAGS) $< $(HOSTLINK) -o $@

$(R)/test_linuxrc: tests/test_linuxrc.c recovery/linuxrc.c recovery/recovery.mk | $(R)/inputs
	$(HOSTCC) $(RFLAGS) $< $(HOSTLINK) -o $@

$(R)/test_backup: tests/test_backup.c recovery/backup.c $(RHEAD) $(R)/inputs
	$(HOSTCC) $(RFLAGS) $< $(ENG)/squash.c $(HOSTLINK) -o $@

$(R)/test_storage: $(R)/stock-id.h
$(R)/test_actions $(R)/test_storage: $(R)/test_%: tests/test_%.c recovery/%.c recovery/backup.c $(RHEAD) $(R)/inputs $(INSPECT)
	$(HOSTCC) $(RFLAGS) $(LZOFLAGS) -DCARD='"card"' $< recovery/backup.c $(INSPECT) $(ENG)/squash.c $(HOSTLINK) -o $@

$(R)/test_recovery_image: tests/test_recovery_image.c recovery/recovery_image.c $(R)/stock-id.h $(RHEAD) $(R)/inputs $(INSPECT)
	$(HOSTCC) $(RFLAGS) $(LZOFLAGS) $< $(INSPECT) $(ENG)/squash.c $(HOSTLINK) -o $@

$(R)/test_userdata: tests/test_userdata.c recovery/userdata.c $(RHEAD) $(R)/inputs
	$(HOSTCC) $(RFLAGS) $< $(ENG)/squash.c $(HOSTLINK) -o $@

$(R)/test_linux_spl: tests/test_linux_spl.c recovery/boot.c recovery/backup.c $(RHEAD) $(R)/inputs
	$(HOSTCC) $(RFLAGS) -DCARD='"."' $< recovery/backup.c $(ENG)/squash.c $(HOSTLINK) -o $@

$(R)/test_slot: tests/test_slot.c recovery/slot.h recovery/boot-flag.h recovery/backup.h recovery/backup.c recovery/card.h $(R)/inputs recovery/recovery.mk
	$(HOSTCC) $(RFLAGS) -DCARD='"card"' $< recovery/backup.c $(ENG)/gpio.c $(ENG)/squash.c $(HOSTLINK) -o $@

$(R)/test_nand: $(R)/inputs
	$(HOSTCC) $(RFLAGS) $(ENG)/tests/test_nand.c $(ENG)/gpio.c $(ENG)/squash.c $(HOSTLINK) -o $@

$(R)/test_power $(R)/test_image: $(R)/inputs
	$(HOSTCC) $(RFLAGS) $(ENG)/tests/$(@F).c $(HOSTLINK) -o $@

$(R)/test_menu: tests/test_menu.c recovery/main.c recovery/menu.c recovery/view.c recovery/platform.c recovery/backup.c recovery/rtc.c $(RHEAD) $(RLIBS) $(R)/runtime/.ready $(R)/evdev.o
	$(CC) $(ABI) $(RFLAGS) $(UIFLAGS) -s -Wl,--wrap=system,--wrap=reboot,--wrap=sync,--wrap=sleep,--wrap=rtc_load,--wrap=rtc_save \
		$< recovery/menu.c recovery/view.c recovery/backup.c recovery/rtc.c $(ENG)/squash.c $(ENG)/gpio.c $(R)/evdev.o $(RLIBS) $(RLINK) -o $@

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
	$(R)/test_linux_spl $(if $(SPL_STOCK),"$(SPL_STOCK)") $(if $(SPL_STOCK_DEC),"$(SPL_STOCK_DEC)")
	bash tests/test_mount_ubifs.sh

.PHONY: rescue-kit
rescue-kit: rescue-probes $(OTA_INFO) $(STOCK_KERNEL) $(STOCK) .build/stock-main-kernel.bin .build/stock-main.squashfs
	$(OTA_PYTHON) pack_rescue.py "$(SPL_REV)"

# These files use public inputs only. The rescue ZIP is staged separately.
.PHONY: release
release: recovery-test kernel-test spl-test recovery-usb-test rescue-test
	$(OTA_PYTHON) -m unittest discover -s tests -p test_ota.py -v
	readelf -h $(R)/recovery-ui | grep -F 'little endian'
	readelf -h $(R)/recovery-ui | grep -F 'nan2008, o32, mips32r2'
	readelf -l $(R)/recovery-ui | grep -F '/lib/ld-linux-mipsn8.so.1'
	$(OTA_PYTHON) release.py "$(STOCK)"
