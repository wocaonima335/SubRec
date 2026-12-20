[CmdletBinding()]
param(
    [switch]$DryRun,
    [string[]]$Scenario = @("T1", "T2", "T3", "T4", "T5", "T6", "T7", "T8"),
    [string[]]$Group = @("G0", "G1", "G2"),
    [ValidateRange(0, 100)]
    [int]$Repeat = 0,
    [string]$OutputRoot = (Join-Path $PSScriptRoot "..\obs-p6-matrix"),
    [string]$SubRecPath = "",
    [string]$SubRecArguments = "",
    [string]$AppOutputRoot = "",
    [ValidateSet("registry", "ini", "both")]
    [string]$SettingsBackend = "registry",
    [string]$SettingsPath = "",
    [string[]]$SettingsOverride = @(),
    [ValidateRange(0, 86400)]
    [int]$DurationSec = 0,
    [ValidateRange(60, 172800)]
    [int]$WaitTimeoutSec = 7200,
    [ValidateRange(0, 100)]
    [int]$PauseCycles = 10,
    [ValidateRange(100, 60000)]
    [int]$PauseMs = 10000,
    [string]$ReferenceText = "",
    [string]$OfflineSrt = "",
    [string]$MemoryCsv = "",
    [string]$FaultKind = "",
    [string]$DllScenario = "",
    [string]$ExternalPreparationNote = ""
)

$ErrorActionPreference = "Stop"
$RegistryRoot = "HKCU:\Software\SubRec\SubRec"
$RegistrySnapshot = @()
$IniHadFile = $false
$IniBackupBytes = $null
$TaskNames = @()

function Expand-List {
    param([string[]]$Values)
    $result = @()
    foreach ($value in @($Values)) {
        if ($null -eq $value) { continue }
        foreach ($part in ([string]$value -split ",")) {
            if (-not [string]::IsNullOrWhiteSpace($part)) {
                $result += $part.Trim().ToUpperInvariant()
            }
        }
    }
    return @($result)
}

function Assert-SafePc3Path {
    param([string]$Value, [string]$Label)
    if (-not [string]::IsNullOrWhiteSpace($Value) -and
        $Value.IndexOf("SubRec-NewUI-f24864d", [System.StringComparison]::OrdinalIgnoreCase) -ge 0) {
        throw "$Label is forbidden by the PC3 constraint: $Value"
    }
}

function Assert-PathInputs {
    param([string[]]$Values)
    foreach ($value in @($Values)) {
        Assert-SafePc3Path -Value $value -Label "matrix input"
    }
}

function Get-ScenarioNote {
    param([string]$Name)
    switch ($Name) {
        "T1" { return "Baseline long record; default plan is 30 min x3 and 60 min x3 per group." }
        "T2" { return "Prepare external CPU competition; this driver does not launch the load." }
        "T3" { return "Prepare external GPU/encoder competition; this driver does not launch the load." }
        "T4" { return "Prepare the supplied fake DLL/fault externally; default is five runs per supplied FaultKind." }
        "T5" { return "Prepare a controlled low-memory/OOM condition externally; this driver does not allocate or kill processes." }
        "T6" { return "No process is started; references the collected T1/T2/T3 runs and writes a manual offline-SRT checklist." }
        "T7" { return "Uses AutoTest pause_cycles with ten pause/resume cycles unless overridden; stripped builds require manual execution." }
        "T8" { return "Prepare and restore the DLL/runtime variant externally; this driver never alters DLL files." }
        default { return "No scenario note." }
    }
}

function Get-GroupOverrides {
    param([string]$Name)
    switch ($Name) {
        "G0" { return @("asr/mode=off", "asr/pipeline=obs", "asr/executor=inproc") }
        "G1" { return @("asr/mode=live", "asr/pipeline=obs", "asr/executor=inproc") }
        "G2" { return @("asr/mode=live", "asr/pipeline=legacy", "asr/executor=inproc") }
        default { throw "Unsupported group: $Name" }
    }
}

function Split-Setting {
    param([string]$Override)
    $parts = $Override -split "=", 2
    if ($parts.Count -ne 2 -or [string]::IsNullOrWhiteSpace($parts[0])) {
        throw "Invalid setting override: $Override"
    }
    $key = $parts[0].Trim()
    $value = $parts[1]
    $slash = $key.LastIndexOf("/")
    if ($slash -lt 1 -or $slash -ge ($key.Length - 1)) {
        throw "Setting key must have a section/name form such as asr/mode: $Override"
    }
    return [pscustomobject]@{ Key = $key; Section = $key.Substring(0, $slash); Name = $key.Substring($slash + 1); Value = $value }
}

