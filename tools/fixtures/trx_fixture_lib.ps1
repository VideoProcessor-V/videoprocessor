# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
#
# Test fixture helper (dot-sourced by tools/test_vp_testplatform.ps1 and tools/test_run_original_pathway_matrix.ps1):
# writes a vstest-shaped TRX (TeamTest 2010 schema) from a list of results, and runs a runner's offline
# -EvaluateTrx mode in a child Windows PowerShell so its exit code is observed exactly.
#
# A result is a hashtable: @{ Name = '<method>'; Outcome = 'Passed|Failed|NotExecuted'; StdOut = '<text>' }.
# The ResultSummary counters are derived from the results, so a fixture is internally consistent: a runner reading
# either the counters or the UnitTestResult elements sees the same run.

function New-VpFixtureTrx {
    param(
        [Parameter(Mandatory)][string]$Path,
        [object[]]$Results = @(),
        [string]$ClassName = 'VideoProcessorTest::FixtureTests'
    )
    $ns = 'http://microsoft.com/schemas/VisualStudio/TeamTest/2010'
    $listId = [guid]::NewGuid().ToString()
    $sb = New-Object System.Text.StringBuilder
    [void]$sb.AppendLine('<?xml version="1.0" encoding="utf-8"?>')
    [void]$sb.AppendLine(('<TestRun id="{0}" name="vp fixture" runUser="fixture" xmlns="{1}">' -f [guid]::NewGuid(), $ns))
    $stamp = 'start="2026-12-05T06:00:00.0000000-05:00" finish="2026-12-05T06:10:00.0000000-05:00"'
    [void]$sb.AppendLine(('  <Times creation="2026-12-05T06:00:00.0000000-05:00" {0} />' -f $stamp))
    [void]$sb.AppendLine('  <Results>')
    $defs = New-Object System.Text.StringBuilder
    $passed = 0
    $failed = 0
    $notExecuted = 0
    foreach ($r in $Results) {
        $testId = [guid]::NewGuid().ToString()
        $execId = [guid]::NewGuid().ToString()
        switch ($r.Outcome) {
            'Passed' { $passed++ }
            'Failed' { $failed++ }
            'NotExecuted' { $notExecuted++ }
            default { throw "fixture outcome not supported: $($r.Outcome)" }
        }
        $name = [Security.SecurityElement]::Escape($r.Name)
        $times = 'duration="00:01:00" startTime="2026-12-05T06:00:00.0000000-05:00" endTime="2026-12-05T06:01:00.0000000-05:00"'
        $head = '    <UnitTestResult executionId="{0}" testId="{1}" testName="{2}" computerName="FIXTURE" {5}' +
            ' testType="13cdc9d9-ddb5-4fa4-a97d-d965ccfc6d4b" outcome="{3}" testListId="{4}" relativeResultsDirectory="{0}">'
        [void]$sb.AppendLine(($head -f $execId, $testId, $name, $r.Outcome, $listId, $times))
        if ($r.StdOut) {
            [void]$sb.AppendLine(('      <Output><StdOut>{0}</StdOut></Output>' -f [Security.SecurityElement]::Escape($r.StdOut)))
        }
        [void]$sb.AppendLine('    </UnitTestResult>')
        $dll = 'C:/fixture/videoprocessor-test.dll'
        $def = '    <UnitTest name="{0}" storage="{4}" id="{1}"><Execution id="{2}" />' +
            '<TestMethod codeBase="{4}" adapterTypeName="executor://cppunittestexecutor/v1" className="{3}" name="{0}" /></UnitTest>'
        [void]$defs.AppendLine(($def -f $name, $testId, $execId, $ClassName, $dll))
    }
    [void]$sb.AppendLine('  </Results>')
    [void]$sb.AppendLine('  <TestDefinitions>')
    [void]$sb.Append($defs.ToString())
    [void]$sb.AppendLine('  </TestDefinitions>')
    $total = @($Results).Count
    $executed = $total - $notExecuted
    $outcome = if ($failed -gt 0) { 'Failed' } else { 'Completed' }
    [void]$sb.AppendLine(('  <ResultSummary outcome="{0}">' -f $outcome))
    $counters = '    <Counters total="{0}" executed="{1}" passed="{2}" failed="{3}" error="0" timeout="0" aborted="0"' +
        ' inconclusive="0" passedButRunAborted="0" notRunnable="0" notExecuted="{4}" disconnected="0" warning="0"' +
        ' completed="0" inProgress="0" pending="0" />'
    [void]$sb.AppendLine(($counters -f $total, $executed, $passed, $failed, $notExecuted))
    [void]$sb.AppendLine('  </ResultSummary>')
    [void]$sb.AppendLine('</TestRun>')
    $dir = Split-Path -Parent $Path
    if ($dir -and -not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
    [IO.File]::WriteAllText($Path, $sb.ToString(), (New-Object System.Text.UTF8Encoding($false)))
    return $Path
}

# Runs `& <Script> <ArgumentText>` in a child Windows PowerShell. Returns @{ Code; Text }.
# Code is the script's exit code; 99 means it THREW (a parameter-binding error, a missing script or a terminating
# error), which never counts as the fail-closed exit 1 the runners promise.
function Invoke-VpRunnerEvaluate {
    param([Parameter(Mandatory)][string]$Script, [Parameter(Mandatory)][string]$ArgumentText)
    $command = "try { & '$Script' $ArgumentText; exit `$LASTEXITCODE } catch { Write-Output ('THREW: ' + `$_.Exception.Message); exit 99 }"
    $text = & powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command $command 2>&1 | Out-String
    return @{ Code = $LASTEXITCODE; Text = $text }
}

function Format-VpPsList([string[]]$Items) {
    return (($Items | ForEach-Object { "'" + ($_ -replace "'", "''") + "'" }) -join ',')
}
