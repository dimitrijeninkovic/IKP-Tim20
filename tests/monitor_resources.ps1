param(
    [int]$Seconds = 30,
    [string]$Label = "benchmark"
)

$ErrorActionPreference = "Stop"

New-Item -ItemType Directory -Path ".\measurements" -Force | Out-Null

$logicalProcessors = [Environment]::ProcessorCount

Get-CimInstance Win32_Process |
    Where-Object {
        $_.Name -eq "Replikator.exe" -or
        $_.Name -eq "ClientLibTests.exe"
    } |
    Select-Object Name, ProcessId, CommandLine |
    Export-Csv ".\measurements\$Label-process-map.csv" -NoTypeInformation

$counters = @(
    '\System\Context Switches/sec'
    '\Processor(_Total)\% Processor Time'
    '\Memory\Available MBytes'
    '\TCPv4\Segments/sec'
    '\TCPv4\Segments Sent/sec'
    '\TCPv4\Segments Received/sec'
    '\Network Interface(*)\Bytes Total/sec'
)

foreach ($name in @("Replikator", "ClientLibTests")) {

    $counters += "\Process(${name}*)\ID Process"
    $counters += "\Process(${name}*)\% Processor Time"
    $counters += "\Process(${name}*)\Working Set"
    $counters += "\Process(${name}*)\Private Bytes"
    $counters += "\Process(${name}*)\Thread Count"
    $counters += "\Process(${name}*)\Handle Count"

    $counters += "\Thread(${name}*)\ID Process"
    $counters += "\Thread(${name}*)\Context Switches/sec"
}

$start = Get-Date
$sampleNumber = 0

Write-Host "Monitoring started."

Get-Counter -Counter $counters -SampleInterval 1 -MaxSamples $Seconds -ErrorAction SilentlyContinue -ErrorVariable counterErrors |
    ForEach-Object {

        $sampleNumber++
        $timestamp = $_.Timestamp
        $elapsed = ($timestamp - $start).TotalMilliseconds

        Write-Host "Sample $sampleNumber / $Seconds"

        foreach ($sample in $_.CounterSamples) {

            [PSCustomObject]@{
                timestamp = $timestamp.ToString("o")
                elapsed_ms = [math]::Round($elapsed, 2)
                counter = $sample.Path
                instance = $sample.InstanceName
                value = $(if ($sample.Status -in @(0, 1)) { $sample.CookedValue.ToString("R", [System.Globalization.CultureInfo]::InvariantCulture) })
                status = $sample.Status
                logical_processors = $logicalProcessors
            }
        }
    } |
    Export-Csv ".\measurements\$Label-counters.csv" -NoTypeInformation

if ($counterErrors) {
    $counterErrors | Out-File ".\measurements\$Label-errors.txt"
    Write-Warning "Some counters reported invalid samples."
}

Write-Host "Collected samples: $sampleNumber / $Seconds"

if ($sampleNumber -eq $Seconds) {
    Write-Host "Monitoring completed."
} else {
    Write-Warning "Monitoring incomplete."
}
Write-Host "Results saved in measurements folder."

