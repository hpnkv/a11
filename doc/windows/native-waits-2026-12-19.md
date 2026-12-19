# Native Windows wait measurements, 19 December 2026

`windows_native_wait_bench` measures Windows kernel waits independently of
Thread, Boost.Context and Python. It records integer QPC ticks, subtracts
timestamps before conversion, and emits JSON only after measurement. One native
responder thread services event round trips. Timer waits block indefinitely on
one reusable timer handle per measurement group. External supervision bounds
each benchmark process to 30 seconds.

Host: Windows 11 Pro build 26300, ARM64, four virtual CPUs, 12 GiB RAM,
Parallels. QPC frequency: 24,000,000 Hz. Compiler: LLVM 21.1.8, optimized Release.
No affinity, priority, spinning, boot-clock or machine power-plan changes apply.

Each process measures 64 event round trips and 64 waits per timer kind and
duration: 1, 2, 10 and 20 ms. Policies run in alternating order across three
trials. `period` requests `timeBeginPeriod(1)` with a matching `timeEndPeriod(1)`;
`honor` disables the process's `IGNORE_TIMER_RESOLUTION` power policy.

Actual 20 ms high-resolution timer **lateness**, in milliseconds:

| Policy | Trial medians | Trial p95 values |
| --- | --- | --- |
| Default | 2.874, 2.390, 3.084 | 10.280, 11.055, 10.157 |
| Period | 2.727, 2.433, 2.710 | 10.170, 9.340, 10.146 |
| Honor | 2.477, 0.642, 3.450 | 10.167, 10.066, 10.175 |
| Period + honor | 4.093, 4.075, 3.116 | 10.187, 10.182, 10.088 |

Event round-trip medians range from 4.958 to 29.375 microseconds across these
12 processes. Every process returns to its starting handle count, 79 or 80.
The period request improves ordinary timers, but does not consistently improve
high-resolution timers. These results do not justify adding a timer-resolution
request to the runtime.

A separate four-policy ETW run records ReadyThread, context-switch, DPC and ISR
events without periodic CPU sampling. The trace reports 125,760 events and zero
lost events. All 2,048 timer samples match a ReadyThread event between timer
arming and wait return. The QPC-to-UTC reference drift is 1.0–1.4 microseconds
per process. Default-policy 20 ms high-resolution waits show:

| Interval | Median | p95 |
| --- | --- | --- |
| Requested deadline to first ReadyThread | 2.666 ms | 10.123 ms |
| First ReadyThread to wait return | 41.5 us | 183.4 us |

Most measured lateness precedes thread readiness. This distinguishes it from
A11 dispatch delay, but does not distinguish Windows timer handling from
virtual timer delivery. The per-sample deadline uses the timestamp after the
arming call; the actual kernel deadline can be earlier by the arming cost.
Readiness-to-return includes OS dispatch, preemption and the wait-return path.
The analyzer uses the first readiness event and does not infer undocumented
CSwitch version-5 binary fields absent from the installed exporter schema.

An earlier native three-process baseline with finite five-second wait timeouts
measures 20 ms high-resolution median lateness of 1.011875–1.286375 ms and p95
of 5.155792–5.224875 ms. The current probe uses indefinite object waits. The
different runs are separate observations; no causal claim about the timeout
value follows from them. Older 55–75 ms observations overlap a confined child
cleanup defect and do not establish a VM timer problem.

Reproduce from a provisioned ARM64 developer shell:

```powershell
cmake --build --preset windows-arm64-fibers-release --target windows_native_wait_bench
.\scripts\windows\measure-native-waits.ps1 `
  -Executable .\cmake-build-windows-arm64-fibers-release\cpp\thread\windows_native_wait_bench.exe `
  -EvidenceDirectory C:\evidence\native-wait-policy -Trials 3
```

For a separate elevated trace run, add `-Trace -Trials 1` and use a new evidence
directory. The script starts and stops its own uniquely named WPR instance.
Export and correlate it with:

```powershell
tracerpt C:\evidence\trace\native-waits.etl -of XML -lr `
  -o C:\evidence\trace\events.xml -summary C:\evidence\trace\summary.txt -y
