# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
#
# VP-V installer builder (zero edits to Bill's tools/build_installer.ps1).
# Mirrors tools/build_installer.ps1 using tools/vpv_package_release.ps1 so that
# vprenderer-beta\libplacebo-388.dll is ALWAYS swapped to VP-V's built
# src\VP-V\third_party\libplacebo-vpv\bin\libplacebo-388.dll (with fail-closed
# SHA-256 verification against both VP-V's DLL and Bill's stock 3rdparty DLL),
# stages the VP-V overlay, reuses build_installer_support.ps1 and
# stage_app_local_runtime.ps1, and omits the auto-updater.
[CmdletBinding()]
param(
    [ValidatePattern('^\d+\.\d+\.\d+(?:-[A-Za-z0-9.-]+)?$')][string]$CoreVersion = '',
    [string]$VcRedistPath = $env:VP_VC_REDIST_X64,
    [string]$IsccPath = '',
    [string]$MSBuildPath = '',
    [string[]]$RuntimeDirectories = @(),
    [switch]$SkipBuild,
    [switch]$PortableZip,
    [ValidateSet('full','config')][string]$Flavor = 'full',
    [ValidateSet('stable','beta')][string]$UpdateChannel = 'beta',
    [ValidateRange(0,9007199254740991)][long]$ReleaseSequence = 0,
    [string]$BuildRoot = '',
    [string]$StageRoot = '',
    [string]$FaceModelRoot = $env:VP_FACE_MODEL_DIR,
    [switch]$DryRun
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$root = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$artifactRoot = [IO.Path]::GetFullPath((Join-Path $root 'artifacts'))
if (-not $BuildRoot) { $BuildRoot = Join-Path $root 'x64\Release' }
if (-not $StageRoot) { $StageRoot = Join-Path $artifactRoot 'release\VideoProcessor' }
$BuildRoot = [IO.Path]::GetFullPath($BuildRoot)
$StageRoot = [IO.Path]::GetFullPath($StageRoot)
if (-not $StageRoot.StartsWith($artifactRoot.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase)) {
    throw "StageRoot must remain under the repository artifact directory: $artifactRoot"
}

if (-not $CoreVersion) {
    if ($DryRun) {
        $CoreVersion = '0.0.0-dryrun'
    } else {
        throw 'Pass -CoreVersion (e.g. 0.10.2) when not running with -DryRun.'
    }
}
if (-not $DryRun) {
    if (-not $VcRedistPath) {
        throw 'Pass -VcRedistPath with the official vc_redist.x64.exe (or set VP_VC_REDIST_X64).'
    }
    if (-not $IsccPath) {
        throw 'Pass -IsccPath pointing to Inno Setup 6.7.3 ISCC.exe.'
    }
}

. (Join-Path $PSScriptRoot 'installer_build_identity.ps1')

Push-Location $root
try {
    $identity = Get-VpSourceIdentity $root
    $commit = $identity.commit
    $buildLabel = $identity.label
    $installerBaseName = Get-VpInstallerBaseName $CoreVersion $identity
    if ($Flavor -eq 'config') { $installerBaseName = $installerBaseName.Replace('VideoProcessorSetup-', 'VideoProcessorConfigSetup-') }
    $numbers = ($CoreVersion -split '-', 2)[0].Split('.')
    if (@($numbers | Where-Object { [int]$_ -gt 65535 }).Count) { throw 'Version components must fit Windows version metadata (0-65535).' }
    $fileVersion = (($numbers | ForEach-Object { [int]$_ }) -join '.') + '.0'

    # Fail-closed check of VP-V packaging inputs and libplacebo-388.dll swap provenance.
    $vpvPackageScript = Join-Path $PSScriptRoot 'vpv_package_release.ps1'
    $supportScript = Join-Path $PSScriptRoot 'build_installer_support.ps1'
    $runtimeScript = Join-Path $PSScriptRoot 'stage_app_local_runtime.ps1'
    $issTemplate = Join-Path $root 'packaging\installer\VideoProcessor.iss'
    $manifestPath = Join-Path $root 'packaging\release-manifest.json'
    $overlayPath = Join-Path $root 'packaging\vpv-release-overlay.json'
    $recoveryDoc = Join-Path $root 'docs\VP-0192_INSTALLER.md'
    $protocolPath = Join-Path $root 'src\VideoProcessor-ConfigCore\ConfigurationRpcProtocol.h'
    $edidSource = Join-Path $root 'docs\edid\vertex2-lg-dv30-hdr10bit.bin'
    $vpvLibplaceboSource = Join-Path $root 'src\VP-V\third_party\libplacebo-vpv\bin\libplacebo-388.dll'
    $vpvLibplaceboReadme = Join-Path $root 'src\VP-V\third_party\libplacebo-vpv\README.txt'
    $billLibplaceboSource = Join-Path $root '3rdparty\libplacebo-beta\bin\libplacebo-388.dll'

    foreach ($required in @($vpvPackageScript, $supportScript, $runtimeScript, $issTemplate, $manifestPath, $overlayPath, $recoveryDoc, $protocolPath, $edidSource, $vpvLibplaceboSource, $vpvLibplaceboReadme)) {
        if (-not (Test-Path -LiteralPath $required -PathType Leaf)) {
            throw "Required installer input is missing: $required"
        }
    }

    $manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
    if ($manifest.schemaVersion -ne 1 -or -not $manifest.files) {
        throw 'Unsupported or empty packaging/release-manifest.json.'
    }
    $manifestDestinations = @($manifest.files | ForEach-Object { [string]$_.destination })
    if ('config/VideoProcessorConfig.exe' -notin $manifestDestinations) {
        throw 'packaging/release-manifest.json is missing expected config/VideoProcessorConfig.exe entry.'
    }
    if ('vprenderer-beta/libplacebo-388.dll' -notin $manifestDestinations) {
        throw 'packaging/release-manifest.json is missing expected vprenderer-beta/libplacebo-388.dll entry.'
    }

    $expectedVpvHash = (Get-FileHash -LiteralPath $vpvLibplaceboSource -Algorithm SHA256).Hash
    $billLibplaceboHash = ''
    if (Test-Path -LiteralPath $billLibplaceboSource -PathType Leaf) {
        $billLibplaceboHash = (Get-FileHash -LiteralPath $billLibplaceboSource -Algorithm SHA256).Hash
        if ($expectedVpvHash -eq $billLibplaceboHash) {
            throw "Fail-closed abort: VP-V libplacebo-388.dll SHA-256 ($expectedVpvHash) matches Bill's stock 3rdparty\libplacebo-beta DLL."
        }
    }

    $protocol = Get-Content -LiteralPath $protocolPath -Raw
    if ($protocol -notmatch 'constexpr\s+\w+\s+Version\s*=\s*(\d+)') { throw 'RPC protocol version not found.' }
    $rpcVersion = [int]$Matches[1]
    if ($protocol -notmatch 'constexpr\s+\w+\s+ConfigurationCompatibilityVersion\s*=\s*(\d+)') { throw 'Configuration compatibility version not found.' }
    $configurationVersion = [int]$Matches[1]

    if ($DryRun) {
        if ($VcRedistPath -and (Test-Path -LiteralPath $VcRedistPath -PathType Leaf)) {
            $packageDryRunArgs = @{
                BuildRoot = $BuildRoot
                StageRoot = $StageRoot
                VcRedistPath = $VcRedistPath
                DryRun = $true
            }
            if ($FaceModelRoot) { $packageDryRunArgs['FaceModelRoot'] = $FaceModelRoot }
            & $vpvPackageScript @packageDryRunArgs
        } else {
            Write-Host "DRY RUN: VcRedistPath not provided; verified installer inputs, release-manifest.json (schema $($manifest.schemaVersion), $($manifest.files.Count) entries), and protocol versions (rpc=$rpcVersion, config=$configurationVersion)."
        }
        Write-Host "DRY RUN: StageRoot=$StageRoot BuildRoot=$BuildRoot Flavor=$Flavor CoreVersion=$CoreVersion"
        Write-Host "DRY RUN: VP-V libplacebo-388.dll SHA-256=$expectedVpvHash (Bill stock SHA-256=$(if ($billLibplaceboHash) { $billLibplaceboHash } else { 'absent' }))"
        Write-Host 'DRY RUN: Would run build_installer_support.ps1, vpv_package_release.ps1, stage_app_local_runtime.ps1, ISCC (no updater staged).'
        Write-Host 'DRY RUN complete: no files were written.'
        return
    }

    $IsccPath = (Resolve-Path -LiteralPath $IsccPath).Path
    $null = New-Item -ItemType Directory -Path $artifactRoot -Force
    $receiptPath = Join-Path $artifactRoot 'installer-build.json'
    if (-not $SkipBuild) {
        if (-not $MSBuildPath) {
            $vswhere = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft Visual Studio\Installer\vswhere.exe'
            $MSBuildPath = & $vswhere -latest -products '*' -requires Microsoft.Component.MSBuild -find 'MSBuild\**\Bin\MSBuild.exe' | Select-Object -First 1
        }
        if (-not $MSBuildPath) { throw 'Install Visual Studio C++ build tools and Qt as documented.' }
        & $MSBuildPath VideoProcessor.sln /t:Rebuild /m /p:Configuration=Release /p:Platform=x64 /nologo /v:minimal /fl "/flp:logfile=$artifactRoot\installer-build.log;verbosity=normal"
        if ($LASTEXITCODE -ne 0) { throw 'x64 Release solution rebuild failed. No installer was generated.' }
        $binaries = @(foreach ($relative in @('VideoProcessor-GUI.exe','VideoProcessorConfig.exe','VideoProcessorConfigDiscovery.dll','vprenderer/VideoProcessorVPRenderer.dll','vprenderer-beta/VideoProcessorVPRendererBeta.dll')) {
            $file = Join-Path $BuildRoot $relative
            [ordered]@{ path=$relative; sha256=(Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash }
        })
        [ordered]@{ commit=$commit; sourceFingerprint=$identity.fingerprint; dirty=$identity.dirty; configuration='Release'; architecture='x64'; binaries=$binaries } |
            ConvertTo-Json -Depth 6 | Set-Content -LiteralPath $receiptPath -Encoding UTF8
    }
    $receipt = Get-Content -LiteralPath $receiptPath -Raw | ConvertFrom-Json
    if (-not $receipt.PSObject.Properties['sourceFingerprint'] -or $receipt.sourceFingerprint -ne $identity.fingerprint -or
        $receipt.dirty -ne $identity.dirty -or $receipt.commit -ne $commit -or $receipt.configuration -ne 'Release' -or $receipt.architecture -ne 'x64' -or $receipt.binaries.Count -ne 5) {
        throw 'No successful x64 Release solution build for these exact sources. Rerun without -SkipBuild.'
    }
    foreach ($binary in $receipt.binaries) {
        if ((Get-FileHash -LiteralPath (Join-Path $BuildRoot $binary.path) -Algorithm SHA256).Hash -ne $binary.sha256) {
            throw "Build output changed since successful rebuild: $($binary.path)"
        }
    }
    $afterBuild = Get-VpSourceIdentity $root
    if ($afterBuild.build -ne $identity.build -or $afterBuild.fingerprint -ne $identity.fingerprint) {
        throw 'Sources changed during the build.'
    }

    $supportBuild = Join-Path $artifactRoot 'installer-support\VideoProcessorInstallSupport.exe'
    & $supportScript -OutputPath $supportBuild
    if ($LASTEXITCODE -ne 0) { throw 'x64 Release installer support helper build failed.' }
    $installerSupport = [ordered]@{
        path='setup/install-support.exe'; architecture='x64'; configuration='Release'
        targetFramework='.NET Framework 4.0'; sha256=(Get-FileHash -LiteralPath $supportBuild -Algorithm SHA256).Hash
    }
    $receipt | Add-Member -NotePropertyName installerSupport -NotePropertyValue $installerSupport -Force
    $receipt | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $receiptPath -Encoding UTF8

    # S6: stage via tools/vpv_package_release.ps1 so vprenderer-beta\libplacebo-388.dll
    # is swapped to VP-V's built DLL and the VP-V overlay is staged + verified.
    $packageArgs = @{
        BuildRoot = $BuildRoot
        StageRoot = $StageRoot
        VcRedistPath = $VcRedistPath
    }
    if ($FaceModelRoot) { $packageArgs['FaceModelRoot'] = $FaceModelRoot }
    & $vpvPackageScript @packageArgs

    $payload = $StageRoot
    # Fail-closed verification: staged vprenderer-beta\libplacebo-388.dll MUST equal VP-V's DLL
    # and MUST NOT equal Bill's stock 3rdparty\libplacebo-beta\bin\libplacebo-388.dll.
    $stagedLibplacebo = Join-Path $payload 'vprenderer-beta\libplacebo-388.dll'
    if (-not (Test-Path -LiteralPath $stagedLibplacebo -PathType Leaf)) {
        throw "Staged payload is missing vprenderer-beta\libplacebo-388.dll: $stagedLibplacebo"
    }
    $stagedVpvHash = (Get-FileHash -LiteralPath $stagedLibplacebo -Algorithm SHA256).Hash
    if ($stagedVpvHash -ne $expectedVpvHash) {
        throw "Fail-closed abort: staged libplacebo-388.dll SHA-256 ($stagedVpvHash) != VP-V source ($expectedVpvHash)."
    }
    if ($billLibplaceboHash -and ($stagedVpvHash -eq $billLibplaceboHash)) {
        throw "Fail-closed abort: staged libplacebo-388.dll matches Bill's stock DLL ($billLibplaceboHash)."
    }
    $stagedConfigExe = Join-Path $payload 'config\VideoProcessorConfig.exe'
    if (-not (Test-Path -LiteralPath $stagedConfigExe -PathType Leaf)) {
        throw "Staged payload is missing config\VideoProcessorConfig.exe: $stagedConfigExe"
    }

    $localRuntime = & $runtimeScript -PayloadRoot $payload -RuntimeDirectories $RuntimeDirectories
    # VP-V policy: no auto-updater (VideoProcessorUpdate.exe) is built or staged.
    $null = New-Item -ItemType Directory -Path (Join-Path $payload 'setup') -Force
    Copy-Item -LiteralPath $supportBuild -Destination (Join-Path $payload 'setup\install-support.exe') -Force
    if ((Get-FileHash -LiteralPath (Join-Path $payload 'setup\install-support.exe') -Algorithm SHA256).Hash -ne $installerSupport.sha256) { throw 'Staged installer helper hash does not match build evidence.' }
    Copy-Item -LiteralPath $recoveryDoc -Destination (Join-Path $payload 'setup\RECOVERY.md') -Force
    # Distributable default; Inno seeds it only when absent.
    Copy-Item -LiteralPath (Join-Path $payload 'VideoProcessor.cfg.example') -Destination (Join-Path $payload 'VideoProcessor.cfg') -Force

    $setupOnly = @(
        'START-HERE.txt', 'SETUP-RUNTIME.cmd', 'RELEASE-MANIFEST.json', 'RELEASE-LAYOUT.md',
        'VideoProcessor.cfg.example', 'docs/REQ-006-sdr-transfer-implementation.md',
        'docs/VP-0174-config-ui.md'
    )
    $cleanupFiles = @()
    $cleanupFiles += [ordered]@{ path='setup/install-support.ps1'; sha256='AD78B0967E2F180FEC1833869B86D811C4D3E5608B1BF1351CE730045C043A64' }
    $files = @(Get-ChildItem -LiteralPath $payload -Recurse -File | Sort-Object FullName | ForEach-Object {
        $relative = $_.FullName.Substring($payload.Length + 1)
        $portablePath = $relative.Replace('\','/')
        if ($portablePath -in $setupOnly -or $portablePath -match '^(prerequisites|setup)/') {
            $cleanupFiles += [ordered]@{ path=$portablePath; sha256=(Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash }
            return
        }
        if ($Flavor -eq 'config' -and $portablePath -notmatch '^(config/|licenses/|LICENSE\.txt$|CONFIGURATION\.html$)') { return }
        $policy = if ($relative -match '^shaders\\|^VideoProcessor\.cfg$') { 'seed' } else { 'managed' }
        [ordered]@{ path=$relative.Replace('\','/'); policy=$policy; sha256=(Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash }
    })
    if ($Flavor -eq 'config') { $localRuntime.files = @($localRuntime.files | Where-Object { $_.path -like 'config/*' }) }

    [ordered]@{
        schemaVersion=1; variant='vp-v'; vpvLibplaceboSha256=$stagedVpvHash; applicationId=$(if ($Flavor -eq 'full') { 'VideoProcessor-42D852F1-70E9-43ED-8739-D61752106D59' } else { 'VideoProcessorConfig-BA15DBE8-210F-42AA-AE86-B4628395E77F' }); flavor=$Flavor; updateSequence=$ReleaseSequence; updateChannel=$UpdateChannel; rpcVersion=$rpcVersion; configurationVersion=$configurationVersion
        coreVersion=$CoreVersion; build=$identity.build; sourceCommit=$commit; sourceFingerprint=$identity.fingerprint; dirty=$identity.dirty; uninstallEntryPoint=$(if ($Flavor -eq 'full') { 'Uninstall VideoProcessor.lnk' } else { 'Uninstall VideoProcessor Config.lnk' }); runtimeMode='app-local'; appLocalRuntime=$localRuntime; installerSupport=$installerSupport; compiler='Inno Setup 6.7.3'; files=$files; cleanupFiles=$cleanupFiles
    } | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath (Join-Path $payload 'INSTALL-MANIFEST.json') -Encoding UTF8

    $include = Join-Path $artifactRoot ('installer-payload-' + $Flavor + '.iss')
    $lines = @(foreach ($entry in $files) {
        $relative = $entry.path.Replace('/','\')
        $directory = Split-Path -Parent $relative
        $dest = if ($directory) { "{app}\$directory" } else { '{app}' }
        $flags = if ($entry.policy -eq 'seed') { 'onlyifdoesntexist uninsneveruninstall' } else { 'ignoreversion' }
        'Source: "' + (Join-Path $payload $relative) + '"; DestDir: "' + $dest + '"; Flags: ' + $flags
    })
    $lines | Set-Content -LiteralPath $include -Encoding UTF8

    $output = Join-Path $artifactRoot 'installers'
    $flavorArguments = @(); if ($Flavor -eq 'config') { $flavorArguments += '/DConfigOnly' }
    & $IsccPath @flavorArguments "/DPayloadRoot=$payload" "/DPayloadInclude=$include" "/DOutputRoot=$output" "/DCoreVersion=$CoreVersion" "/DBuildCommit=$buildLabel" "/DInstallerBaseName=$installerBaseName" "/DFileVersion=$fileVersion" "/DSetupIcon=$root\images\VideoProcessor.ico" $issTemplate
    if ($LASTEXITCODE -ne 0) { throw 'Inno Setup compilation failed.' }

    $installer = Join-Path $output "$installerBaseName.exe"
    "$((Get-FileHash -LiteralPath $installer -Algorithm SHA256).Hash)  $([IO.Path]::GetFileName($installer))" |
        Set-Content -LiteralPath ($installer + '.sha256') -Encoding ASCII
    $manifestCopy = $installer + '.manifest.json'
    Copy-Item -LiteralPath (Join-Path $payload 'INSTALL-MANIFEST.json') -Destination $manifestCopy -Force
    $distributionFiles = @($installer, ($installer + '.sha256'), $manifestCopy)

    if ($PortableZip) {
        & (Join-Path $PSScriptRoot 'test_portable_config_contract.ps1')
        $portable = [IO.Path]::GetFullPath((Join-Path $artifactRoot ('portable\' + $(if ($Flavor -eq 'full') { 'VideoProcessor' } else { 'VideoProcessorConfig' }))))
        if (-not $portable.StartsWith($artifactRoot + '\', [StringComparison]::OrdinalIgnoreCase)) { throw 'Unsafe portable stage.' }
        if (Test-Path -LiteralPath $portable) { Remove-Item -LiteralPath $portable -Recurse -Force }
        $portableManifest = Get-Content -LiteralPath (Join-Path $payload 'INSTALL-MANIFEST.json') -Raw | ConvertFrom-Json
        foreach ($entry in $portableManifest.files) {
            $source = Join-Path $payload $entry.path
            if ($entry.path -eq 'VideoProcessor.cfg') { $entry.path = 'VideoProcessor.cfg.example' }
            $destination = Join-Path $portable $entry.path
            $null = New-Item -ItemType Directory -Path (Split-Path -Parent $destination) -Force
            Copy-Item -LiteralPath $source -Destination $destination
        }
        if ($Flavor -eq 'config') {
            $sample = Join-Path $root 'VideoProcessor.cfg'
            Copy-Item -LiteralPath $sample -Destination (Join-Path $portable 'VideoProcessor.cfg.example')
            $portableManifest.files += [pscustomobject]@{path='VideoProcessor.cfg.example';policy='seed';sha256=(Get-FileHash -LiteralPath $sample -Algorithm SHA256).Hash}
        }
        $portableManifest.cleanupFiles = @($portableManifest.cleanupFiles | Where-Object { $_.path -notin $portableManifest.files.path })
        $portableManifest | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath (Join-Path $portable 'INSTALL-MANIFEST.json') -Encoding UTF8
        $portableName = if ($Flavor -eq 'full') { 'VideoProcessor' } else { 'VideoProcessorConfig' }
        $zip = Join-Path $output "$portableName-$CoreVersion-$buildLabel-x64-Portable.zip"
        Compress-Archive -Path (Join-Path $portable '*') -DestinationPath $zip -Force
        try {
            & (Join-Path $PSScriptRoot 'test_portable_config.ps1') -ZipPath $zip
        } catch {
            Move-Item -LiteralPath $zip -Destination ($zip + '.invalid-' + [guid]::NewGuid().ToString('N'))
            throw
        }
        "$((Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash)  $([IO.Path]::GetFileName($zip))" |
            Set-Content -LiteralPath ($zip + '.sha256') -Encoding ASCII
        $distributionFiles += @($zip, ($zip + '.sha256'))
    }

    $edid = Join-Path $output 'vertex2-lg-dv30-hdr10bit.bin'
    Copy-Item -LiteralPath $edidSource -Destination $edid -Force
    "$((Get-FileHash -LiteralPath $edid -Algorithm SHA256).Hash)  $([IO.Path]::GetFileName($edid))" |
        Set-Content -LiteralPath ($edid + '.sha256') -Encoding ASCII
    $distributionFiles += @($edid, ($edid + '.sha256'))

    $after = Get-VpSourceIdentity $root
    if ($after.build -ne $identity.build -or $after.fingerprint -ne $identity.fingerprint) {
        foreach ($file in $distributionFiles) {
            Move-Item -LiteralPath $file -Destination ($file + '.invalid-' + [guid]::NewGuid().ToString('N'))
        }
        throw 'Sources changed during packaging; the installer is invalid and must not be distributed.'
    }
    Write-Host "VP-V Installer: $installer"
    Write-Host "VP-V libplacebo-388.dll SHA-256: $stagedVpvHash"
    Write-Host "Source: $($identity.build)"
    Write-Host 'No updater was built or staged.'
} finally { Pop-Location }
