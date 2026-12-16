# Step 3 end-to-end test without a real app:
#   asiohost (sine via ASIO Tap -> Focusrite) and, inside the same process, ASIO Tap's live
#   WASAPI output -> proccap records that process with per-process loopback (what Discord
#   uses) -> analyze_tone.py checks the recording for glitches.
param([double]$Seconds = 30)

$ErrorActionPreference = 'Stop'
$bin = Join-Path $PSScriptRoot 'bin'
$out = Join-Path $PSScriptRoot ("results\output-" + (Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Force $out | Out-Null

$host_ = Start-Process -FilePath (Join-Path $bin 'asiohost.exe') -PassThru `
    -ArgumentList "--driver `"ASIO Tap`" --rate 44100 --seconds $Seconds --ref `"$out\ref.wav`"" `
    -RedirectStandardOutput "$out\asiohost.txt" -RedirectStandardError "$out\asiohost_err.txt"
Start-Sleep -Milliseconds 500
& (Join-Path $bin 'proccap.exe') --pid $host_.Id --seconds ($Seconds - 1) --out "$out\loopback.wav" |
    Select-Object -Last 1
Wait-Process -Id $host_.Id -Timeout 30
Get-Content "$out\asiohost.txt" | Select-Object -Last 1
python -I (Join-Path $PSScriptRoot 'analyze_tone.py') "$out\loopback.wav"
Write-Output "results in $out"
