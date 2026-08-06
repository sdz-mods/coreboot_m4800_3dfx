/* SPDX-License-Identifier: GPL-2.0-only */

#include <types.h>
#include <string.h>
#include <arch/io.h>
#include <device/pci_ops.h>
#include <console/console.h>
#include <cpu/x86/cache.h>
#include <device/pci_def.h>
#include <cpu/x86/smm.h>
#include <cpu/intel/em64t101_save_state.h>
#include <elog.h>
#include <halt.h>
#include <option.h>
#include <southbridge/intel/common/finalize.h>
#include <northbridge/intel/haswell/haswell.h>
#include <cpu/intel/haswell/haswell.h>
#include <soc/nvs.h>
#include <smmstore.h>
#include "me.h"
#include "pch.h"

/**
 * @brief Set the EOS bit
 */
void southbridge_smi_set_eos(void)
{
	enable_smi(EOS);
}

static void busmaster_disable_on_bus(int bus)
{
	int slot, func;
	unsigned int val;
	unsigned char hdr;

	for (slot = 0; slot < 0x20; slot++) {
		for (func = 0; func < 8; func++) {
			pci_devfn_t dev = PCI_DEV(bus, slot, func);

			val = pci_read_config32(dev, PCI_VENDOR_ID);

			if (val == 0xffffffff || val == 0x00000000 ||
			    val == 0x0000ffff || val == 0xffff0000)
				continue;

			/* Disable Bus Mastering for this one device */
			pci_and_config16(dev, PCI_COMMAND, ~PCI_COMMAND_MASTER);

			/* If this is a bridge, then follow it. */
			hdr = pci_read_config8(dev, PCI_HEADER_TYPE);
			hdr &= 0x7f;
			if (hdr == PCI_HEADER_TYPE_BRIDGE ||
			    hdr == PCI_HEADER_TYPE_CARDBUS) {
				unsigned int buses;
				buses = pci_read_config32(dev, PCI_PRIMARY_BUS);
				busmaster_disable_on_bus((buses >> 8) & 0xff);
			}
		}
	}
}

static int power_on_after_fail(void)
{
	/* save and recover RTC port values */
	u8 tmp70, tmp72;
	tmp70 = inb(0x70);
	tmp72 = inb(0x72);
	const unsigned int s5pwr = get_uint_option("power_on_after_fail",
					 CONFIG_MAINBOARD_POWER_FAILURE_STATE);
	outb(tmp70, 0x70);
	outb(tmp72, 0x72);

	/* For "KEEP", switch to "OFF" - KEEP is software emulated. */
	return (s5pwr == MAINBOARD_POWER_ON);
}

