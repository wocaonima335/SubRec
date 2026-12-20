[CmdletBinding()]
param()

$ErrorActionPreference = "Stop"
$script:TestRoot = Join-Path ([System.IO.Path]::GetTempPath()) ("obs-p6-test-" + [guid]::NewGuid().ToString("N"))
$script:MockIdentityMode = "unavailable"
$script:MockIdentityValue = $null
$script:RegisterAttempts = @()
$script:RegisterMode = "mapping-first"
$script:StartCount = 0
$script:MemoryRegistryExists = $false
$script:MemoryCurrentReg = $null
$script:MemoryImportMode = "normal"
$script:MemoryRemoveCount = 0
$script:MemoryImportCount = 0
$script:MemoryKeyExists = @{}
$script:MemoryValues = @{}
$script:MemoryNewKeyCount = 0

function Assert-TestTrue {
    param([bool]$Condition, [string]$Message)
    if (-not $Condition) { throw "ASSERT FAILED: $Message" }
}

function Assert-TestEqual {
    param([object]$Actual, [object]$Expected, [string]$Message)
    if ([string]$Actual -cne [string]$Expected) {
        throw "ASSERT FAILED: $Message; expected=[$Expected] actual=[$Actual]"
    }
}

function Assert-TestSequence {
    param([object[]]$Actual, [object[]]$Expected, [string]$Message)
    $actualItems = @($Actual)
    $expectedItems = @($Expected)
    if ($actualItems.Count -ne $expectedItems.Count) {
        throw "ASSERT FAILED: $Message; expected count=$($expectedItems.Count) actual count=$($actualItems.Count)"
    }
    for ($index = 0; $index -lt $expectedItems.Count; ++$index) {
        if ([string]$actualItems[$index] -cne [string]$expectedItems[$index]) {
            throw "ASSERT FAILED: $Message; expected=[$($expectedItems -join ', ')] actual=[$($actualItems -join ', ')]"
        }
    }
}

function Assert-TestThrows {
    param([scriptblock]$Action, [string]$MessagePattern, [string]$Message)
    $thrown = $false
    try {
        & $Action
    } catch {
        $thrown = $true
        if ($MessagePattern -and ([string]$_.Exception.Message -notmatch $MessagePattern)) {
            throw "ASSERT FAILED: $Message; unexpected error: $($_.Exception.Message)"
        }
    }
    if (-not $thrown) { throw "ASSERT FAILED: $Message; no error was thrown" }
}

function Get-TestPowerShellExecutable {
    foreach ($name in @("pwsh", "pwsh.exe", "powershell.exe", "powershell")) {
        $candidate = Join-Path $PSHOME $name
        if (Test-Path -LiteralPath $candidate -PathType Leaf) { return $candidate }
    }
    $commandLine = [Environment]::GetCommandLineArgs()
    if ($commandLine.Count -gt 0 -and [System.IO.Path]::GetExtension($commandLine[0]) -ne ".dll" -and (Test-Path -LiteralPath $commandLine[0] -PathType Leaf)) {
        return $commandLine[0]
    }
    foreach ($name in @("pwsh", "powershell")) {
        $command = Get-Command $name -ErrorAction SilentlyContinue
        if ($command -and $command.Source) { return $command.Source }
    }
    throw "Unable to locate a PowerShell executable for offline script tests."
}

function Invoke-MatrixDryRun {
    param([string]$UiModeValue = "", [string]$OutputPath)
    $arguments = @(
        "-NoProfile",
        "-File", $scriptPath,
        "-DryRun",
        "-Scenario", "T6",
        "-Group", "G0",
        "-OutputRoot", $OutputPath
    )
    if ($UiModeValue) { $arguments += @("-UiMode", $UiModeValue) }
    $output = @(& $script:PowerShellExecutable @arguments 2>&1)
    return [pscustomobject]@{
        ExitCode = $LASTEXITCODE
        Text = (($output | ForEach-Object { [string]$_ }) -join "`n")
    }
}

