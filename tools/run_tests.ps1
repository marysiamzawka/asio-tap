# Step 1 test matrix: does Windows per-process loopback (what Discord stream audio and
# OBS Application Audio Capture use) pick up a process's audio when it renders to a
# non-default endpoint and/or with its volume-mixer session muted?
#
# Each test starts tonegen with one configuration, records its process tree with proccap,
# and collects the RESULT line. Output lands in results\<timestamp>\.
param(
    [string]$NonDefault = 'USB Advanced Audio',  # substring of a non-default render endpoint
    [double]$Seconds = 4,
    [double]$Amp = 0.03                           # ~ -30 dBFS, quiet on purpose
)

$ErrorActionPreference = 'Stop'
$bin = Join-Path $PSScriptRoot 'bin'
$outDir = Join-Path $PSScriptRoot ("results\" + (Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Force $outDir | Out-Null

$tests = @(
    @{ Id = 0; Name = 'control: default, amp 0 (expect SILENT)'; Args = "--amp 0" },
    @{ Id = 1; Name = 'default endpoint, normal';                Args = "" },
    @{ Id = 2; Name = 'non-default endpoint, normal';            Args = "--device `"$NonDefault`"" },
    @{ Id = 3; Name = 'default endpoint, session muted';         Args = "--mute" },
    @{ Id = 4; Name = 'default endpoint, session volume 0';      Args = "--volume 0" },
    @{ Id = 5; Name = 'non-default endpoint, session muted';     Args = "--device `"$NonDefault`" --mute" }
)

$summary = @()
foreach ($t in $tests) {
    $ampArg = if ($t.Args -match '--amp') { '' } else { "--amp $Amp" }
    $tgArgs = "$($t.Args) $ampArg --seconds $($Seconds + 2)".Trim()
    $tgOut = Join-Path $outDir "test$($t.Id)_tonegen.txt"
    $tgErr = Join-Path $outDir "test$($t.Id)_tonegen_err.txt"
    $tg = Start-Process -FilePath (Join-Path $bin 'tonegen.exe') -ArgumentList $tgArgs -PassThru `
        -RedirectStandardOutput $tgOut -RedirectStandardError $tgErr
    Start-Sleep -Milliseconds 1000

    $wav = Join-Path $outDir "test$($t.Id).wav"
    $capLog = Join-Path $outDir "test$($t.Id)_proccap.txt"
    $cap = & (Join-Path $bin 'proccap.exe') --pid $tg.Id --seconds $Seconds --out $wav 2>&1 | ForEach-Object { "$_" }
    $cap | Set-Content -Encoding utf8 $capLog

    try { Wait-Process -Id $tg.Id -Timeout 15 } catch { Stop-Process -Id $tg.Id -Force }

    $result = ($cap | Where-Object { $_ -like 'RESULT *' } | Select-Object -Last 1)
    if (-not $result) { $result = 'RESULT verdict=ERROR ' + (($cap + (Get-Content $tgErr -ErrorAction SilentlyContinue)) -join ' | ') }
    $tgInfo = (Get-Content $tgOut -ErrorAction SilentlyContinue) -join ' / '
    $line = "[{0}] {1}`n    tonegen: {2}`n    {3}" -f $t.Id, $t.Name, $tgInfo, $result
    Write-Output $line
    $summary += $line
}

$summary | Set-Content -Encoding utf8 (Join-Path $outDir 'summary.txt')
Write-Output "`nresults in $outDir"
