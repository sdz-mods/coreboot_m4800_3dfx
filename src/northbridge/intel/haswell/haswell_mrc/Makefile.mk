# SPDX-License-Identifier: GPL-2.0-only

romstage-y += raminit.c

# We don't ship that, but booting without it is bound to fail
cbfs-files-$(CONFIG_HAVE_MRC) += mrc.bin
ifeq ($(CONFIG_M4800_IGD_MEMORY_SETUP),y)
m4800-mrc-input := $(call strip_quotes,$(CONFIG_MRC_FILE))
m4800-mrc-tool := src/mainboard/dell/precision_m4800_3dfx/mrc_graphics_policy.py
mrc.bin-file := $(obj)/m4800-mrc-setup.bin

$(mrc.bin-file): $(m4800-mrc-input) $(m4800-mrc-tool)
	python3 $(m4800-mrc-tool) $< $@
else
mrc.bin-file := $(call strip_quotes,$(CONFIG_MRC_FILE))
endif
mrc.bin-position := 0xfffa0000
mrc.bin-type := mrc