static void southbridge_smi_sleep(void)
{
	u32 reg32;
	u8 slp_typ;
	u16 pmbase = get_pmbase();

	/* First, disable further SMIs */
	disable_smi(SLP_SMI_EN);

	/* Figure out SLP_TYP */
	reg32 = inl(pmbase + PM1_CNT);
	printk(BIOS_SPEW, "SMI#: SLP = 0x%08x\n", reg32);
	slp_typ = acpi_sleep_from_pm1(reg32);

	/* Do any mainboard sleep handling */
	mainboard_smi_sleep(slp_typ);

	/* USB sleep preparations */
#if !CONFIG(FINALIZE_USB_ROUTE_XHCI)
	usb_ehci_sleep_prepare(PCH_EHCI1_DEV, slp_typ);
	usb_ehci_sleep_prepare(PCH_EHCI2_DEV, slp_typ);
#endif
	usb_xhci_sleep_prepare(PCH_XHCI_DEV, slp_typ);

	/* Log S3, S4, and S5 entry */
	if (slp_typ >= ACPI_S3)
		elog_gsmi_add_event_byte(ELOG_TYPE_ACPI_ENTER, slp_typ);

	/* Next, do the deed.
	 */

	switch (slp_typ) {
	case ACPI_S0:
		printk(BIOS_DEBUG, "SMI#: Entering S0 (On)\n");
		break;
	case ACPI_S1:
		printk(BIOS_DEBUG, "SMI#: Entering S1 (Assert STPCLK#)\n");
		break;
	case ACPI_S3:
		printk(BIOS_DEBUG, "SMI#: Entering S3 (Suspend-To-RAM)\n");

		/* Invalidate the cache before going to S3 */
		wbinvd();
		break;
	case ACPI_S4:
		printk(BIOS_DEBUG, "SMI#: Entering S4 (Suspend-To-Disk)\n");
		break;
	case ACPI_S5:
		printk(BIOS_DEBUG, "SMI#: Entering S5 (Soft Power off)\n");

		/* Disable all GPE */
		disable_all_gpe();

		/* Always set the flag in case CMOS was changed on runtime. */
		if (power_on_after_fail())
			pci_and_config8(PCH_LPC_DEV, GEN_PMCON_3, ~1);
		else
			pci_or_config8(PCH_LPC_DEV, GEN_PMCON_3, 1);

		/* also iterates over all bridges on bus 0 */
		busmaster_disable_on_bus(0);
		break;
	default:
		printk(BIOS_DEBUG, "SMI#: ERROR: SLP_TYP reserved\n");
		break;
	}

	/*
	 * Write back to the SLP register to cause the originally intended
	 * event again. We need to set BIT13 (SLP_EN) though to make the
	 * sleep happen.
	 */
	enable_pm1_control(SLP_EN);

	/* Make sure to stop executing code here for S3/S4/S5 */
	if (slp_typ >= ACPI_S3)
		halt();

	/*
	 * In most sleep states, the code flow of this function ends at
	 * the line above. However, if we entered sleep state S1 and wake
	 * up again, we will continue to execute code in this function.
	 */
	reg32 = inl(pmbase + PM1_CNT);
	if (reg32 & SCI_EN) {
		/* The OS is not an ACPI OS, so we set the state to S0 */
		disable_pm1_control(SLP_EN | SLP_TYP);
	}
}

/*
 * Look for Synchronous IO SMI and use save state from that
 * core in case we are not running on the same core that
 * initiated the IO transaction.
 */
static em64t101_smm_state_save_area_t *smi_apmc_find_state_save(u8 cmd)
{
	em64t101_smm_state_save_area_t *state;
	int node;

	/* Check all nodes looking for the one that issued the IO */
	for (node = 0; node < CONFIG_MAX_CPUS; node++) {
		state = smm_get_save_state(node);
		if (!state)
			continue;

		/* Check for Synchronous IO (bit0 == 1) */
		if (!(state->io_misc_info & (1 << 0)))
			continue;

		/* Make sure it was a write (bit4 == 0) */
		if (state->io_misc_info & (1 << 4))
			continue;

		/* Check for APMC IO port */
		if (((state->io_misc_info >> 16) & 0xff) != APM_CNT)
			continue;

		/* Check AX against the requested command */
		if ((state->rax & 0xff) != cmd)
			continue;

		return state;
	}

	return NULL;
}

static void southbridge_smi_gsmi(void)
{
	u32 *ret, *param;
	u8 sub_command;
	em64t101_smm_state_save_area_t *io_smi =
		smi_apmc_find_state_save(APM_CNT_ELOG_GSMI);

	if (!io_smi)
		return;

	/* Command and return value in EAX */
	ret = (u32 *)&io_smi->rax;
	sub_command = (u8)(*ret >> 8);

	/* Parameter buffer in EBX */
	param = (u32 *)&io_smi->rbx;

	/* drivers/elog/gsmi.c */
	*ret = gsmi_exec(sub_command, param);
}

static void southbridge_smi_store(void)
{
	u8 sub_command, ret;
	em64t101_smm_state_save_area_t *io_smi =
		smi_apmc_find_state_save(APM_CNT_SMMSTORE);
	uint32_t reg_ebx;

	if (!io_smi)
		return;
	/* Command and return value in EAX */
	sub_command = (io_smi->rax >> 8) & 0xff;

	/* Parameter buffer in EBX */
	reg_ebx = io_smi->rbx;

	/* drivers/smmstore/smi.c */
	ret = smmstore_exec(sub_command, (void *)reg_ebx);
	io_smi->rax = ret;
}

