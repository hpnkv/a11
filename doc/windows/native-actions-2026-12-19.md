# Native action and filesystem validation, 19 December 2026

Both Windows architectures build the complete configured native runtime,
including Python, Redis, SQLite, HTTP/WebSocket, WebRTC and audio. The latest
visible desktop runs use normal CPU and memory priority:

| Execution | CTest entries passed | GoogleTest passed | Failed | Skipped | Duration |
| --- | ---: | ---: | ---: | ---: | ---: |
| Native ARM64, run 5 | 20/21 | 1,702 | 1 | 1 | 40.53 s |
| x64 through ARM64 emulation, run 1 | 21/21 | 1,703 | 0 | 1 | 66.18 s |

Each matrix contains 1,704 GoogleTest cases across 20 binaries, plus the
provisioning CTest entry. The ARM64 failure remains
ThreadExecutorTest.TimersRegisteredInDecreasingOrderRunOnTime. Its existing
25 ms bound and Thread scheduler remain unchanged. The x64 run passes that
case; it does not establish native x64 processor performance.

The latest builds include the [audio fixes](audio-2026-12-19.md) and the shared
expired-source deadline regression described in the
[Python validation](python-2026-12-19.md). All filesystem, process, sandbox,
networking, Redis, SQLite, Flow and audio entries pass on both architectures.

The skipped HTTP cache metadata test uses POSIX search permissions. Windows
chmod does not establish the corresponding access restriction. It supplies no
evidence for the Windows denied-metadata case.

Flow filesystem actions preserve native filename bytes on both hosts. Windows
UTF-16 filenames with an unpaired surrogate use WTF-8 for the opaque byte
spelling; ordinary Unicode paths keep ordinary UTF-8. POSIX names retain their
native bytes. JSON rejects an unencodable name with INVALID_ARGUMENT and a
MessagePack hint. MessagePack listing and raw path chunks round-trip the same
name into read_file and write_file. Missing-file and denied-root statuses remain
valid Unicode for Python exceptions. Strict UTF-8 validation elsewhere remains
unchanged.

The native Windows regression creates an actual unpaired-surrogate NTFS name
and replaces its bytes atomically. Python exercises listing, read, write, missing
file and root denial with both ordinary Unicode and opaque native names. Both
cases pass on Windows (0.09 s) and Linux (0.05 s). On macOS, the Unicode case
passes and the native filesystem rejects the opaque fixture; that case skips.

Confined Windows process creation requires the names SystemRoot and LOCALAPPDATA
in the environment block. A11 adds empty entries only when a confined launch
omits them. It preserves explicit entries and clears inherited caller values.
Windows can rewrite LOCALAPPDATA to its process-container path. An eight-case
launch matrix isolates the environment dependency from working-directory choice;
a further thirteen-variable matrix identifies LOCALAPPDATA, and a final native
GDI probe launches successfully with both required values empty. The native
regression checks that SystemRoot, PATH and LOCALAPPDATA do not expose inherited
caller values. No filesystem grants are added for this workaround.

All 97 Flow native action cases pass on Windows, including actual read/write
confinement and network behavior. Native fixtures use the built process helper
for executable relocation, environment, read and write operations. Shell utility
fixtures require the provisioned portable Git usr/bin directory in the test
process PATH. Product executable resolution remains normal child PATH lookup.
Linux's full 20-entry CTest suite passes in 14.34 seconds; macOS's two focused
Flow/sandbox entries pass in 2.72 seconds.

The isolated timer test fails nine of ten repetitions. A standalone C++ raw
Windows probe subsequently measures 20 ms high-resolution timer lateness of
6.002 ms median, 113.690 ms p95 and 162.124 ms maximum, while event round trips
remain 12.625 us median. A separate raw ctypes control at 120/60/10 ms deadlines
also observes large late returns with one and four waiters, using both single-
and multiple-object waits; its handle count returns from 114 to 114. These runs
contain no A11 scheduler. They establish an independent Windows wait problem
under the measured conditions; they do not locate its cause within Windows or
the virtual host. The scheduler and existing 25 ms regression bound remain
unchanged. Earlier wait-policy measurements are separate observations.

The test runner subsequently exposes an unintended Task Scheduler background
priority. It now selects task priority 4 and checks actual normal CPU and memory
priority. Both normal-CPU/medium-memory and normal-CPU/normal-memory isolated
timer repetitions still fail. This automation correction is not a timer fix.

A new normal-CPU trace retains all four timer policies. At 20 ms, default
high-resolution waits show 9.023 ms median lateness and 73.546 ms p95. Period,
honor-resolution and combined policies show p95 values of 131.188, 142.196 and
121.648 ms respectively. The default deadline-to-readiness p95 is 73.382 ms;
readiness-to-return p95 is 3.270 ms. These runs use memory priority 3, now recorded
in probe metadata. The separate memory-priority-5 timer regression also fails.
The exporter records 177,909 events and zero lost events, and all 2,048 timer
samples correlate with readiness events. The trace still does not distinguish
Windows timer delivery from virtualization. Raw samples, the exporter summary,
correlated results and the latest full native test reports are retained in
`evidence/native-actions-2026-12-19/`.
