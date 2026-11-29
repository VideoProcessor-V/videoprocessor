function Get-VpPeLinkerVersion {
    param([Parameter(Mandatory = $true)][string]$FilePath)
    $stream = [IO.File]::OpenRead($FilePath)
    $reader = [IO.BinaryReader]::new($stream)
    try {
        if ($reader.ReadUInt16() -ne 0x5a4d) { throw "Not a PE file: $FilePath" }
        $stream.Position = 0x3c
        $offset = $reader.ReadInt32()
        if ($offset -lt 0 -or $offset + 28 -gt $stream.Length) { throw "Invalid PE header: $FilePath" }
        $stream.Position = $offset
        if ($reader.ReadUInt32() -ne 0x4550) { throw "Invalid PE signature: $FilePath" }
        if ($reader.ReadUInt16() -ne 0x8664) { throw "Release binary is not x64: $FilePath" }
        $stream.Position = $offset + 26
        return [version]::new($reader.ReadByte(), $reader.ReadByte(), 0, 0)
    } finally { $reader.Dispose() }
}

# Hunt 2 (2026-10-17, MEDIUM-2): EXE/DLL build identity. Every binary that links
# VideoProcessor-Lib embeds "VP-BUILD-ID:" plus 32 lower-case hex digits
# (src/VideoProcessor-Lib/VpBuildIdentity.cpp). Returns that ID, or $null when the
# binary has none; two different IDs in one binary are an error.
function Get-VpBinaryBuildId {
    param([Parameter(Mandatory = $true)][string]$FilePath)
    $bytes = [IO.File]::ReadAllBytes($FilePath)
    # Latin-1 maps every byte to one char, so offsets and ASCII text survive.
    $text = [Text.Encoding]::GetEncoding(28591).GetString($bytes)
    $ids = @([regex]::Matches($text, 'VP-BUILD-ID:([0-9a-f]{32})(?![0-9a-f])') |
        ForEach-Object { $_.Groups[1].Value } | Sort-Object -Unique)
    if ($ids.Count -gt 1) { throw "Binary carries more than one VP build ID ($($ids -join ', ')): $FilePath" }
    if ($ids.Count -eq 1) { return $ids[0] }
    return $null
}

