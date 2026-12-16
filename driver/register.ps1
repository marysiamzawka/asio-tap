# Registers (or with -Unregister, removes) the "ASIO Tap" driver for 64-bit hosts.
#
# Writes exactly these keys (64-bit registry view) and nothing else:
#   HKLM\SOFTWARE\Classes\CLSID\{E0CEF960-4679-406D-B832-0334BDCB04C0}
#       (default) = "ASIO Tap"
#       InprocServer32\(default) = <full path to driver\bin\asio_tap.dll>
#       InprocServer32\ThreadingModel = "Apartment"   (same as the Focusrite driver)
#   HKLM\SOFTWARE\ASIO\ASIO Tap
#       CLSID = "{E0CEF960-4679-406D-B832-0334BDCB04C0}"
#       Description = "ASIO Tap"
#
# Needs admin; re-launches itself elevated (UAC prompt) if necessary.
param([switch]$Unregister)

$ErrorActionPreference = 'Stop'
$clsid = '{E0CEF960-4679-406D-B832-0334BDCB04C0}'
$name = 'ASIO Tap'
$clsidKey = "HKLM:\SOFTWARE\Classes\CLSID\$clsid"
$asioKey = "HKLM:\SOFTWARE\ASIO\$name"

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    $argList = "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`""
    if ($Unregister) { $argList += ' -Unregister' }
    $ps64 = "$env:WINDIR\System32\WindowsPowerShell\v1.0\powershell.exe"
    $p = Start-Process -FilePath $ps64 -ArgumentList $argList -Verb RunAs -Wait -PassThru
    exit $p.ExitCode
}
if (-not [Environment]::Is64BitProcess) { throw 'run from 64-bit PowerShell so the 64-bit registry view is used' }

$log = Join-Path $PSScriptRoot 'register.log'
try {
    if ($Unregister) {
        foreach ($k in $asioKey, $clsidKey) { if (Test-Path $k) { Remove-Item $k -Recurse -Force } }
        "$(Get-Date -Format s) unregistered $name" | Tee-Object -FilePath $log -Append
    } else {
        $dll = Join-Path $PSScriptRoot 'bin\asio_tap.dll'
        if (-not (Test-Path $dll)) { throw "build first: $dll not found" }
        $dll = (Resolve-Path $dll).Path

        New-Item -Path $clsidKey -Force -Value $name | Out-Null
        New-Item -Path "$clsidKey\InprocServer32" -Force -Value $dll | Out-Null
        New-ItemProperty -Path "$clsidKey\InprocServer32" -Name ThreadingModel -Value 'Apartment' -PropertyType String -Force | Out-Null

        New-Item -Path $asioKey -Force | Out-Null
        New-ItemProperty -Path $asioKey -Name CLSID -Value $clsid -PropertyType String -Force | Out-Null
        New-ItemProperty -Path $asioKey -Name Description -Value $name -PropertyType String -Force | Out-Null
        "$(Get-Date -Format s) registered $name -> $dll" | Tee-Object -FilePath $log -Append
    }
    exit 0
} catch {
    "$(Get-Date -Format s) ERROR $_" | Tee-Object -FilePath $log -Append
    exit 1
}
