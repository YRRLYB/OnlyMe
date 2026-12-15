[CmdletBinding()]
param([switch]$CreateCertificate)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$project = Split-Path -Parent $PSScriptRoot
$base = Join-Path $project 'build_driver'
$kit = Join-Path $project 'third_party\wdk48\c'
$sign = Join-Path $project 'tools\sign-local.ps1'
$directory = Join-Path $base ('test-' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
New-Item -ItemType Directory -Path $directory | Out-Null
$sys = & $sign -Target Driver -DriverDir (Join-Path $base 'unsigned') -PassThru -CreateCertificate:$CreateCertificate
Copy-Item -LiteralPath (Join-Path $sys 'OnlyMeMic.sys'),(Join-Path $base 'unsigned\OnlyMeMic.inf') -Destination $directory
$inf2cat = Join-Path $kit 'bin\10.0.26100.0\x86\Inf2Cat.exe'
& $inf2cat "/driver:$directory" /os:10_VB_X64,10_CO_X64,10_NI_X64,10_GE_X64
if ($LASTEXITCODE) { throw "Inf2Cat failed: $LASTEXITCODE" }
$cat = & $sign -Target Catalog -DriverDir $directory -PassThru
Copy-Item -LiteralPath (Join-Path $cat 'OnlyMeMic.cat') -Destination (Join-Path $directory 'OnlyMeMic.cat') -Force
$installer = & $sign -Target Setup -DriverDir $base -PassThru
Copy-Item -LiteralPath (Join-Path $installer 'OnlyMeMicSetup.exe') -Destination $directory
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'LICENSE-Cableloom.txt') -Destination $directory
& (Join-Path $directory 'OnlyMeMicSetup.exe') check
if ($LASTEXITCODE -notin @(0,2)) { throw 'Driver catalog membership check failed.' }
Get-ChildItem -LiteralPath $directory -File | Sort-Object Name | ForEach-Object {
    (Get-FileHash -Algorithm SHA256 -LiteralPath $_.FullName).Hash + '  ' + $_.Name
} | Set-Content -LiteralPath (Join-Path $directory 'SHA256SUMS.txt') -Encoding Ascii
Write-Host "Test package: $directory"
exit 0
