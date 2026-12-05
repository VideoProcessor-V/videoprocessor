# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
#
# Dot-sourced helper: a writable mirror of Visual Studio's Extensions\TestPlatform directory.
#
# Why: renderer DLLs resolve screenshots\ and shaders\ relative to the test host's directory
# (GetModuleFileNameW(nullptr)). Running vstest.console.exe from Program Files hits Win32
# ACCESS_DENIED (5) without elevation. Every runner takes vstest.console.exe from
# Get-VpWritableVstest, the one place that may name the Visual Studio install folders.
#
# Usage:  . (Join-Path $PSScriptRoot 'lib\VpTestPlatform.ps1')
#         $vstest = Get-VpWritableVstest -StageDir $StageDir

function Resolve-VpTestPlatformDir {
    $candidates = New-Object System.Collections.Generic.List[string]

    $vswhereCandidates = @()
    if (${env:ProgramFiles(x86)}) {
        $vswhereCandidates += (Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe')
    }
    if ($env:ProgramFiles) {
        $vswhereCandidates += (Join-Path $env:ProgramFiles 'Microsoft Visual Studio\Installer\vswhere.exe')
    }

    foreach ($vswhere in $vswhereCandidates) {
        if (-not (Test-Path -LiteralPath $vswhere -PathType Leaf)) {
            continue
        }
        $installPaths = @(& $vswhere -all -prerelease -products * -sort -property installationPath)
        if ($LASTEXITCODE -eq 0) {
            foreach ($install in $installPaths) {
                if (-not [string]::IsNullOrWhiteSpace($install)) {
                    $candidates.Add((Join-Path $install.Trim() 'Common7\IDE\Extensions\TestPlatform'))
                }
            }
        }
    }

    $roots = @()
    if ($env:ProgramFiles) { $roots += $env:ProgramFiles }
    if (${env:ProgramFiles(x86)}) { $roots += ${env:ProgramFiles(x86)} }

    foreach ($root in $roots) {
        foreach ($ver in @('18', '2022')) {
            foreach ($edition in @('Enterprise', 'Professional', 'Community', 'BuildTools', 'Preview')) {
                $rel = "Microsoft Visual Studio\$ver\$edition\Common7\IDE\Extensions\TestPlatform"
                $candidates.Add((Join-Path $root $rel))
            }
        }
    }

    $seen = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($dir in $candidates) {
        if (-not $seen.Add($dir)) {
            continue
        }
        $vstest = Join-Path $dir 'vstest.console.exe'
        $testhost = Join-Path $dir 'testhost.exe'
        if ((Test-Path -LiteralPath $vstest -PathType Leaf) -and (Test-Path -LiteralPath $testhost -PathType Leaf)) {
            return (Resolve-Path -LiteralPath $dir).Path
        }
    }

    throw 'Unable to locate Visual Studio Extensions\TestPlatform containing both vstest.console.exe and testhost.exe.'
}

function Test-VpSameFileMetadata {
    param(
        [string]$SourcePath,
        [string]$DestPath
    )
    if (-not (Test-Path -LiteralPath $DestPath -PathType Leaf)) {
        return $false
    }
    $srcItem = Get-Item -LiteralPath $SourcePath
    $dstItem = Get-Item -LiteralPath $DestPath
    return ($srcItem.LastWriteTimeUtc -eq $dstItem.LastWriteTimeUtc) -and ($srcItem.Length -eq $dstItem.Length)
}

# Mirrors TestPlatform into StageDir (robocopy /MIR, skipped when already current) and returns
# the mirror's vstest.console.exe path. Refuses a StageDir equal to the source (/MIR would
# otherwise delete from the install). -SourceDir overrides the discovered install (tests).
function Get-VpWritableVstest {
    param(
        [Parameter(Mandatory = $true)][string]$StageDir,
        [string]$SourceDir
    )
    if ([string]::IsNullOrWhiteSpace($StageDir)) {
        throw 'StageDir must not be empty.'
    }
    $StageDir = [System.IO.Path]::GetFullPath($StageDir)
    if ([string]::IsNullOrWhiteSpace($SourceDir)) {
        $src = Resolve-VpTestPlatformDir
    }
    else {
        $src = (Resolve-Path -LiteralPath $SourceDir).Path
    }
    $srcNorm = $src.TrimEnd('\')
    $stageNorm = $StageDir.TrimEnd('\')
    if ([System.StringComparer]::OrdinalIgnoreCase.Equals($srcNorm, $stageNorm)) {
        throw "StageDir must not be the same directory as Visual Studio TestPlatform: $StageDir"
    }

    $srcVstest = Join-Path $src 'vstest.console.exe'
    $dstVstest = Join-Path $StageDir 'vstest.console.exe'
    $srcTesthost = Join-Path $src 'testhost.exe'
    $dstTesthost = Join-Path $StageDir 'testhost.exe'

    $mirrorUpToDate = (Test-VpSameFileMetadata -SourcePath $srcVstest -DestPath $dstVstest) -and
                      (Test-VpSameFileMetadata -SourcePath $srcTesthost -DestPath $dstTesthost)

    if (-not $mirrorUpToDate) {
        New-Item -ItemType Directory -Force -Path $StageDir | Out-Null
        $robocopyOut = & robocopy.exe $src $StageDir /MIR /NFL /NDL /NJH /NJS /NP
        $robocopyExit = $LASTEXITCODE
        if ($null -eq $robocopyExit -or $robocopyExit -lt 0 -or $robocopyExit -gt 7) {
            $detail = ($robocopyOut | Out-String).Trim()
            throw "robocopy failed mirroring TestPlatform ($src -> $StageDir) with exit code ${robocopyExit}: $detail"
        }
        if (-not (Test-Path -LiteralPath $dstVstest -PathType Leaf) -or -not (Test-Path -LiteralPath $dstTesthost -PathType Leaf)) {
            throw "Staged TestPlatform mirror is incomplete at $StageDir (missing vstest.console.exe or testhost.exe)."
        }
    }
    return $dstVstest
}

# Removes the transient screenshots\ and shaders\ folders the test host staged beside itself.
function Clear-VpTransientStageDirs {
    param([Parameter(Mandatory = $true)][string]$StageDir)
    foreach ($sub in @('screenshots', 'shaders')) {
        $subPath = Join-Path $StageDir $sub
        if (Test-Path -LiteralPath $subPath) {
            Remove-Item -LiteralPath $subPath -Recurse -Force
        }
    }
}

# Copies StageDir\screenshots into OutDir\screenshots (call before Clear-VpTransientStageDirs).
# Returns the number of files copied; 0 when there is nothing to save.
function Save-VpStageScreenshots {
    param(
        [Parameter(Mandatory = $true)][string]$StageDir,
        [Parameter(Mandatory = $true)][string]$OutDir
    )
    $shots = Join-Path $StageDir 'screenshots'
    if (-not (Test-Path -LiteralPath $shots -PathType Container)) {
        return 0
    }
    $files = @(Get-ChildItem -LiteralPath $shots -File -Recurse -ErrorAction SilentlyContinue)
    if ($files.Count -eq 0) {
        return 0
    }
    $dest = Join-Path $OutDir 'screenshots'
    New-Item -ItemType Directory -Force -Path $dest | Out-Null
    Copy-Item -Path (Join-Path $shots '*') -Destination $dest -Recurse -Force
    return $files.Count
}

# Reads a TRX into a plain summary the fail-closed runners evaluate.
#   Results         one object per UnitTestResult: Name, Outcome, Text (StdOut + StdErr + DebugTrace)
#   CounterExecuted the ResultSummary Counters 'executed' value, or -1 when the TRX has none
function Get-VpTrxSummary {
    param([Parameter(Mandatory = $true)][string]$TrxPath)
    if (-not (Test-Path -LiteralPath $TrxPath -PathType Leaf)) {
        throw "TRX not found: $TrxPath"
    }
    [xml]$doc = Get-Content -LiteralPath $TrxPath -Raw
    $results = New-Object System.Collections.Generic.List[object]
    foreach ($r in @($doc.TestRun.Results.UnitTestResult)) {
        if ($null -eq $r) { continue }
        $text = ''
        if ($r.Output) {
            foreach ($stream in @($r.Output.StdOut, $r.Output.StdErr, $r.Output.DebugTrace)) {
                if ($stream -is [System.Xml.XmlNode]) { $text += $stream.InnerText + "`n" }
                elseif ($stream) { $text += [string]$stream + "`n" }
            }
        }
        $results.Add([pscustomobject]@{ Name = [string]$r.testName; Outcome = [string]$r.outcome; Text = $text })
    }
    $executed = -1
    $counters = $doc.TestRun.ResultSummary.Counters
    if ($counters -and $counters.executed) { $executed = [int]$counters.executed }
    return [pscustomobject]@{ Results = $results.ToArray(); CounterExecuted = $executed }
}

# The common fail-closed verdict. Returns the list of failure reasons (empty = pass).
#   executed count equals the requested count and is greater than 0; every outcome is Passed;
#   no SKIP- marker in any result output.
function Get-VpTrxFailures {
    param(
        [Parameter(Mandatory = $true)]$Summary,
        [Parameter(Mandatory = $true)][int]$ExpectedCount
    )
    $failures = New-Object System.Collections.Generic.List[string]
    $count = @($Summary.Results).Count
    if ($ExpectedCount -le 0) { $failures.Add("no tests were requested") }
    if ($count -eq 0) { $failures.Add("the TRX holds zero test results") }
    if ($count -ne $ExpectedCount) { $failures.Add("TRX holds $count result(s) but $ExpectedCount test(s) were requested") }
    if ($Summary.CounterExecuted -ge 0 -and $Summary.CounterExecuted -ne $ExpectedCount) {
        $failures.Add("TRX counters report $($Summary.CounterExecuted) executed but $ExpectedCount test(s) were requested")
    }
    foreach ($r in @($Summary.Results)) {
        if ($r.Outcome -ne 'Passed') { $failures.Add("outcome $($r.Outcome): $($r.Name)") }
        $marker = [regex]::Match([string]$r.Text, 'SKIP-[A-Za-z0-9][A-Za-z0-9-]*')
        if ($marker.Success) { $failures.Add("skip marker $($marker.Value) in $($r.Name)") }
    }
    return $failures
}
