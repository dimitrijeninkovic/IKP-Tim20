param([Parameter(Mandatory)][string]$Tools, [Parameter(Mandatory)][string]$RunDir)
$ErrorActionPreference = 'Stop'
$gflags = Join-Path $Tools 'gflags.exe'
$root = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Image File Execution Options'
$changed = @()
try {
    foreach ($image in 'Replikator.exe','ClientLibTests.exe') {
        $key = Join-Path $root $image
        $flags = (Get-ItemProperty -LiteralPath $key -ErrorAction SilentlyContinue).GlobalFlag
        if (([uint32]$flags -band 0x1000) -eq 0) {
            & $gflags /i $image +ust
            if ($LASTEXITCODE -ne 0) { throw "GFlags failed: $image" }
            $changed += $image
        }
        $current = (Get-ItemProperty -LiteralPath $key).GlobalFlag
        if (([uint32]$current -band 0x1000) -eq 0) { throw "UST disabled: $image" }
    }
    Set-Content -LiteralPath (Join-Path $RunDir 'ready') -Value 'UST enabled'
    for ($i = 0; $i -lt 600; $i++) {
        if (Test-Path -LiteralPath (Join-Path $RunDir 'finished')) { break }
        Start-Sleep -Milliseconds 500
    }
} finally {
    foreach ($image in $changed) {
        & $gflags /i $image -ust
        if ($LASTEXITCODE -ne 0) { Write-Warning "Check GFlags: $image" }
    }
}
