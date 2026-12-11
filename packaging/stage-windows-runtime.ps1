param(
    [Parameter(Mandatory)] [string] $ZapretArchive,
    [Parameter(Mandatory)] [string] $WinDivertArchive,
    [Parameter(Mandatory)] [string] $CygwinArchive,
    [Parameter(Mandatory)] [string] $OutputDirectory,
    [string] $SignTool
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression.FileSystem

function Read-Sha256([string] $Path) {
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
}

function Assert-Digest([string] $Path, [string] $Expected) {
    if ((Read-Sha256 $Path) -cne $Expected) {
        throw "Unexpected SHA-256 for $Path."
    }
}

function Export-ArchiveMember($Archive, [string] $Member, [string] $Destination) {
    $entry = $Archive.GetEntry($Member)
    if ($null -eq $entry -or $entry.Length -eq 0) {
        throw "Required archive member missing: $Member."
    }
    [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $Destination)
}

$zapretPath = (Resolve-Path -LiteralPath $ZapretArchive).Path
$divertPath = (Resolve-Path -LiteralPath $WinDivertArchive).Path
$cygwinPath = (Resolve-Path -LiteralPath $CygwinArchive).Path
$vendor = Get-Content -Raw -LiteralPath (Join-Path $PSScriptRoot 'windows-vendor-sources.json') | ConvertFrom-Json
Assert-Digest $zapretPath $vendor.zapret.binaryArchive.sha256
Assert-Digest $divertPath $vendor.winDivert.binaryArchive.sha256
Assert-Digest $cygwinPath $vendor.cygwin.binaryArchive.sha256

$runtime = (New-Item -ItemType Directory -Path $OutputDirectory).FullName
New-Item -ItemType Directory -Path (Join-Path $runtime 'bin'), (Join-Path $runtime 'licenses') | Out-Null
$inputBinaryHashes = [ordered]@{
    'winws.exe' = 'a14bff1df6234ea555d2e0c61b589f0707c0b12d6c9b7eeccda76012154996e8'
    'WinDivert.dll' = 'c1e060ee19444a259b2162f8af0f3fe8c4428a1c6f694dce20de194ac8d7d9a2'
    'WinDivert64.sys' = '8da085332782708d8767bcace5327a6ec7283c17cfb85e40b03cd2323a90ddc2'
    'cygwin1.dll' = '103104a52e5293ce418944725df19e2bf81ad9269b9a120d71d39028e821499b'
}

$zapret = [IO.Compression.ZipFile]::OpenRead($zapretPath)
$divert = [IO.Compression.ZipFile]::OpenRead($divertPath)
try {
    foreach ($entry in $inputBinaryHashes.GetEnumerator()) {
        $relative = "bin/$($entry.Key)"
        $file = Join-Path $runtime $relative
        Export-ArchiveMember $zapret "zapret-v72.13/binaries/windows-x86_64/$($entry.Key)" $file
        Assert-Digest $file $entry.Value

        if ($entry.Key -in ('WinDivert.dll', 'WinDivert64.sys')) {
            $official = $divert.GetEntry("WinDivert-2.2.2-A/x64/$($entry.Key)")
            if ($null -eq $official) { throw "Official WinDivert binary missing: $($entry.Key)." }
            $stream = $official.Open()
            try {
                $digest = (Get-FileHash -InputStream $stream -Algorithm SHA256).Hash.ToLowerInvariant()
                if ($digest -cne $entry.Value) { throw "WinDivert release bytes differ: $($entry.Key)." }
            } finally {
                $stream.Dispose()
            }
        }
    }
    Export-ArchiveMember $zapret 'zapret-v72.13/docs/LICENSE.txt' (Join-Path $runtime 'licenses/Zapret-MIT.txt')
    Export-ArchiveMember $divert 'WinDivert-2.2.2-A/LICENSE' (Join-Path $runtime 'licenses/WinDivert-LICENSE.txt')
} finally {
    $zapret.Dispose()
    $divert.Dispose()
}

Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'NOTICE.windows') -Destination (Join-Path $runtime 'licenses/NOTICE.txt')
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'licenses/LGPL-3.0-only.txt') -Destination (Join-Path $runtime 'licenses/Cygwin-LGPL-3.0.txt')

