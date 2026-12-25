[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$BuildDirectory,
    [Parameter(Mandatory)][string]$Version,
    [Parameter(Mandatory)][string]$KeyId,
    [Parameter(Mandatory)][string]$PrivateKeyPath,
    [string]$Platform = 'windows-x64',
    [string]$PublishedAt = '',
    [string]$OutputDirectory = ''
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

function Get-Asset([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path)) { throw "missing release asset: $(Split-Path -Leaf $Path)" }
    $item = Get-Item -LiteralPath $Path
    [ordered]@{
        size   = [long]$item.Length
        sha256 = (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
    }
}

function Get-Value($Object, [string]$Lower, [string]$Upper) {
    if ($null -ne $Object.PSObject.Properties[$Lower]) { return $Object.PSObject.Properties[$Lower].Value }
    if ($null -ne $Object.PSObject.Properties[$Upper]) { return $Object.PSObject.Properties[$Upper].Value }
    throw "file inventory entry lacks $Lower/$Upper"
}

function Get-Inventory([string]$ManifestPath) {
    if (-not (Test-Path -LiteralPath $ManifestPath)) { throw "missing package manifest: $(Split-Path -Leaf $ManifestPath)" }
    $manifest = Get-Content -LiteralPath $ManifestPath -Raw | ConvertFrom-Json
    $entries = @($manifest.InstallFiles)
    if ($entries.Count -eq 0) { throw "empty file inventory in $(Split-Path -Leaf $ManifestPath)" }
    $list = foreach ($entry in $entries) {
        [ordered]@{
            path   = [string](Get-Value $entry 'path' 'Path')
            size   = [long](Get-Value $entry 'size' 'Bytes')
            sha256 = ([string](Get-Value $entry 'sha256' 'Sha256')).ToLowerInvariant()
        }
    }
    ,@($list)
}

if ([string]::IsNullOrWhiteSpace($OutputDirectory)) { $OutputDirectory = $BuildDirectory }
if ([string]::IsNullOrWhiteSpace($PublishedAt)) {
    $PublishedAt = [DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ')
}

$base = "snow-shot-mini-$Version-$Platform"
$installerPath = Join-Path $BuildDirectory "$base-online.exe"
$updatePath = Join-Path $BuildDirectory "$base-online-update.zip"
$portablePath = Join-Path $BuildDirectory "$base-portable.zip"
$updateManifest = Join-Path $BuildDirectory "$base-online-update.manifest.json"
$portableManifest = Join-Path $BuildDirectory "$base-portable.manifest.json"

$installer = Get-Asset $installerPath
$update = Get-Asset $updatePath
$portable = Get-Asset $portablePath
$updateFiles = Get-Inventory $updateManifest
$portableFiles = Get-Inventory $portableManifest

foreach ($manifest in @($updateManifest, $portableManifest)) {
    $audit = Get-Content -LiteralPath $manifest -Raw | ConvertFrom-Json
    # The online manifest drops Archive and declares the NSIS installer instead.
    $declared = if ($null -ne $audit.PSObject.Properties['Archive']) { $audit.Archive }
    elseif ($null -ne $audit.PSObject.Properties['Installer']) { $audit.Installer }
    else { throw "package manifest declares no artifact: $(Split-Path -Leaf $manifest)" }
    $artifact = Join-Path $BuildDirectory ([string]$declared.Path)
    if (-not (Test-Path -LiteralPath $artifact)) { throw "manifest artifact is missing: $($declared.Path)" }
    $hash = (Get-FileHash -LiteralPath $artifact -Algorithm SHA256).Hash.ToLowerInvariant()
    if ([long]$declared.Bytes -ne [long](Get-Item -LiteralPath $artifact).Length -or
        ([string]$declared.Sha256).ToLowerInvariant() -ne $hash) {
        throw "declared artifact does not match the produced file: $($declared.Path)"
    }
}

foreach ($required in @('bin/snow_shot_mini.exe', 'bin/snow-shot-mini-updater.exe', 'snow-shot-mini-installation.json')) {
    if (-not (@($updateFiles | Where-Object { $_.path -eq $required }).Count)) {
        throw "update archive inventory lacks $required"
    }
}

$prefix = "setup/snow-shot-mini_$Platform-"
$payload = [ordered]@{
    schema      = 1
    product     = 'snow-shot-mini'
    platform    = $Platform
    version     = $Version
    publishedAt = $PublishedAt
    packages    = @(
        [ordered]@{ variant = 'online'; kind = 'installer'; path = "$prefix" + 'online.exe'; size = $installer.size; sha256 = $installer.sha256 }
        [ordered]@{ variant = 'online'; kind = 'update'; path = "$prefix" + 'online-update.zip'; size = $update.size; sha256 = $update.sha256; files = $updateFiles }
        [ordered]@{ variant = 'portable'; kind = 'portable'; path = "$prefix" + 'portable.zip'; size = $portable.size; sha256 = $portable.sha256; files = $portableFiles }
    )
}

$payloadBytes = [Text.Encoding]::UTF8.GetBytes(($payload | ConvertTo-Json -Depth 8 -Compress))

$rsa = [Security.Cryptography.RSA]::Create()
try {
    $rsa.ImportFromPem((Get-Content -LiteralPath $PrivateKeyPath -Raw))
    if ($rsa.KeySize -ne 3072) { throw "signing key must be 3072 bits, got $($rsa.KeySize)" }
    $signature = $rsa.SignData($payloadBytes, [Security.Cryptography.HashAlgorithmName]::SHA256, [Security.Cryptography.RSASignaturePadding]::Pss)
}
finally {
    $rsa.Dispose()
}

$envelope = [ordered]@{
    schema    = 1
    keyId     = $KeyId
    payload   = [Convert]::ToBase64String($payloadBytes)
    signature = [Convert]::ToBase64String($signature)
}

$output = Join-Path $OutputDirectory 'latest-version-mini.json'
[IO.File]::WriteAllText($output, ($envelope | ConvertTo-Json -Depth 4 -Compress), [Text.UTF8Encoding]::new($false))
Write-Output "signed feed: $output"
