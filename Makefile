SHELL := /bin/bash
.DELETE_ON_ERROR:
CROSS ?= mipsel-linux-gnu-
CC := $(CROSS)gcc

# discfw's bare-metal X2000 SFC driver and SHA-256 (GPL-3.0-or-later).
# No upstream partition writer or flash plan is linked.
SPL_DIR := .build/spl
SPL_REV := 6814410c44c3afe196f425423ab88cd6cff622df
SPL_DRIVER := $(addprefix $(SPL_DIR)/,nand.h sfc.c)
SPL_HASH := $(addprefix $(SPL_DIR)/,sha256.h sha256.c)
SPL_FLAGS := -EL -march=mips32r2 -mabi=32 -msoft-float -G0 -mno-abicalls -fno-pic \
             -ffreestanding -fno-builtin -nostdlib -fno-stack-protector -static \
             -Os -Wall -Wextra -Werror -Wframe-larger-than=512 -ffunction-sections \
             -fdata-sections -I$(SPL_DIR) -Wl,--build-id=none,--gc-sections
SPL_PYTHON ?= $(if $(wildcard .build/spl-env/bin/python),.build/spl-env/bin/python,python3)

.PHONY: spl spl-env spl-test factory-test custom-spl-test
SPL_READERS := $(addprefix $(SPL_DIR)/,probe.bin boot-recovery.bin boot-auto.bin)
SPL_IMAGES := $(SPL_READERS) $(SPL_DIR)/set-recovery.bin
spl: $(SPL_READERS)

spl-env:
	test -x .build/spl-env/bin/python || uv venv --python 3.13 .build/spl-env
	uv pip install --python .build/spl-env/bin/python pyusb==1.3.1 unicorn==2.1.4

$(SPL_DIR)/nand.h: SHA := 9983fcd03dd4c546957bf1f437b82f45898021243a43087881fe195c2afc3b0f
$(SPL_DIR)/sfc.c: SHA := 707a27ef62909c74087730b0dbfa5c83b8d8c49f446b0b1d5e30717d4bf4b2e8
$(SPL_DIR)/sha256.h: SHA := dacea07a729f4114fb1078284ec7f3e37bb60d920ee9273468d9a5ce54b25240
$(SPL_DIR)/sha256.c: SHA := 1b7b474fbb8c34fe875b9f4e49e1aee5452d933d2b874ed7ce3fd35dbd2144ac
$(SPL_DRIVER) $(SPL_HASH): Makefile
	mkdir -p $(@D)
	curl --retry 4 -fsSL https://raw.githubusercontent.com/olegantonyan/discfw/$(SPL_REV)/flasher-app/writer/$(@F) -o $@
	echo '$(SHA)  $@' | sha256sum -c -

# nand_program supplies the column in ARG0; the upstream PROGRAM LOAD
# descriptor selects ARG2 (feature address), dropping the plane bit.
$(SPL_DIR)/disc-sfc.c: $(SPL_DIR)/sfc.c Makefile
	sed 's/cdt(9, CDT_LINK(0, 2, 0)/cdt(9, CDT_LINK(0, 0, 0)/' $< > $@
	grep -Fq 'cdt(9, CDT_LINK(0, 0, 0), CDT_XFER(2, 0, 1, 0x02)' $@

$(SPL_DIR)/set-recovery.bin: SPL_VARIANT := -DSET_RECOVERY
$(SPL_DIR)/boot-recovery.bin: SPL_VARIANT := -DBOOT_RECOVERY
$(SPL_DIR)/boot-auto.bin: SPL_VARIANT := -DBOOT_AUTO
$(SPL_DIR)/boot-auto.bin: $(SPL_HASH)
$(SPL_DIR)/boot-auto.bin $(SPL_DIR)/boot-recovery.bin: spl/panel.h spl/kernels.h
CUSTOM_SPL_IMAGES := $(SPL_DIR)/check-spl.bin $(SPL_DIR)/install-custom-spl.bin
$(SPL_DIR)/boot-identities.h: spl/identities.py spl/interrupted.py spl/factory.py spl/boot-matrix.h
	mkdir -p $(@D)
	python3 $< > $@.tmp && mv $@.tmp $@