function Set-IniOverrides {
    param([string]$Path, [string[]]$Overrides)
    if ([string]::IsNullOrWhiteSpace($Path)) { return }
    $lines = @()
    if (Test-Path -LiteralPath $Path -PathType Leaf) { $lines = @(Get-Content -LiteralPath $Path) }
    foreach ($override in @($Overrides)) {
        $setting = Split-Setting -Override $override
        $escapedSection = [regex]::Escape($setting.Section)
        $escapedName = [regex]::Escape($setting.Name)
        $sectionStart = -1
        for ($index = 0; $index -lt $lines.Count; ++$index) {
            if ($lines[$index] -match "^\s*\[$escapedSection\]\s*$") {
                $sectionStart = $index
                break
            }
        }
        $found = $false
        if ($sectionStart -ge 0) {
            for ($index = $sectionStart + 1; $index -lt $lines.Count; ++$index) {
                if ($lines[$index] -match '^\s*\[[^]]+\]\s*$') { break }
                if ($lines[$index] -match "^\s*$escapedName\s*=") {
                    $lines[$index] = "{0}={1}" -f $setting.Name, $setting.Value
                    $found = $true
                    break
                }
            }
            if (-not $found) {
                $insertAt = $lines.Count
                for ($index = $sectionStart + 1; $index -lt $lines.Count; ++$index) {
                    if ($lines[$index] -match '^\s*\[[^]]+\]\s*$') { $insertAt = $index; break }
                }
                $prefix = if ($insertAt -gt 0 -and $lines[$insertAt - 1] -ne '') { @('') } else { @() }
                $before = @()
                $after = @()
                if ($insertAt -gt 0) { $before = @($lines[0..($insertAt - 1)]) }
                if ($insertAt -lt $lines.Count) { $after = @($lines[$insertAt..($lines.Count - 1)]) }
                $lines = @($before + $prefix + @("{0}={1}" -f $setting.Name, $setting.Value) + $after)
                $found = $true
            }
        }
        if (-not $found) {
            if ($lines.Count -gt 0 -and $lines[$lines.Count - 1] -ne '') { $lines += '' }
            $lines += "[$($setting.Section)]"
            $lines += "{0}={1}" -f $setting.Name, $setting.Value
        }
    }
    $parent = Split-Path -Parent $Path
    if ($parent) { New-Item -ItemType Directory -Path $parent -Force | Out-Null }
    Set-Content -LiteralPath $Path -Value $lines -Encoding UTF8
}

