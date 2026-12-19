[CmdletBinding()]
param(
    [ValidateSet('x64')][string]$Architecture='x64',
    [string]$Version='1.0.1',
    [string]$Cache=(Join-Path $env:LOCALAPPDATA 'TailRemoteBuild'),
    [string]$OutputDir=(Join-Path (Split-Path $PSScriptRoot -Parent) 'dist'),
    [string]$SignThumbprint=$env:SIGN_THUMBPRINT,
    [string]$SignTimestampServer=$(if ($env:SIGN_TIMESTAMP_SERVER) { $env:SIGN_TIMESTAMP_SERVER } else { 'http://timestamp.sectigo.com' }),
    [switch]$SkipBuild
)
$ErrorActionPreference='Stop'
$root=Split-Path $PSScriptRoot -Parent

$signToolPath=$null
if ($SignThumbprint) {
    $cmd=Get-Command signtool.exe -ErrorAction SilentlyContinue
    if ($cmd) {
        $signToolPath=$cmd.Source
    } else {
        $sdkTool=Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\bin' -Recurse -Filter 'signtool.exe' -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match '\\x64\\' } |
            Sort-Object FullName -Descending |
            Select-Object -First 1
        if ($sdkTool) { $signToolPath=$sdkTool.FullName }
    }
    if (-not $signToolPath) {
        throw "SignThumbprint was provided, but signtool.exe was not found in PATH or Windows 10 SDK."
    }
}

function Invoke-CodeSign([string]$FilePath) {
    if (-not $SignThumbprint) { return }
    Write-Host "Signing $FilePath..."
    & $signToolPath sign /v /as /fd sha256 /sha1 $SignThumbprint /tr $SignTimestampServer /td sha256 $FilePath
    if ($LASTEXITCODE -ne 0) {
        throw "signtool sign failed for $FilePath (exit $LASTEXITCODE)"
    }
    & $signToolPath verify /pa /all /v $FilePath
    if ($LASTEXITCODE -ne 0) {
        throw "signtool verify failed for $FilePath (exit $LASTEXITCODE)"
    }
}

if ($SkipBuild) {
    $out=Join-Path (Resolve-Path $Cache).Path "build-$Architecture\Release"
} else {
    $buildArgs=@{ Architecture=$Architecture; Version=$Version; Cache=$Cache }
    $out=(& "$PSScriptRoot/build.ps1" @buildArgs | Select-Object -Last 1)
}
$exePath=Join-Path $out 'TailRemote.exe'
if (!(Test-Path -LiteralPath $exePath)) {
    throw "Release binaries not found in $out"
}
$expectedVer=($Version -replace '^[vV]','')
if ($expectedVer -match '^(\d+\.\d+\.\d+)') {
    $numericVer=$Matches[1]
    $actualVer=(Get-Item -LiteralPath $exePath).VersionInfo.FileVersion
    if (-not $actualVer -or ($actualVer -ne $numericVer -and -not $actualVer.StartsWith("$numericVer."))) {
        throw "TailRemote.exe FileVersion mismatch: expected $numericVer, got '$actualVer'"
    }
}