/*
 * SeaBIOS "call32" service: run a 32-bit BIOS function from 16-bit/V86 mode.
 *
 * Some INT13 disk paths (AHCI, NVMe, ...) can only touch their controller from
 * 32-bit mode. SeaBIOS's direct 16->32 switch (C16_BIG) works in real mode but
 * NOT in V86 mode - so once an OS runs BIOS INT13 from V86 (Windows 9x DOS/
 * compatibility mode, EMM386, ...) AHCI disk access hangs. SeaBIOS's fix is a
 * SMM trampoline (C16_SMM), but that needs SeaBIOS to own the SMI handler,
 * which it cannot on coreboot (we own and lock SMM). So we provide the service
 * from coreboot's handler instead, keeping SMM ownership, the dock handler,
 * ACPI-enable and SMRAM lock intact.
 *
 * Protocol (matches SeaBIOS src/stacks.c call32_smm + a CAPTURE we added):
 *   APMC cmd 0xB5, sub-command in ECX, target EIP in EBX:
 *     CAPTURE (0x9ABC): snapshot the caller's (SeaBIOS 32-bit-flat) save state
 *                       into backup1; ack in EDX so SeaBIOS enables the service.
 *     ENTER   (0x1234): save caller -> backup2, load backup1 (32-bit-flat mode
 *                       incl. hidden segment descriptors), carry the caller's
 *                       GP regs, resume at EIP=EBX -> runs the 32-bit function.
 *     RETURN  (0x5678): restore backup2, carry GP regs, resume at EIP=EBX.
 * The em64t101 save state is exactly one 0x400-byte Intel save-state region, so
 * a whole-struct copy carries the hidden segment state that RSM restores.
 */
#define APM_CNT_CALL32SMM	0xb5
#define CALL32SMM_CAPTUREID	0x9abc
#define CALL32SMM_ENTERID	0x1234
#define CALL32SMM_RETURNID	0x5678
#define CALL32SMM_ACK		0x600dca11

static em64t101_smm_state_save_area_t c32_backup1, c32_backup2;
static int c32_have_backup1;
static int c32_backup_a20;
static u32 c32_smi_en_saved;	/* SMI sources masked across a call32 window */

/*
 * Every SMI source other than APMC, which is the one the 32-bit window needs to
 * get back out again (the RETURN request is a write to APM_CNT). Taking any
 * other SMI while the CPU runs on the borrowed 32-bit context wedges the
 * transfer - the SW-SMI timer was found to do exactly that, and the dock EC
 * poll it runs is not the only handler here that assumes an OS context. Mask
 * the sources for the duration instead of trying to make each one safe.
 * GBL_SMI_EN, APMC_EN, EOS and BIOS_RLS are deliberately left alone.
 */
#define C32_SMI_SRC_MASK	(INTEL_USB2_EN | LEGACY_USB2_EN | PERIODIC_EN | \
				 TCO_EN | MCSMI_EN | SWSMI_TMR_EN | SLP_SMI_EN | \
				 LEGACY_USB_EN | BIOS_EN)

/*
 * Load a captured execution context into a live save state.
 *
 * The captured buffer is a whole 0x400-byte save-state region, which is what
 * carries the hidden segment state RSM needs - but it also carries fields that
 * describe the CPU and the SMI currently being serviced rather than the
 * execution context being restored. Copying those wholesale is wrong: SMBASE is
 * per-CPU and controls where that core's *next* SMI lands, and the I/O and halt
 * restart fields tell RSM to re-execute the interrupted instruction. Keep the
 * destination's own values for all of them.
 */
static void c32_load_state(em64t101_smm_state_save_area_t *d,
			   const em64t101_smm_state_save_area_t *src)
{
	const u32 smbase = d->smbase;
	const u32 smm_revision = d->smm_revision;
	const u16 io_restart = d->io_restart;
	const u16 autohalt_restart = d->autohalt_restart;
	const u32 shutdown_auto_restart = d->shutdown_auto_restart;
	const u64 io_mem_addr = d->io_mem_addr;
	const u32 io_misc_info = d->io_misc_info;

	memcpy(d, src, sizeof(*d));

	d->smbase = smbase;
	d->smm_revision = smm_revision;
	d->io_restart = io_restart;
	d->autohalt_restart = autohalt_restart;
	d->shutdown_auto_restart = shutdown_auto_restart;
	d->io_mem_addr = io_mem_addr;
	d->io_misc_info = io_misc_info;
}

