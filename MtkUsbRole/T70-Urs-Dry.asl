// SPDX-License-Identifier: BSD-2-Clause-Patent
// ACPICA fixture for the T70 role client. Both new devices are absent.
DefinitionBlock ("", "SSDT", 2, "TECLST", "T70URTST", 2)
{
    External (\_SB.I2C6, DeviceObj)
    External (\_SB.GPO0, DeviceObj)
    External (\_SB.BAT0.CPIN, MethodObj)
    External (\_SB.USB0.MCLK, MethodObj)
    External (\_SB.USB0.MGON, MethodObj)
    External (\_SB.USB0.MHRD, MethodObj)
    External (\_SB.USB0.MROU, MethodObj)

    Scope (\_SB)
    {
#define T70_USB_ROLE_STA Zero
#include "../../Silicium-ACPI/Platforms/Teclast/t70pro/UsbRoleDevices.asi"
    }
}