$(CUSTOM_SPL_IMAGES): spl/boot-block.h $(SPL_DIR)/boot-identities.h
$(SPL_DIR)/check-spl.bin: SPL_VARIANT := -DCHECK_SPL
$(SPL_DIR)/install-custom-spl.bin: SPL_VARIANT := -DINSTALL_CUSTOM_SPL
$(SPL_DIR)/install-custom-spl.bin: spl/custom-spl-patch.S $(SPL_HASH)
UI_PROBES := $(addprefix $(SPL_DIR)/,trace-ui.bin test-ui.bin)
$(UI_PROBES): SPL_VARIANT = -DBOOT_AUTO -DTRACE_UI='"$(shell sha256sum $(@:-ui.bin=.tar) | cut -d" " -f1)"' \
                           -DUI_KIB='"$(shell stat -c %s $(@:-ui.bin=.tar) | awk '{print $$1 / 1024}')"'
$(SPL_DIR)/trace-ui.bin: $(SPL_DIR)/trace.tar
$(SPL_DIR)/test-ui.bin: $(SPL_DIR)/test.tar
$(UI_PROBES): spl/panel.h spl/kernels.h $(SPL_HASH)
$(SPL_DIR)/trace.tar: tests/trace_ui.c tests/trace_ui.sh recovery/recovery.mk Makefile
	mkdir -p $(@D)
	$(CC) $(ABI) -Os -Wall -Wextra -Werror -fPIC -shared -s $< -ldl -o $(@D)/trace_ui.so
	tar -cf $@ --format=ustar --transform='s|^trace_ui.sh$$|start.sh|' -C $(abspath $(@D)) trace_ui.so -C $(abspath tests) trace_ui.sh

RECOVERY_USB := $(addprefix $(SPL_DIR)/,read-recovery.bin write-recovery.bin)
$(RECOVERY_USB): spl/recovery-usb.h
$(SPL_DIR)/read-recovery.bin: SPL_VARIANT := -DREAD_RECOVERY
$(SPL_DIR)/write-recovery.bin: SPL_VARIANT := -DWRITE_RECOVERY
$(SPL_DIR)/write-recovery.bin: $(SPL_HASH)

.PHONY: rescue-probes rescue-test rescue-web
RESCUE_USB := $(addprefix $(SPL_DIR)/,rescue-read.bin rescue-write.bin rescue-main.bin)
$(RESCUE_USB): spl/recovery-usb.h spl/rescue-usb.h
$(SPL_DIR)/rescue-read.bin: SPL_VARIANT := -DREAD_RESCUE
$(SPL_DIR)/rescue-read.bin: INLINE_SFC := $(SPL_DIR)/disc-sfc.c
$(SPL_DIR)/rescue-read.bin: $(SPL_DIR)/disc-power.h
$(SPL_DIR)/rescue-write.bin: SPL_VARIANT := -DWRITE_RESCUE
$(SPL_DIR)/rescue-main.bin: SPL_VARIANT := -DWRITE_RESCUE -DRESCUE_MAINOS
# Keep the complete interrupted-write SHA-256 table in the 10 KiB SRAM window.
$(SPL_DIR)/rescue-write.bin $(SPL_DIR)/rescue-main.bin: private SPL_FLAGS += -flto
$(SPL_DIR)/rescue-write.bin $(SPL_DIR)/rescue-main.bin: spl/boot-block.h $(SPL_DIR)/boot-identities.h $(SPL_DIR)/boot-layout.h $(SPL_HASH)
rescue-probes: $(RESCUE_USB)
rescue-test: rescue-probes $(SPL_DIR)/custom-spl-patch.bin
	$(SPL_PYTHON) tests/test_rescue.py

# Build separate installer and stock rescue profiles from the same WebUSB engine.
# The Pages job supplies web-releases.json, web-sdcr.json and web-sdcr.sha.
WEB_REV := 41500d636cb1123c98c814cc70cc21d0c737f6ed
WEB_SHA := ff92ddff42640da3c3655fe77e692a46d04f2470dab613c46784cd8c28151f4b
WEB_TAR := .build/x2000-$(WEB_REV).tar.gz
$(WEB_TAR):
	mkdir -p $(@D)
	curl --retry 4 -fsSL --max-filesize 2097152 https://codeload.github.com/linuxct/ingenic-x2000-web-flasher/tar.gz/$(WEB_REV) -o $@