$scriptPath = Join-Path $PSScriptRoot "run_obs_shortfall_matrix.ps1"
$script:PowerShellExecutable = Get-TestPowerShellExecutable
$tokens = $null
$parseErrors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($scriptPath, [ref]$tokens, [ref]$parseErrors)
if ($parseErrors.Count -gt 0) {
    throw "Product script parse failed: $($parseErrors -join '; ')"
}
foreach ($functionAst in @($ast.FindAll({ param($node) $node -is [System.Management.Automation.Language.FunctionDefinitionAst] }, $true))) {
    . ([scriptblock]::Create($functionAst.Extent.Text))
}

$RegistryTreeRoot = "HKCU:\Software\SubRec"
$RegistryRoot = "HKCU:\Software\SubRec\SubRec"
$RegistryExportRoot = "HKCU\Software\SubRec"
$RegistryHadTree = $false
$RegistrySnapshot = @()
$BackupMarkerPath = $null
$RegistryBackupPath = $null
$IniBackupPath = $null
$SettingsBackend = "registry"
$SettingsPath = ""

function Get-CurrentWindowsIdentityName {
    if ($script:MockIdentityMode -eq "throw") { throw "WindowsIdentity unavailable" }
    return $script:MockIdentityValue
}

function Join-RegistryProviderPath {
    param([string]$Root, [string]$Child)
    return $Root + "\" + $Child
}

$originalEnvironment = @{}
foreach ($name in @("USERNAME", "USERDOMAIN", "COMPUTERNAME", "SystemRoot")) {
    $originalEnvironment[$name] = [Environment]::GetEnvironmentVariable($name, "Process")
}

