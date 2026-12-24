[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [Alias('Keelc')]
    [string]$Kova,

    [Parameter(Mandatory = $true)]
    [string]$VcpkgRoot,

    [Parameter(Mandatory = $true)]
    [string]$Runtime,

    [Parameter(Mandatory = $true)]
    [string]$Work
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

function Invoke-Native([string]$Command, [string[]]$Arguments) {
    & $Command @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Command failed with exit code $LASTEXITCODE" }
}

$repo = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../..')).ProviderPath
$Kova = (Resolve-Path -LiteralPath $Kova).ProviderPath
$VcpkgRoot = (Resolve-Path -LiteralPath $VcpkgRoot).ProviderPath
$Runtime = [System.IO.Path]::GetFullPath($Runtime)
$Work = [System.IO.Path]::GetFullPath($Work)
$triplet = 'x64-windows'
$project = Join-Path $Work 'project'
$build = Join-Path $Work 'build'
$scratch = Join-Path $Work 'scratch'
$launch = Join-Path $Work 'launch'

foreach ($directory in @($Runtime, $project, $build, $scratch, $launch)) {
    New-Item -ItemType Directory -Path $directory -Force | Out-Null
}

$touched = @(
    'PATH', 'TMP', 'TEMP', 'DWU031_RUNTIME', 'KEEL_CACHE_DIR', 'KEEL_LOCAL_CACHE_DIR',
    'KEEL_GLOBAL_CACHE_DIR', 'KEEL_RT_LIB_PATH', 'KEEL_CRYPTO_RT_LIB_PATH',
    'KEEL_RT_COMPACT_LIB_PATH', 'KEEL_RUNTIME_LIB', 'KEEL_LIBRARY_PATH', 'KEEL_LD_LIBRARY_PATH'
)
$prior = @{}
foreach ($name in $touched) {
    $prior[$name] = [Environment]::GetEnvironmentVariable($name, 'Process')
}

try {
    $zlib = @('zlib1.dll', 'libz.dll') | ForEach-Object {
        Join-Path $VcpkgRoot "installed/$triplet/bin/$_"
    } | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
    if (-not $zlib) { throw 'Missing zlib runtime library (zlib1.dll or libz.dll).' }
    $staged = @(
        @{ Name = 'sqlite3.dll'; Source = Join-Path $VcpkgRoot "installed/$triplet/bin/sqlite3.dll" },
        @{ Name = 'zlib1.dll'; Source = $zlib },
        @{ Name = 'lz4.dll'; Source = Join-Path $VcpkgRoot "installed/$triplet/bin/lz4.dll" },
        @{ Name = 'zstd.dll'; Source = Join-Path $VcpkgRoot "installed/$triplet/bin/zstd.dll" }
    )
    foreach ($library in $staged) {
        if (-not (Test-Path -LiteralPath $library.Source -PathType Leaf)) {
            throw "Missing staged runtime library $($library.Source)."
        }
        Copy-Item -LiteralPath $library.Source -Destination (Join-Path $Runtime $library.Name)
    }

    $redistRoots = @($env:VCToolsRedistDir, (Join-Path $env:VCINSTALLDIR 'Redist/MSVC')) |
        Where-Object { -not [string]::IsNullOrWhiteSpace($_) -and (Test-Path -LiteralPath $_ -PathType Container) }
    if ($redistRoots.Count -eq 0) { throw 'Cannot locate the Visual C++ redistributable directory.' }
    $crtDlls = @()
    foreach ($root in $redistRoots) {
        $x64 = Join-Path $root 'x64'
        $search = if (Test-Path -LiteralPath $x64 -PathType Container) { $x64 } else { $root }
        $directories = Get-ChildItem -LiteralPath $search -Directory |
            Where-Object { $_.Name -like 'Microsoft.VC*.CRT' }
        $crtDlls += @($directories | ForEach-Object {
            Get-ChildItem -LiteralPath $_.FullName -Filter '*.dll' -File
        })
        if ($crtDlls.Count -gt 0) { break }
    }
    if ($crtDlls.Count -eq 0) { throw 'No x64 Visual C++ runtime DLLs were found.' }
    foreach ($dll in $crtDlls) {
        Copy-Item -LiteralPath $dll.FullName -Destination (Join-Path $Runtime $dll.Name) -Force
    }

    Copy-Item -LiteralPath (Join-Path $repo 'mod.kova') -Destination $project
    Copy-Item -LiteralPath (Join-Path $repo 'x') -Destination $project -Recurse
    $fixturePath = Join-Path $project 'tests/dwu/031'
    New-Item -ItemType Directory -Path $fixturePath -Force | Out-Null
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'windows_runtime.kova') -Destination $fixturePath

    $env:TMP = $scratch
    $env:TEMP = $scratch
    $env:KOVA_CACHE_DIR = Join-Path $Work 'cache'
    if (-not $env:KOVA_MAX_JOBS) { $env:KOVA_MAX_JOBS = '4' }
    $env:KEEL_CGU_COUNT = '1'

    $shim = Join-Path $build 'dlopen_shim.dll'
    $shimLib = Join-Path $build 'dlopen_shim.lib'
    Push-Location -LiteralPath $build
    try {
        Invoke-Native -Command cl.exe -Arguments @(
            '/nologo', '/LD', '/O2', '/W4', '/WX', '/std:c11', '/D_CRT_SECURE_NO_WARNINGS',
            "/I$(Join-Path $VcpkgRoot "installed/$triplet/include")",
            (Join-Path $PSScriptRoot 'dlopen_shim.c'),
            '/link', "/OUT:$shim", "/IMPLIB:$shimLib"
        )
    }
    finally {
        Pop-Location
    }
    if (-not (Test-Path -LiteralPath $shimLib -PathType Leaf)) {
        throw "The shim import library was not produced at $shimLib."
    }
    Copy-Item -LiteralPath $shim -Destination (Join-Path $Runtime 'dlopen_shim.dll')

    $nativeBuild = Join-Path $build 'native'
    New-Item -ItemType Directory -Path $nativeBuild -Force | Out-Null
    $nativeSources = @(
        'x/sqlite/native/rt_sqlite_dyn.c',
        'x/sql/native/uuid.c',
        'x/columnar/native/columnar.c',
        'x/columnar/native/arrow.c'
    )
    $nativeObjs = @()
    foreach ($relative in $nativeSources) {
        $source = Join-Path $project $relative
        $obj = Join-Path $nativeBuild ("$([System.IO.Path]::GetFileNameWithoutExtension($relative)).obj")
        Invoke-Native -Command clang.exe -Arguments @(
            '-std=gnu11', '-O2', '-fno-autolink', '-D_CRT_SECURE_NO_WARNINGS',
            '-c', $source, '-o', $obj
        )
        $nativeObjs += $obj
    }
    $driversLib = Join-Path $build 'drivers_native.lib'
    Invoke-Native -Command lib.exe -Arguments (@('/nologo', "/OUT:$driversLib") + $nativeObjs)
    if (-not (Test-Path -LiteralPath $driversLib -PathType Leaf)) {
        throw "The native driver library was not produced at $driversLib."
    }

    $exe = Join-Path $Runtime 'dwu031_windows_runtime.exe'
    Push-Location -LiteralPath $project
    try {
        Invoke-Native -Command $Kova -Arguments @(
            'build', 'tests/dwu/031/windows_runtime.kova', '-o', $exe,
            "--link-lib=$shimLib",
            "--link-lib=$driversLib"
        )
    }
    finally {
        Pop-Location
    }

    $systemRoot = $env:SystemRoot
    $runPath = @($Runtime, (Join-Path $systemRoot 'System32'), (Join-Path $systemRoot 'System32/Wbem')) -join ';'
    $env:PATH = $runPath
    $env:DWU031_RUNTIME = $Runtime
    $env:TMP = $scratch
    $env:TEMP = $scratch
    foreach ($name in @(
        'KEEL_CACHE_DIR', 'KEEL_LOCAL_CACHE_DIR', 'KEEL_GLOBAL_CACHE_DIR',
        'KEEL_RT_LIB_PATH', 'KEEL_CRYPTO_RT_LIB_PATH', 'KEEL_RT_COMPACT_LIB_PATH',
        'KEEL_RUNTIME_LIB', 'KEEL_LIBRARY_PATH', 'KEEL_LD_LIBRARY_PATH'
    )) {
        Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
    }

    Push-Location -LiteralPath $launch
    try {
        & $exe
        $status = $LASTEXITCODE
        if ($status -ne 0) { throw "Windows runtime check failed with exit code $status" }
    }
    finally {
        Pop-Location
    }
}
finally {
    foreach ($name in $touched) {
        [Environment]::SetEnvironmentVariable($name, $prior[$name], 'Process')
    }
}