# The paired binaries (VideoProcessor.exe and the renderer DLLs) must come from one
# build: each record must be current (schema 2, hash), name a build ID equal to the
# one embedded in the binary, and all IDs must be equal. A GUI-only build or a
# manual copy that leaves a stale DLL fails here. Returns the common ID.
function Assert-VpPairedBuildIdentity {
    param($CopyPlan, [string[]]$PairedArtifacts)
    if (@($PairedArtifacts).Count -lt 2) { throw 'The release manifest must name at least two paired build artifacts.' }
    $seen = [ordered]@{}
    foreach ($destination in $PairedArtifacts) {
        $entry = @($CopyPlan | Where-Object { $_.RelativeDestination -eq $destination.Replace('/', '\') })
        if ($entry.Count -ne 1) { throw "Missing/duplicate paired build artifact: $destination" }
        $recordPath = $entry[0].Source + '.runtime.json'
        if (-not (Test-Path -LiteralPath $recordPath -PathType Leaf)) {
            throw "Missing build runtime record: $recordPath. Rebuild x64 Release with Directory.Build.targets before packaging."
        }
        $record = Get-Content -LiteralPath $recordPath -Raw | ConvertFrom-Json
        if ($record.schemaVersion -ne 2 -or -not $record.PSObject.Properties['buildId'] -or
            $record.sha256 -ne (Get-FileHash -LiteralPath $entry[0].Source -Algorithm SHA256).Hash) {
            throw "Stale or invalid runtime build record (build ID): $recordPath. Rebuild the x64 Release solution."
        }
        $embedded = Get-VpBinaryBuildId -FilePath $entry[0].Source
        if (-not $embedded) { throw "Paired build artifact has no VP build ID: $destination" }
        if ($record.buildId -ne $embedded) {
            throw "Runtime build record names build ID $($record.buildId) but $destination carries $embedded."
        }
        $seen[$destination] = $embedded
    }
    $distinct = @($seen.Values | Sort-Object -Unique)
    if ($distinct.Count -ne 1) {
        $detail = ($seen.Keys | ForEach-Object { "$_=$($seen[$_])" }) -join ', '
        throw "EXE/DLL build ID mismatch: $detail. VideoProcessor.exe and the renderer DLLs must come from one x64 Release solution build; rebuild the solution (not one project) and package again."
    }
    return $distinct[0]
}

function Get-VpPackageRuntimeRequirement {
    param($CopyPlan, $Policy, [string]$InstallerPath)
    $minimum = [version]$Policy.minimumVersion
    $buildRecords = @()
    foreach ($destination in $Policy.buildArtifacts) {
        $entry = @($CopyPlan | Where-Object { $_.RelativeDestination -eq $destination.Replace('/', '\') })
        if ($entry.Count -ne 1) { throw "Missing/duplicate runtime build artifact: $destination" }
        $recordPath = $entry[0].Source + '.runtime.json'
        if (-not (Test-Path -LiteralPath $recordPath -PathType Leaf)) {
            throw "Missing build runtime record: $recordPath. Rebuild x64 Release with Directory.Build.targets before packaging."
        }
        $record = Get-Content -LiteralPath $recordPath -Raw | ConvertFrom-Json
        if ($record.schemaVersion -ne 2 -or $record.configuration -ne 'Release' -or
            $record.architecture -ne 'x64' -or
            $record.sha256 -ne (Get-FileHash -LiteralPath $entry[0].Source -Algorithm SHA256).Hash) {
            throw "Stale or invalid runtime build record: $recordPath"
        }
        $toolset = [version]$record.toolsetVersion
        if ($toolset -gt $minimum) { $minimum = $toolset }
        $buildRecords += [ordered]@{ file = $destination; toolsetVersion = $toolset.ToString(); sha256 = $record.sha256; buildId = $record.buildId }
    }
    # Include shipped third-party DLLs (especially Qt), not just VP's host toolset.
    # The policy floor records the tested full runtime version for binary dependencies;
    # PE headers additionally prevent silently accepting a newer linker family.
    foreach ($entry in $CopyPlan) {
        if ($entry.RelativeDestination -eq 'prerequisites\vc_redist.x64.exe' -or
            [IO.Path]::GetExtension($entry.Source) -notin @('.exe', '.dll')) { continue }
        $linker = Get-VpPeLinkerVersion $entry.Source
        if ($linker.Major -ge 14 -and $linker -gt $minimum) { $minimum = $linker }
    }
    $installerVersion = Assert-VpRedistributable -FilePath $InstallerPath -MinimumVersion $minimum
    return [ordered]@{
        schemaVersion = 1
        architecture = 'x64'
        minimumVersion = $minimum.ToString()
        installerVersion = $installerVersion.ToString()
        installerSha256 = (Get-FileHash -LiteralPath $InstallerPath -Algorithm SHA256).Hash
        runtimeFiles = $Policy.runtimeFiles
        buildArtifacts = $buildRecords
    }
}

# W6 fix B13 (2026-11-29): app-local third-party runtime (ONNX Runtime + DirectML) for the
# subtitle and face detectors, which load onnxruntime.dll beside VideoProcessor.exe
# (GpuSubtitleDetector.cpp ModuleDirectory + LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR). The policy is
# packaging/release-manifest.json "thirdPartyRuntime"; each library is verified in the staged
# layout for presence, the manifest sha256, x64, its version floor, a valid Microsoft
# Authenticode signature and dependency closure over its import and delay-import tables.

# Import and delay-import DLL names of an x64 PE image, lower case. Inspects the file only.
function Get-VpPeImports {
    param([Parameter(Mandatory = $true)][string]$FilePath)
    $bytes = [IO.File]::ReadAllBytes($FilePath)
    if ([BitConverter]::ToUInt16($bytes, 0) -ne 0x5a4d) { throw "Not a PE file: $FilePath" }
    $pe = [BitConverter]::ToInt32($bytes, 0x3c)
    if ([BitConverter]::ToUInt32($bytes, $pe) -ne 0x4550) { throw "Invalid PE signature: $FilePath" }
    if ([BitConverter]::ToUInt16($bytes, $pe + 4) -ne 0x8664) { throw "Release binary is not x64: $FilePath" }
    $sectionCount = [BitConverter]::ToUInt16($bytes, $pe + 6)
    $optionalSize = [BitConverter]::ToUInt16($bytes, $pe + 20)
    $optional = $pe + 24
    if ([BitConverter]::ToUInt16($bytes, $optional) -ne 0x20b) { throw "Not a PE32+ image: $FilePath" }
    $sections = @(for ($i = 0; $i -lt $sectionCount; $i++) {
        $at = $optional + $optionalSize + 40 * $i
        [pscustomobject]@{
            Va = [BitConverter]::ToUInt32($bytes, $at + 12)
            Size = [Math]::Max([BitConverter]::ToUInt32($bytes, $at + 8), [BitConverter]::ToUInt32($bytes, $at + 16))
            Raw = [BitConverter]::ToUInt32($bytes, $at + 20)
        }
    })
    $toOffset = {
        param([uint32]$Rva)
        foreach ($section in $sections) {
            if ($Rva -ge $section.Va -and $Rva -lt $section.Va + $section.Size) { return [int]($Rva - $section.Va + $section.Raw) }
        }
        throw "RVA 0x$('{0:x}' -f $Rva) is outside every section: $FilePath"
    }
    $readName = {
        param([int]$Offset)
        $end = [Array]::IndexOf($bytes, [byte]0, $Offset)
        [Text.Encoding]::ASCII.GetString($bytes, $Offset, $end - $Offset).ToLowerInvariant()
    }
    $names = @()
    # Data directory 1 = imports (20-byte descriptors, name RVA at +12);
    # 13 = delay imports (32-byte descriptors, name RVA at +4).
    foreach ($directory in @(@{ Index = 1; Stride = 20; Name = 12 }, @{ Index = 13; Stride = 32; Name = 4 })) {
        $rva = [BitConverter]::ToUInt32($bytes, $optional + 112 + 8 * $directory.Index)
        if ($rva -eq 0) { continue }
        $at = & $toOffset $rva
        while ($true) {
            $nameRva = [BitConverter]::ToUInt32($bytes, $at + $directory.Name)
            if ($nameRva -eq 0) { break }
            $names += & $readName (& $toOffset $nameRva)
            $at += $directory.Stride
        }
    }
    return @($names | Sort-Object -Unique)
}

# Every manifest file entry that records a sha256 must be staged at exactly that hash.
function Assert-VpStagedHashes {
    param([Parameter(Mandatory = $true)][string]$StageRoot, [Parameter(Mandatory = $true)]$Manifest)
    foreach ($entry in @($Manifest.files)) {
        if (-not $entry.PSObject.Properties['sha256']) { continue }
        $relative = ([string]$entry.destination).Replace('/', '\')
        $path = Join-Path $StageRoot $relative
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { throw "Release file missing from the staged layout: $relative" }
        $hash = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash
        if ($hash -ne ([string]$entry.sha256).ToUpperInvariant()) {
            throw "Staged hash mismatch for ${relative}: $hash, manifest records $($entry.sha256)"
        }
    }
}

# Files the subtitle detector (and the face.mask producer) need beside VideoProcessor.exe:
# ONNX Runtime, DirectML, their licences and notices, and the subtitle model with its licence.
# The YuNet face model is checked by face_model_packaging.ps1 (packaged from VP_FACE_MODEL_DIR).
$script:VpDetectorRuntimeFiles = @('onnxruntime.dll', 'DirectML.dll', 'LICENSE-onnxruntime.txt',
    'ThirdPartyNotices-onnxruntime.txt', 'LICENSE-DirectML.txt', 'ThirdPartyNotices-DirectML.txt',
    'subtitle_text_detection.onnx', 'LICENSE-PP-OCRv3.txt')

function Assert-VpThirdPartyRuntime {
    param([Parameter(Mandatory = $true)][string]$StageRoot, [Parameter(Mandatory = $true)]$Manifest)
    foreach ($name in $script:VpDetectorRuntimeFiles) {
        $file = Join-Path $StageRoot $name
        if (-not (Test-Path -LiteralPath $file -PathType Leaf) -or (Get-Item -LiteralPath $file).Length -le 0) {
            throw "Detector runtime file missing or empty beside the exe: $name"
        }
    }
    if (-not $Manifest.PSObject.Properties['thirdPartyRuntime'] -or -not @($Manifest.thirdPartyRuntime.files).Count) {
        throw 'The release manifest must declare thirdPartyRuntime.files (onnxruntime.dll, DirectML.dll).'
    }
    $policy = $Manifest.thirdPartyRuntime
    $declared = @($policy.files | ForEach-Object { ([string]$_.path).ToLowerInvariant() })
    $vcRuntime = '^(msvcp140.*|vcruntime140.*|concrt140|vccorlib140|mfc140u|vcomp140)\.dll$'
    foreach ($library in @($policy.files)) {
        $relative = ([string]$library.path).Replace('/', '\')
        $path = Join-Path $StageRoot $relative
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { throw "App-local runtime missing from the staged layout: $relative" }
        $entry = @($Manifest.files | Where-Object { ([string]$_.destination).Replace('/', '\') -eq $relative })
        if ($entry.Count -ne 1 -or -not $entry[0].PSObject.Properties['sha256']) {
            throw "App-local runtime $relative needs exactly one manifest file entry with a sha256."
        }
        $hash = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash
        if ($hash -ne ([string]$entry[0].sha256).ToUpperInvariant()) {
            throw "App-local runtime hash mismatch for ${relative}: $hash, manifest records $($entry[0].sha256)"
        }
        $null = Get-VpPeLinkerVersion $path
        $version = Get-VpFileVersion $path
        if ($version -lt [version]$library.minimumVersion) {
            throw "App-local runtime $relative version $version is below its floor $($library.minimumVersion) ($($library.floorSource))"
        }
        $signature = Get-AuthenticodeSignature -LiteralPath $path
        if ($signature.Status -ne 'Valid' -or -not $signature.SignerCertificate -or
            $signature.SignerCertificate.Subject -notmatch '(^|, )O=Microsoft Corporation(,|$)') {
            throw "App-local runtime must have a valid Microsoft signature: $relative ($($signature.Status))"
        }
        $directory = Split-Path -Parent $path
        foreach ($dependency in @($library.dependsOn)) {
            if (-not $dependency) { continue }
            if ($declared -notcontains ([string]$dependency).ToLowerInvariant() -or
                -not (Test-Path -LiteralPath (Join-Path $directory $dependency) -PathType Leaf)) {
                throw "Dependency closure: $relative needs $dependency staged beside it"
            }
        }
        foreach ($import in Get-VpPeImports $path) {
            if (Test-Path -LiteralPath (Join-Path $directory $import) -PathType Leaf) {
                if ($declared -notcontains $import -and $import -notmatch $vcRuntime) {
                    throw "Dependency closure: $relative imports $import, which is staged but not in thirdPartyRuntime"
                }
                continue
            }
            if ($import -match $vcRuntime) { continue }
            if (@($policy.systemImports | Where-Object { $import -match $_ }).Count) { continue }
            throw "Dependency closure: $relative imports $import, which is neither staged beside it nor a declared system import"
        }
    }
}
