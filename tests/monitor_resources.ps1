param(
    [ValidateRange(1, 3600)]
    [int]$Seconds = 30,
    [ValidatePattern('^[A-Za-z0-9_-]+$')]
    [string]$Label = "benchmark"
)

$ErrorActionPreference = "Stop"
$culture = [System.Globalization.CultureInfo]::InvariantCulture
$logicalProcessors = [Environment]::ProcessorCount
$output = Join-Path (Get-Location) "measurements"
New-Item -ItemType Directory -Path $output -Force | Out-Null

$processes = @(Get-CimInstance Win32_Process |
    Where-Object {
        $_.Name -eq "Replikator.exe" -or
        $_.Name -eq "ClientLibTests.exe"
    } |
    Select-Object Name, ProcessId, CommandLine)

if ($processes.Count -eq 0) {
    throw "Start Replikator and ClientLibTests before monitoring."
}

$processes | Export-Csv (Join-Path $output "$Label-process-map.csv") -NoTypeInformation
$targetNames = @{}
foreach ($p in $processes) {
    $targetNames[[int]$p.ProcessId] = [IO.Path]::GetFileNameWithoutExtension($p.Name).ToLowerInvariant()
}

if ($processes.Count -ne 4) {
    Write-Warning "Expected two replicators and two clients; found $($processes.Count) processes."
}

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
}

# A fixed wildcard Get-Counter query may miss threads created later.
# Re-read the complete Thread category for every sample.
$threadCategory = New-Object System.Diagnostics.PerformanceCounterCategory -ArgumentList "Thread"

function Get-ThreadSnapshot {
    $data = $threadCategory.ReadCategory()
    $owners = $data["ID Process"]
    $ids = $data["ID Thread"]
    $switches = $data["Context Switches/sec"]
    $starts = $data["Elapsed Time"]

    if ($null -eq $owners -or $null -eq $ids -or $null -eq $switches) {
        throw "Required Thread performance counters are unavailable."
    }

    $result = @{}

    foreach ($instance in $owners.Keys) {
        $ownerId = [int]$owners[$instance].RawValue
        if (-not $targetNames.ContainsKey($ownerId)) {
            continue
        }

        if ($null -eq $ids[$instance] -or $null -eq $switches[$instance]) {
            continue
        }

        $threadId = [int]$ids[$instance].RawValue
        if ($threadId -le 0) {
            continue
        }

        $key = "$ownerId/$threadId"
        $startRaw = $null
        if ($null -ne $starts -and $null -ne $starts[$instance]) {
            $startRaw = $starts[$instance].RawValue
        }

        $result[$key] = [PSCustomObject]@{
            ProcessId = $ownerId
            ThreadId = $threadId
            Name = $targetNames[$ownerId]
            StartRaw = $startRaw
            Sample = $switches[$instance].Sample
        }
    }

    return $result
}

function New-CounterRow {
    param($timestamp, $elapsed, $path, $instance, $value, $status)

    $formatted = $null
    if ($null -ne $value -and $status -in @(0, 1)) {
        $formatted = ([double]$value).ToString("R", $culture)
    }

    [PSCustomObject]@{
        timestamp = $timestamp.ToString("o")
        elapsed_ms = $elapsed.ToString("F2", $culture)
        counter = $path
        instance = $instance
        value = $formatted
        status = $status
        logical_processors = $logicalProcessors
    }
}

# Warm-up: rate counters need two raw samples.
$previous = Get-ThreadSnapshot
$start = Get-Date
$sampleNumber = 0
$coverage = New-Object 'System.Collections.Generic.List[Object]'

Write-Host "Monitoring started. Run the test now."