/*
 * Non-zero while a call32 transaction is in flight (between ENTER and RETURN),
 * i.e. while the CPU is running the borrowed 32-bit context. Other SMI sources
 * that share this handler must not disturb that context; the SW-SMI-timer dock
 * poll (mainboard_smi_swsmi_tmr) checks this and skips its EC/LPC access. APMC
 * is dispatched before SWSMI_TMR (bit 5 vs 6), so a same-SMI collision still
 * sees the flag set.
 */
int call32_smm_in_flight;

/* Fast A20 gate (port 0x92 bit 1). Never touch bit 0 (fast INIT/reset). */
static int smm_set_a20(int on)
{
	u8 v = inb(0x92);
	int prev = (v >> 1) & 1;
	v = (on ? (v | (1 << 1)) : (v & ~(1 << 1))) & ~(1 << 0);
	outb(v, 0x92);
	return prev;
}

static void c32_carry_gp(em64t101_smm_state_save_area_t *d, const u64 *gp)
{
	d->rax = gp[0]; d->rcx = gp[1]; d->rdx = gp[2]; d->rbx = gp[3];
	d->rsp = gp[4]; d->rbp = gp[5]; d->rsi = gp[6]; d->rdi = gp[7];
}

/*
 * Fallback caller lookup.
 *
 * smi_apmc_find_state_save() identifies the CPU that raised the SMI from the
 * save state's synchronous-I/O record. That record is only valid when the SMI
 * was recognized during the OUT itself; if it is recognized at a later
 * instruction boundary the field is stale and the strict match finds nothing.
 * Measured on this board: after hundreds of good transactions one request
 * arrives with no node matching at all, and returning without redirecting
 * leaves the caller on SeaBIOS's unreachable hlt - fatal in V86 (Windows 98
 * driving INT13 through the compatibility path faults with a #GP there).
 *
 * A call32 caller is still identifiable without that record: it parks the
 * command in AL and one of the three protocol magics in ECX, which nothing
 * else on this platform does. Match on that signature so a request is honoured
 * even when the I/O info is missing.
 */
static em64t101_smm_state_save_area_t *c32_find_by_signature(void)
{
	em64t101_smm_state_save_area_t *state;
	int node;

	for (node = 0; node < CONFIG_MAX_CPUS; node++) {
		state = smm_get_save_state(node);
		if (!state)
			continue;
		if ((state->rax & 0xff) != APM_CNT_CALL32SMM)
			continue;

		/*
		 * Without the I/O record there is no proof this state is a live
		 * request rather than the residue of one already serviced, so
		 * only accept a request that agrees with where the transaction
		 * currently is: an ENTER cannot be pending inside the 32-bit
		 * window, and a RETURN cannot be pending outside it.
		 */
		switch ((u32)state->rcx) {
		case CALL32SMM_CAPTUREID:
			return state;
		case CALL32SMM_ENTERID:
			if (!call32_smm_in_flight)
				return state;
			break;
		case CALL32SMM_RETURNID:
			if (call32_smm_in_flight)
				return state;
			break;
		}
	}

	return NULL;
}

