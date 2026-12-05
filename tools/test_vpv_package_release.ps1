# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
#
# P-TOOLS Item 1 part A red contract (R1.1-R1.5) for tools/vpv_package_release.ps1, the VP-V release wrapper around
# Bill's tools/package_release.ps1 (zero Bill edits): merged-manifest shader set, overlay staging, hashes, exact set.
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools/test_vpv_package_release.ps1 `
#       -BuildRoot <x64 Release folder with .runtime.json records> -VcRedistPath <official vc_redist.x64.exe> `
#       -FaceModelSource <folder holding face_detection_yunet_2026may.onnx and LICENSE-YuNet.txt>
# The end-to-end part needs all three; a missing one is a FAIL (never a skip). Nothing is written inside this worktree:
# the end-to-end runs use a temp copy of the tracked release inputs (its own artifacts root) and a temp face model folder.
param(
    [string]$BuildRoot = $env:VP_RELEASE_BUILD_ROOT,
    [string]$VcRedistPath = $env:VP_VC_REDIST_X64,
    [string]$FaceModelSource = $env:VP_FACE_MODEL_DIR
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$repositoryRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
if (-not $BuildRoot) {
    $BuildRoot = Join-Path $repositoryRoot 'x64\Release'
}
. (Join-Path $PSScriptRoot 'onnx_runtime_packaging.ps1')
. (Join-Path $PSScriptRoot 'face_model_packaging.ps1')
$failures = New-Object System.Collections.Generic.List[string]
$passed = 0
$billBase = '246353416'
$c9a7 = 'c9a7edae8'
$wrapperName = 'vpv_package_release.ps1'

function Check([string]$Name, [scriptblock]$Body) {
    try {
        & $Body
        $script:passed++
        Write-Host "PASS $Name"
    } catch {
        $script:failures.Add("$Name : $($_.Exception.Message)")
        Write-Host "FAIL $Name : $($_.Exception.Message)"
    }
}

function Throws([string]$Name, [string]$Like, [scriptblock]$Action) {
    $expect = $Like
    $act = $Action
    Check $Name {
        $threw = $false
        try {
            & $act
        } catch {
            $threw = $true
            if ($_.Exception.Message -notlike $expect) {
                throw "threw '$($_.Exception.Message)', want like '$expect'"
            }
        }
        if (-not $threw) {
            throw 'did not throw'
        }
    }
}

function Invoke-Git([string]$Root, [string[]]$Arguments) {
    $output = & git -C $Root @Arguments 2>&1
    if ($LASTEXITCODE -ne 0) {
        throw "git $($Arguments -join ' ') failed ($LASTEXITCODE): $output"
    }
    return @($output | ForEach-Object { [string]$_ })
}

function Get-TrackedShaders([string]$Root) {
    return @(Invoke-Git $Root @('-c', 'core.quotepath=false', 'ls-files', 'shaders') | Where-Object { $_ } | Sort-Object)
}

function Get-BillManifest([string]$Root) {
    return Get-Content -LiteralPath (Join-Path $Root 'packaging\release-manifest.json') -Raw | ConvertFrom-Json
}

function Get-Overlay([string]$Root) {
    return Get-Content -LiteralPath (Join-Path $Root 'packaging\vpv-release-overlay.json') -Raw | ConvertFrom-Json
}

function Get-Sha256([string]$Path) {
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash
}

# ---------------------------------------------------------------------------------------------------------------------
# Part 1: manifest-level contract (no build needed).
# ---------------------------------------------------------------------------------------------------------------------
$work = Join-Path ([IO.Path]::GetTempPath()) ('vp-vpv-pkg-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $work | Out-Null
try {
    $tracked = Get-TrackedShaders $repositoryRoot
    $billShaders = @((Get-BillManifest $repositoryRoot).files | ForEach-Object { ([string]$_.destination).Replace('\', '/') } |
        Where-Object { $_.StartsWith('shaders/') } | Sort-Object)
    $vpvShaders = @($tracked | Where-Object { $billShaders -notcontains $_ })

    Check 'the tracked shader tree is Bill''s 7 plus the VP-V files (both non-empty, Bill''s all tracked)' {
        if ($billShaders.Count -ne 7) { throw "Bill's manifest lists $($billShaders.Count) shaders, want 7" }
        $untracked = @($billShaders | Where-Object { $tracked -notcontains $_ })
        if ($untracked.Count) { throw "Bill shaders not tracked: $($untracked -join ', ')" }
        if (-not $vpvShaders.Count) { throw 'no VP-V shader files tracked' }
        foreach ($name in @('shaders/Temporal sigma-delta.glsl', 'shaders/SDR tone shape.glsl', 'shaders/LED compensation.glsl',
                'shaders/DV trims.glsl', 'shaders/SSimDownscaler.glsl', 'shaders/CfL_Prediction.glsl')) {
            if ($vpvShaders -notcontains $name) { throw "a shader production loads by name is not a tracked VP-V file: $name" }
        }
    }

    # R1.1: on the real tree, without an ExpectedShaderPaths override, the merged manifest's shader set is exact.
    Check 'R1.1 Assert-VpExactShaderSet passes on the real tree with the merged manifest (no ExpectedShaderPaths)' {
        $merged = Get-VpMergedReleaseManifest -RepositoryRoot $repositoryRoot
        Assert-VpExactShaderSet -RepositoryRoot $repositoryRoot -Manifest $merged
    }

    # R1.1 mutation proof: the c9a7edae8 overlay (2 VP-V shaders) must fail, naming the sigma-delta the FL35 link needs.
    $oldOverlay = Join-Path $work 'overlay-c9a7.json'
    $oldText = (Invoke-Git $repositoryRoot @('show', "${c9a7}:packaging/vpv-release-overlay.json")) -join "`n"
    [IO.File]::WriteAllText($oldOverlay, $oldText, [Text.UTF8Encoding]::new($false))
    Throws 'R1.1 the c9a7edae8 overlay (2 shaders) throws naming Temporal sigma-delta.glsl' '*Temporal sigma-delta.glsl*' {
        $old = Get-VpMergedReleaseManifest -RepositoryRoot $repositoryRoot -OverlayManifestPath $oldOverlay
        Assert-VpExactShaderSet -RepositoryRoot $repositoryRoot -Manifest $old
    }

    Check 'overlay: one entry per tracked VP-V shader-tree file, repository source == destination, no Bill shader' {
        $entries = @((Get-Overlay $repositoryRoot).files | Where-Object {
            ([string]$_.destination).Replace('\', '/').StartsWith('shaders/') })
        $dest = @($entries | ForEach-Object { ([string]$_.destination).Replace('\', '/') } | Sort-Object)
        if (($dest -join '|') -cne ($vpvShaders -join '|')) {
            throw "overlay shader entries [$($dest -join ', ')] != tracked VP-V shaders [$($vpvShaders -join ', ')]"
        }
        foreach ($e in $entries) {
            if ([string]$e.sourceRoot -ne 'repository') { throw "$($e.destination): sourceRoot $($e.sourceRoot)" }
            if (([string]$e.source).Replace('\', '/') -cne ([string]$e.destination).Replace('\', '/')) {
                throw "$($e.destination): source $($e.source) differs"
            }
        }
    }

    Check 'overlay: every shader entry names owner, consumer, loadMechanism and reason (no placeholder text)' {
        $entries = @((Get-Overlay $repositoryRoot).files | Where-Object {
            ([string]$_.destination).Replace('\', '/').StartsWith('shaders/') })
        foreach ($e in $entries) {
            foreach ($field in @('owner', 'consumer', 'loadMechanism', 'reason')) {
                if (-not $e.PSObject.Properties[$field]) { throw "$($e.destination): no $field" }
                $value = [string]$e.$field
                if ([string]::IsNullOrWhiteSpace($value) -or $value -match '(?i)\b(TODO|TBD|FIXME|XXX|placeholder|lorem)\b') {
                    throw "$($e.destination): $field is empty or a placeholder ('$value')"
                }
            }
        }
    }

    # R1.4: Bill's packaging files are byte-identical to the Bill base (zero Bill edits), committed and in the worktree.
    Check "R1.4 Bill's packaging files are identical to $billBase" {
        $paths = @('tools/build_installer.ps1', 'tools/package_release.ps1', 'packaging/release-manifest.json',
            'packaging/installer', 'tools/runtime_packaging.ps1', 'tools/stage_app_local_runtime.ps1')
        $diff = Invoke-Git $repositoryRoot (@('diff', '--name-only', $billBase, '--') + $paths)
        $changed = @($diff | Where-Object { $_ })
        if ($changed.Count) { throw "Bill files differ from ${billBase}: $($changed -join ', ')" }
    }

    Check 'tools/vpv_package_release.ps1: VP-V header and the spec''s parameters' {
        $path = Join-Path $PSScriptRoot $wrapperName
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { throw "missing $path" }
        $text = [IO.File]::ReadAllText($path)
        if ($text -notmatch 'Copyright\(C\) 2026 VP-V contributors' -or $text -notmatch 'GPL-3\.0-only') {
            throw 'no VP-V copyright / GPL-3.0-only header'
        }
        $tokens = $null
        $errors = $null
        $ast = [Management.Automation.Language.Parser]::ParseFile($path, [ref]$tokens, [ref]$errors)
        if ($errors.Count) { throw "parse errors: $($errors[0].Message)" }
        if (-not $ast.ParamBlock) { throw 'no param block' }
        $names = @($ast.ParamBlock.Parameters | ForEach-Object { $_.Name.VariablePath.UserPath })
        foreach ($want in @('BuildRoot', 'StageRoot', 'VcRedistPath', 'DryRun', 'FaceModelRoot')) {
            if ($names -notcontains $want) { throw "no -$want parameter (has: $($names -join ', '))" }
        }
    }
} finally {
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}

# ---------------------------------------------------------------------------------------------------------------------
# Part 2: end-to-end on a temp copy of the tracked release inputs (R1.2, R1.3, R1.5).
# ---------------------------------------------------------------------------------------------------------------------
$prerequisites = @()
if (-not (Test-Path -LiteralPath (Join-Path $BuildRoot 'VideoProcessor-GUI.exe') -PathType Leaf)) {
    $prerequisites += "BuildRoot '$BuildRoot' has no VideoProcessor-GUI.exe (pass -BuildRoot <x64 Release folder>)"
}
if (-not $VcRedistPath -or -not (Test-Path -LiteralPath $VcRedistPath -PathType Leaf)) {
    $prerequisites += 'pass -VcRedistPath <official vc_redist.x64.exe> (or set VP_VC_REDIST_X64)'
}
if (-not $FaceModelSource -or -not (Test-Path -LiteralPath (Join-Path $FaceModelSource 'face_detection_yunet_2026may.onnx'))) {
    $prerequisites += 'pass -FaceModelSource <folder with face_detection_yunet_2026may.onnx, LICENSE-YuNet.txt> (or VP_FACE_MODEL_DIR)'
}

$e2e = Join-Path ([IO.Path]::GetTempPath()) ('vp-vpv-e2e-' + [Guid]::NewGuid().ToString('N'))
try {
    Check 'end-to-end prerequisites present (a missing build, redistributable or face model is a FAIL, not a skip)' {
        if ($prerequisites.Count) { throw ($prerequisites -join '; ') }
    }
    if (-not $prerequisites.Count) {
        $copy = Join-Path $e2e 'repo'
        $faceDir = Join-Path $e2e 'face-model'
        New-Item -ItemType Directory -Path $copy, $faceDir -Force | Out-Null
        # The tracked release inputs only: tools' own files, packaging, shaders, models, docs, the libraries the two
        # manifests read from, and the root files. A git repository of its own, so `git ls-files shaders` works there.
        $dirs = @('packaging', 'shaders', 'models', 'docs', '3rdparty/libplacebo', '3rdparty/libplacebo-beta', '3rdparty/nvapi',
            '3rdparty/onnxruntime_directml')
        $files = @(Invoke-Git $repositoryRoot (@('-c', 'core.quotepath=false', 'ls-files', '--') + $dirs) | Where-Object { $_ })
        $files += @(Invoke-Git $repositoryRoot @('-c', 'core.quotepath=false', 'ls-files') | Where-Object {
            $_ -and ($_ -notmatch '/' -or $_ -match '^tools/[^/]+$') })
        # The tools' scripts as they are on disk (the wrapper under test may not be committed yet).
        $files += @(Get-ChildItem -LiteralPath $PSScriptRoot -Filter '*.ps1' -File | ForEach-Object { 'tools/' + $_.Name })
        $files = @($files | Sort-Object -Unique)
        foreach ($rel in $files) {
            $target = Join-Path $copy $rel
            $parent = Split-Path -Parent $target
            if (-not (Test-Path -LiteralPath $parent)) { New-Item -ItemType Directory -Path $parent -Force | Out-Null }
            Copy-Item -LiteralPath (Join-Path $repositoryRoot $rel) -Destination $target
        }
        Invoke-Git $copy @('init', '-q') | Out-Null
        Invoke-Git $copy @('-c', 'core.autocrlf=false', 'add', '-A') | Out-Null
        Invoke-Git $copy @('-c', 'user.name=t', '-c', 'user.email=t@t', 'commit', '-qm', 'release inputs') | Out-Null
        foreach ($name in $script:VpFaceModelFiles) {
            Copy-Item -LiteralPath (Join-Path $FaceModelSource $name) -Destination (Join-Path $faceDir $name)
        }
        $stage = Join-Path $copy 'artifacts\release\VideoProcessor-ptools'
        $wrapper = Join-Path $copy ('tools\' + $wrapperName)

        function Invoke-Wrapper([string]$FaceRoot, [string[]]$InjectWhen) {
            if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
            $arguments = '-NoProfile -ExecutionPolicy Bypass -File "' + $wrapper + '" -BuildRoot "' + $BuildRoot + '" -StageRoot "' +
                $stage + '" -VcRedistPath "' + $VcRedistPath + '" -FaceModelRoot "' + $FaceRoot + '"'
            $info = New-Object Diagnostics.ProcessStartInfo
            $info.FileName = 'powershell.exe'
            $info.Arguments = $arguments
            $info.UseShellExecute = $false
            $info.RedirectStandardOutput = $true
            $info.RedirectStandardError = $true
            $info.WorkingDirectory = $copy
            $process = [Diagnostics.Process]::Start($info)
            $stdout = $process.StandardOutput.ReadToEndAsync()
            $stderr = $process.StandardError.ReadToEndAsync()
            $injected = $false
            while (-not $process.HasExited) {
                if ($InjectWhen -and -not $injected) {
                    foreach ($trigger in $InjectWhen) {
                        if (Test-Path -LiteralPath (Join-Path $stage $trigger)) {
                            [IO.File]::WriteAllText((Join-Path $stage 'PTOOLS-UNLISTED-EXTRA.txt'), 'not in any manifest')
                            $injected = $true
                            break
                        }
                    }
                }
                Start-Sleep -Milliseconds 2
            }
            $process.WaitForExit()
            return [pscustomobject]@{
                ExitCode = $process.ExitCode
                Output = $stdout.Result + "`n" + $stderr.Result
                Injected = $injected
            }
        }

        function Assert-Refused($Run, [string]$Name) {
            if ($Run.ExitCode -eq 0) { throw "exit 0 (not refused); output: $($Run.Output)" }
            if (-not $Run.Output.Contains($Name)) { throw "exit $($Run.ExitCode) without naming '$Name'; output: $($Run.Output)" }
        }

        # R1.2 positive end-to-end.
        $run = Invoke-Wrapper $faceDir @()
        Check 'R1.2 the wrapper stages the release (exit 0)' {
            if ($run.ExitCode -ne 0) { throw "exit $($run.ExitCode): $($run.Output)" }
        }
        $merged = Get-VpMergedReleaseManifest -RepositoryRoot $copy
        Check 'R1.2 detector runtime, licences/notices, subtitle model + licence, YuNet model + licence are staged' {
            foreach ($name in @('onnxruntime.dll', 'DirectML.dll', 'LICENSE-onnxruntime.txt', 'ThirdPartyNotices-onnxruntime.txt',
                    'LICENSE-DirectML.txt', 'ThirdPartyNotices-DirectML.txt', 'subtitle_text_detection.onnx', 'LICENSE-PP-OCRv3.txt',
                    'face_detection_yunet_2026may.onnx', 'LICENSE-YuNet.txt')) {
                $path = Join-Path $stage $name
                if (-not (Test-Path -LiteralPath $path -PathType Leaf) -or (Get-Item -LiteralPath $path).Length -le 0) {
                    throw "missing or empty: $name"
                }
            }
            foreach ($name in $script:VpFaceModelFiles) {
                if ((Get-Sha256 (Join-Path $stage $name)) -ne (Get-Sha256 (Join-Path $faceDir $name))) {
                    throw "$name is not the configured face model folder's file"
                }
            }
        }
        Check 'R1.2 all tracked shaders (Bill''s and VP-V) are staged byte-identical to the repository' {
            foreach ($rel in $tracked) {
                $staged = Join-Path $stage $rel
                if (-not (Test-Path -LiteralPath $staged -PathType Leaf)) { throw "not staged: $rel" }
                if ((Get-Sha256 $staged) -ne (Get-Sha256 (Join-Path $repositoryRoot $rel))) { throw "staged bytes differ: $rel" }
            }
            $stagedShaders = @(Get-ChildItem -LiteralPath (Join-Path $stage 'shaders') -Recurse -File)
            if ($stagedShaders.Count -ne $tracked.Count) { throw "staged $($stagedShaders.Count) shader files, tracked $($tracked.Count)" }
        }
        Check 'R1.2 VPV-RELEASE-OVERLAY.json is the overlay, byte for byte' {
            $path = Join-Path $stage 'VPV-RELEASE-OVERLAY.json'
            if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { throw 'VPV-RELEASE-OVERLAY.json not staged' }
            if ((Get-Sha256 $path) -ne (Get-Sha256 (Join-Path $repositoryRoot 'packaging\vpv-release-overlay.json'))) {
                throw 'VPV-RELEASE-OVERLAY.json differs from packaging/vpv-release-overlay.json'
            }
        }
        Check 'R1.2 every merged-manifest sha256 matches the staged file' {
            $withHash = @($merged.files | Where-Object { $_.PSObject.Properties['sha256'] })
            if ($withHash.Count -lt 5) { throw "only $($withHash.Count) hashed entries in the merged manifest" }
            foreach ($entry in $withHash) {
                $path = Join-Path $stage (([string]$entry.destination).Replace('/', '\'))
                if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { throw "not staged: $($entry.destination)" }
                if ((Get-Sha256 $path) -ne ([string]$entry.sha256).ToUpperInvariant()) { throw "hash differs: $($entry.destination)" }
            }
            Assert-VpStagedHashes -StageRoot $stage -Manifest $merged
            Assert-VpThirdPartyRuntime -StageRoot $stage -Manifest $merged
            Assert-VpFaceModelStaged -StageRoot $stage -Manifest $merged
        }
        Check 'R1.2 the staged set is exactly Bill''s set + the overlay destinations + VPV-RELEASE-OVERLAY.json' {
            $expected = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
            foreach ($entry in @((Get-BillManifest $copy).files) + @((Get-Overlay $copy).files)) {
                [void]$expected.Add(([string]$entry.destination).Replace('/', '\'))
            }
            foreach ($generated in @((Get-BillManifest $copy).generatedFiles)) { [void]$expected.Add(([string]$generated).Replace('/', '\')) }
            [void]$expected.Add('VPV-RELEASE-OVERLAY.json')
            $root = $stage.TrimEnd('\')
            $actual = @(Get-ChildItem -LiteralPath $stage -Recurse -File | ForEach-Object { $_.FullName.Substring($root.Length + 1) })
            $unexpected = @($actual | Where-Object { -not $expected.Contains($_) })
            $missing = @($expected | Where-Object { $actual -notcontains $_ })
            if ($unexpected.Count -or $missing.Count) {
                throw "Missing=[$($missing -join ', ')] Unexpected=[$($unexpected -join ', ')]"
            }
        }
        Check 'R1.5 no updater in the part-A payload (owner: no updater in FL35 deploys)' {
            $updaters = @(Get-ChildItem -LiteralPath $stage -Recurse -File -Filter 'VideoProcessorUpdate*')
            if ($updaters.Count) { throw "updater staged: $($updaters.FullName -join ', ')" }
        }

        # R1.3 staged onnxruntime.dll altered by one byte: the staged-layout checks name it.
        Check 'R1.3 a staged onnxruntime.dll altered by one byte fails the staged hashes and the runtime check, naming it' {
            $stagedOrt = Join-Path $stage 'onnxruntime.dll'
            if (-not (Test-Path -LiteralPath $stagedOrt -PathType Leaf)) { throw 'onnxruntime.dll was not staged' }
            Assert-VpStagedHashes -StageRoot $stage -Manifest $merged
            $bytes = [IO.File]::ReadAllBytes($stagedOrt)
            $bytes[$bytes.Length - 1] = $bytes[$bytes.Length - 1] -bxor 0xFF
            [IO.File]::WriteAllBytes($stagedOrt, $bytes)
            foreach ($probe in @({ Assert-VpStagedHashes -StageRoot $stage -Manifest $merged },
                    { Assert-VpThirdPartyRuntime -StageRoot $stage -Manifest $merged })) {
                $message = $null
                try { & $probe } catch { $message = $_.Exception.Message }
                if ($null -eq $message) { throw "not refused: $probe" }
                if ($message -notlike '*onnxruntime.dll*') { throw "refused without naming onnxruntime.dll: $message" }
            }
        }

        # R1.3 negatives through the wrapper; each mutation of the copy is restored before the next.
        $sigma = Join-Path $copy 'shaders\Temporal sigma-delta.glsl'
        $saved = [IO.File]::ReadAllBytes($sigma)
        Remove-Item -LiteralPath $sigma
        $run = Invoke-Wrapper $faceDir @()
        [IO.File]::WriteAllBytes($sigma, $saved)
        Check 'R1.3 an overlay shader missing on disk is refused, naming it' { Assert-Refused $run 'Temporal sigma-delta.glsl' }

        $ort = Join-Path $copy '3rdparty\onnxruntime_directml\x64\onnxruntime.dll'
        $saved = [IO.File]::ReadAllBytes($ort)
        $flipped = [byte[]]$saved.Clone()
        $flipped[$flipped.Length - 1] = $flipped[$flipped.Length - 1] -bxor 0xFF
        [IO.File]::WriteAllBytes($ort, $flipped)
        $run = Invoke-Wrapper $faceDir @()
        [IO.File]::WriteAllBytes($ort, $saved)
        Check 'R1.3 an onnxruntime.dll source altered by one byte is refused, naming it' { Assert-Refused $run 'onnxruntime.dll' }

        $run = Invoke-Wrapper $faceDir @('onnxruntime.dll', 'DirectML.dll', 'VPV-RELEASE-OVERLAY.json',
            'face_detection_yunet_2026may.onnx', 'shaders\Temporal sigma-delta.glsl')
        Check 'R1.3 an extra unlisted file in the stage is refused by the exact staged-set check, naming it' {
            if (-not $run.Injected) { throw "the extra file was never injected (the wrapper staged no overlay file); output: $($run.Output)" }
            Assert-Refused $run 'PTOOLS-UNLISTED-EXTRA.txt'
        }

        $inside = Join-Path $copy 'face-model-inside-repo'
        New-Item -ItemType Directory -Path $inside | Out-Null
        foreach ($name in $script:VpFaceModelFiles) {
            Copy-Item -LiteralPath (Join-Path $faceDir $name) -Destination (Join-Path $inside $name)
        }
        $run = Invoke-Wrapper $inside @()
        Remove-Item -LiteralPath $inside -Recurse -Force
        Check 'R1.3 a face model folder inside the repository is refused, naming it' {
            Assert-Refused $run 'face-model-inside-repo'
            if (Test-Path -LiteralPath (Join-Path $stage 'face_detection_yunet_2026may.onnx')) { throw 'the in-repo model was staged' }
        }

        $license = Join-Path $copy 'LICENSE.txt'
        $saved = [IO.File]::ReadAllBytes($license)
        Remove-Item -LiteralPath $license
        $run = Invoke-Wrapper $faceDir @()
        [IO.File]::WriteAllBytes($license, $saved)
        Check 'R1.3 a package_release.ps1 failure propagates (not swallowed) and stops the wrapper' {
            Assert-Refused $run 'LICENSE.txt'
            foreach ($name in @('VPV-RELEASE-OVERLAY.json', 'onnxruntime.dll', 'face_detection_yunet_2026may.onnx')) {
                if (Test-Path -LiteralPath (Join-Path $stage $name)) { throw "the wrapper went on after the failure: $name staged" }
            }
        }

        $overlayPath = Join-Path $copy 'packaging\vpv-release-overlay.json'
        $savedOverlay = [IO.File]::ReadAllBytes($overlayPath)
        $overlay = Get-Overlay $copy
        $escape = [pscustomobject]@{
            sourceRoot = 'repository'
            source = 'LICENSE.txt'
            destination = '..\x'
            owner = 'P-TOOLS red fixture'
            sourceVersion = 'fixture'
            consumer = 'fixture'
            loadMechanism = 'fixture'
            reason = 'path escape probe'
        }
        $overlay.files = @($overlay.files) + @($escape)
        [IO.File]::WriteAllText($overlayPath, ($overlay | ConvertTo-Json -Depth 12), [Text.UTF8Encoding]::new($false))
        $run = Invoke-Wrapper $faceDir @()
        [IO.File]::WriteAllBytes($overlayPath, $savedOverlay)
        Check 'R1.3 an overlay destination "..\x" is refused, naming it, and nothing lands outside the stage' {
            if ($run.ExitCode -eq 0) { throw "exit 0; output: $($run.Output)" }
            if (-not ($run.Output.Contains('..\x') -or $run.Output.Contains('../x'))) { throw "does not name ..\x: $($run.Output)" }
            if (Test-Path -LiteralPath (Join-Path (Split-Path -Parent $stage) 'x')) { throw 'x was written beside the stage' }
        }
    }
} finally {
    Remove-Item -LiteralPath $e2e -Recurse -Force -ErrorAction SilentlyContinue
}

Write-Host "vpv package release: $passed passed, $($failures.Count) failed"
if ($failures.Count -gt 0) { exit 1 }
exit 0
