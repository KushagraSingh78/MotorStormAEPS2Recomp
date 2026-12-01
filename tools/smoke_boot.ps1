# smoke_boot.ps1 — timed boot harness for msae_recomp.
# Runs the recompiled executable for a bounded number of seconds, captures
# stdout/stderr to logs, terminates the process, and prints a summary tail.
#
# Usage:
#   pwsh ./tools/smoke_boot.ps1 [-Exe <path>] [-Seconds <n>] [-Elf <path>] [-LogDir <dir>]
#
# Defaults target ./msae_recomp/build/Release/msae_recomp.exe and a 30s run.

param(
    [string]$Exe = (Join-Path $PSScriptRoot "..\msae_recomp\build\Release\msae_recomp.exe"),
    [int]$Seconds = 30,
    [string]$Elf = "",
    [string]$LogDir = (Join-Path $PSScriptRoot "logs")
)

$ErrorActionPreference = "Stop"

if (-not (Test-Path $Exe)) {
    Write-Host "[smoke] executable not found: $Exe" -ForegroundColor Red
    exit 2
}

New-Item -ItemType Directory -Force -Path $LogDir | Out-Null
$stamp = Get-Date -Format "yyyyMMdd_HHmmss"
$outLog = Join-Path $LogDir "boot_$stamp.out.log"
$errLog = Join-Path $LogDir "boot_$stamp.err.log"

$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = $Exe
if ($Elf -ne "") { $psi.Arguments = '"' + $Elf + '"' }
$psi.UseShellExecute = $false
$psi.RedirectStandardOutput = $true
$psi.RedirectStandardError = $true
$psi.RedirectStandardInput = $true
$psi.WorkingDirectory = Split-Path -Parent $Exe

Write-Host "[smoke] exe   : $Exe"
Write-Host "[smoke] args  : $($psi.Arguments)"
Write-Host "[smoke] limit: ${Seconds}s"
Write-Host "[smoke] out  : $outLog"

$proc = New-Object System.Diagnostics.Process
$proc.StartInfo = $psi

$outBuilder = New-Object System.Text.StringBuilder
$errBuilder = New-Object System.Text.StringBuilder
$proc.add_OutputDataReceived({ if ($EventArgs.Data -ne $null) { [void]$outBuilder.AppendLine($EventArgs.Data) } })
$proc.add_ErrorDataReceived({ if ($EventArgs.Data -ne $null) { [void]$errBuilder.AppendLine($EventArgs.Data) } })

[void]$proc.Start()
$proc.BeginOutputReadLine()
$proc.BeginErrorReadLine()

$exited = $proc.WaitForExit($Seconds * 1000)
if (-not $exited) {
    Write-Host "[smoke] timeout reached — killing process tree"
    try { & taskkill /PID $proc.Id /T /F | Out-Null } catch {}
    [void]$proc.WaitForExit(5000)
    $status = "TIMEOUT (still running after ${Seconds}s — killed)"
} else {
    $status = "EXITED code=$($proc.ExitCode) after $($proc.TotalProcessorTime.TotalSeconds.ToString('0.0'))s cpu"
}

[System.IO.File]::WriteAllText($outLog, $outBuilder.ToString())
[System.IO.File]::WriteAllText($errLog, $errBuilder.ToString())

Write-Host ""
Write-Host "[smoke] status: $status"
Write-Host "[smoke] stdout lines: $(($outBuilder.ToString() -split "`n" | Measure-Object).Count)  stderr lines: $(($errBuilder.ToString() -split "`n" | Measure-Object).Count)"
Write-Host "----- stdout tail -----"
$outBuilder.ToString() -split "`r?`n" | Select-Object -Last 40 | Where-Object { $_ -ne "" } | ForEach-Object { $_ }
Write-Host "----- stderr tail -----"
$errBuilder.ToString() -split "`r?`n" | Select-Object -Last 25 | Where-Object { $_ -ne "" } | ForEach-Object { $_ }
Write-Host "----- full logs in $LogDir -----"
