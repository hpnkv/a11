$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$root = 'C:\whim-port-20261218'
$source = Join-Path $root 'a11'
$env:A11_LLVM_ROOT = "$root\tools\llvm-21.1.8"
$env:A11_WINDOWS_RUST_ROOT = $root
$gitRoot = "$root\tools\git-2.98-arm64-v2"
$tests = '^(a11_core_test|a11_process_contract_test|a11_sandbox_process_test|a11_io_search_test|a11_flow_actions_test|a11_flow_cli_contract|windows_context_lifecycle_test|fiber_introspect_test)$'
foreach ($architecture in @('arm64', 'x64')) {
    $env:A11_DEPS_PREFIX = "$root\deps-$architecture"
    $env:A11_PYTHON_ROOT = "$root\python-$architecture\python"
    . "$source\scripts\enter_windows_toolchain.ps1" -Architecture $architecture
    $preset = "windows-$architecture-python-dev"
    $directory = "$root\cleanup-validation-$architecture-3"
    if (Test-Path -LiteralPath $directory) { throw 'Use a new verification directory.' }
    New-Item -ItemType Directory -Path $directory | Out-Null
    $cmake = (Get-Command cmake.exe -CommandType Application | Select-Object -First 1).Source
    $timer = [Diagnostics.Stopwatch]::StartNew()
    Push-Location $source
    try {
        $process = Start-Process $cmake `
            -ArgumentList @('--build', '--preset', $preset, '--parallel', '4') `
            -NoNewWindow -PassThru -RedirectStandardOutput "$directory\build.log" `
            -RedirectStandardError "$directory\build.err"
        try {
            $handle = $process.Handle
            if ($handle -eq [IntPtr]::Zero) { throw 'Build process handle is missing.' }
            $process.WaitForExit()
            $timer.Stop()
            $code = $process.ExitCode
            if ($null -eq $code) { throw 'Build process did not report an exit code.' }
        } finally { $process.Dispose() }
    } finally { Pop-Location }
    [ordered]@{
        preset = $preset; exitCode = $code; wallTicks = $timer.ElapsedTicks
        frequency = [Diagnostics.Stopwatch]::Frequency
    } | ConvertTo-Json | Set-Content -Encoding UTF8 "$directory\build-invocation.json"
    Get-Content -LiteralPath "$directory\build.log" -Tail 8
    if ($code) { throw "Retained build failed: $code" }
    & "$source\scripts\windows\test-native.ps1" -Preset $preset `
        -GitRoot $gitRoot -OutputDirectory "$directory\native" -TestsRegex $tests
    if ($LASTEXITCODE) { throw "Retained native tests failed: $LASTEXITCODE" }
}

