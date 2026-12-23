# Licenses

Two licenses apply, by file.

* Files whose first lines carry SPDX-License-Identifier: GPL-2.0-only are
  ports of GPLv2-only Linux kernel sources: the CCCI/CCIF modem transport
  and the tests that drive it. Today:
  * MtkBattery/BatteryCore.c
  * MtkBattery/BatteryCoreTest.c
  * MtkBattery/Driver.c
  * MtkBattery/StockProfile.h
  * MtkCamera/Sensors/MtkSensorTables.c
  * MtkCamera/Sensors/MtkSensorTables.h
  * MtkCamera/Sensors/SensorInfo.h
  * MtkSpm/MdDirect.c
  * MtkSpm/MdDirect.h
  * MtkWwan/CcciCcifCore.c
  * MtkWwan/CcciCcifCore.h
  * MtkWwan/CcciCcifResources.c
  * MtkWwan/CcciCcifResources.h
  * MtkWwan/CcciNet.c
  * MtkWwan/CcciNet.h
  * MtkWwan/CcciRing.c
  * MtkWwan/CcciRing.h
  * MtkWwan/CcifHif.c
  * MtkWwan/CcifHif.h
  * MtkWwan/DpmaifBatCore.c
  * MtkWwan/DpmaifBatCore.h
  * MtkWwan/DpmaifBatCoreTest.c
  * MtkWwan/DpmaifDescriptor.c
  * MtkWwan/DpmaifDescriptor.h
  * MtkWwan/DpmaifDma.h
  * MtkWwan/DpmaifHwCore.c
  * MtkWwan/DpmaifHwCore.h
  * MtkWwan/DpmaifHwCoreTest.c
  * MtkWwan/DpmaifLayout.c
  * MtkWwan/DpmaifLayout.h
  * MtkWwan/DpmaifLayoutTest.c
  * MtkWwan/DpmaifResources.c
  * MtkWwan/DpmaifResources.h
  * MtkWwan/DpmaifResourcesTest.c
  * MtkWwan/DpmaifRing.c
  * MtkWwan/DpmaifRing.h
  * MtkWwan/DpmaifRingTest.c
  * MtkWwan/DpmaifSgCore.c
  * MtkWwan/DpmaifSgCore.h
  * MtkWwan/DpmaifSgCoreTest.c
  * MtkWwan/DpmaifTxPacket.c
  * MtkWwan/DpmaifTxPacket.h
  * MtkWwan/DpmaifTxPacketTest.c
  * MtkWwan/DpmaifWdmDma.c
  * MtkWwan/DpmaifWdmDma.h
  * MtkWwan/LkCcciTags.c
  * MtkWwan/LkCcciTags.h
  * MtkWwan/MdBoot.c
  * MtkWwan/MdBoot.h
  * MtkWwan/MdCcb.c
  * MtkWwan/MdCcb.h
  * MtkWwan/MdException.c
  * MtkWwan/MdException.h
  * MtkWwan/MdPower.c
  * MtkWwan/MdPower.h
  * MtkWwan/MdRuntime.c
  * MtkWwan/MdRuntime.h
  * MtkWwan/MdSmem.c
  * MtkWwan/MdSmem.h
  * MtkWwan/MdmPlatform.c
  * MtkWwan/Tests/CcifHifTest.c
  * MtkWwan/Tests/LkCcciTagsTest.c
  * MtkWwan/Tests/MdBootTest.c
  * MtkWwan/Tests/MdCcbTest.c
  * MtkWwan/Tests/MdExceptionTest.c
  * MtkWwan/Tests/MdPowerTest.c
  * MtkWwan/Tests/MdSmemFailureTest.c

* Everything else is BSD-2-Clause-Patent.

The GPL files are compiled into the same driver binaries as the rest, so a
binary that includes them is distributed as a whole under GPL-2.0-only, and
the BSD statement applies to the remaining sources. When a file moves
between the two sides, re-check its header and this list.