try {
    $defaultDryRunRoot = Join-Path $script:TestRoot "dry-run-default"
    $defaultDryRun = Invoke-MatrixDryRun -OutputPath $defaultDryRunRoot
    Assert-TestEqual -Actual $defaultDryRun.ExitCode -Expected 0 -Message "default UiMode DryRun succeeds"
    Assert-TestTrue -Condition ($defaultDryRun.Text -match '(?m)^UiMode:\s*new\s*$') -Message "default UiMode is new in DryRun output"
    Assert-TestTrue -Condition (-not (Test-Path -LiteralPath $defaultDryRunRoot)) -Message "default DryRun does not create OutputRoot"

    $oldDryRunRoot = Join-Path $script:TestRoot "dry-run-old"
    $oldDryRun = Invoke-MatrixDryRun -UiModeValue "old" -OutputPath $oldDryRunRoot
    Assert-TestEqual -Actual $oldDryRun.ExitCode -Expected 0 -Message "old UiMode DryRun succeeds"
    Assert-TestTrue -Condition ($oldDryRun.Text -match '(?m)^UiMode:\s*old\s*$') -Message "explicit old UiMode is in DryRun output"
    Assert-TestTrue -Condition (-not (Test-Path -LiteralPath $oldDryRunRoot)) -Message "old DryRun does not create OutputRoot"

    $invalidDryRunRoot = Join-Path $script:TestRoot "dry-run-invalid"
    $invalidDryRun = Invoke-MatrixDryRun -UiModeValue "bogus" -OutputPath $invalidDryRunRoot
    Assert-TestTrue -Condition ($invalidDryRun.ExitCode -ne 0) -Message "invalid UiMode is rejected"
    Assert-TestTrue -Condition ($invalidDryRun.Text -match '(?i)UiMode|ValidateSet|Cannot validate argument') -Message "invalid UiMode reports parameter validation"
    Assert-TestTrue -Condition (-not (Test-Path -LiteralPath $invalidDryRunRoot)) -Message "invalid UiMode does not create OutputRoot"

    $wrapperRoot = Join-Path $script:TestRoot "wrappers"
    New-Item -ItemType Directory -Path $wrapperRoot -Force | Out-Null
    $SubRecPath = Join-Path $wrapperRoot "appSubRec.exe"
    $SubRecArguments = ""
    $WaitTimeoutSec = 60
    $PauseMs = 10000
    $wrapperItem = [pscustomobject]@{ Scenario = "T1"; Group = "G1"; Run = 1; DurationSec = 1 }
    foreach ($mode in @("new", "old")) {
        $UiMode = $mode
        $wrapperPath = Join-Path $wrapperRoot ("run-wrapper-{0}.ps1" -f $mode)
        New-AutoTestWrapper -Item $wrapperItem -WrapperPath $wrapperPath -OutputFile (Join-Path $wrapperRoot "record.mp4") `
            -LogPath (Join-Path $wrapperRoot "SubRec.log") -ExitCodePath (Join-Path $wrapperRoot "wrapper.exitcode") `
            -PidPath (Join-Path $wrapperRoot "run.pid") -WorkingDirectory $wrapperRoot
        $wrapperText = [System.IO.File]::ReadAllText($wrapperPath)
        $expectedUiAssignment = [regex]::Escape('$env:SUBREC_AUTOTEST_UI = ' + (Quote-PowerShellLiteral -Value $mode))
        Assert-TestTrue -Condition ($wrapperText -match ("(?m)^" + $expectedUiAssignment + "$")) -Message ("{0} wrapper sets SUBREC_AUTOTEST_UI" -f $mode)
    }

    $OutputRoot = Join-Path $script:TestRoot "manifest-output"
    New-Item -ItemType Directory -Path $OutputRoot -Force | Out-Null
    $UiMode = "new"
    $manifestItem = [pscustomobject]@{ Scenario = "T1"; Group = "G1"; Run = 1; DurationSec = 1 }
    $manifestRunDir = Join-Path $OutputRoot "T1\G1\run01"
    $manifestPath = Collect-RunArtifacts -Item $manifestItem -StartedUtc ([datetime]::UtcNow.AddSeconds(-1)) -EndedUtc ([datetime]::UtcNow) `
        -RunDir $manifestRunDir -LogPath (Join-Path $manifestRunDir "SubRec.log") -OutputFile (Join-Path $manifestRunDir "artifacts\record.mp4") `
        -SourceRoot "" -ExitCode 0 -ExitCodeKnown $false -TaskResult $null -ExitCodeHex "" -TaskResultHex "" `
        -TimedOut $false -Killed $false -PlannedPauseMs @() -ReferencePath "" -OfflinePath "" -MemoryPath "" `
        -FaultKindValue "" -DllScenarioValue "" -PreparationNote ""
    $manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
    Assert-TestEqual -Actual $manifest.uiMode -Expected "new" -Message "run manifest records new uiMode"
    Assert-TestEqual -Actual $manifest.metadata.uiMode -Expected "new" -Message "run manifest metadata records new uiMode"

    $UiMode = "old"
    $t6Item = [pscustomobject]@{ Scenario = "T6"; Group = "G0"; Run = 1; DurationSec = 0 }
    $t6RunDir = Join-Path $OutputRoot "T6\G0\run01"
    $t6ManifestPath = New-T6Manifest -Item $t6Item -RunDir $t6RunDir
    $t6Manifest = Get-Content -LiteralPath $t6ManifestPath -Raw | ConvertFrom-Json
    Assert-TestEqual -Actual $t6Manifest.uiMode -Expected "old" -Message "T6 manifest records old uiMode"
    Assert-TestEqual -Actual $t6Manifest.metadata.uiMode -Expected "old" -Message "T6 manifest metadata records old uiMode"

    $env:USERNAME = "alice"
    $env:USERDOMAIN = "CORP"
    $env:COMPUTERNAME = "PC3"
    $script:MockIdentityMode = "available"
    $script:MockIdentityValue = "CORP\alice"
    Assert-TestSequence -Actual @(Resolve-InteractiveTaskUser) -Expected @("CORP\alice", "alice") -Message "WindowsIdentity candidate and domain de-duplication"

    $script:MockIdentityMode = "throw"
    $env:USERDOMAIN = "WORKGROUP"
    Assert-TestSequence -Actual @(Resolve-InteractiveTaskUser) -Expected @("PC3\alice", "alice") -Message "WORKGROUP uses computer account"
    $env:USERDOMAIN = "workgroup"
    Assert-TestSequence -Actual @(Resolve-InteractiveTaskUser) -Expected @("PC3\alice", "alice") -Message "lowercase workgroup uses computer account"
    $env:USERDOMAIN = ""
    Assert-TestSequence -Actual @(Resolve-InteractiveTaskUser) -Expected @("PC3\alice", "alice") -Message "empty domain uses computer account"
    $env:USERDOMAIN = "CORP"
    Assert-TestSequence -Actual @(Resolve-InteractiveTaskUser) -Expected @("CORP\alice", "alice") -Message "domain environment uses domain account"
    $script:MockIdentityMode = "available"
    $script:MockIdentityValue = "PC3\alice"
    $env:USERDOMAIN = "WORKGROUP"
    Assert-TestSequence -Actual @(Resolve-InteractiveTaskUser) -Expected @("PC3\alice", "alice") -Message "candidate list is case-insensitive de-duplicated"

    $env:SystemRoot = "/tmp"
    function New-ScheduledTaskAction {
        param([string]$Execute, [string]$Argument, [string]$WorkingDirectory)
        return [pscustomobject]@{ Execute = $Execute; Argument = $Argument; WorkingDirectory = $WorkingDirectory }
    }
    function New-ScheduledTaskPrincipal {
        param([string]$UserId, [string]$LogonType, [string]$RunLevel)
        return [pscustomobject]@{ UserId = $UserId; LogonType = $LogonType; RunLevel = $RunLevel }
    }
    function Register-ScheduledTask {
        param([string]$TaskName, [object]$Action, [object]$Principal, [switch]$Force)
        $script:RegisterAttempts += $Principal.UserId
        if ($script:RegisterMode -eq "mapping-first" -and $script:RegisterAttempts.Count -eq 1) {
            throw "No mapping between account names and security IDs was done. (HRESULT 0x80070534)"
        }
        if ($script:RegisterMode -eq "mapping-all") {
            throw "No mapping between account names and security IDs was done. (HRESULT 0x80070534)"
        }
        if ($script:RegisterMode -eq "other") { throw "Access denied" }
        return [pscustomobject]@{ TaskName = $TaskName }
    }
    function Start-ScheduledTask {
        param([string]$TaskName)
        $script:StartCount++
    }

    $script:MockIdentityMode = "available"
    $script:MockIdentityValue = "BAD\alice"
    $env:USERDOMAIN = "CORP"
    $script:RegisterMode = "mapping-first"
    $script:RegisterAttempts = @()
    $script:StartCount = 0
    Invoke-InteractiveScheduledTask -TaskName "test-task" -WrapperPath "/tmp/wrapper.ps1" -WorkingDirectory "/tmp"
    Assert-TestSequence -Actual $script:RegisterAttempts -Expected @("BAD\alice", "CORP\alice") -Message "mapping error falls back to next candidate"
    Assert-TestEqual -Actual $script:StartCount -Expected 1 -Message "task starts after fallback registration"

    $script:RegisterMode = "other"
    $script:RegisterAttempts = @()
    $script:StartCount = 0
    Assert-TestThrows -Action { Invoke-InteractiveScheduledTask -TaskName "test-other" -WrapperPath "/tmp/wrapper.ps1" -WorkingDirectory "/tmp" } -MessagePattern "Access denied" -Message "non-mapping registration error is not retried"
    Assert-TestSequence -Actual $script:RegisterAttempts -Expected @("BAD\alice") -Message "non-mapping error has one attempt"
    Assert-TestEqual -Actual $script:StartCount -Expected 0 -Message "task is not started after non-mapping error"

    $script:RegisterMode = "mapping-all"
    $script:RegisterAttempts = @()
    Assert-TestThrows -Action { Invoke-InteractiveScheduledTask -TaskName "test-all" -WrapperPath "/tmp/wrapper.ps1" -WorkingDirectory "/tmp" } -MessagePattern "BAD\\alice.*CORP\\alice.*alice" -Message "all mapping failures list every attempted account"
    Assert-TestSequence -Actual $script:RegisterAttempts -Expected @("BAD\alice", "CORP\alice", "alice") -Message "all candidates are attempted on mapping failures"

    function Test-RegistryKeyExists {
        param([string]$Path)
        return $script:MemoryKeyExists.ContainsKey($Path)
    }
    function New-RegistryKey {
        param([string]$Path)
        $script:MemoryNewKeyCount++
        $script:MemoryKeyExists[$Path] = $true
    }
    function Set-RegistryValue {
        param([string]$Path, [string]$Name, [object]$Value, [string]$PropertyType)
        $script:MemoryValues[($Path + "|" + $Name)] = [string]$Value
    }

    $asrPath = $RegistryRoot + "\asr"
    $script:MemoryKeyExists = @{}
    $script:MemoryKeyExists[$asrPath] = $true
    $script:MemoryValues = @{}
    $script:MemoryValues[($asrPath + "|modelDir")] = "D:\\models\\sensevoice"
    $script:MemoryValues[($asrPath + "|showFloatingLine")] = "true"
    $script:MemoryNewKeyCount = 0
    Set-RegistryOverrides -Overrides @("asr/mode=off")
    Assert-TestEqual -Actual $script:MemoryNewKeyCount -Expected 0 -Message "Ensure-RegistryKey does not recreate an existing key"
    Assert-TestEqual -Actual $script:MemoryValues[($asrPath + "|modelDir")] -Expected "D:\\models\\sensevoice" -Message "existing registry values survive override"
    Assert-TestEqual -Actual $script:MemoryValues[($asrPath + "|showFloatingLine")] -Expected "true" -Message "existing sibling values survive override"
    Assert-TestEqual -Actual $script:MemoryValues[($asrPath + "|mode")] -Expected "off" -Message "override value is written"
    $newKeyPath = $RegistryRoot + "\newSection"
    $script:MemoryKeyExists["HKCU:\"] = $true
    $script:MemoryKeyExists["HKCU:\Software"] = $true
    $script:MemoryKeyExists[$RegistryTreeRoot] = $true
    $script:MemoryKeyExists[$RegistryRoot] = $true
    $script:MemoryKeyExists.Remove($newKeyPath)
    Set-RegistryOverrides -Overrides @("newSection/value=created")
    Assert-TestTrue -Condition ($script:MemoryNewKeyCount -gt 0 -and $script:MemoryKeyExists.ContainsKey($newKeyPath)) -Message "Ensure-RegistryKey creates a missing key"

    function Test-RegistryTreeExists {
        return [bool]$script:MemoryRegistryExists
    }
    function Export-RegistryTree {
        param([string]$Destination)
        if (-not $script:MemoryRegistryExists) { return $false }
        [System.IO.File]::WriteAllText($Destination, [string]$script:MemoryCurrentReg)
        return $true
    }
    function Remove-RegistryTree {
        $script:MemoryRemoveCount++
        $script:MemoryRegistryExists = $false
        $script:MemoryCurrentReg = $null
    }
    function Import-RegistryTree {
        param([string]$Source)
        $script:MemoryImportCount++
        if ($script:MemoryImportMode -eq "throw") { throw "simulated registry import failure" }
        $script:MemoryRegistryExists = $true
        if ($script:MemoryImportMode -eq "wrong") {
            $script:MemoryCurrentReg = $script:WrongReg
        } else {
            $script:MemoryCurrentReg = [System.IO.File]::ReadAllText($Source)
        }
    }

    New-Item -ItemType Directory -Path $script:TestRoot -Force | Out-Null
    $backupContent = @'
Windows Registry Editor Version 5.00

[HKEY_CURRENT_USER\Software\SubRec]
@="root-default"

[HKEY_CURRENT_USER\Software\SubRec\SubRec]

[HKEY_CURRENT_USER\Software\SubRec\SubRec\asr]
"mode"="live"
"modelDir"="D:\\models\\sensevoice"
"showFloatingLine"="true"
"dwordValue"=dword:0000002a
"binaryValue"=hex:01,02,0A
"qwordValue"=hex(b):08,07,06,05,04,03,02,01
"multiValue"=hex(7):61,00,00,00,62,00,00,00,00,00

[HKEY_CURRENT_USER\Software\SubRec\SubRec\ui\floatingBarPos]
"DISPLAY1"="@Point(950 330)"
'@
    $currentWithExtras = $backupContent.Replace('"showFloatingLine"="true"', '"showFloatingLine"="true"`n"runtimeExtra"="remove-me"')
    $currentWithExtras += "`n[HKEY_CURRENT_USER\Software\SubRec\SubRec\runtimeOnly]`n" + '"value"="remove-me"' + "`n"
    $script:WrongReg = $backupContent.Replace('"mode"="live"', '"mode"="wrong"')
    $registryBackupPath = Join-Path $script:TestRoot "SubRec-backup.reg"
    $backupMarkerPath = Join-Path $script:TestRoot "settings-backup.json"
    $iniPath = Join-Path $script:TestRoot "SubRec.ini"
    $iniBackupPath = Join-Path $script:TestRoot "SubRec.ini.bak"
    [System.IO.File]::WriteAllText($registryBackupPath, $backupContent)
    [System.IO.File]::WriteAllText($iniBackupPath, "original-bytes`n")
    [System.IO.File]::WriteAllText($iniPath, "changed-bytes`n")
    $markerPayload = [ordered]@{
        schema = "obs-p6-settings-backup/v1"
        registryRoot = $RegistryRoot
        registryManaged = $true
        registryBackupPath = $registryBackupPath
        registryExists = $true
        snapshots = @()
        ini = [ordered]@{ path = $iniPath; managed = $true; exists = $true; backupPath = $iniBackupPath }
    }
    $markerPayload | ConvertTo-Json -Depth 10 | Set-Content -LiteralPath $backupMarkerPath -Encoding UTF8
    $BackupMarkerPath = $backupMarkerPath
    $RegistryBackupPath = $registryBackupPath
    $IniBackupPath = $iniBackupPath
    $SettingsPath = $iniPath
    $SettingsBackend = "both"
    $script:MemoryRegistryExists = $true
    $script:MemoryCurrentReg = $currentWithExtras
    $script:MemoryImportMode = "normal"
    $script:MemoryRemoveCount = 0
    $script:MemoryImportCount = 0
    $backup = Read-SettingsBackup
    $restoreErrors = @(Restore-SettingsBackups -Backup $backup)
    Assert-TestEqual -Actual $restoreErrors.Count -Expected 0 -Message "full registry and INI restore succeeds"
    Assert-TestTrue -Condition ($script:MemoryRemoveCount -eq 1 -and $script:MemoryImportCount -eq 1) -Message "restore deletes the current tree before importing the backup"
    $restoredState = @(Convert-RegistryRegFileToState -Path $registryBackupPath)
    $currentStatePath = Join-Path $script:TestRoot "current-after-restore.reg"
    [System.IO.File]::WriteAllText($currentStatePath, $script:MemoryCurrentReg)
    $currentState = @(Convert-RegistryRegFileToState -Path $currentStatePath)
    Assert-TestTrue -Condition (Test-RegistryTreeStateEqual -Expected $restoredState -Actual $currentState) -Message "restored registry state equals complete backup tree"
    Assert-TestTrue -Condition (($currentState -join "`n") -match "modelDir") -Message "modelDir is restored"
    Assert-TestTrue -Condition (($currentState -join "`n") -match "showFloatingLine") -Message "showFloatingLine is restored"
    Assert-TestTrue -Condition (($currentState -join "`n") -match "floatingBarPos") -Message "nested floatingBarPos key is restored"
    Assert-TestTrue -Condition (($currentState -join "`n") -match "multiValue") -Message "multi-type registry value is restored"
    Assert-TestTrue -Condition (($currentState -join "`n") -notmatch "runtimeExtra|runtimeOnly") -Message "runtime registry values and keys are removed"
    Assert-TestTrue -Condition (Test-FileBytesEqual -FirstPath $iniPath -SecondPath $iniBackupPath) -Message "INI restore is byte-for-byte"
    Remove-SettingsBackups -Backup $backup
    Assert-TestTrue -Condition (-not (Test-Path -LiteralPath $backupMarkerPath) -and -not (Test-Path -LiteralPath $registryBackupPath) -and -not (Test-Path -LiteralPath $iniBackupPath)) -Message "successful restore removes all backup files"

    [System.IO.File]::WriteAllText($registryBackupPath, $backupContent)
    [System.IO.File]::WriteAllText($iniBackupPath, "original-bytes`n")
    [System.IO.File]::WriteAllText($iniPath, "changed-again`n")
    $markerPayload | ConvertTo-Json -Depth 10 | Set-Content -LiteralPath $backupMarkerPath -Encoding UTF8
    $script:MemoryRegistryExists = $true
    $script:MemoryCurrentReg = $currentWithExtras
    $script:MemoryImportMode = "wrong"
    $backup = Read-SettingsBackup
    $restoreErrors = @(Restore-SettingsBackups -Backup $backup)
    Assert-TestTrue -Condition ($restoreErrors.Count -gt 0) -Message "registry consistency mismatch is reported"
    Assert-TestTrue -Condition ((Test-Path -LiteralPath $backupMarkerPath) -and (Test-Path -LiteralPath $registryBackupPath) -and (Test-Path -LiteralPath $iniBackupPath)) -Message "mismatch retains all backup files"

    $script:MemoryImportMode = "throw"
    $script:MemoryCurrentReg = $currentWithExtras
    $restoreErrors = @(Restore-SettingsBackups -Backup $backup)
    Assert-TestTrue -Condition ($restoreErrors.Count -gt 0) -Message "registry import failure is reported"
    Assert-TestTrue -Condition ((Test-Path -LiteralPath $backupMarkerPath) -and (Test-Path -LiteralPath $registryBackupPath) -and (Test-Path -LiteralPath $iniBackupPath)) -Message "import failure retains all backup files"

    $script:MemoryImportMode = "normal"
    $script:MemoryCurrentReg = $currentWithExtras
    $restoreErrors = @(Restore-SettingsBackups -Backup $backup)
    Assert-TestEqual -Actual $restoreErrors.Count -Expected 0 -Message "recovery can be retried after a failed restore"
    Remove-SettingsBackups -Backup $backup

    $absentMarkerPath = Join-Path $script:TestRoot "absent-settings-backup.json"
    $absentRegistryPath = Join-Path $script:TestRoot "absent-registry.reg"
    $absentPayload = [ordered]@{
        registryManaged = $true
        registryBackupPath = $absentRegistryPath
        registryExists = $false
        snapshots = @()
        ini = [ordered]@{ managed = $false; exists = $false }
    }
    $absentPayload | ConvertTo-Json -Depth 10 | Set-Content -LiteralPath $absentMarkerPath -Encoding UTF8
    $BackupMarkerPath = $absentMarkerPath
    $RegistryBackupPath = $absentRegistryPath
    $script:MemoryRegistryExists = $true
    $script:MemoryCurrentReg = $currentWithExtras
    $backup = Read-SettingsBackup
    $restoreErrors = @(Restore-SettingsBackups -Backup $backup)
    Assert-TestEqual -Actual $restoreErrors.Count -Expected 0 -Message "missing-at-backup registry tree is removed and verified absent"
    Assert-TestTrue -Condition (-not $script:MemoryRegistryExists) -Message "registry tree is deleted when it did not exist at backup time"
    Remove-SettingsBackups -Backup $backup

    Write-Host "PASS: run_obs_shortfall_matrix offline tests"
} finally {
    foreach ($name in @("USERNAME", "USERDOMAIN", "COMPUTERNAME", "SystemRoot")) {
        $value = $originalEnvironment[$name]
        if ($null -eq $value) {
            Remove-Item -LiteralPath ("Env:" + $name) -ErrorAction SilentlyContinue
        } else {
            Set-Item -LiteralPath ("Env:" + $name) -Value $value
        }
    }
    if (Test-Path -LiteralPath $script:TestRoot) {
        Remove-Item -LiteralPath $script:TestRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}
