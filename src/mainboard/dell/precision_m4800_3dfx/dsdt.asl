/* SPDX-License-Identifier: GPL-2.0-only */


#include <acpi/acpi.h>

DefinitionBlock(
	"dsdt.aml",
	"DSDT",
	ACPI_DSDT_REV_2,
	OEM_ID,
	ACPI_TABLE_CREATOR,
	0x00000014	/* OEM revision */
)
{
	#include <acpi/dsdt_top.asl>
	#include "acpi/platform.asl"
	#include "acpi/lid.asl"
	#include <cpu/intel/common/acpi/cpu.asl>
	#include <southbridge/intel/common/acpi/platform.asl>
	/* global NVS and variables. */
	#include <southbridge/intel/lynxpoint/acpi/globalnvs.asl>
	#include "acpi/sleepstates.asl"

	Device (\_SB.PCI0)
	{
		#include <northbridge/intel/haswell/acpi/hostbridge.asl>
#if CONFIG(ONBOARD_VGA_IS_PRIMARY)
		#include <drivers/intel/gma/acpi/default_brightness_levels.asl>
#endif
		#include <southbridge/intel/lynxpoint/acpi/pch.asl>
	}
}