New-Item -ItemType Directory -Force $OutputDir | Out-Null
$stage=Join-Path ([System.IO.Path]::GetTempPath()) ("TailRemote-stage-" + [System.Guid]::NewGuid().ToString('N'))
$bundle=Join-Path $stage 'TailRemote'
New-Item -ItemType Directory -Force $bundle | Out-Null
try {
    $required=@('TailRemote.exe','tailremote.com')
    foreach($name in $required){
        $src=Join-Path $out $name
        if(!(Test-Path -LiteralPath $src)){ throw "Missing required release file: $src" }
        $dst=Join-Path $bundle $name
        Copy-Item -LiteralPath $src -Destination $dst -Force
        Invoke-CodeSign $dst
    }
    Copy-Item -LiteralPath (Join-Path $out 'Web') -Destination (Join-Path $bundle 'Web') -Recurse -Force
    $stagedIcon180 = Join-Path $bundle 'Web\icon-180.png'
    if (Test-Path -LiteralPath $stagedIcon180) { Remove-Item -LiteralPath $stagedIcon180 -Force }
    $minifyScript = Join-Path $root 'scripts\minify-web.py'
    $pythonExe = $null
    $pythonArgs = @()
    foreach ($cand in @(
        @{ Name = 'py'; Args = @('-3') },
        @{ Name = 'python'; Args = @() },
        @{ Name = 'python3'; Args = @() }
    )) {
        $cmd = Get-Command $cand.Name -ErrorAction SilentlyContinue
        if (-not $cmd) { continue }
        try {
            & $cmd.Source @($cand.Args) -c "import sys; raise SystemExit(0 if sys.version_info[0] == 3 else 1)" 2>$null | Out-Null
            if ($LASTEXITCODE -eq 0) {
                $pythonExe = $cmd.Source
                $pythonArgs = $cand.Args
                break
            }
        } catch {
            continue
        }
    }
    if (-not $pythonExe) {
        throw "A working Python 3 interpreter is required to minify Web assets and package Windows release artifacts."
    }
    if (Test-Path -LiteralPath $minifyScript) {
        & $pythonExe @pythonArgs $minifyScript (Join-Path $bundle 'Web')
        if ($LASTEXITCODE -ne 0) { throw 'Web asset minification failed' }
    }
    foreach($doc in @('LICENSE','THIRD_PARTY_LICENSES.md')){
        $src=Join-Path $root $doc
        if(Test-Path -LiteralPath $src){ Copy-Item -LiteralPath $src -Destination $bundle -Force }
    }
    $zipPath=Join-Path (Resolve-Path $OutputDir).Path "TailRemote-$Version-windows-$Architecture.zip"
    if(Test-Path -LiteralPath $zipPath){ Remove-Item -LiteralPath $zipPath -Force }
    if ($pythonExe) {
        $zipScript = @'
import os, struct, sys, zipfile, zlib

root, dst = sys.argv[1], sys.argv[2]
base = os.path.dirname(root)
files = [
    (os.path.join(dp, fn), os.path.relpath(os.path.join(dp, fn), base).replace("\\", "/"))
    for dp, _, fs in os.walk(root)
    for fn in sorted(fs)
]

zopfli_raw = None
try:
    import zopfli.zlib as _zz
    zopfli_raw = lambda b: _zz.compress(b, numiterations=5)[2:-4]
except Exception:
    try:
        import zopfli.deflate as _zd
        zopfli_raw = lambda b: _zd.compress(b, numiterations=5)
    except Exception:
        zopfli_raw = None

if zopfli_raw is None:
    with zipfile.ZipFile(dst, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for full, arc in files:
            z.write(full, arc)
else:
    entries = []
    with open(dst, "wb") as out:
        for full, arc in files:
            with open(full, "rb") as f:
                data = f.read()
            zi = zipfile.ZipInfo.from_file(full, arc)
            zi.compress_type = zipfile.ZIP_DEFLATED
            zi.CRC = zlib.crc32(data) & 0xFFFFFFFF
            zi.file_size = len(data)
            comp = zopfli_raw(data)
            zi.compress_size = len(comp)
            zi.header_offset = out.tell()
            out.write(zi.FileHeader(zip64=False))
            out.write(comp)
            entries.append(zi)
        cd_offset = out.tell()
        for zi in entries:
            fname = zi.filename.encode("utf-8") if zi.flag_bits & 0x800 else zi.filename.encode("cp437")
            dt = zi.date_time
            dosdate = (dt[0] - 1980) << 9 | dt[1] << 5 | dt[2]
            dostime = dt[3] << 11 | dt[4] << 5 | (dt[5] // 2)
            out.write(struct.pack(
                "<4sHHHHHHIIIHHHHHII",
                b"PK\x01\x02", (zi.create_system << 8) | zi.create_version, zi.extract_version,
                zi.flag_bits, zi.compress_type, dostime, dosdate,
                zi.CRC, zi.compress_size, zi.file_size,
                len(fname), len(zi.extra), len(zi.comment),
                0, zi.internal_attr, zi.external_attr, zi.header_offset
            ))
            out.write(fname + zi.extra + zi.comment)
        cd_size = out.tell() - cd_offset
        out.write(struct.pack("<4sHHHHIIH", b"PK\x05\x06", 0, 0, len(entries), len(entries), cd_size, cd_offset, 0))
    with zipfile.ZipFile(dst, "r") as z:
        bad = z.testzip()
        if bad is not None:
            raise RuntimeError(f"ZIP integrity check failed on {bad}")
'@
        $zipScriptFile = Join-Path $stage 'make-zip.py'
        Set-Content -LiteralPath $zipScriptFile -Value $zipScript -Encoding ascii
        & $pythonExe @pythonArgs $zipScriptFile $bundle $zipPath
        if ($LASTEXITCODE -ne 0) { throw "Failed to create ZIP archive at $zipPath" }
    } else {
        Compress-Archive -Path $bundle -DestinationPath $zipPath -CompressionLevel Optimal
    }
    Write-Output $zipPath

    $setupSrc=Join-Path $out 'TailRemote.Setup.exe'
    if(Test-Path -LiteralPath $setupSrc){
        $setupPath=Join-Path (Resolve-Path $OutputDir).Path "TailRemote-$Version-windows-$Architecture-setup.exe"
        $setupStage=Join-Path $stage 'setup.exe'
        Copy-Item -LiteralPath $setupSrc -Destination $setupStage -Force
        if (-not ('TailRemoteResEmbed' -as [type])) {
            Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class TailRemoteResEmbed {
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern IntPtr BeginUpdateResourceW(string pFileName, bool bDeleteExistingResources);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern bool UpdateResourceW(IntPtr hUpdate, IntPtr lpType, IntPtr lpName, ushort wLanguage, byte[] lpData, uint cbData);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern bool EndUpdateResourceW(IntPtr hUpdate, bool fDiscard);
}
"@
        }
        $tarPath=Join-Path $stage 'payload.tar'
        & tar.exe -cf $tarPath -C $stage TailRemote
        if ($LASTEXITCODE -ne 0 -or !(Test-Path -LiteralPath $tarPath)) {
            throw "Failed to create solid tar payload for setup.exe"
        }
        if (-not $pythonExe) {
            throw "Python is required to compress setup.exe payload with BCJ x86 + LZMA1."
        }
        $lzmaPath=Join-Path $stage 'payload.trl1'
        $lzmaScript = @'
import lzma, struct, sys

src_path, dst_path = sys.argv[1], sys.argv[2]
with open(src_path, "rb") as f:
    raw = f.read()

if not raw or len(raw) > 128 * 1024 * 1024:
    raise RuntimeError(f"Invalid payload.tar size: {len(raw)}")

lc, lp, pb = 3, 0, 2
dict_size = 16 * 1024 * 1024
filters = [
    {"id": lzma.FILTER_X86},
    {"id": lzma.FILTER_LZMA1, "preset": 9 | lzma.PRESET_EXTREME, "lc": lc, "lp": lp, "pb": pb, "dict_size": dict_size},
]
comp = lzma.compress(raw, format=lzma.FORMAT_RAW, filters=filters)
if lzma.decompress(comp, format=lzma.FORMAT_RAW, filters=filters) != raw:
    raise RuntimeError("LZMA1+BCJ self-check failed")

prop = lc + lp * 9 + pb * 45
header = struct.pack("<4sBIQ", b"TRL1", prop, dict_size, len(raw))
with open(dst_path, "wb") as f:
    f.write(header)
    f.write(comp)
'@
        $lzmaScriptFile = Join-Path $stage 'make-lzma.py'
        Set-Content -LiteralPath $lzmaScriptFile -Value $lzmaScript -Encoding ascii
        & $pythonExe @pythonArgs $lzmaScriptFile $tarPath $lzmaPath
        if ($LASTEXITCODE -ne 0 -or !(Test-Path -LiteralPath $lzmaPath)) {
            throw "Failed to compress solid tar payload with BCJ x86 + LZMA1"
        }
        $payloadBytes=[System.IO.File]::ReadAllBytes($lzmaPath)
        $hUpd=[TailRemoteResEmbed]::BeginUpdateResourceW($setupStage, $false)
        if ($hUpd -eq [IntPtr]::Zero) {
            throw "BeginUpdateResourceW failed for $setupStage (err=$([System.Runtime.InteropServices.Marshal]::GetLastWin32Error()))"
        }
        $ok=[TailRemoteResEmbed]::UpdateResourceW($hUpd, [IntPtr]10, [IntPtr]201, 0, $payloadBytes, [uint32]$payloadBytes.Length)
        if (-not $ok) {
            [void][TailRemoteResEmbed]::EndUpdateResourceW($hUpd, $true)
            throw "UpdateResourceW failed for $setupStage (err=$([System.Runtime.InteropServices.Marshal]::GetLastWin32Error()))"
        }
        if (-not [TailRemoteResEmbed]::EndUpdateResourceW($hUpd, $false)) {
            throw "EndUpdateResourceW failed for $setupStage (err=$([System.Runtime.InteropServices.Marshal]::GetLastWin32Error()))"
        }
        Invoke-CodeSign $setupStage
        Move-Item -LiteralPath $setupStage -Destination $setupPath -Force
        Write-Output $setupPath
    }
} finally {
    Remove-Item -LiteralPath $stage -Recurse -Force -ErrorAction SilentlyContinue
}