Get-Counter -Counter $counters -SampleInterval 1 -MaxSamples $Seconds -ErrorAction SilentlyContinue -ErrorVariable counterErrors |
    ForEach-Object {
        $sampleNumber++
        $timestamp = $_.Timestamp
        $elapsed = ($timestamp - $start).TotalMilliseconds
        $samples = $_.CounterSamples

        # Map each process counter instance back to its actual process ID.
        $instanceToProcess = @{}
        $expectedByProcess = @{}

        foreach ($sample in $samples) {
            if ($sample.Status -in @(0, 1) -and $sample.Path -match '\\process\(.+\)\\id process$') {
                $basePath = $sample.Path -replace '\\id process$', ''
                $instanceToProcess[$basePath] = [int]$sample.CookedValue
            }
        }

        foreach ($sample in $samples) {
            if ($sample.Status -in @(0, 1) -and $sample.Path -match '\\process\(.+\)\\thread count$') {
                $basePath = $sample.Path -replace '\\thread count$', ''
                if ($instanceToProcess.ContainsKey($basePath)) {
                    $ownerId = $instanceToProcess[$basePath]
                    $expectedByProcess[$ownerId] = [int]$sample.CookedValue
                }
            }

            New-CounterRow $timestamp $elapsed $sample.Path $sample.InstanceName $sample.CookedValue $sample.Status
        }

        $current = Get-ThreadSnapshot
        $validRates = @{}

        foreach ($key in $current.Keys) {
            $thread = $current[$key]
            $instance = "$($thread.Name)/$($thread.ProcessId)/$($thread.ThreadId)"
            $prefix = "\\$env:COMPUTERNAME\thread($instance)"

            New-CounterRow $timestamp $elapsed "$prefix\id process" $instance $thread.ProcessId 0
            New-CounterRow $timestamp $elapsed "$prefix\id thread" $instance $thread.ThreadId 0

            # -1: no matching previous sample (new thread).
            # -2: rate cannot be calculated; never replace with a fake zero.
            $status = -1
            $value = $null

            if ($previous.ContainsKey($key)) {
                $old = $previous[$key]

                if ($old.StartRaw -eq $thread.StartRaw) {
                    $status = -2
                    if ($thread.Sample.TimeStamp -gt $old.Sample.TimeStamp) {
                        try {
                            $rate = [double][System.Diagnostics.CounterSample]::Calculate($old.Sample, $thread.Sample)

                            if (-not [double]::IsNaN($rate) -and -not [double]::IsInfinity($rate) -and $rate -ge 0) {
                                $value = $rate
                                $status = 0
                                $validRates[$key] = $true
                            }
                        }
                        catch {
                            Write-Warning "Could not calculate context switch rate for thread $key."
                        }
                    }
                }
            }

            New-CounterRow $timestamp $elapsed "$prefix\context switches/sec" $instance $value $status
        }

        $seenTotal = 0
        $expectedTotal = 0
        $validTotal = 0
        $matched = $true

        foreach ($p in $processes) {
            $ownerId = [int]$p.ProcessId
            $observed = @($current.Values | Where-Object { $_.ProcessId -eq $ownerId })
            $valid = @($observed | Where-Object { $validRates.ContainsKey("$ownerId/$($_.ThreadId)") }).Count

            $expected = $null
            if ($expectedByProcess.ContainsKey($ownerId)) {
                $expected = $expectedByProcess[$ownerId]
                $expectedTotal += $expected
            }

            $snapshotComplete = ($null -ne $expected -and $expected -gt 0 -and $expected -eq $observed.Count)
            $ratesComplete = ($snapshotComplete -and $valid -eq $observed.Count)
            if (-not $snapshotComplete) { $matched = $false }

            $seenTotal += $observed.Count
            $validTotal += $valid

            $coverage.Add([PSCustomObject]@{
                sample = $sampleNumber
                timestamp = $timestamp.ToString("o")
                elapsed_ms = $elapsed.ToString("F2", $culture)
                process = $p.Name
                process_id = $ownerId
                expected_threads = $expected
                observed_threads = $observed.Count
                valid_rates = $valid
                unavailable_rates = $observed.Count - $valid
                snapshot_complete = [int]$snapshotComplete
                rates_complete = [int]$ratesComplete
            })
        }

        Write-Host "Sample $sampleNumber / $Seconds - threads $seenTotal/$expectedTotal, valid rates $validTotal"

        if (-not $matched) {
            Write-Warning "Thread coverage differs from process counters in this sample."
        }

        # Drop vanished threads; new ones acquire a rate on the next sample.
        $previous = $current
    } |
    Export-Csv (Join-Path $output "$Label-counters.csv") -NoTypeInformation

$coverage | Export-Csv (Join-Path $output "$Label-thread-coverage.csv") -NoTypeInformation

if ($counterErrors) {
    $counterErrors | Out-File (Join-Path $output "$Label-errors.txt")
    Write-Warning "Some Get-Counter samples reported errors."
}

Write-Host "Collected samples: $sampleNumber / $Seconds"
$missingSnapshots = @($coverage | Where-Object { $_.snapshot_complete -eq 0 }).Count
$missingRates = @($coverage | Where-Object { $_.rates_complete -eq 0 }).Count
Write-Host "Incomplete process snapshots: $missingSnapshots / $($coverage.Count)"
Write-Host "Incomplete process rate samples: $missingRates / $($coverage.Count)"

if ($sampleNumber -eq $Seconds) {
    Write-Host "Monitoring completed."
} else {
    Write-Warning "Monitoring incomplete."
}

Write-Host "Results saved in measurements folder."
