# SPDX-License-Identifier: GPL-2.0-only

romstage-y += raminit.c

# We don't ship that, but booting without it is bound to fail
cbfs-files-$(CONFIG_HAVE_MRC) += mrc.bin
ifeq ($(CONFIG_BOARD_DELL_PRECISION_M4800_3DFX)$(CONFIG_ONBOARD_VGA_IS_PRIMARY),yy)
m4800-mrc-input := $(call strip_quotes,$(CONFIG_MRC_FILE))
m4800-mrc-tool := src/mainboard/dell/precision_m4800_3dfx/mrc_graphics_policy.py
m4800-graphics-mib := $(if $(filter y,$(CONFIG_M4800_IGD_64M)),64,32)
mrc.bin-file := $(obj)/m4800-mrc-$(m4800-graphics-mib).bin

$(mrc.bin-file): $(m4800-mrc-input) $(m4800-mrc-tool)
	python3 $(m4800-mrc-tool) $< $@ $(m4800-graphics-mib)
else
mrc.bin-file := $(call strip_quotes,$(CONFIG_MRC_FILE))
endif
mrc.bin-position := 0xfffa0000
mrc.bin-type := mrc
