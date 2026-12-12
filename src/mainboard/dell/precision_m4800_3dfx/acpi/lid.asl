/* SPDX-License-Identifier: GPL-2.0-only */

Scope (\_SB)
{
	Device (LID0)
	{
		Name (_HID, EisaId ("PNP0C0D"))

		Method (_LID, 0, NotSerialized)
		{
			/* OEM lid state: EC byte 0x00, bit 4; one means open. */
			Return (\_SB.PCI0.LPCB.ECDV.ECG3 ())
		}
	}
}
