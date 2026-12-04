/* SPDX-License-Identifier: GPL-2.0-only */

#include <arch/io.h>
#include <acpi/acpi.h>
#include <console/console.h>
#include <soc/nvs.h>
#include <string.h>
#include "ec_global_lock.h"
#include <cpu/x86/smm.h>
#include <southbridge/intel/lynxpoint/pch.h>

/*
 * Robust hot-undock teardown (runs in SMM).
 *
 * The dock's LPC devices are reached through the ENE ECE5048 bridge, whose
 * dock-LPC forwarding is gated by the control register at I/O 0x928. When the
 * dock is pulled with forwarding still enabled, an access to the dock ports
 * is claimed by the bridge and forwarded to hardware that is no longer
 * there; the claimed cycle never completes and hangs the LPC bus. With
 * forwarding disabled the same access goes unclaimed and harmlessly returns
 * 0xFF - so forwarding must be dropped before anything touches the vanished
 * ports. This is handled here from SMM - exactly what the OEM firmware does.
 *
 * Dock presence is EC RAM byte 0x2D (0x01 docked, 0xFF undocked), read through
 * the MEC's ACPI EC interface (I/O 0x930 data / 0x934 command-status). Those
 * ports are shared with the OS EC driver. Hold the FACS Global Lock for
 * the complete poll, and retain the IBF/OBF/BURST checks as additional guards.
 * If the lock is unavailable, skip this tick and try again 16 ms later.
 * coreboot arms the PCH software-SMI timer at boot (see mainboard.c), and
 * this handler polls on each tick.
 */
#define EC_DATA			0x930	/* EC data port */
#define EC_CMD			0x934	/* EC command / status port */
#define EC_OBF			(1 << 0)
#define EC_IBF			(1 << 1)
#define EC_BURST		(1 << 4)
#define EC_RD_CMD		0x80	/* read EC RAM */
#define EC_DOCK_BYTE		0x2d
#define EC_POLL_MAX		5000	/* ~5 ms bound on a single EC read */

#define ECE5048_CTRL		0x928	/* dock-LPC forwarding enable (bit 0) */
#define DOCK_UNDOCK_DEBOUNCE	2	/* consecutive undock reads (~32 ms) */

/*
 * Wireless hardware switch. The ECE5048 senses the physical switch and mirrors
 * its position into MEC EC RAM byte 0x05 bit 0 (1 = radios on, 0 = off/airplane).
 * The radios themselves are driven with the MEC5035 radio-control command over
 * the command mailbox (index/data at
 * 0x910/0x911, register N addressed as N+0x10) - distinct from the ACPI EC
 * interface used for the reads above. This mirrors mec5035_control_radio().
 */
#define EC_RADIO_BYTE		0x05
#define EC_MBOX_IDX		0x910
#define EC_MBOX_DATA		0x911
#define CMD_RADIO_CTRL		0x2b
#define RADIO_WLAN		0
#define RADIO_WWAN		1	/* the WWAN/mSATA connector (a.k.a. SWLAN) */
#define RADIO_BT		2
#define RADIO_OFF		0
#define RADIO_ON		1
#define RADIO_OFF_DEBOUNCE	3	/* three polls: >=32 ms between first and last */

/* Per-radio enable options in CMOS (cmos.layout / SeaBIOS setup): byte 0x33,
   bit 7 = WLAN, bit 5 = WWAN, bit 4 = Bluetooth. */
#define CMOS_RADIO_BYTE		0x33
#define CMOS_WLAN_BIT		(1 << 7)
#define CMOS_WWAN_BIT		(1 << 5)
#define CMOS_BT_BIT		(1 << 4)

/* Set in the lynxpoint SMI handler while a SeaBIOS call32 transaction runs on
   the borrowed 32-bit context; touching the EC over LPC then can wedge it. */
extern int call32_smm_in_flight;

/* Copy the boot-time address once; never follow an OS-writable GNVS pointer
 * during runtime. If the handoff is absent/invalid, skip EC polling entirely.
 */
static volatile uint32_t *ec_global_lock;

int mainboard_smi_apmc(u8 command)
{
	static bool initialized;
	uintptr_t address;
	acpi_facs_t *facs;

	if (command != M4800_APM_EC_LOCK_INIT || initialized)
		return 0;
	initialized = true;
	if (!gnvs)
		return 0;
	address = gnvs->ec_facs;
	if (address < 0x100000 || (address & 63) ||
	    smm_points_to_smram((void *)address, sizeof(*facs)))
		return 0;
	facs = (void *)address;
	if (memcmp(facs->signature, "FACS", 4) || facs->length < sizeof(*facs))
		return 0;
	ec_global_lock = (void *)(address + offsetof(acpi_facs_t, global_lock));
	printk(BIOS_INFO, "M4800 EC: FACS Global Lock at %p, no startup delay\n",
	       (void *)ec_global_lock);
	return 0;
}

/* Read one EC RAM byte while the caller owns the Global Lock.
 * The hardware flags alone do NOT prove that an OS transaction is finished.
 * Returns 0 with *val on success, -1 to skip this tick.
 */
