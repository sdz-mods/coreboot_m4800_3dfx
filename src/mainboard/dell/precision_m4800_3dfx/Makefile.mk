## SPDX-License-Identifier: GPL-2.0-only

bootblock-y += early_init.c
bootblock-y += gpio.c
romstage-y += gpio.c
ramstage-y += o2sd.c
smm-y += smihandler.c
ramstage-$(CONFIG_MAINBOARD_USE_LIBGFXINIT) += gma-mainboard.ads

ifeq ($(CONFIG_M4800_IGD_MEMORY_SETUP)$(CONFIG_PAYLOAD_SEABIOS),yy)
$(call add_intermediate, m4800_igd_default, $(CBFSTOOL))
	$(if $(CONFIG_UPDATE_IMAGE),-$(CBFSTOOL) $< remove -n etc/m4800-igd-default 2>/dev/null)
	$(CBFSTOOL) $< add-int -n etc/m4800-igd-default -i $(if $(filter y,$(CONFIG_M4800_IGD_64M)),64,32)
endif
