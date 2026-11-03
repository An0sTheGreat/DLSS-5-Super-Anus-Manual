# NR runtime-compatibility regression (needs an NVIDIA RTX 50 GPU).
# Runs the integrated FrameGen/NR fixture for one add-on candidate on every runtime
# folder given (each holds nvngx_dlss.dll + nvngx_dlssnr.dll), plus the ReShade-proxy
# contract probe. Fails on any crash dump, missing summary or failing probe case.
# Example:
#   .\scripts\test\test-nr-runtime-compat.ps1 -Candidate build\manager-1.1.4-addon\renodx-dlss5-super-anus.addon64 `
#     -Runtimes build\nr-runtimes\nv3109,build\nr-runtimes\sf3108 -ReShadeDll <game>\dxgi.dll -FixtureIni <ReShade.ini>
param(
    [Parameter(Mandatory=$true)][string]$Candidate,
    [Parameter(Mandatory=$true)][string[]]$Runtimes,
    [Parameter(Mandatory=$true)][string]$ReShadeDll,
    [Parameter(Mandatory=$true)][string]$FixtureIni)
$ErrorActionPreference = 'Stop'
$root = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
$failures = @()
$cases = @(
    @{ Name='rec';    Env=@{}; Scale=0 },
    @{ Name='mp3-50'; Env=@{NR_TEST_MULTIPASS_STRESS='3'}; Scale=50 },
    @{ Name='mp2-150';Env=@{NR_TEST_MULTIPASS_STRESS='2'}; Scale=150 },
    @{ Name='toggle'; Env=@{NR_TEST_MULTIPASS_STRESS='3'; NR_TEST_PASS_TOGGLE='1'}; Scale=75 },
    @{ Name='knobs';  Env=@{NR_TEST_MULTIPASS_STRESS='2'; NR_TEST_RECOVERY_PRESSURE='1'}; Scale=0 })
foreach ($runtime in $Runtimes) {
    $label = Split-Path -Leaf $runtime
    foreach ($case in $cases) {
        $relative = "build\framegen-fixture-compat-$label-$($case.Name)"
        $directory = Join-Path $root $relative
        if (Test-Path -LiteralPath $directory) { Remove-Item -LiteralPath $directory -Recurse -Force }
        New-Item -ItemType Directory -Path $directory | Out-Null
        Copy-Item -LiteralPath $FixtureIni -Destination (Join-Path $directory 'ReShade.ini')
        foreach ($k in $case.Env.Keys) { [Environment]::SetEnvironmentVariable($k, $case.Env[$k]) }
        try {
            $arguments = @{ Directory=$relative; Recovery=$true; Candidate=$Candidate; RuntimeDir=(Resolve-Path $runtime).Path; ReShadeDll=$ReShadeDll }
            if ($case.Scale) { $arguments.InitialScale = $case.Scale }
            & (Join-Path $root 'tools\run-framegen-fixture.ps1') @arguments *> $null
        } catch { } finally { foreach ($k in $case.Env.Keys) { [Environment]::SetEnvironmentVariable($k, $null) } }
        $summary = Get-Content -LiteralPath (Join-Path $directory 'host.out') -ErrorAction SilentlyContinue |
            Select-String -Pattern '^(Multipass stress:|Upstream routing:)'
        $crashed = Test-Path -LiteralPath (Join-Path $directory 'dlss5-feed-crash.dmp')
        $ok = $summary -and -not $crashed
        "{0,-8} {1,-8} {2}" -f $label, $case.Name, $(if ($ok) { 'PASS' } else { "FAIL (crash=$crashed)" })
        if (-not $ok) { $failures += "$label/$($case.Name)" }
    }
}
# ReShade-proxy domain, matching the add-on rule: NVIDIA-signed builds record into the proxy
# list; the SF repack (hash-mismatched signature) keeps the native list.
$probeRoot = Join-Path $root 'build\nr-contract'
foreach ($runtime in $Runtimes) {
    $label = (Split-Path -Leaf $runtime) + '-rs'
    $directory = Join-Path $probeRoot $label
    New-Item -ItemType Directory -Path (Join-Path $directory 'no-addons') -Force | Out-Null
    Copy-Item -LiteralPath (Join-Path $runtime 'nvngx_dlssnr.dll') -Destination $directory -Force
    Copy-Item -LiteralPath $ReShadeDll -Destination (Join-Path $directory 'dxgi.dll') -Force
    "[GENERAL]`r`nAddonPath=.\no-addons`r`nEffectSearchPaths=.\no-addons`r`n[INPUT]`r`nKeyOverlay=0,0,0,0" | Set-Content (Join-Path $directory 'ReShade.ini') -Encoding ascii
    $signed = (Get-AuthenticodeSignature -LiteralPath (Join-Path $runtime 'nvngx_dlssnr.dll')).Status -eq 'Valid'
    $mode = if ($signed) { '--proxy-list' } else { '' }
    $out = cmd /c "`"$root\scripts\test\test-nr-contract.cmd`" x $label --create 1280x720 $mode 2>&1"
    $ok = ($out | Select-String 'RESULT PASS') -and ($out | Select-String 'wrapped=1')
    "{0,-8} probe {1,-12} {2}" -f $label, $(if ($signed) { 'proxy-list' } else { 'native-list' }), $(if ($ok) { 'PASS' } else { 'FAIL' })
    if (-not $ok) { $failures += "$label/probe" }
}
if ($failures) { throw "NR runtime compatibility FAILED: $($failures -join ', ')" }
'NR runtime compatibility: all cases passed.'
