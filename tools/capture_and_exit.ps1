param(
    [int]$Seconds = 15,
    [string]$OutFile = "$PSScriptRoot\window.png",
    [string]$GameElf = (Join-Path $PSScriptRoot '..\game_data\SCES_555.73'),
    [string]$Exe = (Join-Path $PSScriptRoot '..\msae_recomp\build\Release\msae_recomp.exe'),
    [hashtable]$Environment = @{}
)

$proc = Start-Process -FilePath $Exe -ArgumentList $GameElf -PassThru -Environment $Environment
try {
    Start-Sleep -Seconds $Seconds
    & (Join-Path $PSScriptRoot 'capture_window.ps1') -OutFile $OutFile
    Write-Output "captured $OutFile after ${Seconds}s (pid $($proc.Id))"
}
finally {
    if (-not $proc.HasExited) {
        $proc.Kill()
    }
}
