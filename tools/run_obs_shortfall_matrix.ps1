[CmdletBinding()]
param(
    [switch]$DryRun,
    [switch]$RestoreOnly,
    [switch]$Overwrite,
    [string[]]$Scenario = @("T1", "T2", "T3", "T4", "T5", "T6", "T7", "T8"),
    [string[]]$Group = @("G0", "G1", "G2"),
    [ValidateRange(0, 100)]
    [int]$Repeat = 0,
    [string]$OutputRoot = (Join-Path $PSScriptRoot "..\obs-p6-matrix"),
    [string]$SubRecPath = "",
    [string]$SubRecArguments = "",
    [ValidateSet("new", "old")]
    [string]$UiMode = "new",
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
    [string]$PerRunEvidenceRoot = "",
    [string]$FaultKind = "",
    [string]$DllScenario = "",
    [string]$ExternalPreparationNote = ""
)

$ErrorActionPreference = "Stop"
$UiMode = $UiMode.ToLowerInvariant()
$RegistryTreeRoot = "HKCU:\Software\SubRec"
$RegistryRoot = "HKCU:\Software\SubRec\SubRec"
$RegistryExportRoot = "HKCU\Software\SubRec"
$RegistrySnapshot = @()
$RegistryHadTree = $false
$IniHadFile = $false
$IniBackupBytes = $null
$TaskNames = @()
$RunRecords = @()
$RestoreErrors = @()
$BackupMarkerPath = $null
$RegistryBackupPath = $null
$IniBackupPath = $null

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

function Assert-ReferenceTextFormat {
    if ([string]::IsNullOrWhiteSpace($ReferenceText)) { return }
    $extension = [System.IO.Path]::GetExtension($ReferenceText).ToLowerInvariant()
    if ($extension -notin @(".srt", ".vtt")) {
        throw "-ReferenceText only accepts timestamped .srt or .vtt files; got: $ReferenceText"
    }
}

function Convert-ToSigned32Value {
    param([object]$Value)
    if ($null -eq $Value) { return $null }
    try {
        $number = [int64]$Value
        if ($number -lt 0) {
            if ($number -ge -2147483648) { return $number }
            $number += 4294967296
        }
        if ($number -lt 0 -or $number -gt 4294967295) { return $null }
        if ($number -ge 2147483648) { return $number - 4294967296 }
        return $number
    } catch {
        return $null
    }
}

function Convert-ToExitCodeHex {
    param([object]$Value)
    if ($null -eq $Value) { return $null }
    try {
        $number = [int64]$Value
        if ($number -lt 0) { $number += 4294967296 }
        if ($number -lt 0 -or $number -gt 4294967295) { return $null }
        return ("0x{0}" -f $number.ToString("X8"))
    } catch {
        return $null
    }
}