static void southbridge_smi_call32(void)
{
	em64t101_smm_state_save_area_t *s;

	s = smi_apmc_find_state_save(APM_CNT_CALL32SMM);
	if (!s) {
		s = c32_find_by_signature();
		if (!s)
			return;
	}

	const u64 gp[8] = { s->rax, s->rcx, s->rdx, s->rbx,
			    s->rsp, s->rbp, s->rsi, s->rdi };

	switch ((u32)s->rcx) {
	case CALL32SMM_CAPTUREID:
		memcpy(&c32_backup1, s, sizeof(c32_backup1));
		c32_have_backup1 = 1;
		s->rdx = CALL32SMM_ACK;		/* leave RIP: resume past the OUT */
		break;
	case CALL32SMM_ENTERID:
		if (!c32_have_backup1)
			break;
		memcpy(&c32_backup2, s, sizeof(c32_backup2));	/* save caller */
		c32_load_state(s, &c32_backup1);		/* load 32-bit flat */
		c32_carry_gp(s, gp);				/* caller GP regs */
		/* EBX = target. SeaBIOS loads it with a 32-bit operand, so mask
		   to 32 bits rather than trusting the whole of RBX. */
		s->rip = gp[3] & 0xffffffff;
		/*
		 * Run the 32-bit function with interrupts disabled, matching
		 * SeaBIOS's own real-mode switch (transition32 does 'cli').
		 * The call32 targets (AHCI/USB/...) are polled I/O and never
		 * need interrupts; if IF stays set, a maskable IRQ - notably
		 * the ~55ms DOS timer tick when an OS drives INT13 from V86
		 * (Win98 compat mode, EMM386) - lands in SeaBIOS's POST IDT
		 * while the CPU is in 32-bit mode and wedges the transfer.
		 */
		s->rflags &= ~(u64)(1 << 9);			/* IF = 0 */
		c32_backup_a20 = smm_set_a20(1);
		call32_smm_in_flight = 1;
		/*
		 * Silence every SMI source except APMC for the 32-bit window;
		 * RETURN restores them. (APMC is dispatched first, so if another
		 * source is pending in the same SMI this disable still wins.)
		 */
		{
			u16 pmbase = get_pmbase();
			u32 smi_en = inl(pmbase + SMI_EN);
			c32_smi_en_saved = smi_en & C32_SMI_SRC_MASK;
			outl(smi_en & ~C32_SMI_SRC_MASK, pmbase + SMI_EN);
		}
		break;
	case CALL32SMM_RETURNID:
		c32_load_state(s, &c32_backup2);		/* restore caller */
		c32_carry_gp(s, gp);
		/*
		 * A RETURN always resumes a 16-bit context (real/V86/big-real),
		 * so the target in EBX is a segment offset below 64 KiB. SeaBIOS
		 * loads it with a 32-bit 'movl $off,%ebx'; if that ever executes
		 * with a 16-bit operand size it writes only BX and leaves a stale
		 * high word from the prior ENTER's flat target (BUILD_BIOS_ADDR |
		 * off). Resuming a V86 caller at that inflated RIP exceeds the
		 * 64 KiB segment limit and #GPs (seen as JemmEx exception 0D at
		 * F000:000Fxxxx when an OS drives INT13 from V86). Mask to the
		 * 16-bit offset the caller actually intends.
		 */
		s->rip = gp[3] & 0xffff;
		if (!c32_backup_a20)
			smm_set_a20(0);
		call32_smm_in_flight = 0;
		/* Restore the sources masked at ENTER. The SW-SMI timer among
		   them is a one-shot re-armed by this 0->1 edge. */
		if (c32_smi_en_saved) {
			u16 pmbase = get_pmbase();
			u32 smi_en = inl(pmbase + SMI_EN) & ~C32_SMI_SRC_MASK;
			outl(smi_en | c32_smi_en_saved, pmbase + SMI_EN);
			c32_smi_en_saved = 0;
		}
		break;
	}

	/*
	 * Drop the synchronous-I/O record now the request has been serviced.
	 * It is only valid for the instruction that raised this SMI, but the
	 * CPU leaves it in place, so a later SMI from an unrelated source would
	 * still present a save state that looks like a pending call32 request -
	 * and acting on that would redirect a CPU that never asked to be.
	 */
	s->io_misc_info &= ~(u32)1;
}