static int ec_read(u8 addr, u8 *val)
{
	int t;

	if (inb(EC_CMD) & (EC_IBF | EC_OBF | EC_BURST))
		return -1;			/* OS transaction in flight */

	outb(EC_RD_CMD, EC_CMD);
	for (t = EC_POLL_MAX; t && (inb(EC_CMD) & EC_IBF); t--)
		;
	if (!t)
		return -1;

	outb(addr, EC_DATA);
	for (t = EC_POLL_MAX; t && !(inb(EC_CMD) & EC_OBF); t--)
		;
	if (!t)
		return -1;

	*val = inb(EC_DATA);
	return 0;
}

/* Raw CMOS read (matches coreboot's cmos_read: index to 0x70, data from 0x71). */
static u8 smm_cmos_read(u8 addr)
{
	outb(addr, 0x70);
	return inb(0x71);
}

static void ec_mbox_set(u8 index, u8 data)
{
	outb(index + 0x10, EC_MBOX_IDX);
	outb(data, EC_MBOX_DATA);
}

/* Mirror mec5035_control_radio() for SMM use, with a bounded EC-busy wait so a
   wedged EC can never hang the handler. */
static void smm_control_radio(u8 dev, u8 state)
{
	int t;

	ec_mbox_set(2, dev);
	ec_mbox_set(3, 2);	/* required constant, per the ramstage driver */
	ec_mbox_set(4, state);
	outb(0, EC_MBOX_IDX);
	outb(CMD_RADIO_CTRL, EC_MBOX_DATA);
	for (t = EC_POLL_MAX; t; t--) {		/* bounded wait_ec */
		outb(0, EC_MBOX_IDX);
		if (!inb(EC_MBOX_DATA))
			break;
	}
}

/* Filter only RFkill assertion. One bad OFF sample must not drop the radios;
 * accept ON immediately so recovery never waits for a debounce interval.
 * Pass -1 on failed/skipped polls: separated OFF samples are not consecutive.
 * Apply the same filtering to the initial state, before any radio command.
 */
static bool radio_switch_changed(int on)
{
	static unsigned int off_seen;
	static int last_radio_sw = -1;

	if (on < 0) {
		off_seen = 0;
		return false;
	}

	if (on)
		off_seen = 0;
	else if (off_seen < RADIO_OFF_DEBOUNCE)
		off_seen++;

	if ((!on && off_seen < RADIO_OFF_DEBOUNCE) || on == last_radio_sw)
		return false;

	last_radio_sw = on;
	return true;
}

/*
 * SW-SMI-timer handler (armed at boot in mainboard.c). Two independent EC jobs
 * run on each ~16 ms tick: the wireless master switch (always) and the
 * hot-undock teardown (until the dock is removed once).
 */
void mainboard_smi_swsmi_tmr(void)
{
	static unsigned int undock_seen;
	static int dock_gone;		/* set once undock has been handled */
	const u16 pmbase = get_pmbase();
	u8 v;

	/* While a call32 transaction is in flight the ENTER handler has masked
	   this timer and RETURN re-arms it. Do nothing so that management stands
	   (re-arming here would race it and could let the timer fire on the
	   borrowed 32-bit context). State is caught on a later tick. */
	if (call32_smm_in_flight) {
		radio_switch_changed(-1);
		return;
	}

	if (!ec_global_lock || !ec_global_lock_try(ec_global_lock)) {
		radio_switch_changed(-1);
		goto rearm;
	}

	/*
	 * Wireless master switch. After three consecutive OFF reads, kill all;
	 * on restores each radio to its CMOS enable option. The physical switch
	 * is thus a hard master over the per-radio options.
	 */
	if (ec_read(EC_RADIO_BYTE, &v) == 0) {
		const int on = v & 1;
		if (radio_switch_changed(on)) {
			const u8 opt = on ? smm_cmos_read(CMOS_RADIO_BYTE) : 0;
			smm_control_radio(RADIO_WLAN, (opt & CMOS_WLAN_BIT) ? RADIO_ON : RADIO_OFF);
			smm_control_radio(RADIO_WWAN, (opt & CMOS_WWAN_BIT) ? RADIO_ON : RADIO_OFF);
			smm_control_radio(RADIO_BT,   (opt & CMOS_BT_BIT)   ? RADIO_ON : RADIO_OFF);
		}
	} else {
		radio_switch_changed(-1);
	}

	/*
	 * Hot-undock teardown. Kill dock-LPC forwarding before a stalled cycle
	 * can hang the bus, then stop checking - but, unlike before, keep the
	 * timer running for the switch above (a redock still needs a reboot).
	 */
	if (!dock_gone && ec_read(EC_DOCK_BYTE, &v) == 0) {
		if (v == 0x01)
			undock_seen = 0;
		else if (++undock_seen >= DOCK_UNDOCK_DEBOUNCE) {
			outb(0x00, ECE5048_CTRL);
			dock_gone = 1;
		}
	}

	/* An OS waiting on us must receive its ACPI Global Lock release event.
	 * BIOS_RLS is a write-only strobe; preserve the other SMI enables.
	 */
	if (ec_global_lock_release(ec_global_lock))
		outl(inl(pmbase + SMI_EN) | BIOS_RLS, pmbase + SMI_EN);

rearm:
	/* The SWSMI timer is a one-shot; re-arm by toggling enable 1->0->1. */
	outl(inl(pmbase + SMI_EN) & ~SWSMI_TMR_EN, pmbase + SMI_EN);
	outl(inl(pmbase + SMI_EN) |  SWSMI_TMR_EN, pmbase + SMI_EN);
}
