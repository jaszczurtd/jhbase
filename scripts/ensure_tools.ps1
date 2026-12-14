$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$sourceRoot = (Get-Item -LiteralPath (Join-Path $PSScriptRoot '..')).FullName
$toolsRoot = $env:JHBASE_TOOLS_ROOT
if (-not $toolsRoot) { $toolsRoot = Join-Path $sourceRoot '.build/tools' }
$bootstrap = Join-Path $PSScriptRoot 'bootstrap_tools.cmake'
$mode = 'install'
$cmake = 'cmake'
$git = 'git'
$jobs = ''
$nativeArguments = [System.Collections.Generic.List[string]]::new()

for ($i = 0; $i -lt $args.Count; $i++) {
    $argument = $args[$i]
    switch -CaseSensitive -Regex ($argument) {
        '^--check$' {
            $mode = 'check'
            $nativeArguments.Add($argument)
        }
        '^--help$' {
            & $cmake '-DJB_BOOTSTRAP_MODE=help' -P $bootstrap
            exit $LASTEXITCODE
        }
        '^(--tools-root|--cmake|--git|-j)$' {
            if ($i + 1 -ge $args.Count -or -not $args[$i + 1]) {
                [Console]::Error.WriteLine("$argument needs a value")
                exit 2
            }
            $i++
            switch -CaseSensitive ($argument) {
                '--tools-root' { $toolsRoot = $args[$i] }
                '--cmake' { $cmake = $args[$i] }
                '--git' { $git = $args[$i] }
                '-j' { $jobs = $args[$i] }
            }
        }
        '^-j.+' { $jobs = $argument.Substring(2) }
        default { $nativeArguments.Add($argument) }
    }
}
if ($jobs -and $jobs -cnotmatch '^[1-9][0-9]*$') {
    [Console]::Error.WriteLine('Invalid job count')
    exit 2
}

$toolsRoot = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($toolsRoot)
$cmake = (Get-Command -Name $cmake -CommandType Application | Select-Object -First 1).Source
$git = (Get-Command -Name $git -CommandType Application | Select-Object -First 1).Source
$nativeArguments.AddRange([string[]]@('--source-root', $sourceRoot,
    '--tools-root', $toolsRoot, '--cmake', $cmake, '--git', $git))
if ($jobs) { $nativeArguments.AddRange([string[]]@('-j', $jobs)) }

$native = & $cmake "-DJB_BOOTSTRAP_MODE=$mode" `
    "-DJB_BOOTSTRAP_JOBS=$jobs" "-Djb_git=$git" -P $bootstrap
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$program = Join-Path $sourceRoot $native
& $program @nativeArguments
if ($mode -eq 'check' -or $LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $cmake '-DJB_BOOTSTRAP_MODE=hooks' "-Djb_git=$git" -P $bootstrap
exit $LASTEXITCODE