function Get-SafeTaskResult {
    param([object]$Info)
    if ($null -eq $Info) { return $null }
    try {
        $signed = Convert-ToSigned32Value -Value ([int64]$Info.LastTaskResult)
        if ($null -eq $signed) { return $null }
        return [pscustomobject]@{
            Value = $signed
            Hex = Convert-ToExitCodeHex -Value $signed
        }
    } catch {
        Write-Warning "Unable to read scheduled-task LastTaskResult: $($_.Exception.Message)"
        return $null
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
        "T7" { return "Uses ten AutoTest pause/resume cycles with per-cycle 1-30 s durations; stripped builds require manual execution." }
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

function Test-RegistryKeyExists {
    param([string]$Path)
    return [bool](Test-Path -LiteralPath $Path -PathType Container)
}

function New-RegistryKey {
    param([string]$Path)
    New-Item -ItemType Directory -Path $Path | Out-Null
}

function Ensure-RegistryKey {
    param([string]$Path)
    if ([string]::IsNullOrWhiteSpace($Path) -or (Test-RegistryKeyExists -Path $Path)) { return }
    $parent = Split-Path -Parent $Path
    if ($parent -and $parent -ne $Path -and -not (Test-RegistryKeyExists -Path $parent)) {
        Ensure-RegistryKey -Path $parent
    }
    if (-not (Test-RegistryKeyExists -Path $Path)) {
        New-RegistryKey -Path $Path
    }
}

function Set-RegistryValue {
    param(
        [string]$Path,
        [string]$Name,
        [object]$Value,
        [string]$PropertyType
    )
    New-ItemProperty -LiteralPath $Path -Name $Name -Value $Value -PropertyType $PropertyType -Force | Out-Null
}

function Join-RegistryProviderPath {
    param([string]$Root, [string]$Child)
    return (Join-Path $Root $Child)
}

function Get-RegistryValueSnapshot {
    param([string[]]$Overrides)
    $snapshots = @()
    $seen = @{}
    foreach ($override in @($Overrides)) {
        $setting = Split-Setting -Override $override
        $registryPath = Join-RegistryProviderPath -Root $RegistryRoot -Child ($setting.Section -replace "/", "\")
        $identity = ($registryPath + "|" + $setting.Name).ToLowerInvariant()
        if ($seen.ContainsKey($identity)) { continue }
        $seen[$identity] = $true
        $keyExists = Test-Path -LiteralPath $registryPath
        $valueExists = $false
        $oldValue = $null
        $valueKind = $null
        if ($keyExists) {
            $item = Get-Item -LiteralPath $registryPath
            $names = @($item.GetValueNames())
            if ($names -contains $setting.Name) {
                $valueExists = $true
                $oldValue = $item.GetValue($setting.Name, $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
                $valueKind = [string]$item.GetValueKind($setting.Name)
            }
        }
        $snapshots += [pscustomobject]@{
            Path = $registryPath
            Name = $setting.Name
            KeyExists = [bool]$keyExists
            ValueExists = [bool]$valueExists
            ValueKind = $valueKind
            Value = $oldValue
        }
    }
    return @($snapshots)
}

function Convert-ToRegistryPropertyType {
    param([string]$ValueKind)
    switch ($ValueKind) {
        "String" { return "String" }
        "ExpandString" { return "ExpandString" }
        "Binary" { return "Binary" }
        "DWord" { return "DWord" }
        "QWord" { return "QWord" }
        "MultiString" { return "MultiString" }
        default { return "String" }
    }
}

function Convert-ToRegistryValue {
    param([object]$Value, [string]$ValueKind)
    switch ($ValueKind) {
        "Binary" { return [byte[]]@($Value) }
        "MultiString" { return [string[]]@($Value) }
        "DWord" { return [int]$Value }
        "QWord" { return [long]$Value }
        default { return $Value }
    }
}

function Test-RegistryKeyEmpty {
    param([string]$Path)
    if (-not (Test-Path -LiteralPath $Path)) { return $true }
    $item = Get-Item -LiteralPath $Path
    return (@($item.GetValueNames()).Count -eq 0 -and @($item.GetSubKeyNames()).Count -eq 0)
}

function Set-RegistrySnapshotValue {
    param([object]$Snapshot)
    if ($Snapshot.KeyExists) {
        Ensure-RegistryKey -Path $Snapshot.Path
    }
    if ($Snapshot.ValueExists) {
        Ensure-RegistryKey -Path $Snapshot.Path
        $kind = Convert-ToRegistryPropertyType -ValueKind ([string]$Snapshot.ValueKind)
        $value = Convert-ToRegistryValue -Value $Snapshot.Value -ValueKind ([string]$Snapshot.ValueKind)
        Set-RegistryValue -Path $Snapshot.Path -Name $Snapshot.Name -Value $value -PropertyType $kind
    } elseif (Test-Path -LiteralPath $Snapshot.Path) {
        Remove-ItemProperty -LiteralPath $Snapshot.Path -Name $Snapshot.Name -ErrorAction SilentlyContinue
    }
    if (-not $Snapshot.KeyExists -and (Test-RegistryKeyEmpty -Path $Snapshot.Path)) {
        Remove-Item -LiteralPath $Snapshot.Path -Force -ErrorAction SilentlyContinue
    }
}

function Set-RegistryOverrides {
    param([string[]]$Overrides)
    foreach ($override in @($Overrides)) {
        $setting = Split-Setting -Override $override
        $registryPath = Join-RegistryProviderPath -Root $RegistryRoot -Child ($setting.Section -replace "/", "\")
        Ensure-RegistryKey -Path $registryPath
        Set-RegistryValue -Path $registryPath -Name $setting.Name -Value $setting.Value -PropertyType String
    }
}

function Restore-RegistryOverrides {
    param([object[]]$Snapshots)
    foreach ($snapshot in @($Snapshots)) {
        Set-RegistrySnapshotValue -Snapshot $snapshot
    }
}

function Test-RegistryTreeExists {
    return [bool](Test-Path -LiteralPath $RegistryTreeRoot -PathType Container)
}

function Export-RegistryTree {
    param([string]$Destination)
    if (-not (Test-RegistryTreeExists)) { return $false }
    & reg.exe export $RegistryExportRoot $Destination /y | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "reg.exe export failed with exit code $LASTEXITCODE" }
    return $true
}

function Remove-RegistryTree {
    if (Test-RegistryTreeExists) {
        Remove-Item -LiteralPath $RegistryTreeRoot -Recurse -Force -ErrorAction Stop
    }
}

function Import-RegistryTree {
    param([string]$Source)
    & reg.exe import $Source | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "reg.exe import failed with exit code $LASTEXITCODE" }
}

function Read-TextFileWithBomDetection {
    param([string]$Path)
    $reader = New-Object -TypeName System.IO.StreamReader -ArgumentList @($Path, [System.Text.Encoding]::UTF8, $true)
    try {
        return $reader.ReadToEnd()
    } finally {
        $reader.Dispose()
    }
}

function Convert-RegistryRegQuotedString {
    param([string]$Text)
    $value = [string]$Text
    if ($value.Length -ge 2 -and $value.StartsWith('"') -and $value.EndsWith('"')) {
        $value = $value.Substring(1, $value.Length - 2)
    }
    $builder = New-Object System.Text.StringBuilder
    for ($index = 0; $index -lt $value.Length; ++$index) {
        $character = $value[$index]
        if ($character -eq [char]92 -and $index + 1 -lt $value.Length) {
            $next = $value[$index + 1]
            if ($next -eq [char]92 -or $next -eq [char]34) {
                [void]$builder.Append($next)
                $index++
                continue
            }
        }
        [void]$builder.Append($character)
    }
    return $builder.ToString()
}

function Convert-RegistryRegHexData {
    param([string]$Text)
    $bytes = @()
    foreach ($part in ([string]$Text -split ",")) {
        $clean = $part.Trim()
        if ([string]::IsNullOrWhiteSpace($clean)) { continue }
        $bytes += [Convert]::ToByte($clean, 16)
    }
    return (($bytes | ForEach-Object { ([byte]$_).ToString("X2") }) -join "")
}

function Convert-RegistryRegFileToState {
    param([string]$Path)
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        throw "Registry backup file is missing: $Path"
    }
    $text = Read-TextFileWithBomDetection -Path $Path
    $logicalLines = @()
    $pending = ""
    foreach ($rawLine in ($text -split "`r?`n")) {
        $line = [string]$rawLine
        if ($pending) {
            $line = $pending + $line.Trim()
            $pending = ""
        }
        $trimmed = $line.TrimEnd()
        if ($trimmed.EndsWith([string][char]92)) {
            $pending = $trimmed.Substring(0, $trimmed.Length - 1)
            continue
        }
        $logicalLines += $line
    }
    if ($pending) { $logicalLines += $pending }

    $records = @()
    $currentKey = $null
    foreach ($rawLine in $logicalLines) {
        $line = ([string]$rawLine).Trim()
        if ([string]::IsNullOrWhiteSpace($line) -or $line.StartsWith(";") -or $line.StartsWith("#")) { continue }
        if ($line -match '^\[([^\]]+)\]$') {
            $currentKey = $matches[1].ToLowerInvariant()
            $records += "K|$currentKey"
            continue
        }
        if ($null -eq $currentKey) { continue }

        $valueName = $null
        $rightHandSide = $null
        if ($line -match '^@\s*=\s*(.*)$') {
            $valueName = ""
            $rightHandSide = $matches[1].Trim()
        } elseif ($line -match '^\s*"((?:\\.|[^"])*)"\s*=\s*(.*)$') {
            $valueName = Convert-RegistryRegQuotedString -Text ('"' + $matches[1] + '"')
            $rightHandSide = $matches[2].Trim()
        } else {
            throw "Unrecognized registry value line in ${Path}: $line"
        }

        $valueKind = $null
        $valueData = $null
        if ($rightHandSide -match '^"((?:\\.|[^"])*)"\s*$') {
            $valueKind = "String"
            $valueData = Convert-RegistryRegQuotedString -Text ('"' + $matches[1] + '"')
        } elseif ($rightHandSide -match '^dword:([0-9a-fA-F]+)\s*$') {
            $valueKind = "DWord"
            $valueData = ([uint32]([Convert]::ToUInt32($matches[1], 16))).ToString("X8")
        } elseif ($rightHandSide -match '^hex(?:\(([^\)]+)\))?:(.*)$') {
            $tag = if ($matches[1]) { $matches[1].ToLowerInvariant() } else { "" }
            switch ($tag) {
                "1" { $valueKind = "String" }
                "2" { $valueKind = "ExpandString" }
                "3" { $valueKind = "Binary" }
                "7" { $valueKind = "MultiString" }
                "b" { $valueKind = "QWord" }
                default { $valueKind = if ($tag) { "Hex($tag)" } else { "Binary" } }
            }
            $valueData = Convert-RegistryRegHexData -Text $matches[2]
        } else {
            throw "Unrecognized registry value data in ${Path}: $rightHandSide"
        }
        $record = [ordered]@{
            key = $currentKey
            name = $valueName.ToLowerInvariant()
            kind = $valueKind
            data = $valueData
        }
        $records += "V|$($record | ConvertTo-Json -Compress)"
    }
    return @($records | Sort-Object)
}

function Test-RegistryTreeStateEqual {
    param([object[]]$Expected, [object[]]$Actual)
    $expectedItems = @($Expected | ForEach-Object { [string]$_ } | Sort-Object)
    $actualItems = @($Actual | ForEach-Object { [string]$_ } | Sort-Object)
    if ($expectedItems.Count -ne $actualItems.Count) { return $false }
    for ($index = 0; $index -lt $expectedItems.Count; ++$index) {
        if ($expectedItems[$index] -cne $actualItems[$index]) { return $false }
    }
    return $true
}

function Test-RegistryTreeMatchesState {
    param([object[]]$ExpectedState)
    $temporaryPath = [System.IO.Path]::GetTempFileName()
    try {
        $currentExists = [bool](Export-RegistryTree -Destination $temporaryPath)
        $actualState = @()
        if ($currentExists) {
            $actualState = @(Convert-RegistryRegFileToState -Path $temporaryPath)
        }
        if (-not (Test-RegistryTreeStateEqual -Expected $ExpectedState -Actual $actualState)) {
            throw "Registry restore verification failed: current HKCU\Software\SubRec does not match its backup tree."
        }
    } finally {
        if (Test-Path -LiteralPath $temporaryPath -PathType Leaf) {
            Remove-Item -LiteralPath $temporaryPath -Force -ErrorAction SilentlyContinue
        }
    }
}

function Test-ObjectPropertyPresent {
    param([object]$Object, [string]$Name)
    return ($null -ne $Object -and $null -ne $Object.PSObject.Properties[$Name])
}

function Write-SettingsBackup {
    param([object[]]$Snapshots)
    $payload = [ordered]@{
        schema = "obs-p6-settings-backup/v1"
        createdUtc = [datetime]::UtcNow.ToString("o")
        registryRoot = $RegistryRoot
        registryManaged = [bool]($SettingsBackend -in @("registry", "both"))
        registryBackupPath = $RegistryBackupPath
        registryExists = if ($SettingsBackend -in @("registry", "both")) { [bool]$RegistryHadTree } else { $null }
        snapshots = @($Snapshots)
        ini = [ordered]@{
            path = $SettingsPath
            managed = [bool]($SettingsBackend -in @("ini", "both"))
            exists = [bool]$IniHadFile
            backupPath = $IniBackupPath
        }
    }
    $payload | ConvertTo-Json -Depth 16 | Set-Content -LiteralPath $BackupMarkerPath -Encoding UTF8
}

function Create-SettingsBackups {
    param([object[]]$Snapshots)
    $BackupMarkerPath = Join-Path $OutputRoot "settings-backup.json"
    $script:BackupMarkerPath = $BackupMarkerPath
    $script:RegistryBackupPath = Join-Path $OutputRoot "SubRec-backup.reg"
    $script:IniBackupPath = if ($SettingsBackend -in @("ini", "both")) { Join-Path $OutputRoot "SubRec.ini.bak" } else { $null }
    if ($script:IniBackupPath -and (Test-Path -LiteralPath $script:IniBackupPath -PathType Leaf)) {
        throw "INI backup target already exists: $script:IniBackupPath"
    }
    if ($SettingsBackend -in @("registry", "both")) {
        $script:RegistryHadTree = [bool](Test-RegistryTreeExists)
        if ($script:RegistryHadTree) { Export-RegistryTree -Destination $RegistryBackupPath | Out-Null }
    }
    if ($SettingsBackend -in @("ini", "both") -and $SettingsPath -and $IniHadFile) {
        [System.IO.File]::Copy($SettingsPath, $IniBackupPath, $true)
    }
    Write-SettingsBackup -Snapshots $Snapshots
}

function Read-SettingsBackup {
    if (-not (Test-Path -LiteralPath $BackupMarkerPath -PathType Leaf)) {
        throw "No settings-backup.json found under $OutputRoot."
    }
    $data = Get-Content -LiteralPath $BackupMarkerPath -Raw | ConvertFrom-Json
    $snapshots = @()
    if ($data.snapshots) { $snapshots = @($data.snapshots) }
    return [pscustomobject]@{ Data = $data; Snapshots = $snapshots }
}

function Restore-RegistryFromBackup {
    param([object]$Backup)
    $data = $Backup.Data
    $registryBackupPath = if ($data.registryBackupPath) { [string]$data.registryBackupPath } else { $null }
    $managed = $false
    if (Test-ObjectPropertyPresent -Object $data -Name "registryManaged") {
        $managed = [bool]$data.registryManaged
    } elseif (($Backup.Snapshots.Count -gt 0) -or ($registryBackupPath -and (Test-Path -LiteralPath $registryBackupPath -PathType Leaf))) {
        $managed = $true
    }
    if (-not $managed) { return }

    $hasRegistryExists = Test-ObjectPropertyPresent -Object $data -Name "registryExists"
    $registryExists = if ($hasRegistryExists) { [bool]$data.registryExists } else { $null }
    if ($registryBackupPath -and (Test-Path -LiteralPath $registryBackupPath -PathType Leaf)) {
        $expectedState = @(Convert-RegistryRegFileToState -Path $registryBackupPath)
        Remove-RegistryTree
        Import-RegistryTree -Source $registryBackupPath
        Test-RegistryTreeMatchesState -ExpectedState $expectedState
        return
    }
    if ($hasRegistryExists -and -not $registryExists) {
        Remove-RegistryTree
        Test-RegistryTreeMatchesState -ExpectedState @()
        return
    }
    if ($hasRegistryExists -and $registryExists) {
        throw "Registry backup file is missing: $registryBackupPath"
    }
    if ($Backup.Snapshots.Count -gt 0) {
        Restore-RegistryOverrides -Snapshots $Backup.Snapshots
    }
}

function Test-FileBytesEqual {
    param([string]$FirstPath, [string]$SecondPath)
    if (-not (Test-Path -LiteralPath $FirstPath -PathType Leaf) -or -not (Test-Path -LiteralPath $SecondPath -PathType Leaf)) {
        return $false
    }
    $first = [System.IO.File]::ReadAllBytes($FirstPath)
    $second = [System.IO.File]::ReadAllBytes($SecondPath)
    if ($first.Length -ne $second.Length) { return $false }
    for ($index = 0; $index -lt $first.Length; ++$index) {
        if ($first[$index] -ne $second[$index]) { return $false }
    }
    return $true
}

function Restore-SettingsBackups {
    param([object]$Backup)
    $errors = @()
    try {
        $ini = $Backup.Data.ini
        if ($ini -and [bool]$ini.managed) {
            $iniPath = if ($ini.path) { [string]$ini.path } else { $null }
            $iniBackup = if ($ini.backupPath) { [string]$ini.backupPath } else { $null }
            if ($iniPath) {
                if ([bool]$ini.exists -and $iniBackup -and (Test-Path -LiteralPath $iniBackup -PathType Leaf)) {
                    [System.IO.File]::Copy($iniBackup, $iniPath, $true)
                } elseif ([bool]$ini.exists) {
                    throw "INI backup file is missing: $iniBackup"
                } elseif (-not [bool]$ini.exists -and (Test-Path -LiteralPath $iniPath -PathType Leaf)) {
                    [System.IO.File]::Delete($iniPath)
                }
            }
            if ([bool]$ini.exists) {
                if (-not $iniBackup -or -not (Test-FileBytesEqual -FirstPath $iniPath -SecondPath $iniBackup)) {
                    throw "INI restore verification failed: $iniPath does not match its backup."
                }
            } elseif (Test-Path -LiteralPath $iniPath -PathType Leaf) {
                throw "INI restore verification failed: original INI file should be absent: $iniPath"
            }
        }
    } catch {
        $errors += "INI restore: $($_.Exception.Message)"
    }
    try {
        Restore-RegistryFromBackup -Backup $Backup
    } catch {
        $errors += "registry restore: $($_.Exception.Message)"
    }
    return @($errors)
}

function Remove-SettingsBackups {
    param([object]$Backup = $null)
    $paths = @()
    if ($Backup -and $Backup.Data.registryBackupPath) {
        $paths += [string]$Backup.Data.registryBackupPath
    }
    if ($Backup -and $Backup.Data.ini -and [bool]$Backup.Data.ini.managed -and $Backup.Data.ini.backupPath) {
        $paths += [string]$Backup.Data.ini.backupPath
    }
    $paths += $BackupMarkerPath
    $seen = @{}
    foreach ($path in $paths) {
        if ($path -and -not $seen.ContainsKey([string]$path)) {
            $seen[[string]$path] = $true
            if (Test-Path -LiteralPath $path -PathType Leaf) {
                Remove-Item -LiteralPath $path -Force -ErrorAction Stop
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
        [string]$PidPath,
        [string]$WorkingDirectory,
        [string]$PauseMsList = ""
    )
    $runtime = Get-AutoTestRuntime -Item $Item
    $quitMs = [int64]$runtime.DurationMs + 120000
    $lines = @(
        '$ErrorActionPreference = "Continue"',
        ('$executable = ' + (Quote-PowerShellLiteral -Value $SubRecPath)),
        ('$arguments = ' + (Quote-PowerShellLiteral -Value $SubRecArguments)),
        ('$workingDirectory = ' + (Quote-PowerShellLiteral -Value $WorkingDirectory)),
        ('$exitCodePath = ' + (Quote-PowerShellLiteral -Value $ExitCodePath)),
        ('$pidPath = ' + (Quote-PowerShellLiteral -Value $PidPath)),
        ('$waitTimeoutMs = ' + ([string]([int64]$WaitTimeoutSec * 1000))),
        ('$env:SUBREC_AUTOTEST_SCENARIO = ' + (Quote-PowerShellLiteral -Value $runtime.Scenario)),
        ('$env:SUBREC_AUTOTEST_UI = ' + (Quote-PowerShellLiteral -Value $UiMode)),
        ('$env:SUBREC_AUTOTEST_OUTPUT = ' + (Quote-PowerShellLiteral -Value $OutputFile)),
        ('$env:SUBREC_LOG_FILE = ' + (Quote-PowerShellLiteral -Value $LogPath)),
        ('$env:SUBREC_AUTOTEST_QUIT_MS = ' + (Quote-PowerShellLiteral -Value ([string]$quitMs))),
        '$env:SUBREC_DEBUG_LOG = "1"',
        'Remove-Item Env:SUBREC_TEST_ASR_SETTINGS -ErrorAction SilentlyContinue',
        'Remove-Item Env:SUBREC_AUTOTEST_PAUSE_CYCLES -ErrorAction SilentlyContinue',
        'Remove-Item Env:SUBREC_AUTOTEST_PAUSE_MS -ErrorAction SilentlyContinue',
        'Remove-Item Env:SUBREC_AUTOTEST_PAUSE_MS_LIST -ErrorAction SilentlyContinue',
        'Remove-Item Env:SUBREC_AUTOTEST_RECORD_SECONDS -ErrorAction SilentlyContinue',
        'Remove-Item Env:SUBREC_AUTOTEST_RECORD_MS -ErrorAction SilentlyContinue'
    )
    if ($Item.Scenario -eq "T7") {
        $lines += ('$env:SUBREC_AUTOTEST_RECORD_SECONDS = ' + (Quote-PowerShellLiteral -Value ([string]$Item.DurationSec)))
        $lines += ('$env:SUBREC_AUTOTEST_RECORD_MS = ' + (Quote-PowerShellLiteral -Value ([string]$runtime.DurationMs)))
        $lines += ('$env:SUBREC_AUTOTEST_PAUSE_CYCLES = ' + (Quote-PowerShellLiteral -Value "10"))
        $lines += ('$env:SUBREC_AUTOTEST_PAUSE_MS = ' + (Quote-PowerShellLiteral -Value ([string]$PauseMs)))
        $lines += ('$env:SUBREC_AUTOTEST_PAUSE_MS_LIST = ' + (Quote-PowerShellLiteral -Value $PauseMsList))
    } else {
        $lines += ('$env:SUBREC_AUTOTEST_RECORD_MS = ' + (Quote-PowerShellLiteral -Value ([string]$runtime.DurationMs)))
    }
    $lines += @(
        'Set-Location -LiteralPath $workingDirectory',
        '$code = 125',
        '$timedOut = $false',
        'try {',
        '    $psi = New-Object System.Diagnostics.ProcessStartInfo',
        '    $psi.FileName = $executable',
        '    $psi.WorkingDirectory = $workingDirectory',
        '    $psi.UseShellExecute = $false',
        '    if (-not [string]::IsNullOrWhiteSpace($arguments)) { $psi.Arguments = $arguments }',
        '    $process = [System.Diagnostics.Process]::Start($psi)',
        '    $startTime = $process.StartTime',
        '    $pidRecord = [ordered]@{ Pid = $process.Id; StartTime = $startTime.ToString("o"); StartTimeUtc = $startTime.ToUniversalTime().ToString("o") }',
        '    $pidRecord | ConvertTo-Json -Compress | Set-Content -LiteralPath $pidPath -Encoding ASCII',
        '    if (-not $process.WaitForExit([int]$waitTimeoutMs)) {',
        '        $timedOut = $true',
        '        try { $process.Kill() } catch { $_ | Out-File -LiteralPath ($exitCodePath + ".kill.error") -Encoding UTF8 }',
        '        try { $process.WaitForExit(30000) | Out-Null } catch { }',
        '        Set-Content -LiteralPath ($exitCodePath + ".timeout") -Value "1" -Encoding ASCII',
        '        Set-Content -LiteralPath ($exitCodePath + ".killed") -Value "1" -Encoding ASCII',
        '        $code = 124',
        '    } else {',
        '        $code = [int]$process.ExitCode',
        '    }',
        '} catch {',
        '    $_ | Out-File -LiteralPath ($exitCodePath + ".error") -Encoding UTF8',
        '}',
        '[System.IO.File]::WriteAllText($exitCodePath, [string]$code, [System.Text.Encoding]::ASCII)',
        'exit $code'
    )
    Set-Content -LiteralPath $WrapperPath -Value $lines -Encoding UTF8
}

function Get-CurrentWindowsIdentityName {
    try {
        $identity = [System.Security.Principal.WindowsIdentity]::GetCurrent()
        if ($identity -and -not [string]::IsNullOrWhiteSpace($identity.Name)) {
            return [string]$identity.Name
        }
    } catch {
    }
    return $null
}

function Resolve-InteractiveTaskUser {
    $candidates = @()
    $identityName = $null
    try {
        $identityName = Get-CurrentWindowsIdentityName
    } catch {
        $identityName = $null
    }
    if (-not [string]::IsNullOrWhiteSpace($identityName)) {
        $candidates += [string]$identityName
    }

    $userName = [string]$env:USERNAME
    if (-not [string]::IsNullOrWhiteSpace($userName)) {
        $userDomain = [string]$env:USERDOMAIN
        if ([string]::IsNullOrWhiteSpace($userDomain) -or $userDomain.Equals("WORKGROUP", [System.StringComparison]::OrdinalIgnoreCase)) {
            $prefix = [string]$env:COMPUTERNAME
        } else {
            $prefix = $userDomain
        }
        if (-not [string]::IsNullOrWhiteSpace($prefix)) {
            $candidates += "$prefix\$userName"
        }
        $candidates += $userName
    }

    $result = @()
    $seen = @{}
    foreach ($candidate in $candidates) {
        if ([string]::IsNullOrWhiteSpace([string]$candidate)) { continue }
        $key = ([string]$candidate).ToUpperInvariant()
        if (-not $seen.ContainsKey($key)) {
            $seen[$key] = $true
            $result += [string]$candidate
        }
    }
    return @($result)
}

function Test-AccountMappingFailure {
    param([object]$ErrorRecord)
    $exception = $null
    if ($ErrorRecord -and $ErrorRecord.Exception) { $exception = $ErrorRecord.Exception }
    if ($exception) {
        try {
            $hresult = [int64]$exception.HResult
            if ($hresult -lt 0) { $hresult += 4294967296 }
            if ($hresult -eq 2147943732) { return $true }
        } catch {
        }
    }
    $message = [string]$ErrorRecord
    return ($message -match '(?i)No mapping between account names and security IDs|0x80070534|80070534')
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
    $candidates = @(Resolve-InteractiveTaskUser)
    if ($candidates.Count -eq 0) {
        throw "Unable to resolve an interactive scheduled-task account from the current Windows identity and environment."
    }
    $attempts = @()
    $registered = $false
    foreach ($principalName in $candidates) {
        try {
            $principal = New-ScheduledTaskPrincipal -UserId $principalName -LogonType Interactive -RunLevel Limited
            Register-ScheduledTask -TaskName $TaskName -Action $action -Principal $principal -Force | Out-Null
            $registered = $true
            break
        } catch {
            if (-not (Test-AccountMappingFailure -ErrorRecord $_)) { throw }
            $attempts += "{0}: {1}" -f $principalName, $_.Exception.Message
        }
    }
    if (-not $registered) {
        throw "Register-ScheduledTask failed for all candidate accounts ($($candidates -join ', ')): $($attempts -join '; ')"
    }
    Start-ScheduledTask -TaskName $TaskName
}

function Test-FreshFile {
    param([string]$Path, [datetime]$StartedUtc)
    if ([string]::IsNullOrWhiteSpace($Path) -or -not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $false }
    try {
        return (Get-Item -LiteralPath $Path).LastWriteTimeUtc -ge $StartedUtc
    } catch {
        return $false
    }
}

function Test-RunPidExited {
    param([string]$PidPath, [datetime]$StartedUtc)
    if (-not (Test-FreshFile -Path $PidPath -StartedUtc $StartedUtc)) { return $false }
    try {
        $record = Get-Content -LiteralPath $PidPath -Raw -ErrorAction Stop | ConvertFrom-Json
        $pidValue = [int]$record.Pid
        $recordStart = [datetime]::Parse([string]$record.StartTimeUtc).ToUniversalTime()
        if ($recordStart -lt $StartedUtc.AddSeconds(-2)) {
            Write-Warning "Ignoring stale run.pid ${PidPath}: StartTimeUtc $recordStart predates the run start $StartedUtc."
            return $false
        }
        $process = Get-Process -Id $pidValue -ErrorAction SilentlyContinue
        if ($null -eq $process) { return $true }
        try {
            $actualStart = $process.StartTime.ToUniversalTime()
            if ([math]::Abs(($actualStart - $recordStart).TotalSeconds) -gt 2) {
                Write-Warning "PID $pidValue is no longer the recorded appSubRec process."
                return $true
            }
        } catch {
            Write-Warning "Cannot verify PID $pidValue start time; treating the recorded process as exited."
            return $true
        }
        return $false
    } catch {
        Write-Warning "Cannot validate run.pid ${PidPath}: $($_.Exception.Message)"
        return $false
    }
}

function Wait-InteractiveScheduledTask {
    param([string]$TaskName, [string]$ExitCodePath, [string]$PidPath, [string]$ExpectedPath, [datetime]$StartedUtc, [int]$TimeoutSeconds)
    $deadline = [datetime]::UtcNow.AddSeconds($TimeoutSeconds)
    while ([datetime]::UtcNow -lt $deadline) {
        if (Test-FreshFile -Path $ExitCodePath -StartedUtc $StartedUtc) {
            $text = (Get-Content -LiteralPath $ExitCodePath -Raw -ErrorAction SilentlyContinue)
            $parsed = [int64]0
            if ($null -ne $text -and [int64]::TryParse($text.Trim(), [ref]$parsed)) {
                $pidExited = Test-RunPidExited -PidPath $PidPath -StartedUtc $StartedUtc
                $launchErrorFresh = Test-FreshFile -Path ($ExitCodePath + ".error") -StartedUtc $StartedUtc
                if (-not $pidExited -and -not $launchErrorFresh) {
                    Start-Sleep -Seconds 1
                    continue
                }
                $info = Get-ScheduledTaskInfo -TaskName $TaskName -ErrorAction SilentlyContinue
                $safeTaskResult = Get-SafeTaskResult -Info $info
                $markerTimedOut = Test-Path -LiteralPath ($ExitCodePath + ".timeout") -PathType Leaf
                $markerKilled = Test-FreshFile -Path ($ExitCodePath + ".killed") -StartedUtc $StartedUtc
                return [pscustomobject]@{
                    ExitCode = $parsed
                    ExitCodeHex = Convert-ToExitCodeHex -Value $parsed
                    TaskResult = if ($safeTaskResult) { $safeTaskResult.Value } else { $null }
                    TaskResultHex = if ($safeTaskResult) { $safeTaskResult.Hex } else { $null }
                    TimedOut = (Test-FreshFile -Path ($ExitCodePath + ".timeout") -StartedUtc $StartedUtc)
                    Killed = $markerKilled
                }
            }
        }
        Start-Sleep -Seconds 2
    }
    Stop-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
    $processStopped = $false
    try { $processStopped = Stop-RunAppProcess -PidPath $PidPath -ExpectedPath $ExpectedPath -StartedUtc $StartedUtc } catch { throw }
    $info = Get-ScheduledTaskInfo -TaskName $TaskName -ErrorAction SilentlyContinue
    $safeTaskResult = Get-SafeTaskResult -Info $info
    return [pscustomobject]@{
        ExitCode = $null
        ExitCodeHex = $null
        TaskResult = if ($safeTaskResult) { $safeTaskResult.Value } else { $null }
        TaskResultHex = if ($safeTaskResult) { $safeTaskResult.Hex } else { $null }
        TimedOut = $true
        Killed = $processStopped
    }
}

function Stop-RunAppProcess {
    param([string]$PidPath, [string]$ExpectedPath, [datetime]$StartedUtc = [datetime]::MinValue)
    if ([string]::IsNullOrWhiteSpace($PidPath) -or -not (Test-Path -LiteralPath $PidPath -PathType Leaf)) { return $false }
    if ($StartedUtc -ne [datetime]::MinValue) {
        try {
            if ((Get-Item -LiteralPath $PidPath).LastWriteTimeUtc -lt $StartedUtc) {
                Write-Warning "Ignoring stale run.pid ${PidPath}: LastWriteTimeUtc predates the run start $StartedUtc."
                return $false
            }
        } catch {
            Write-Warning "Cannot read run.pid ${PidPath} timestamp; refusing to terminate a process."
            return $false
        }
    }
    try {
        $record = Get-Content -LiteralPath $PidPath -Raw -ErrorAction Stop | ConvertFrom-Json
        $pidValue = [int]$record.Pid
        $recordStart = [datetime]::Parse([string]$record.StartTimeUtc).ToUniversalTime()
    } catch {
        Write-Warning "Cannot read run.pid $PidPath; refusing to terminate a process: $($_.Exception.Message)"
        return $false
    }
    if ($StartedUtc -ne [datetime]::MinValue -and $recordStart -lt $StartedUtc.AddSeconds(-2)) {
        Write-Warning "Ignoring stale run.pid ${PidPath}: StartTimeUtc $recordStart predates the run start $StartedUtc."
        return $false
    }
    $process = Get-Process -Id $pidValue -ErrorAction SilentlyContinue
    if ($null -eq $process) { return $false }
    try {
        $actualStart = $process.StartTime.ToUniversalTime()
    } catch {
        Write-Warning "Cannot read PID $pidValue start time; refusing to terminate it."
        return $false
    }
    if ([math]::Abs(($actualStart - $recordStart).TotalSeconds) -gt 2) {
        Write-Warning "PID $pidValue start time mismatch; refusing to terminate it."
        return $false
    }
    if ([string]::IsNullOrWhiteSpace($ExpectedPath)) {
        Write-Warning "Expected appSubRec path is unavailable; refusing to terminate PID $pidValue."
        return $false
    }
    $expectedFull = [System.IO.Path]::GetFullPath($ExpectedPath)
    $actualPath = $null
    try {
        if ([string]::IsNullOrWhiteSpace([string]$process.Path)) {
            Write-Warning "Cannot read PID $pidValue path; refusing to terminate it."
            return $false
        }
        $actualPath = [System.IO.Path]::GetFullPath($process.Path)
    } catch {
        Write-Warning "Cannot read PID $pidValue path; refusing to terminate it."
        return $false
    }
    if ($actualPath -ne $expectedFull) {
        Write-Warning "PID $pidValue path mismatch; refusing to terminate $actualPath."
        return $false
    }
    Stop-Process -Id $pidValue -Force -ErrorAction SilentlyContinue
    for ($attempt = 0; $attempt -lt 30; ++$attempt) {
        $remaining = Get-Process -Id $pidValue -ErrorAction SilentlyContinue
        if ($null -eq $remaining) { return $true }
        Start-Sleep -Seconds 1
    }
    throw "PID $pidValue did not exit within 30 seconds after identity matched."
}

function Prepare-RunDirectory {
    param([string]$RunDir)
    if (Test-Path -LiteralPath $RunDir -PathType Container) {
        $entries = @(Get-ChildItem -LiteralPath $RunDir -Force -ErrorAction SilentlyContinue)
        if ($entries.Count -gt 0) {
            if (-not $Overwrite) {
                throw "Run directory already exists and is not empty: $RunDir. Use -Overwrite or choose a new -OutputRoot."
            }
            $oldPidPath = Join-Path $RunDir "run.pid"
            if (Test-Path -LiteralPath $oldPidPath -PathType Leaf) {
                try {
                    Stop-RunAppProcess -PidPath $oldPidPath -ExpectedPath $SubRecPath | Out-Null
                } catch {
                    throw "Cannot archive active run directory ${RunDir}: $($_.Exception.Message)"
                }
            }
            $stamp = [datetime]::UtcNow.ToString("yyyyMMddTHHmmssfffZ")
            $archive = "$RunDir.prev-$stamp"
            $suffix = 0
            while (Test-Path -LiteralPath $archive) {
                $suffix++
                $archive = "$RunDir.prev-$stamp-$suffix"
            }
            Move-Item -LiteralPath $RunDir -Destination $archive -ErrorAction Stop
            Write-Host "Archived previous run directory to $archive" -ForegroundColor Yellow
        }
    }
    New-Item -ItemType Directory -Path $RunDir -Force | Out-Null
}

function Get-PerRunEvidencePath {
    param([string]$RunDir, [string]$ScenarioName, [string]$GroupName, [int]$RunNumber, [string]$Name)
    $candidates = @()
    $candidates += Join-Path $RunDir $Name
    if ($PerRunEvidenceRoot) {
        $rootRun = Join-Path (Join-Path (Join-Path $PerRunEvidenceRoot $ScenarioName) $GroupName) ("run{0:D2}" -f $RunNumber)
        $candidates += Join-Path $rootRun $Name
    }
    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate -PathType Leaf) {
            Assert-SafePc3Path -Value $candidate -Label "per-run evidence"
            return $candidate
        }
    }
    return $null
}

function Get-T7PausePlan {
    $values = @()
    for ($index = 0; $index -lt 10; ++$index) {
        $values += Get-Random -Minimum 1000 -Maximum 30001
    }
    return @($values)
}

function Get-PauseEvidence {
    param([string]$LogPath, [int[]]$PlannedPauseMs)
    $pauses = @{}
    $resumes = @{}
    if ($LogPath -and (Test-Path -LiteralPath $LogPath -PathType Leaf)) {
        $text = Get-Content -LiteralPath $LogPath -Raw -ErrorAction SilentlyContinue
        $pattern = '(?im)\[AutoTest\]\s+(pause|resume)\s+(\d+)\s+at\s+mediaUs/wall\s+(-?\d+)\s+(-?\d+)'
        foreach ($match in [regex]::Matches($text, $pattern)) {
            $kind = $match.Groups[1].Value.ToLowerInvariant()
            $cycle = [int]$match.Groups[2].Value
            $mediaMs = [math]::Round(([double]$match.Groups[3].Value) / 1000.0, 3)
            $wallMs = [math]::Round(([double]$match.Groups[4].Value) / 1000.0, 3)
            $item = [ordered]@{ cycle = $cycle; mediaMs = $mediaMs; wallMs = $wallMs }
            if ($kind -eq "pause") { $pauses[$cycle] = $item } else { $resumes[$cycle] = $item }
        }
    }
    $boundaries = @()
    $boundaryEvents = @()
    $intervals = @()
    foreach ($cycle in ($pauses.Keys | Sort-Object)) {
        $pause = $pauses[$cycle]
        $boundaries += $pause.mediaMs
        $boundaryEvents += [ordered]@{ cycle = [int]$cycle; kind = "pause"; mediaMs = $pause.mediaMs; wallMs = $pause.wallMs }
        if ($resumes.ContainsKey($cycle)) {
            $resume = $resumes[$cycle]
            $boundaries += $resume.mediaMs
            $boundaryEvents += [ordered]@{ cycle = [int]$cycle; kind = "resume"; mediaMs = $resume.mediaMs; wallMs = $resume.wallMs }
            $wallDurationMs = [math]::Max(0, [double]$resume.wallMs - [double]$pause.wallMs)
            $intervals += [ordered]@{
                cycle = [int]$cycle
                startMs = $pause.mediaMs
                endMs = $resume.mediaMs
                startWallMs = $pause.wallMs
                endWallMs = $resume.wallMs
                wallDurationMs = [math]::Round($wallDurationMs, 3)
            }
        }
    }
    return [ordered]@{
        pauseBoundariesMs = @($boundaries)
        pauseBoundaryEvents = @($boundaryEvents)
        pauseIntervalsMs = @($intervals)
        plannedPauseMsList = @($PlannedPauseMs)
        pauseEvidence = if ($intervals.Count -gt 0) { "observed pause/resume boundaries parsed from SubRec.log" } else { "plannedPauseMsList only; no observed pause/resume boundaries" }
    }
}

function Add-ArtifactPath {
    param([hashtable]$Paths, [string]$Key, [string]$Source, [string]$Destination, [string]$RunDir)
    $relative = Copy-Artifact -Source $Source -Destination $Destination -Base $RunDir
    if ($relative) { $Paths[$Key] = $relative }
}

function Get-LogEvidence {
    param([string]$LogPath, [int64]$ExitCode, [bool]$ExitCodeKnown, [string]$Mp4Path)
    $text = ""
    if ($LogPath -and (Test-Path -LiteralPath $LogPath -PathType Leaf)) {
        $text = Get-Content -LiteralPath $LogPath -Raw -ErrorAction SilentlyContinue
    }
    $resultMatches = @([regex]::Matches($text, '(?im)\[AutoTest\][^\r\n]*?\bresult\s*=\s*(PASS|FAIL)\b'))
    $lastResult = if ($resultMatches.Count -gt 0) { $resultMatches[$resultMatches.Count - 1] } else { $null }
    $verdict = if ($lastResult) { $lastResult.Groups[1].Value.ToUpperInvariant() } else { $null }
    $pass = $verdict -eq "PASS"
    $failure = $verdict -eq "FAIL"
    $hasResult = $null -ne $lastResult
    $abnormalExit = $ExitCodeKnown -and (($ExitCode -lt 0) -or ($ExitCode -eq 124) -or ((-not $hasResult) -and $ExitCode -ne 0))
    $bytesMatches = @([regex]::Matches($text, '(?im)\[AutoTest\][^\r\n]*?result=\s*\S+\s+file=[^\r\n]*?\s+bytes=\s*(-?\d+)'))
    $bytesMatch = if ($bytesMatches.Count -gt 0) { $bytesMatches[$bytesMatches.Count - 1] } else { $null }
    $bytes = $null
    if ($bytesMatch -and $bytesMatch.Success) { $bytes = [int64]$bytesMatch.Groups[1].Value }
    $mp4Exists = $Mp4Path -and (Test-Path -LiteralPath $Mp4Path -PathType Leaf)
    $result = [ordered]@{ Text = $text; HasPass = $pass; HasFailure = $failure; HasResult = $hasResult; Verdict = $verdict; Crash = $abnormalExit; Bytes = $bytes }
    if ($ExitCodeKnown) { $result["processTerminated"] = [bool]$abnormalExit }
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
        [int64]$ExitCode,
        [bool]$ExitCodeKnown,
        [object]$TaskResult,
        [string]$ExitCodeHex,
        [string]$TaskResultHex,
        [bool]$TimedOut,
        [bool]$Killed,
        [int[]]$PlannedPauseMs,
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
    $pauseEvidence = if ($Item.Scenario -eq "T7") { Get-PauseEvidence -LogPath $LogPath -PlannedPauseMs $PlannedPauseMs } else { @{} }
    $launchFailed = (Test-Path -LiteralPath ($RunDir + "\wrapper.exitcode.error") -PathType Leaf) -or ($ExitCodeKnown -and $ExitCode -eq 125)
    $metadata = [ordered]@{
        uiMode = $UiMode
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
    if ($ExitCodeKnown) { $metadata["exitCodeHex"] = $ExitCodeHex }
    if ($null -ne $TaskResult) { $metadata["taskResult"] = $TaskResult }
    if ($null -ne $TaskResult) { $metadata["taskResultHex"] = $TaskResultHex }
    if ($TimedOut) { $metadata["timedOut"] = $true; $metadata["pendingManual"] = $true }
    if ($Killed) { $metadata["killed"] = $true }
    if ($launchFailed) { $metadata["launchFailed"] = $true }
    foreach ($key in @("pauseBoundariesMs", "pauseBoundaryEvents", "pauseIntervalsMs", "plannedPauseMsList", "pauseEvidence")) {
        if ($pauseEvidence.Contains($key)) { $metadata[$key] = $pauseEvidence[$key] }
    }
    foreach ($key in @("processTerminated", "mp4Finalized", "recordingUnaffected")) {
        if ($logEvidence.Contains($key)) { $metadata[$key] = $logEvidence[$key] }
    }
    if ($logEvidence.Contains("Verdict") -and $logEvidence["Verdict"]) { $metadata["autotestVerdict"] = $logEvidence["Verdict"] }
    if ($logEvidence.Contains("HasResult")) { $metadata["autotestResultSeen"] = [bool]$logEvidence["HasResult"] }
    if ($PreparationNote) { $metadata["preparationNote"] = $PreparationNote }

    $manifest = [ordered]@{
        schema = "obs-gap-matrix/v1"
        scenario = $Item.Scenario
        group = $Item.Group
        run = $Item.Run
        uiMode = $UiMode
        startedUtc = $StartedUtc.ToString("o")
        endedUtc = $EndedUtc.ToString("o")
        durationSec = [math]::Round(($EndedUtc - $StartedUtc).TotalSeconds, 3)
        recordedMs = [int64]$Item.DurationSec * 1000
        paths = $paths
        notes = @(
            (Get-ScenarioNote -Name $Item.Scenario),
            "No screen capture API or tool is used by this driver.",
            $PreparationNote
        )
        metadata = $metadata
        launchFailed = [bool]$launchFailed
        timedOut = [bool]$TimedOut
        killed = [bool]$Killed
    }
    if ($ExitCodeKnown) {
        $manifest["exitCode"] = $ExitCode
        $manifest["exitCodeHex"] = $ExitCodeHex
    }
    if ($null -ne $TaskResult) {
        $manifest["taskResult"] = $TaskResult
        $manifest["taskResultHex"] = $TaskResultHex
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
        uiMode = $UiMode
        pendingManual = $true
        sourceRuns = $sourceRuns
        preparationNote = "Provide one offline full-recognition SRT for each source run; this manifest intentionally does not copy a global latest file."
    }
    $manifest = [ordered]@{
        schema = "obs-gap-matrix/v1"
        scenario = "T6"
        group = $Item.Group
        run = $Item.Run
        uiMode = $UiMode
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
    Write-Host ("UiMode: {0}" -f $UiMode)
    $taskUsers = @(Resolve-InteractiveTaskUser)
    if ($taskUsers.Count -gt 0) {
        Write-Host ("Interactive task account candidates: {0}" -f ($taskUsers -join ", "))
    } else {
        Write-Host "Interactive task account candidates: <none>"
    }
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
if (-not $RestoreOnly -and $SettingsBackend -in @("ini", "both") -and [string]::IsNullOrWhiteSpace($SettingsPath)) {
    throw "-SettingsPath is required when -SettingsBackend is ini or both."
}
Assert-PathInputs -Values @(
    $OutputRoot, $SubRecPath, $SubRecArguments, $AppOutputRoot, $SettingsPath,
    $ReferenceText, $OfflineSrt, $MemoryCsv, $FaultKind, $DllScenario,
    $ExternalPreparationNote, $SettingsOverride
)
Assert-ReferenceTextFormat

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

Assert-SafePc3Path -Value $PerRunEvidenceRoot -Label "per-run evidence root"
Assert-SafePc3Path -Value $OutputRoot -Label "output root"
$script:BackupMarkerPath = Join-Path $OutputRoot "settings-backup.json"
$script:RegistryBackupPath = Join-Path $OutputRoot "SubRec-backup.reg"
$script:IniBackupPath = $null

if ($RestoreOnly) {
    $backup = Read-SettingsBackup
    if ($backup.Data.registryBackupPath) {
        $script:RegistryBackupPath = [string]$backup.Data.registryBackupPath
    }
    if ($backup.Data.ini -and [bool]$backup.Data.ini.managed -and $backup.Data.ini.backupPath) {
        $script:IniBackupPath = [string]$backup.Data.ini.backupPath
    }
    $restoreErrors = @(Restore-SettingsBackups -Backup $backup)
    if ($restoreErrors.Count -eq 0) {
        try {
            Remove-SettingsBackups -Backup $backup
        } catch {
            $restoreErrors += "settings backup cleanup: $($_.Exception.Message)"
        }
        if ($restoreErrors.Count -eq 0) {
            Write-Host "Settings restored from $BackupMarkerPath" -ForegroundColor Green
            exit 0
        }
    }
    foreach ($errorText in $restoreErrors) { Write-Host $errorText -ForegroundColor Red }
    throw "RestoreOnly failed; backup files were retained for another recovery attempt."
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
New-Item -ItemType Directory -Path $OutputRoot -Force | Out-Null

if (Test-Path -LiteralPath $BackupMarkerPath -PathType Leaf) {
    throw "Found residual settings-backup.json at $BackupMarkerPath. Refusing to start; run -RestoreOnly first."
}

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
    Create-SettingsBackups -Snapshots $RegistrySnapshot

    foreach ($item in $plan) {
        $runDir = Join-Path (Join-Path (Join-Path $OutputRoot $item.Scenario) $item.Group) ("run{0:D2}" -f $item.Run)
        Assert-SafePc3Path -Value $runDir -Label "run output directory"
        Prepare-RunDirectory -RunDir $runDir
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

        $artifactDir = Join-Path $runDir "artifacts"
        New-Item -ItemType Directory -Path $artifactDir -Force | Out-Null
        $outputFile = Join-Path $artifactDir "record.mp4"
        $logPath = Join-Path $runDir "SubRec.log"
        $exitCodePath = Join-Path $runDir "wrapper.exitcode"
        $pidPath = Join-Path $runDir "run.pid"
        $wrapperPath = Join-Path $runDir "run-wrapper.ps1"
        $workingDirectory = Split-Path -Parent $SubRecPath
        $taskName = "SubRec-ObsP6-$($item.Scenario)-$($item.Group)-$($item.Run)-$([guid]::NewGuid().ToString('N').Substring(0, 8))"
        $TaskNames += $taskName
        $runRecord = [pscustomobject]@{ TaskName = $taskName; PidPath = $pidPath; RunDir = $runDir; StartedUtc = [datetime]::MinValue; ProcessExited = $false }
        $RunRecords += $runRecord
        $note = Get-ScenarioNote -Name $item.Scenario
        if ($ExternalPreparationNote) { $note = "$note $ExternalPreparationNote" }
        if ($FaultKind) { $note = "$note faultKind=$FaultKind" }
        if ($DllScenario) { $note = "$note dllScenario=$DllScenario" }
        $plannedPauseMs = if ($item.Scenario -eq "T7") { @(Get-T7PausePlan) } else { @() }
        $pauseList = if ($plannedPauseMs.Count -gt 0) { $plannedPauseMs -join "," } else { "" }
        New-AutoTestWrapper -Item $item -WrapperPath $wrapperPath -OutputFile $outputFile -LogPath $logPath -ExitCodePath $exitCodePath -PidPath $pidPath -WorkingDirectory $workingDirectory -PauseMsList $pauseList

        $startedUtc = [datetime]::UtcNow
        $runRecord.StartedUtc = $startedUtc
        Write-Host ("Starting {0}/{1}/run{2:D2} via Interactive scheduled task; AutoTest controls start/stop/exit." -f $item.Scenario, $item.Group, $item.Run) -ForegroundColor Cyan
        Invoke-InteractiveScheduledTask -TaskName $taskName -WrapperPath $wrapperPath -WorkingDirectory $workingDirectory
        $wait = Wait-InteractiveScheduledTask -TaskName $taskName -ExitCodePath $exitCodePath -PidPath $pidPath -ExpectedPath $SubRecPath -StartedUtc $startedUtc -TimeoutSeconds $WaitTimeoutSec
        $endedUtc = [datetime]::UtcNow
        $exitKnown = $null -ne $wait.ExitCode
        $exitCode = if ($exitKnown) { [int64]$wait.ExitCode } else { [int64]0 }
        $taskResult = if ($null -ne $wait.TaskResult) { [int64]$wait.TaskResult } else { $null }
        $killed = [bool]$wait.Killed
        try {
            if (Stop-RunAppProcess -PidPath $pidPath -ExpectedPath $SubRecPath -StartedUtc $startedUtc) { $killed = $true }
            $runRecord.ProcessExited = $true
        } catch {
            throw "Run cleanup failed for ${runDir}: $($_.Exception.Message)"
        }
        $offlinePath = Get-PerRunEvidencePath -RunDir $runDir -ScenarioName $item.Scenario -GroupName $item.Group -RunNumber $item.Run -Name "offline.srt"
        $memoryPath = Get-PerRunEvidencePath -RunDir $runDir -ScenarioName $item.Scenario -GroupName $item.Group -RunNumber $item.Run -Name "memory.csv"
        $manifestPath = Collect-RunArtifacts -Item $item -StartedUtc $startedUtc -EndedUtc $endedUtc `
            -RunDir $runDir -LogPath $logPath -OutputFile $outputFile -SourceRoot $AppOutputRoot `
            -ExitCode $exitCode -ExitCodeKnown $exitKnown -TaskResult $taskResult -ExitCodeHex $wait.ExitCodeHex -TaskResultHex $wait.TaskResultHex -TimedOut $wait.TimedOut `
            -Killed $killed -PlannedPauseMs $plannedPauseMs -ReferencePath $ReferenceText -OfflinePath $offlinePath -MemoryPath $memoryPath `
            -FaultKindValue $FaultKind -DllScenarioValue $DllScenario -PreparationNote $note
        if ((Test-Path -LiteralPath ($exitCodePath + ".error") -PathType Leaf) -or ($exitKnown -and $exitCode -eq 125)) {
            Write-Host ("ERROR: launch failed for {0}/{1}/run{2:D2}; see {3}" -f $item.Scenario, $item.Group, $item.Run, ($exitCodePath + ".error")) -ForegroundColor Red
        }
        if ($wait.TimedOut -or $killed) {
            Write-Host ("ERROR: run {0}/{1}/run{2:D2} timed out or was killed; it is invalid evidence." -f $item.Scenario, $item.Group, $item.Run) -ForegroundColor Red
        }
        Write-Host "Manifest: $manifestPath"
    }
}
finally {
    foreach ($taskName in $TaskNames) {
        try { Stop-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue } catch { $RestoreErrors += "Stop-ScheduledTask ${taskName}: $($_.Exception.Message)" }
    }
    foreach ($record in $RunRecords | Where-Object { -not $_.ProcessExited }) {
        try {
            Stop-RunAppProcess -PidPath $record.PidPath -ExpectedPath $SubRecPath -StartedUtc $record.StartedUtc | Out-Null
            $record.ProcessExited = $true
        } catch { $RestoreErrors += "process cleanup $($record.RunDir): $($_.Exception.Message)" }
    }
    try {
        $activeBackup = $null
        if (Test-Path -LiteralPath $BackupMarkerPath -PathType Leaf) {
            $activeBackup = Read-SettingsBackup
            if ($activeBackup.Data.registryBackupPath) {
                $script:RegistryBackupPath = [string]$activeBackup.Data.registryBackupPath
            }
            if ($activeBackup.Data.ini -and [bool]$activeBackup.Data.ini.managed -and $activeBackup.Data.ini.backupPath) {
                $script:IniBackupPath = [string]$activeBackup.Data.ini.backupPath
            }
            $RestoreErrors += @(Restore-SettingsBackups -Backup $activeBackup)
        }
    } catch { $RestoreErrors += "settings restore: $($_.Exception.Message)" }
    foreach ($taskName in $TaskNames) {
        try { Unregister-ScheduledTask -TaskName $taskName -Confirm:$false -ErrorAction SilentlyContinue } catch { $RestoreErrors += "Unregister-ScheduledTask ${taskName}: $($_.Exception.Message)" }
    }
    if ($RestoreErrors.Count -eq 0) {
        try {
            Remove-SettingsBackups -Backup $activeBackup
        } catch {
            $RestoreErrors += "settings backup cleanup: $($_.Exception.Message)"
        }
        if ($RestoreErrors.Count -gt 0) {
            foreach ($errorText in $RestoreErrors) { Write-Host $errorText -ForegroundColor Red }
        }
    } else {
        foreach ($errorText in $RestoreErrors) { Write-Host $errorText -ForegroundColor Red }
    }
}

if ($RestoreErrors.Count -gt 0) { throw "OBS P6 cleanup/restore failed; backup files were retained under $OutputRoot." }
Write-Host "OBS P6 matrix collection complete: $OutputRoot" -ForegroundColor Green