static void southbridge_smi_apmc(void)
{
	u8 reg8;
	static int chipset_finalized = 0;

	reg8 = apm_get_apmc();
	switch (reg8) {
	case APM_CNT_CALL32SMM:
		southbridge_smi_call32();
		break;
	case APM_CNT_FINALIZE:
		if (chipset_finalized) {
			printk(BIOS_DEBUG, "SMI#: Already finalized\n");
			return;
		}

		intel_pch_finalize_smm();
		intel_cpu_haswell_finalize_smm();

		chipset_finalized = 1;
		break;
	case APM_CNT_ACPI_DISABLE:
		disable_pm1_control(SCI_EN);
		break;
	case APM_CNT_ACPI_ENABLE:
		enable_pm1_control(SCI_EN);
		break;
	case APM_CNT_ROUTE_ALL_XHCI:
		usb_xhci_route_all();
		break;
	case APM_CNT_ELOG_GSMI:
		if (CONFIG(ELOG_GSMI))
			southbridge_smi_gsmi();
		break;
	case APM_CNT_SMMSTORE:
		if (CONFIG(SMMSTORE))
			southbridge_smi_store();
		break;
	}

	mainboard_smi_apmc(reg8);
}

static void southbridge_smi_pm1(void)
{
	u16 pm1_sts = clear_pm1_status();

	/* While OSPM is not active, poweroff immediately
	 * on a power button event.
	 */
	if (pm1_sts & PWRBTN_STS) {
		/* power button pressed */
		elog_gsmi_add_event(ELOG_TYPE_POWER_BUTTON);
		disable_pm1_control(-1);
		enable_pm1_control(SLP_EN | (SLP_TYP_S5 << 10));
	}
}

static void southbridge_smi_gpe0(void)
{
	clear_gpe_status();
}

static void southbridge_smi_swsmi_tmr(void)
{
	mainboard_smi_swsmi_tmr();
}

static void southbridge_smi_gpi(void)
{
	mainboard_smi_gpi(clear_alt_smi_status());

	/* Clear again after mainboard handler */
	clear_alt_smi_status();
}

static void southbridge_smi_mc(void)
{
	u32 reg32 = inl(get_pmbase() + SMI_EN);

	/* Are microcontroller SMIs enabled? */
	if ((reg32 & MCSMI_EN) == 0)
		return;

	printk(BIOS_DEBUG, "Microcontroller SMI.\n");
}

static void southbridge_smi_tco(void)
{
	u32 tco_sts = clear_tco_status();

	/* Any TCO event? */
	if (!tco_sts)
		return;

	// BIOSWR
	if (tco_sts & (1 << 8)) {
		u8 bios_cntl = pci_read_config8(PCH_LPC_DEV, BIOS_CNTL);

		if (bios_cntl & 1) {
			/*
			 * BWE is RW, so the SMI was caused by a
			 * write to BWE, not by a write to the BIOS
			 *
			 * This is the place where we notice someone
			 * is trying to tinker with the BIOS. We are
			 * trying to be nice and just ignore it. A more
			 * resolute answer would be to power down the
			 * box.
			 */
			printk(BIOS_DEBUG, "Switching back to RO\n");
			pci_write_config8(PCH_LPC_DEV, BIOS_CNTL, (bios_cntl & ~1));
		} /* No else for now? */
	} else if (tco_sts & (1 << 3)) { /* TIMEOUT */
		/* Handle TCO timeout */
		printk(BIOS_DEBUG, "TCO Timeout.\n");
	}
}

static void southbridge_smi_periodic(void)
{
	u32 reg32 = inl(get_pmbase() + SMI_EN);

	/* Are periodic SMIs enabled? */
	if ((reg32 & PERIODIC_EN) == 0)
		return;

	printk(BIOS_DEBUG, "Periodic SMI.\n");
}

