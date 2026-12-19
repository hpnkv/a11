# Windows notification audit, 18 December 2026

Windows provisioning and test supervision use blocking notifications:

| Operation | Mechanism |
| --- | --- |
| Dependency prefix ownership | Named kernel mutex, with an acquisition deadline and abandoned-owner recovery |
| Desktop or standard-user task result | Directory change notification and a kernel event, armed before task launch |
| Test process and descendant termination | Retained process handles and process-exit waits |
| Benchmark termination and peak memory | Process-exit wait, then kernel peak working-set and commit counters |
| Python CLI pipe readiness | Blocking buffered pipe read on a helper thread and an event |

The native process implementation registers process-exit callbacks, including
for retained descendants. Its zero-time handle checks run after notifications;
they do not run on a periodic timer. Runtime shutdown uses atomic wait/notify.
The Windows worker park waits on a wake event and a one-shot deadline timer.
Native TLS verification returns through libuv worker completion callbacks.
The audit found no additional Windows periodic waits in these native paths.

The desktop timeout regression exposed surviving descendants after a scheduled
task stop. Each task wrapper now joins a nested Windows Job Object with
`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` before executing the test body. Its
non-inheritable job handle remains owned by the wrapper until process exit.
The job therefore cleans up descendants on both normal and forced wrapper exit.

Actual checks on Windows 11 ARM64:

| Check | Result | Evidence under `C:\whim-port-20261218` |
| --- | --- | --- |
| Atomic publication before/concurrent with waiting, timeout followed by publication, kernel counters after process exit | 64 publication cases passed | `notifications-test-3` |
| Interactive standard token, screenshot, exit-7 rejection, five-second timeout, child/grandchild cleanup, task cleanup | Passed | `desktop-notifications-2` |
| Clean standard-user private files and public control, in both account directions | Passed | `privacy-notifications-2` |
| CLI streaming, cancellation, anonymous pipes and console input | 64 passed, no skips, 4.57 s | `python-flow-cli-notifications-1.log` and `.xml` |
| Offline dependency provisioning through the mutex path | Passed | Existing ARM64 prefix, `-Components 'boost alsa' -NoDownload ON` |
| Complete benchmark runner with kernel peak accounting | Both backends built; 4/4 CTest suites and one benchmark trial passed for each | `contexts-notifications-1` |

The unchanged POSIX readiness path also passed all 64 CLI tests on macOS in
3.45 s (`/tmp/a11-macos-notifications-flow-1.xml`). Test fixture sleeps model
idle processes for termination; they do not probe for readiness. These checks
cover the notification changes and do not establish complete Windows support.
The benchmark-runner check overlapped a separate build and is functional
validation, rather than a controlled performance comparison.
A subsequent three-trial run (`contexts-notifications-2`) rejected the fcontext
suite after the existing decreasing-deadline timer regression measured
54.958 ms and 63.2444 ms lateness against its 25 ms bound. Its other three
suites and three benchmark processes passed. This timing failure remains under
investigation; the runner retained the failure and did not proceed to WinFib.

Reproduce notification and desktop supervision checks with:

```powershell
.\scripts\windows\test-notifications.ps1 -OutputDirectory C:\evidence\notifications
..\whim\tests\windows\desktop_runner_test.ps1 -OutputDirectory C:\evidence\desktop
```

Run the notification script in a fresh PowerShell process. Each evidence
directory must be new. The desktop check requires a logged-in desktop session.
