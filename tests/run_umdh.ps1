param(
    [Parameter(Mandatory)][string]$Tools,
    [Parameter(Mandatory)][string]$OutputDir
)
$ErrorActionPreference = 'Stop'
$Tools = (Resolve-Path -LiteralPath $Tools).Path
$run = (New-Item -ItemType Directory -Path $OutputDir).FullName
$scriptPath = Join-Path $PSScriptRoot 'ust_session.ps1'
$umdh = Join-Path $Tools 'umdh.exe'
$arguments = "-NoProfile -ExecutionPolicy Bypass -File ""$scriptPath"" -Tools ""$Tools"" -RunDir ""$run"""
$helper = Start-Process powershell.exe -WindowStyle Hidden -Verb RunAs -ArgumentList $arguments -PassThru
try {
    for ($i = 0; $i -lt 60; $i++) {
        if (Test-Path -LiteralPath (Join-Path $run 'ready')) { break }
        if ($helper.HasExited) { throw 'GFlags setup failed' }
        Start-Sleep -Milliseconds 500
    }
    if ($i -eq 60) { throw 'GFlags startup timeout' }
    python -B (Join-Path $PSScriptRoot 'heap_validation.py') (Join-Path $run 'results') --umdh $umdh
    if ($LASTEXITCODE -ne 0) { throw 'Heap validation failed' }
} finally {
    Set-Content -LiteralPath (Join-Path $run 'finished') -Value 'done'
    if (!$helper.WaitForExit(15000) -or $helper.ExitCode -ne 0) { Write-Warning 'Check GFlags restoration' }
}
