[CmdletBinding()]
param()
$ErrorActionPreference = 'Stop'
$root = Join-Path (Split-Path -Parent $PSScriptRoot) 'third_party\wdk48'
$name = 'microsoft.windows.wdk.x64'
$version = '10.0.26100.6584'
$hash = 'c393d03dfb640b5c92f546b32f6770ef68cd3aaf691956e7d66d8e2c28a1b55e'
$package = Join-Path $root 'windows-wdk.nupkg'
New-Item -ItemType Directory -Path $root -Force | Out-Null
if (!(Test-Path -LiteralPath $package)) {
    Invoke-WebRequest -UseBasicParsing -Uri "https://api.nuget.org/v3-flatcontainer/$name/$version/$name.$version.nupkg" -OutFile $package
}
if ((Get-FileHash -LiteralPath $package -Algorithm SHA256).Hash -ne $hash) { throw 'WDK package SHA256 mismatch' }
Add-Type -AssemblyName System.IO.Compression.FileSystem
$zip = [IO.Compression.ZipFile]::OpenRead($package)
try {
    foreach ($file in $zip.Entries) {
        if (!$file.Name -or $file.FullName -notmatch '^(LICENSE.txt$|c/(Include/10.0.26100.0/(km|shared)/|Lib/10.0.26100.0/km/x64/|bin/10.0.26100.0/x86/|tools/+10.0.26100.0/x64/))') { continue }
        $path = [IO.Path]::GetFullPath((Join-Path $root $file.FullName))
        if (!$path.StartsWith($root + '\', [StringComparison]::OrdinalIgnoreCase)) { throw 'Invalid WDK path' }
        [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($path)) | Out-Null
        [IO.Compression.ZipFileExtensions]::ExtractToFile($file, $path, $true)
    }
} finally { $zip.Dispose() }
Write-Host "Verified Microsoft Windows WDK x64 $version. See $root\LICENSE.txt"
