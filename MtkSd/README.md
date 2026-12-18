# SD power PRM close policy (0.2.15.2)

The Windows PRM module pin and the firmware SD power lease have distinct
lifetimes. SD always attempts to return the former before reporting a successful
transaction; a legitimate firmware rail lease can remain held. Only statuses
that explicitly refuse execution permit retrying the unlock. Contention has
the existing 50 ms budget plus an explicit attempt limit. Interface inaccessible
gets at most one immediate retry and cannot delay boot waiting for PRM to open.

After a refused unlock, the next live power call must close the recorded pin
before it can start any other rail request. The passive slot Cleanup callback
also attempts a close-only drain even when DMA or the SD clock blocks rail-off.
A failed close is never reported as success. After an ambiguous unlock error
the driver quarantines rail operations and does not try to unlock since Windows
may already have granted the module to a sibling. Exhausted refusals are not
proof of an unowned lock. No force-unlock, new waits in SDPORT Save/RestoreContext,
nor PRM work in the crash-dump path.

The existing offline MtkSd slot record includes a power close note with the
unmodified Windows status: value `0x53504C01` means known pin retained,
`0x53504C02` means ambiguous ownership. This is separate from PMIC response
Busy, rail adoption/fallback, or any evidence about the holder of another
driver's lock.