python .\scripts\windows\analyze_native_waits.py C:\evidence\trace C:\evidence\trace\events.xml
```

Check the exporter summary for lost events before interpreting a trace.
Raw integer samples, process summaries and correlated results are retained in
`evidence/native-waits-2026-12-19/`. Full host traces remain outside the checkout.
The host evidence directories are `C:\whim-port-20261218\native-wait-policy-2`
and `C:\whim-port-20261218\native-wait-trace-1`.

[Microsoft's timestamp guidance](https://learn.microsoft.com/en-us/windows/win32/sysinfo/acquiring-high-resolution-time-stamps)
recommends QPC for interval measurement; its resolution does not promise a
thread wake-up bound. The
[timer-resolution documentation](https://learn.microsoft.com/en-us/windows/win32/api/timeapi/nf-timeapi-timebeginperiod)
describes process requests, Windows 11 visibility policy and power costs.
[Bruce Dawson's timer article](https://randomascii.wordpress.com/2020/10/04/windows-timer-resolution-the-great-rule-change/)
also reports effects with high-resolution waitable timers.

## ARM64 instruction feasibility

`windows_arm_wait_probe` executes isolated instructions under Windows structured
exception handling. Only illegal-instruction and privileged-instruction faults
are recorded as probe results. The supervisor bounds the process to five
seconds. It makes one instruction call per sample; it does not retry early
returns until the requested deadline.

The native ARM64 limited-token desktop run (`arm-wait-desktop-2`) and the CMake
build run (`arm-wait-cmake-1`) both observe:

| Operation | Actual result |
| --- | --- |
| Read `CNTVCT_EL0`, `CNTFRQ_EL0` | Succeeds; virtual counter frequency 24 MHz |
| Read `ID_AA64ISAR2_EL1` from user mode | Illegal-instruction exception `0xc000001d` |
| Single `WFE` | Returns immediately |
| Single `WFI` | Returns in approximately 1 us |
| `WFET`, 1 ms and 20 ms future deadlines | All 128 calls return early; median two QPC ticks, approximately 83 ns |
| `WFIT`, 1 ms and 20 ms future deadlines | All 128 calls return early; median 22–23 QPC ticks, approximately 0.92–0.96 us |

The disassembly contains `wfe` (`d503205f`), `wfi` (`d503207f`), `wfet x0`
(`d5031000`) and `wfit x0` (`d5031020`). The probe therefore measures the
intended instructions. Successful execution alone does not establish an
effective timed wait or identify which layer causes an early return. No useful
timed suspension is observed in these Windows runs. Repeated immediate returns
would require polling to reach a deadline; no instruction-based runtime wait
backend is added.

`WFET` and `WFIT` are part of Arm's
[FEAT_WFxT](https://support.arm.com/documentation/ddi0487/mb/-Part-A-Arm-Architecture-Introduction-and-Overview/-Chapter-A2-A-profile-Architecture-Extensions/-A2-2-Armv8-A-architecture-extensions/-A2-2-8-The-Armv8-7-architecture-extension?lang=en).
They use absolute `CNTVCT_EL0` thresholds. OS and hypervisor controls can trap
low-power entry; `WFE` and `WFI` can also complete without a wake-up event.
See Arm's [EL0 trap controls](https://support.arm.com/documentation/ddi0601/2026-03/AArch64-Registers/SCTLR-EL1--System-Control-Register--EL1-).
These instructions do not themselves transfer the application thread into the
Windows scheduler's blocked state.

Build and run the diagnostic from the provisioned ARM64 Clang shell:

```powershell
cmake --build --preset windows-arm64-fibers-release --target windows_arm_wait_probe
.\scripts\windows\probe-arm-waits.ps1 `
  -Executable .\cmake-build-windows-arm64-fibers-release\cpp\thread\windows_arm_wait_probe.exe `
  -EvidenceDirectory C:\evidence\arm-waits
```

The output files in `evidence/native-waits-2026-12-19/` retain both runs. A zero
process exit code means the diagnostic completed; inspect early-return counts
and exceptions to assess actual behavior.