function Get-RegistryValueSnapshot {
    param([string[]]$Overrides)
    $snapshots = @()
    $seen = @{}
    foreach ($override in @($Overrides)) {
        $setting = Split-Setting -Override $override
        $registryPath = Join-Path $RegistryRoot ($setting.Section -replace "/", "\")
        $identity = ($registryPath + "|" + $setting.Name).ToLowerInvariant()
        if ($seen.ContainsKey($identity)) { continue }
        $seen[$identity] = $true
        $keyExists = Test-Path -LiteralPath $registryPath
        $valueExists = $false
        $oldValue = $null
        if ($keyExists) {
            $item = Get-Item -LiteralPath $registryPath
            $names = @($item.GetValueNames())
            if ($names -contains $setting.Name) {
                $valueExists = $true
                $oldValue = $item.GetValue($setting.Name, $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
            }
        }
        $snapshots += [pscustomobject]@{
            Path = $registryPath
            Name = $setting.Name
            KeyExists = $keyExists
            ValueExists = $valueExists
            Value = $oldValue
        }
    }
    return @($snapshots)
}

function Set-RegistryOverrides {
    param([string[]]$Overrides)
    foreach ($override in @($Overrides)) {
        $setting = Split-Setting -Override $override
        $registryPath = Join-Path $RegistryRoot ($setting.Section -replace "/", "\")
        New-Item -ItemType Directory -Path $registryPath -Force | Out-Null
        New-ItemProperty -LiteralPath $registryPath -Name $setting.Name -Value $setting.Value -PropertyType String -Force | Out-Null
    }
}

function Restore-RegistryOverrides {
    param([object[]]$Snapshots)
    foreach ($snapshot in @($Snapshots)) {
        if ($snapshot.ValueExists) {
            New-Item -ItemType Directory -Path $snapshot.Path -Force | Out-Null
            New-ItemProperty -LiteralPath $snapshot.Path -Name $snapshot.Name -Value $snapshot.Value -PropertyType String -Force | Out-Null
        } elseif (Test-Path -LiteralPath $snapshot.Path) {
            Remove-ItemProperty -LiteralPath $snapshot.Path -Name $snapshot.Name -ErrorAction SilentlyContinue
            if (-not $snapshot.KeyExists) {
            }
        }
    }
}

function Get-RelativePath {
    param([string]$Base, [string]$Path)
    $baseFull = [System.IO.Path]::GetFullPath($Base).TrimEnd([char]92, [char]47) + [char]92
    $pathFull = [System.IO.Path]::GetFullPath($Path)
    $baseUri = New-Object System.Uri($baseFull)
    $pathUri = New-Object System.Uri($pathFull)
    return $baseUri.MakeRelativeUri($pathUri).ToString().Replace("/", "\")
}

function Quote-WindowsArgument {
    param([string]$Value)
    return '"' + $Value.Replace('"', '\"') + '"'
}

function Quote-PowerShellLiteral {
    param([string]$Value)
    return "'" + $Value.Replace("'", "''") + "'"
}

function Get-RecentFile {
    param(
        [string]$Root,
        [string]$Filter,
        [string]$Stem,
        [datetime]$StartedUtc,
        [datetime]$EndedUtc
    )
    if ([string]::IsNullOrWhiteSpace($Root) -or -not (Test-Path -LiteralPath $Root -PathType Container)) { return $null }
    Assert-SafePc3Path -Value $Root -Label "artifact root"
    $lowerStem = if ($Stem) { $Stem.ToLowerInvariant() } else { "" }
    $minTime = $StartedUtc.AddSeconds(-30)
    $maxTime = $EndedUtc.AddMinutes(5)
    $items = @(Get-ChildItem -LiteralPath $Root -Filter $Filter -File -Recurse -ErrorAction SilentlyContinue |
        Where-Object {
            Assert-SafePc3Path -Value $_.FullName -Label "discovered artifact"
            $nameOk = [string]::IsNullOrWhiteSpace($lowerStem) -or $_.BaseName.ToLowerInvariant() -eq $lowerStem
            $nameOk -and $_.LastWriteTimeUtc -ge $minTime -and $_.LastWriteTimeUtc -le $maxTime
        } | Sort-Object LastWriteTimeUtc -Descending)
    if ($items.Count -eq 0) { return $null }
    return $items[0].FullName
}

function Copy-Artifact {
    param([string]$Source, [string]$Destination, [string]$Base)
    if ([string]::IsNullOrWhiteSpace($Source) -or -not (Test-Path -LiteralPath $Source -PathType Leaf)) { return $null }
    Assert-SafePc3Path -Value $Source -Label "artifact source"
    New-Item -ItemType Directory -Path (Split-Path -Parent $Destination) -Force | Out-Null
    $sourceFull = [System.IO.Path]::GetFullPath($Source)
    $destinationFull = [System.IO.Path]::GetFullPath($Destination)
    if ($sourceFull -ne $destinationFull) { Copy-Item -LiteralPath $Source -Destination $Destination -Force }
    return (Get-RelativePath -Base $Base -Path $Destination)
}

function Get-DefaultDurations {
    param([string]$Name)
    if ($DurationSec -gt 0) { return @($DurationSec) }
    if ($Repeat -gt 0) {
        $default = switch ($Name) {
            "T1" { 1800 }
            "T2" { 1800 }
            "T3" { 1800 }
            "T4" { 1800 }
            "T5" { 3600 }
            "T6" { 0 }
            "T7" { 1200 }
            "T8" { 1800 }
        }
        return @(1..$Repeat | ForEach-Object { $default })
    }
    switch ($Name) {
        "T1" { return @(1800, 1800, 1800, 3600, 3600, 3600) }
        "T2" { return @(1800, 1800, 1800) }
        "T3" { return @(1800, 1800, 1800) }
        "T4" { return @(1800, 1800, 1800, 1800, 1800) }
        "T5" { return @(3600, 3600) }
        "T6" { return @(0) }
        "T7" { return @(1200, 1200, 1200) }
        "T8" { return @(1800) }
        default { throw "Unsupported scenario: $Name" }
    }
}

function Get-AutoTestRuntime {
    param([pscustomobject]$Item)
    $subtitle = $Item.Group -ne "G0" -and $Item.Scenario -ne "T8"
    $scenario = if ($Item.Scenario -eq "T7") {
        if ($Item.Group -eq "G0") { "pause_cycles" } else { "record_seconds_subtitle_live" }
    } elseif ($subtitle) {
        "record_seconds_subtitle_live"
    } else {
        "record_seconds"
    }
    return [pscustomobject]@{ Scenario = $scenario; DurationMs = [int64]$Item.DurationSec * 1000 }
}

function New-AutoTestWrapper {
    param(
        [pscustomobject]$Item,
        [string]$WrapperPath,
        [string]$OutputFile,
        [string]$LogPath,
        [string]$ExitCodePath,
        [string]$WorkingDirectory
    )
    $runtime = Get-AutoTestRuntime -Item $Item
    $lines = @(
        '$ErrorActionPreference = "Continue"',
        ('$executable = ' + (Quote-PowerShellLiteral -Value $SubRecPath)),
        ('$arguments = ' + (Quote-PowerShellLiteral -Value $SubRecArguments)),
        ('$workingDirectory = ' + (Quote-PowerShellLiteral -Value $WorkingDirectory)),
        ('$exitCodePath = ' + (Quote-PowerShellLiteral -Value $ExitCodePath)),
        ('$env:SUBREC_AUTOTEST_SCENARIO = ' + (Quote-PowerShellLiteral -Value $runtime.Scenario)),
        ('$env:SUBREC_AUTOTEST_OUTPUT = ' + (Quote-PowerShellLiteral -Value $OutputFile)),
        ('$env:SUBREC_LOG_FILE = ' + (Quote-PowerShellLiteral -Value $LogPath)),
        '$env:SUBREC_DEBUG_LOG = "1"',
        'Remove-Item Env:SUBREC_TEST_ASR_SETTINGS -ErrorAction SilentlyContinue',
        'Remove-Item Env:SUBREC_AUTOTEST_PAUSE_CYCLES -ErrorAction SilentlyContinue',
        'Remove-Item Env:SUBREC_AUTOTEST_PAUSE_MS -ErrorAction SilentlyContinue',
        'Remove-Item Env:SUBREC_AUTOTEST_RECORD_SECONDS -ErrorAction SilentlyContinue',
        'Remove-Item Env:SUBREC_AUTOTEST_RECORD_MS -ErrorAction SilentlyContinue'
    )
    if ($Item.Scenario -eq "T7") {
        $lines += ('$env:SUBREC_AUTOTEST_RECORD_SECONDS = ' + (Quote-PowerShellLiteral -Value ([string]$Item.DurationSec)))
        $lines += ('$env:SUBREC_AUTOTEST_RECORD_MS = ' + (Quote-PowerShellLiteral -Value ([string]$runtime.DurationMs)))
        $lines += ('$env:SUBREC_AUTOTEST_PAUSE_CYCLES = ' + (Quote-PowerShellLiteral -Value ([string]$PauseCycles)))
        $lines += ('$env:SUBREC_AUTOTEST_PAUSE_MS = ' + (Quote-PowerShellLiteral -Value ([string]$PauseMs)))
    } else {
        $lines += ('$env:SUBREC_AUTOTEST_RECORD_MS = ' + (Quote-PowerShellLiteral -Value ([string]$runtime.DurationMs)))
    }
    $lines += @(
        'Set-Location -LiteralPath $workingDirectory',
        '$code = 125',
        'try {',
        '    $process = Start-Process -FilePath $executable -ArgumentList $arguments -WorkingDirectory $workingDirectory -PassThru -Wait',
        '    $code = [int]$process.ExitCode',
        '} catch {',
        '    $_ | Out-File -LiteralPath ($exitCodePath + ".error") -Encoding UTF8',
        '}',
        '[System.IO.File]::WriteAllText($exitCodePath, [string]$code, [System.Text.Encoding]::ASCII)',
        'exit $code'
    )
    Set-Content -LiteralPath $WrapperPath -Value $lines -Encoding UTF8
}

function Invoke-InteractiveScheduledTask {
    param(
        [string]$TaskName,
        [string]$WrapperPath,
        [string]$WorkingDirectory
    )
    $powershellPath = Join-Path $env:SystemRoot "System32\WindowsPowerShell\v1.0\powershell.exe"
    $actionArgs = "-NoProfile -ExecutionPolicy Bypass -File " + (Quote-WindowsArgument -Value $WrapperPath)
    $action = New-ScheduledTaskAction -Execute $powershellPath -Argument $actionArgs -WorkingDirectory $WorkingDirectory
    $principalName = "$env:USERDOMAIN\$env:USERNAME"
    $principal = New-ScheduledTaskPrincipal -UserId $principalName -LogonType Interactive -RunLevel Limited
    Register-ScheduledTask -TaskName $TaskName -Action $action -Principal $principal -Force | Out-Null
    Start-ScheduledTask -TaskName $TaskName
}

function Wait-InteractiveScheduledTask {
    param([string]$TaskName, [string]$ExitCodePath, [int]$TimeoutSeconds)
    $deadline = [datetime]::UtcNow.AddSeconds($TimeoutSeconds)
    $timedOut = $false
    while ([datetime]::UtcNow -lt $deadline) {
        if (Test-Path -LiteralPath $ExitCodePath -PathType Leaf) {
            $text = (Get-Content -LiteralPath $ExitCodePath -Raw -ErrorAction SilentlyContinue).Trim()
            $parsed = 0
            if ([int]::TryParse($text, [ref]$parsed)) {
                $info = Get-ScheduledTaskInfo -TaskName $TaskName -ErrorAction SilentlyContinue
                        $taskResultValue = $null
                if ($info) { $taskResultValue = [int]$info.LastTaskResult }
                return [pscustomobject]@{ ExitCode = $parsed; TaskResult = $taskResultValue; TimedOut = $false }
            }
        }
        Start-Sleep -Seconds 2
    }
    $timedOut = $true
    Stop-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
    $info = Get-ScheduledTaskInfo -TaskName $TaskName -ErrorAction SilentlyContinue
    $taskResultValue = $null
    if ($info) { $taskResultValue = [int]$info.LastTaskResult }
    return [pscustomobject]@{ ExitCode = $null; TaskResult = $taskResultValue; TimedOut = $timedOut }
}

function Add-ArtifactPath {
    param([hashtable]$Paths, [string]$Key, [string]$Source, [string]$Destination, [string]$RunDir)
    $relative = Copy-Artifact -Source $Source -Destination $Destination -Base $RunDir
    if ($relative) { $Paths[$Key] = $relative }
}

function Get-LogEvidence {
    param([string]$LogPath, [int]$ExitCode, [bool]$ExitCodeKnown, [string]$Mp4Path)
    $text = ""
    if ($LogPath -and (Test-Path -LiteralPath $LogPath -PathType Leaf)) {
        $text = Get-Content -LiteralPath $LogPath -Raw -ErrorAction SilentlyContinue
    }
    $pass = $text -match '(?i)\[AutoTest\].*result\s*=\s*PASS'
    $failure = $text -match '(?i)\[AutoTest\].*result\s*=\s*FAIL'
    $crash = $text -match '(?i)(process crashed|qprocess crashed|access violation|segmentation fault|abort|unhandled exception)'
    $bytesMatch = [regex]::Match($text, '(?i)bytes\s*=\s*(-?\d+)')
    $bytes = $null
    if ($bytesMatch.Success) { $bytes = [int64]$bytesMatch.Groups[1].Value }
    $mp4Exists = $Mp4Path -and (Test-Path -LiteralPath $Mp4Path -PathType Leaf)
    $result = [ordered]@{ Text = $text; HasPass = $pass; HasFailure = $failure; Crash = $crash; Bytes = $bytes }
    if ($ExitCodeKnown -and ($pass -or $failure) -and -not $crash) { $result["processTerminated"] = $false }
    elseif ($crash) { $result["processTerminated"] = $true }
    if ($pass -and $mp4Exists -and ((Get-Item -LiteralPath $Mp4Path).Length -gt 0)) {
        $result["mp4Finalized"] = $true
        $result["recordingUnaffected"] = $true
    } elseif ($failure -and $null -ne $bytes -and $bytes -le 0) {
        $result["mp4Finalized"] = $false
        $result["recordingUnaffected"] = $false
    }
    return $result
}

function Collect-RunArtifacts {
    param(
        [pscustomobject]$Item,
        [datetime]$StartedUtc,
        [datetime]$EndedUtc,
        [string]$RunDir,
        [string]$LogPath,
        [string]$OutputFile,
        [string]$SourceRoot,
        [int]$ExitCode,
        [bool]$ExitCodeKnown,
        [object]$TaskResult,
        [bool]$TimedOut,
        [string]$ReferencePath,
        [string]$OfflinePath,
        [string]$MemoryPath,
        [string]$FaultKindValue,
        [string]$DllScenarioValue,
        [string]$PreparationNote
    )
    New-Item -ItemType Directory -Path $RunDir -Force | Out-Null
    $artifactDir = Join-Path $RunDir "artifacts"
    New-Item -ItemType Directory -Path $artifactDir -Force | Out-Null
    $paths = @{}
    if (Test-Path -LiteralPath $LogPath -PathType Leaf) { $paths["log"] = "SubRec.log" }

    $stem = [System.IO.Path]::GetFileNameWithoutExtension($OutputFile)
    $mp4Source = if (Test-Path -LiteralPath $OutputFile -PathType Leaf) { $OutputFile } else { Get-RecentFile -Root $SourceRoot -Filter "*.mp4" -Stem $stem -StartedUtc $StartedUtc -EndedUtc $EndedUtc }
    $srtExpected = [System.IO.Path]::ChangeExtension($OutputFile, ".srt")
    $srtSource = if (Test-Path -LiteralPath $srtExpected -PathType Leaf) { $srtExpected } else { Get-RecentFile -Root $SourceRoot -Filter "*.srt" -Stem $stem -StartedUtc $StartedUtc -EndedUtc $EndedUtc }
    if ($mp4Source) { Add-ArtifactPath -Paths $paths -Key "mp4" -Source $mp4Source -Destination (Join-Path $artifactDir ([System.IO.Path]::GetFileName($mp4Source))) -RunDir $RunDir }
    if ($srtSource) { Add-ArtifactPath -Paths $paths -Key "srt" -Source $srtSource -Destination (Join-Path $artifactDir ([System.IO.Path]::GetFileName($srtSource))) -RunDir $RunDir }
    if ($ReferencePath) { Add-ArtifactPath -Paths $paths -Key "reference" -Source $ReferencePath -Destination (Join-Path $RunDir ("reference" + [System.IO.Path]::GetExtension($ReferencePath))) -RunDir $RunDir }
    if ($OfflinePath) { Add-ArtifactPath -Paths $paths -Key "offlineSrt" -Source $OfflinePath -Destination (Join-Path $RunDir "offline.srt") -RunDir $RunDir }
    if ($MemoryPath) { Add-ArtifactPath -Paths $paths -Key "memoryCsv" -Source $MemoryPath -Destination (Join-Path $RunDir "memory.csv") -RunDir $RunDir }

    $logEvidence = Get-LogEvidence -LogPath $LogPath -ExitCode $ExitCode -ExitCodeKnown $ExitCodeKnown -Mp4Path $mp4Source
    $metadata = [ordered]@{
        faultKind = $FaultKindValue
        dllScenario = $DllScenarioValue
        configuredDurationSec = $Item.DurationSec
        maxLagMs = 8000
        autoTestScenario = (Get-AutoTestRuntime -Item $Item).Scenario
        sourceRoot = $SourceRoot
        evidence = @(
            "SubRec.log is written with SUBREC_LOG_FILE for this run.",
            "mp4 path is pinned with SUBREC_AUTOTEST_OUTPUT for this run.",
            "GUI is launched only by an Interactive scheduled task wrapper."
        )
    }
    if ($ExitCodeKnown) { $metadata["exitCode"] = $ExitCode }
    if ($null -ne $TaskResult) { $metadata["taskResult"] = $TaskResult }
    if ($TimedOut) { $metadata["timedOut"] = $true; $metadata["pendingManual"] = $true }
    foreach ($key in @("processTerminated", "mp4Finalized", "recordingUnaffected")) {
        if ($logEvidence.Contains($key)) { $metadata[$key] = $logEvidence[$key] }
    }
    if ($PreparationNote) { $metadata["preparationNote"] = $PreparationNote }

    $manifest = [ordered]@{
        schema = "obs-gap-matrix/v1"
        scenario = $Item.Scenario
        group = $Item.Group
        run = $Item.Run
        startedUtc = $StartedUtc.ToString("o")
        endedUtc = $EndedUtc.ToString("o")
        durationSec = [math]::Round(($EndedUtc - $StartedUtc).TotalSeconds, 3)
        paths = $paths
        notes = @(
            (Get-ScenarioNote -Name $Item.Scenario),
            "No screen capture API or tool is used by this driver.",
            $PreparationNote
        )
        metadata = $metadata
    }
    $manifestPath = Join-Path $RunDir "manifest.json"
    $manifest | ConvertTo-Json -Depth 12 | Set-Content -LiteralPath $manifestPath -Encoding UTF8
    return $manifestPath
}

function New-T6Manifest {
    param([pscustomobject]$Item, [string]$RunDir)
    New-Item -ItemType Directory -Path $RunDir -Force | Out-Null
    $sourceRuns = @()
    foreach ($sourceScenario in @("T1", "T2", "T3")) {
        $sourceRoot = Join-Path (Join-Path $OutputRoot $sourceScenario) $Item.Group
        if (-not (Test-Path -LiteralPath $sourceRoot -PathType Container)) { continue }
        foreach ($manifest in @(Get-ChildItem -LiteralPath $sourceRoot -Filter "manifest.json" -File -Recurse -ErrorAction SilentlyContinue | Sort-Object FullName)) {
            Assert-SafePc3Path -Value $manifest.FullName -Label "T6 source manifest"
            $sourceRuns += (Get-RelativePath -Base $OutputRoot -Path $manifest.FullName)
        }
    }
    $metadata = [ordered]@{
        pendingManual = $true
        sourceRuns = $sourceRuns
        preparationNote = "Provide one offline full-recognition SRT for each source run; this manifest intentionally does not copy a global latest file."
    }
    $manifest = [ordered]@{
        schema = "obs-gap-matrix/v1"
        scenario = "T6"
        group = $Item.Group
        run = $Item.Run
        startedUtc = [datetime]::UtcNow.ToString("o")
        endedUtc = [datetime]::UtcNow.ToString("o")
        durationSec = 0
        paths = @{}
        notes = @((Get-ScenarioNote -Name "T6"), "sourceRuns are relative to OutputRoot; no process was started.")
        metadata = $metadata
    }
    $manifestPath = Join-Path $RunDir "manifest.json"
    $manifest | ConvertTo-Json -Depth 12 | Set-Content -LiteralPath $manifestPath -Encoding UTF8
    return $manifestPath
}

function Show-Plan {
    param([object[]]$Items)
    Write-Host "OBS P6 matrix plan (DryRun=$DryRun)" -ForegroundColor Cyan
    Write-Host "DryRun performs no registry/INI backup, setting change, task registration, process start, or artifact write."
    Write-Host ("Settings backend: {0}; Repeat=0 means the section 6.2 default counts; DurationSec=0 means per-scenario defaults." -f $SettingsBackend)
    $Items | Format-Table Scenario, Group, Run, DurationSec, Note -AutoSize
}

$scenarios = Expand-List -Values $Scenario
$groups = Expand-List -Values $Group
if ($scenarios.Count -eq 0) { throw "No scenarios selected." }
if ($groups.Count -eq 0) { throw "No groups selected." }
foreach ($scenarioName in $scenarios) {
    if ($scenarioName -notin @("T1", "T2", "T3", "T4", "T5", "T6", "T7", "T8")) { throw "Invalid scenario: $scenarioName" }
}
foreach ($groupName in $groups) {
    if ($groupName -notin @("G0", "G1", "G2")) { throw "Invalid group: $groupName" }
}
if ($SettingsBackend -in @("ini", "both") -and [string]::IsNullOrWhiteSpace($SettingsPath)) {
    throw "-SettingsPath is required when -SettingsBackend is ini or both."
}
Assert-PathInputs -Values @(
    $OutputRoot, $SubRecPath, $SubRecArguments, $AppOutputRoot, $SettingsPath,
    $ReferenceText, $OfflineSrt, $MemoryCsv, $FaultKind, $DllScenario,
    $ExternalPreparationNote, $SettingsOverride
)

$plan = @()
foreach ($scenarioName in $scenarios) {
    $durations = @(Get-DefaultDurations -Name $scenarioName)
    foreach ($groupName in $groups) {
        for ($index = 0; $index -lt $durations.Count; ++$index) {
            $plan += [pscustomobject]@{
                Scenario = $scenarioName
                Group = $groupName
                Run = $index + 1
                DurationSec = [int]$durations[$index]
                Note = Get-ScenarioNote -Name $scenarioName
            }
        }
    }
}

if ($DryRun) {
    Show-Plan -Items $plan
    exit 0
}

$hasProcessRun = @($plan | Where-Object { $_.Scenario -ne "T6" }).Count -gt 0
if ($hasProcessRun) {
    if ([string]::IsNullOrWhiteSpace($SubRecPath)) { throw "Actual process runs require -SubRecPath; use -DryRun to inspect a plan only." }
    if (-not (Test-Path -LiteralPath $SubRecPath -PathType Leaf)) { throw "SubRec executable not found: $SubRecPath" }
}
if ([string]::IsNullOrWhiteSpace($AppOutputRoot) -and $SubRecPath) { $AppOutputRoot = Split-Path -Parent $SubRecPath }
if ($AppOutputRoot) {
    Assert-SafePc3Path -Value $AppOutputRoot -Label "application output root"
    if (-not (Test-Path -LiteralPath $AppOutputRoot -PathType Container)) { throw "App output root not found: $AppOutputRoot" }
}
Assert-SafePc3Path -Value $OutputRoot -Label "output root"
New-Item -ItemType Directory -Path $OutputRoot -Force | Out-Null

try {
    $allOverrides = @()
    foreach ($groupName in $groups) { $allOverrides += Get-GroupOverrides -Name $groupName }
    $allOverrides += @($SettingsOverride)
    if ($SettingsBackend -in @("registry", "both")) {
        $RegistrySnapshot = @(Get-RegistryValueSnapshot -Overrides $allOverrides)
    }
    if ($SettingsBackend -in @("ini", "both")) {
        Assert-SafePc3Path -Value $SettingsPath -Label "settings path"
        if (Test-Path -LiteralPath $SettingsPath -PathType Leaf) {
            $IniHadFile = $true
            $IniBackupBytes = [System.IO.File]::ReadAllBytes($SettingsPath)
        }
    }

    foreach ($item in $plan) {
        $runDir = Join-Path (Join-Path (Join-Path $OutputRoot $item.Scenario) $item.Group) ("run{0:D2}" -f $item.Run)
        Assert-SafePc3Path -Value $runDir -Label "run output directory"
        if ($item.Scenario -eq "T6") {
            $manifestPath = New-T6Manifest -Item $item -RunDir $runDir
            Write-Host "T6 manifest: $manifestPath"
            continue
        }

        $overrides = @()
        $overrides += Get-GroupOverrides -Name $item.Group
        $overrides += @($SettingsOverride)
        if ($SettingsBackend -in @("registry", "both")) { Set-RegistryOverrides -Overrides $overrides }
        if ($SettingsBackend -in @("ini", "both")) { Set-IniOverrides -Path $SettingsPath -Overrides $overrides }

        New-Item -ItemType Directory -Path $runDir -Force | Out-Null
        $artifactDir = Join-Path $runDir "artifacts"
        New-Item -ItemType Directory -Path $artifactDir -Force | Out-Null
        $outputFile = Join-Path $artifactDir "record.mp4"
        $logPath = Join-Path $runDir "SubRec.log"
        $exitCodePath = Join-Path $runDir "wrapper.exitcode"
        $wrapperPath = Join-Path $runDir "run-wrapper.ps1"
        $workingDirectory = Split-Path -Parent $SubRecPath
        $taskName = "SubRec-ObsP6-$($item.Scenario)-$($item.Group)-$($item.Run)-$([guid]::NewGuid().ToString('N').Substring(0, 8))"
        $TaskNames += $taskName
        $note = Get-ScenarioNote -Name $item.Scenario
        if ($ExternalPreparationNote) { $note = "$note $ExternalPreparationNote" }
        if ($FaultKind) { $note = "$note faultKind=$FaultKind" }
        if ($DllScenario) { $note = "$note dllScenario=$DllScenario" }
        New-AutoTestWrapper -Item $item -WrapperPath $wrapperPath -OutputFile $outputFile -LogPath $logPath -ExitCodePath $exitCodePath -WorkingDirectory $workingDirectory

        $startedUtc = [datetime]::UtcNow
        Write-Host ("Starting {0}/{1}/run{2:D2} via Interactive scheduled task; AutoTest controls start/stop/exit." -f $item.Scenario, $item.Group, $item.Run) -ForegroundColor Cyan
        Invoke-InteractiveScheduledTask -TaskName $taskName -WrapperPath $wrapperPath -WorkingDirectory $workingDirectory
        $wait = Wait-InteractiveScheduledTask -TaskName $taskName -ExitCodePath $exitCodePath -TimeoutSeconds $WaitTimeoutSec
        $endedUtc = [datetime]::UtcNow
        $exitKnown = $null -ne $wait.ExitCode
        $exitCode = if ($exitKnown) { [int]$wait.ExitCode } else { 0 }
        $taskResult = if ($null -ne $wait.TaskResult) { [int]$wait.TaskResult } else { $null }
        $manifestPath = Collect-RunArtifacts -Item $item -StartedUtc $startedUtc -EndedUtc $endedUtc `
            -RunDir $runDir -LogPath $logPath -OutputFile $outputFile -SourceRoot $AppOutputRoot `
            -ExitCode $exitCode -ExitCodeKnown $exitKnown -TaskResult $taskResult -TimedOut $wait.TimedOut `
            -ReferencePath $ReferenceText -OfflinePath $OfflineSrt -MemoryPath $MemoryCsv `
            -FaultKindValue $FaultKind -DllScenarioValue $DllScenario -PreparationNote $note
        Write-Host "Manifest: $manifestPath"
        Unregister-ScheduledTask -TaskName $taskName -Confirm:$false -ErrorAction SilentlyContinue
    }
}
finally {
    foreach ($taskName in $TaskNames) {
        Unregister-ScheduledTask -TaskName $taskName -Confirm:$false -ErrorAction SilentlyContinue
    }
    if ($SettingsBackend -in @("ini", "both") -and $SettingsPath) {
        if ($IniHadFile) {
            [System.IO.File]::WriteAllBytes($SettingsPath, $IniBackupBytes)
        } elseif (Test-Path -LiteralPath $SettingsPath -PathType Leaf) {
            [System.IO.File]::Delete($SettingsPath)
        }
    }
    if ($SettingsBackend -in @("registry", "both") -and $RegistrySnapshot.Count -gt 0) {
        Restore-RegistryOverrides -Snapshots $RegistrySnapshot
    }
}

Write-Host "OBS P6 matrix collection complete: $OutputRoot" -ForegroundColor Green