# Match the upstream packaged DLL to the Cygwin binary package and include the
# GPL text incorporated by the LGPL. Only these two archive members are read.
$check = (New-Item -ItemType Directory -Path (Join-Path $runtime '.cygwin-check')).FullName
& tar.exe -xf $cygwinPath -C $check 'usr/bin/cygwin1.dll' 'usr/share/doc/Cygwin/COPYING'
if ($LASTEXITCODE -ne 0) { throw 'Could not extract the two verification members from the Cygwin archive.' }
$originalDll = Join-Path $check 'usr/bin/cygwin1.dll'
$originalGpl = Join-Path $check 'usr/share/doc/Cygwin/COPYING'
Assert-Digest $originalDll $inputBinaryHashes['cygwin1.dll']
[IO.File]::AppendAllText((Join-Path $runtime 'licenses/Cygwin-LGPL-3.0.txt'),
    "`n`nGNU General Public License version 3, incorporated by the LGPL`n`n" + [IO.File]::ReadAllText($originalGpl))
Remove-Item -LiteralPath $originalDll, $originalGpl
foreach ($directory in @('usr/bin','usr/share/doc/Cygwin','usr/share/doc','usr/share','usr')) {
    Remove-Item -LiteralPath (Join-Path $check $directory)
}
Remove-Item -LiteralPath $check

foreach ($profile in @('general.bat', 'general (Pass through).bat')) {
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot "profiles/$profile") -Destination $runtime
}

$driver = Join-Path $runtime 'bin/WinDivert64.sys'
$signature = Get-AuthenticodeSignature -LiteralPath $driver
if ($signature.Status -ne 'Valid' -or
    $signature.SignerCertificate.Thumbprint -cne '043589F75FCE2795E7F2CC3E526D46784D5DDAB3') {
    throw 'The packaged WinDivert driver failed its known Authenticode signature check.'
}

$allSignatures = 'NotChecked'
$whcpSignature = 'NotChecked'
if ($SignTool) {
    $signToolPath = (Resolve-Path -LiteralPath $SignTool).Path
    $allOutput = & $signToolPath verify /pa /all /v $driver
    if ($LASTEXITCODE -ne 0) { throw 'SignTool failed to verify all signatures on the WinDivert driver.' }
    $allSignatures = 'Valid'
    $allOutput | Out-File -LiteralPath (Join-Path $runtime 'authenticode-all.log') -Encoding utf8
    $secondaryOutput = & $signToolPath verify /pa /ds 1 /v $driver
    if ($LASTEXITCODE -ne 0 -or ($secondaryOutput -join "`n") -notmatch '451B7F8A4C0E669189E9382A09E423C2B875AD42') {
        throw 'SignTool could not verify the pinned Microsoft WHCP signature on the WinDivert driver.'
    }
    $whcpSignature = 'Valid'
    $secondaryOutput | Out-File -LiteralPath (Join-Path $runtime 'authenticode-secondary.log') -Encoding utf8
}

$payloadPaths = @('bin/winws.exe','bin/WinDivert.dll','bin/WinDivert64.sys','bin/cygwin1.dll',
    'general.bat','general (Pass through).bat','licenses/NOTICE.txt','licenses/Zapret-MIT.txt',
    'licenses/WinDivert-LICENSE.txt','licenses/Cygwin-LGPL-3.0.txt')
$payloadFiles = foreach ($relative in $payloadPaths) {
    $file = Get-Item -LiteralPath (Join-Path $runtime $relative)
    [ordered]@{ path = $relative; bytes = $file.Length; sha256 = Read-Sha256 $file.FullName }
}
$receipt = [ordered]@{
    zapretVersion = 'v72.13'
    zapretBinaryArchiveSha256 = Read-Sha256 $zapretPath
    winDivertVersion = '2.2.2-A'
    winDivertBinaryArchiveSha256 = Read-Sha256 $divertPath
    cygwinVersion = '3.4.10-1'
    cygwinBinaryArchiveSha256 = Read-Sha256 $cygwinPath
    driverAuthenticode = 'Valid'
    driverSignerThumbprint = $signature.SignerCertificate.Thumbprint
    driverAllSignatures = $allSignatures
    driverWhcpSignature = $whcpSignature
    sourceArchives = @($vendor.zapret.sourceArchive, $vendor.winDivert.sourceArchive, $vendor.cygwin.sourceArchive)
    files = @($payloadFiles)
}
$receipt | ConvertTo-Json -Depth 5 | Out-File -LiteralPath (Join-Path $runtime 'runtime-manifest.json') -Encoding utf8
Write-Output "Windows runtime ready at $runtime. Authenticode valid. WHCP signature: $whcpSignature."
