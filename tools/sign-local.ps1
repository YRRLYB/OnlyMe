# Local Authenticode test signing. No machine trust, boot or driver changes.
[CmdletBinding()]
param(
    [string]$BuildDir = "build",
    [ValidateSet("App", "Driver", "Catalog", "Setup")]
    [string]$Target = "App",
    [string]$DriverDir,
    [switch]$CreateCertificate,
    [switch]$PassThru
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"
$project = Split-Path -Parent $PSScriptRoot
$kits = Join-Path (Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Windows Kits\Installed Roots').KitsRoot10 'bin'
$tool = Get-ChildItem -LiteralPath $kits -Directory |
    Where-Object { $_.Name -match '^10\.0\.\d+\.\d+$' } |
    Sort-Object { [version]$_.Name } -Descending |
    ForEach-Object { Join-Path $_.FullName 'x64\signtool.exe' } |
    Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } |
    Select-Object -First 1
if (!$tool) { throw 'Install Windows SDK x64 signing tools.' }

if ($Target -eq 'App') {
    $source = Join-Path $project $BuildDir
    $files = @('onlyme.exe', 'onlyme-tray.exe')
    $copy = @('onnxruntime.dll')
} else {
    if (!$DriverDir) { throw 'Specify -DriverDir containing the built OnlyMe driver artifacts.' }
    $source = (Resolve-Path -LiteralPath $DriverDir).Path
    $files = switch ($Target) {
        Driver { 'OnlyMeMic.sys' }
        Catalog { 'OnlyMeMic.cat' }
        Setup { 'OnlyMeMicSetup.exe' }
    }
    $copy = @()
}
foreach ($name in (@($files) + $copy)) {
    $path = Join-Path $source $name
    if (!(Test-Path -LiteralPath $path -PathType Leaf)) { throw "Missing input: $path" }
    if ($name -in $files -and (Get-AuthenticodeSignature -LiteralPath $path).Status -ne 'NotSigned') {
        throw "Refusing to replace a signature: $name"
    }
}

$subject = 'CN=OnlyMe Local Test Signing'
$store = 'Cert:\CurrentUser\My'
$cert = Get-ChildItem -LiteralPath $store -CodeSigningCert |
    Where-Object { $_.Subject -eq $subject -and $_.Issuer -eq $subject -and $_.HasPrivateKey -and
                   $_.NotBefore -le (Get-Date) -and $_.NotAfter -gt (Get-Date) } |
    Sort-Object NotAfter -Descending | Select-Object -First 1
if (!$cert) {
    if (!$CreateCertificate) { throw 'No local OnlyMe test certificate. First use requires -CreateCertificate.' }
    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject -CertStoreLocation $store `
        -KeyAlgorithm RSA -KeyLength 3072 -HashAlgorithm SHA256 -KeyExportPolicy NonExportable `
        -NotAfter (Get-Date).AddYears(1) -FriendlyName 'OnlyMe local development only'
}

$folder = Join-Path $project ('test-signed\' + $Target + '-' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
New-Item -ItemType Directory -Path $folder -ErrorAction Stop | Out-Null
Add-Type -AssemblyName System.Security
foreach ($name in $copy) {
    Copy-Item -LiteralPath (Join-Path $source $name) -Destination $folder
}
foreach ($name in $files) {
    $out = Join-Path $folder $name
    Copy-Item -LiteralPath (Join-Path $source $name) -Destination $out
    & $tool sign /s My /sha1 $cert.Thumbprint /fd SHA256 /d 'OnlyMe local test build' $out | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "SignTool failed for $name" }
    $sig = Get-AuthenticodeSignature -LiteralPath $out
    if (!$sig.SignerCertificate -or $sig.SignerCertificate.Thumbprint -ne $cert.Thumbprint -or
        $sig.Status -notin @('Valid','UnknownError','NotTrusted')) {
        throw "Unexpected signer or signature status on $name"
    }
    # Check the signed message without adding a self-signed certificate to Root.
    # Windows additionally reports the file hash and publisher trust above.
    $data = [IO.File]::ReadAllBytes($out)
    if ($Target -ne 'Catalog') {
        $pe = [BitConverter]::ToInt32($data, 60)
        $optional = $pe + 24
        $directories = if ([BitConverter]::ToUInt16($data, $optional) -eq 0x20b) { 112 } else { 96 }
        $offset = [BitConverter]::ToInt32($data, ($optional + $directories + 32))
        $length = [BitConverter]::ToInt32($data, $offset)
        if ($offset -lt 1 -or $length -le 8 -or $offset + $length -gt $data.Length) {
            throw "Missing embedded signature on $name"
        }
        $data = [byte[]]$data[($offset+8)..($offset+$length-1)]
    }
    $message = New-Object System.Security.Cryptography.Pkcs.SignedCms
    $message.Decode($data)
    $message.CheckSignature($true)
    if ($message.SignerInfos.Count -ne 1 -or $message.SignerInfos[0].Certificate.Thumbprint -ne $cert.Thumbprint) {
        throw "Signer mismatch on $name"
    }
    Write-Host "$name - signed message verified, Windows status: $($sig.Status) ($($sig.StatusMessage))"
}
Get-ChildItem -LiteralPath $folder -File | Sort-Object Name | ForEach-Object {
    (Get-FileHash -Algorithm SHA256 -LiteralPath $_.FullName).Hash + '  ' + $_.Name
} | Set-Content -LiteralPath (Join-Path $folder 'SHA256SUMS.txt') -Encoding Ascii
Write-Host "Local test copies: $folder"
Write-Warning 'Development signatures only. No trusted roots installed. Not Microsoft driver signing.'
if ($PassThru) { Write-Output $folder }
