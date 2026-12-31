/*
 * wake.asl -- a q35's chipset kept across S3 (project.md section 4.11,
 * Sleep). qemu resets it as the machine wakes and SeaBIOS puts back none of
 * it: the power management ports unmapped, so that the guest neither sleeps
 * a second time nor powers itself off, the PCI Express window closed and
 * the interrupt routes gone. Every system calls _PTS as it goes to sleep
 * and _WAK as it wakes. Added to the guest's tables by `-acpitable`;
 * wake_aml.h is this compiled, `make wake-aml` where iasl is installed.
 */
DefinitionBlock ("", "SSDT", 2, "HULL", "Q35WAKE", 0x00000001)
{
	/* qemu's names for 00:00.0, the host bridge, and 00:1f.0, the LPC. */
	External (\_SB.PCI0.S00, DeviceObj)
	External (\_SB.PCI0.SF8, DeviceObj)

	Scope (\_SB.PCI0.S00)
	{
		OperationRegion (HULC, PCI_Config, 0x60, 0x08)
		Field (HULC, DWordAcc, NoLock, Preserve)
		{
			PXLO, 32,           /* PCIEXBAR, its enable in the low half */
			PXHI, 32
		}
	}
	Scope (\_SB.PCI0.SF8)
	{
		OperationRegion (HULC, PCI_Config, 0x40, 0xB4)
		Field (HULC, DWordAcc, NoLock, Preserve)
		{
			PMBA, 32,           /* PMBASE */
			Offset (0x20),
			PIR1, 32,           /* the PIRQs' routes, A to D */
			Offset (0x28),
			PIR2, 32,           /* and E to H */
			Offset (0xB0),
			RCBA, 32
		}
		Field (HULC, ByteAcc, NoLock, Preserve)
		{
			Offset (0x04),
			ACNT, 8             /* ACPI_CNTL, PMBASE's enable */
		}
	}
	/* The ports PMBASE maps, where qemu's FADT has them. */
	OperationRegion (\HULP, SystemIO, 0x0600, 0x30)
	Field (\HULP, WordAcc, NoLock, Preserve)
	{
		Offset (0x02),
		PM1E, 16,
		PM1C, 16
	}
	Field (\HULP, ByteAcc, NoLock, Preserve)
	{
		Offset (0x28),
		GPE0, 8,
		GPE1, 8
	}
	/* What each held as the guest went to sleep. */
	Name (\HULS, Package (0x0A) { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 })

	Method (\_PTS, 1, Serialized)
	{
		If ((Arg0 == 0x03))
		{
			\HULS [0x00] = \_SB.PCI0.S00.PXLO
			\HULS [0x01] = \_SB.PCI0.S00.PXHI
			\HULS [0x02] = \_SB.PCI0.SF8.PMBA
			\HULS [0x03] = \_SB.PCI0.SF8.ACNT
			\HULS [0x04] = \_SB.PCI0.SF8.PIR1
			\HULS [0x05] = \_SB.PCI0.SF8.PIR2
			\HULS [0x06] = \_SB.PCI0.SF8.RCBA
			\HULS [0x07] = PM1E
			\HULS [0x08] = GPE0
			\HULS [0x09] = GPE1
		}
	}

	Method (\_WAK, 1, Serialized)
	{
		If ((Arg0 == 0x03))
		{
			\_SB.PCI0.S00.PXHI = DerefOf (\HULS [0x01])
			\_SB.PCI0.S00.PXLO = DerefOf (\HULS [0x00])
			\_SB.PCI0.SF8.PMBA = DerefOf (\HULS [0x02])
			\_SB.PCI0.SF8.ACNT = DerefOf (\HULS [0x03])
			\_SB.PCI0.SF8.PIR1 = DerefOf (\HULS [0x04])
			\_SB.PCI0.SF8.PIR2 = DerefOf (\HULS [0x05])
			\_SB.PCI0.SF8.RCBA = DerefOf (\HULS [0x06])
			PM1C = (PM1C | One)      /* SCI_EN: the guest had ACPI on */
			PM1E = DerefOf (\HULS [0x07])
			GPE0 = DerefOf (\HULS [0x08])
			GPE1 = DerefOf (\HULS [0x09])
		}
		Return (Package (0x02) { Zero, Zero })
	}
}