static void southbridge_smi_monitor(void)
{
#define IOTRAP(x) (trap_sts & (1 << x))
	u32 trap_sts, trap_cycle;
	u32 mask = 0;
	int i;

	trap_sts = RCBA32(0x1e00); // TRSR - Trap Status Register
	RCBA32(0x1e00) = trap_sts; // Clear trap(s) in TRSR

	trap_cycle = RCBA32(0x1e10);
	for (i = 16; i < 20; i++) {
		if (trap_cycle & (1 << i))
			mask |= (0xff << ((i - 16) << 3));
	}

	/* IOTRAP(3) SMI function call */
	if (IOTRAP(3)) {
		if (gnvs && gnvs->smif)
			io_trap_handler(gnvs->smif); // call function smif
		return;
	}

	/* IOTRAP(2) currently unused
	 * IOTRAP(1) currently unused */

	/* IOTRAP(0) SMIC */
	if (IOTRAP(0)) {
		// It's a write
		if (!(trap_cycle & (1 << 24))) {
			printk(BIOS_DEBUG, "SMI1 command\n");
			(void)RCBA32(0x1e18);
			// data = RCBA32(0x1e18);
			// data &= mask;
			// if (smi1)
			//	southbridge_smi_command(data);
			// return;
		}
		// Fall through to debug
	}

	printk(BIOS_DEBUG, "  trapped io address = 0x%x\n",
	       trap_cycle & 0xfffc);
	for (i = 0; i < 4; i++)
		if (IOTRAP(i))
			printk(BIOS_DEBUG, "  TRAP = %d\n", i);
	printk(BIOS_DEBUG, "  AHBE = %x\n", (trap_cycle >> 16) & 0xf);
	printk(BIOS_DEBUG, "  MASK = 0x%08x\n", mask);
	printk(BIOS_DEBUG, "  read/write: %s\n",
	       (trap_cycle & (1 << 24)) ? "read" : "write");

	if (!(trap_cycle & (1 << 24))) {
		/* Write Cycle */
		printk(BIOS_DEBUG, "  iotrap written data = 0x%08x\n", RCBA32(0x1e18));
	}
#undef IOTRAP
}

typedef void (*smi_handler_t)(void);

static smi_handler_t southbridge_smi[32] = {
	NULL,			  //  [0] reserved
	NULL,			  //  [1] reserved
	NULL,			  //  [2] BIOS_STS
	NULL,			  //  [3] LEGACY_USB_STS
	southbridge_smi_sleep,	  //  [4] SLP_SMI_STS
	southbridge_smi_apmc,	  //  [5] APM_STS
	southbridge_smi_swsmi_tmr, //  [6] SWSMI_TMR_STS
	NULL,			  //  [7] reserved
	southbridge_smi_pm1,	  //  [8] PM1_STS
	southbridge_smi_gpe0,	  //  [9] GPE0_STS
	southbridge_smi_gpi,	  // [10] GPI_STS
	southbridge_smi_mc,	  // [11] MCSMI_STS
	NULL,			  // [12] DEVMON_STS
	southbridge_smi_tco,	  // [13] TCO_STS
	southbridge_smi_periodic, // [14] PERIODIC_STS
	NULL,			  // [15] SERIRQ_SMI_STS
	NULL,			  // [16] SMBUS_SMI_STS
	NULL,			  // [17] LEGACY_USB2_STS
	NULL,			  // [18] INTEL_USB2_STS
	NULL,			  // [19] reserved
	NULL,			  // [20] PCI_EXP_SMI_STS
	southbridge_smi_monitor,  // [21] MONITOR_STS
	NULL,			  // [22] reserved
	NULL,			  // [23] reserved
	NULL,			  // [24] reserved
	NULL,			  // [25] EL_SMI_STS
	NULL,			  // [26] SPI_STS
	NULL,			  // [27] reserved
	NULL,			  // [28] reserved
	NULL,			  // [29] reserved
	NULL,			  // [30] reserved
	NULL			  // [31] reserved
};

/**
 * @brief Interrupt handler for SMI#
 */
void southbridge_smi_handler(void)
{
	int i;
	u32 smi_sts;

	/* We need to clear the SMI status registers, or we won't see what's
	 * happening in the following calls.
	 */
	smi_sts = clear_smi_status();

	/* Call SMI sub handler for each of the status bits */
	for (i = 0; i < 31; i++) {
		if (smi_sts & (1 << i)) {
			if (southbridge_smi[i]) {
				southbridge_smi[i]();
			} else {
				printk(BIOS_DEBUG,
				       "SMI_STS[%d] occurred, but no "
				       "handler available.\n", i);
			}
		}
	}
}