.PHONY: check-web-engine
check-web-engine: $(WEB_TAR)
	echo '$(WEB_SHA)  $<' | sha256sum -c -

# Share power commands and preserve-only boot checks with the WebUSB probes.
$(SPL_DIR)/disc-power.h $(SPL_DIR)/boot-layout.h: $(WEB_TAR) check-web-engine
	mkdir -p $(@D)
	tar -xOzf $< ingenic-x2000-web-flasher-$(WEB_REV)/device/$(@F) > $@

rescue-web: rescue-probes $(SPL_DIR)/custom-spl-patch.bin check-web-engine
	$(OTA_PYTHON) web_rescue.py "$(SPL_REV)" .build/web-releases.json "$(WEB_REV)"

$(SPL_IMAGES) $(CUSTOM_SPL_IMAGES) $(RECOVERY_USB) $(RESCUE_USB) $(UI_PROBES): spl/start.S spl/probe.c spl/ram.ld spl/nand_profiles.h spl/boot-matrix.h Makefile $(SPL_DIR)/nand.h $(SPL_DIR)/disc-sfc.c
	$(CC) $(SPL_FLAGS) -Tspl/ram.ld $(SPL_VARIANT) $(filter-out $(INLINE_SFC),$(filter %.S %.c,$^)) -o $(@:.bin=.elf)
	$(CROSS)nm $(@:.bin=.elf) > $(@:.bin=.symbols)
	if [[ ! '$(@F)' =~ ^(set-recovery|install-custom-spl|write-recovery|rescue-write|rescue-main)\.bin$$ ]]; then ! grep -E ' (nand_erase|nand_program|nand_set_feature)$$' $(@:.bin=.symbols); fi
	$(CROSS)objcopy -O binary $(@:.bin=.elf) $@
	sha256sum $@ > $@.sha256

# Local overlay only. No FiiO image is linked or distributed.
$(SPL_DIR)/custom-spl-patch.bin: spl/custom-spl-patch.S Makefile
	mkdir -p $(@D)
	$(CC) -EL -march=mips32r2 -mabi=32 -mno-abicalls -fno-pic -nostdlib -static \
		-Wl,--build-id=none,--section-start=.selector=0xb2403940,-e,selector \
		$< -o $(@:.bin=.elf)
	$(CROSS)objcopy -j .selector -O binary $(@:.bin=.elf) $@

$(SPL_DIR)/factory-usb.bin: spl/factory-start.S spl/factory-usb.c spl/factory-usb.ld \
                          spl/panel.h spl/kernels.h Makefile $(SPL_DIR)/nand.h $(SPL_HASH)
	$(CC) $(SPL_FLAGS) -Tspl/factory-usb.ld $(filter %.S %.c,$^) -o $(@:.bin=.elf)
	$(CROSS)objcopy -O binary $(@:.bin=.elf) $@
	sha256sum $@ > $@.sha256

factory-test: $(SPL_DIR)/custom-spl-patch.bin $(SPL_DIR)/factory-usb.bin
	$(SPL_PYTHON) tests/test_factory.py
ifdef SPL_STOCK_DEC
	SPL_STOCK="$(SPL_STOCK_DEC)" $(SPL_PYTHON) tests/test_factory.py
endif
ifdef SPL_STOCK_MAR
	SPL_STOCK="$(SPL_STOCK_MAR)" $(SPL_PYTHON) tests/test_factory.py
endif

custom-spl-test: $(CUSTOM_SPL_IMAGES) $(SPL_DIR)/custom-spl-patch.bin
	$(SPL_PYTHON) tests/test_stock.py
	$(SPL_PYTHON) tests/test_boot_block.py

spl-test: $(SPL_IMAGES)
	$(SPL_PYTHON) tests/test_spl.py

.PHONY: recovery-usb-test
recovery-usb-test: $(RECOVERY_USB) $(SPL_DIR)/check-spl.bin $(SPL_DIR)/boot-recovery.bin $(SPL_DIR)/custom-spl-patch.bin
	$(SPL_PYTHON) tests/test_recovery_usb.py

include recovery/recovery.mk
