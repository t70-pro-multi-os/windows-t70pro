# T70 SPM diagnostics

The existing WoA collector reads the last completed start record and the
last failure in each device power direction. Start stages: 1 already
started/local admission, 2 lower START IRP, 3 resources/provider start,
4 publication, 5 completed. Publication detail: 1 CONN, 2 MFG, 3 CAM,
4 VCODEC, 5 MD. A successful start resets publication detail to 0.

Suspend (D3) / resume (D0) failure stages: 1 local fence or suspend,
2 lower power IRP, 3 local resume after lower completion. A failed lower D3
has a separate rollback status from the existing local resume. Status
0x00000103 indicates rollback was not run. The latest failure survives
following successful transitions when registry data is eventually flushed.
Records may be from an earlier boot; successful runtime state changes are
only logged to the debugger. Driver power callbacks do not call ZwFlushKey
or initiate a new hardware operation for logging.

Correlate the report with the System event sleep/wake timeline. A D0
success alone or a sleep event does not prove the platform entered its
lowest-power state.
