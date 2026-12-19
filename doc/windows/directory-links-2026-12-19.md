# Directory-link contracts, 19 December 2026

The coding-agent suite passes 49 tests on each of Windows ARM64, macOS and
Linux after the directory-link and Linux sandbox fixes below. The Windows run
uses the real standard account `A11PortTest`, session 1, normal CPU priority
and memory priority 5. These are source-tree tests; the updated wheel matrix
and its clean-account installed-package checks remain in progress.

## Directory links and result limits

The standard account cannot create a Windows symbolic link: the OS returns
error 1314. Directory-link fixtures use a junction when that specific error
occurs and record the actual link kind in JUnit properties. They continue to
use symbolic links where creation succeeds. The fixture does not grant a new
privilege or enable Developer Mode.

The first isolated installed-wheel run with complete fixtures reports
135 passed and two failed tests. Every loaded implementation module resolves
inside the relocated wheel (`escaped_modules` is empty). Git for Windows
follows a junction during its search fallback, exposing matches from a linked
directory that the other backends exclude. With a one-match limit, unwanted
matches fill the cap and hide a real later file.

Search now examines bounded Git results for symbolic links and Windows
junctions. It adds literal Git pathspec exclusions and repeats the query before
applying the result cap. Each repetition must exclude another link; a backend
that ignores an existing exclusion returns an error. Metadata is cached only
for that request. There is no timer, background watcher or polling wait.

The corresponding file-listing regression also fails on POSIX: Git lists a
directory symlink itself, and the former result conversion resolves it into a
directory reported as a file. The listing fallback now applies the same link
exclusions on POSIX. Native POSIX Git search keeps its existing path.

Two new regressions put excluded directory-link content ahead of a real file
and request a one-result limit. Search and listing must return the real file
without a false truncation flag. The existing fallback, Unicode/literal text,
dependency exclusion and linked-project patch tests remain covered.

## Linux control

The initial real Linux run reports 38 passed and 11 failed coding-agent tests.
Ripgrep is absent, and Landlock grants `/dev/null` read access but rejects Git's
read/write open. Ripgrep 14.1.0-1 is installed from the configured Ubuntu
repository. The sandbox grants read/write access to the null device, with a
native process regression under a read-only workspace.

The remaining failure reads a fixture credential from a home directory beneath
the default shared `/tmp` grant. Linux Landlock grants are additive: the broad
scratch grant also permits that home directory. Default Linux scratch roots
now omit ancestors of the current canonical home directory. Explicit workspace
and process grants retain their meaning. The existing real confined-process
credential test then passes without changing its assertions.

Actual controls after these changes:

| Check | Result |
| --- | --- |
| Windows standard-user coding-agent suite | 49 passed, 5.26 s |
| macOS coding-agent suite | 49 passed, 3.63 s |
| Linux coding-agent suite | 49 passed, 1.12 s |
| Linux native CTest | 20/20 passed, 14.36 s |

Windows evidence is retained under `git-links-source-green-2` and
`wheel-arm64-installed-standard-5` on the validation host. Linux JUnit files
are `a11-git-link-linux-{1,2,3}.xml` and
`a11-linux-scratch-native-all-1.xml` in its isolated validation directory.
The installed-package run's failures remain evidence; they do not establish
support for that checkpoint wheel.
