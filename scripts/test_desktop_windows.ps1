$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
Set-StrictMode -Version Latest

if ($env:RUNNER_NAME -ne 'OfficeWindows') {
    throw "Desktop tests must run on OfficeWindows; actual runner is '$env:RUNNER_NAME'."
}

$root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$desktop = Join-Path $root 'user/desktop'
$tests = Join-Path $root 'tests'
$include = Join-Path $root 'include'
$tmp = Join-Path ([System.IO.Path]::GetTempPath()) ("prosenjitos-desktop-" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $tmp | Out-Null

function Import-VisualStudioEnvironment {
    $programFilesX86 = [Environment]::GetEnvironmentVariable('ProgramFiles(x86)')
    $candidates = @()
    if ($programFilesX86) {
        $candidates += (Join-Path $programFilesX86 'Microsoft Visual Studio\Installer\vswhere.exe')
    }
    if ($env:ProgramFiles) {
        $candidates += (Join-Path $env:ProgramFiles 'Microsoft Visual Studio\Installer\vswhere.exe')
    }
    $vswhere = $candidates | Where-Object {
        Test-Path -LiteralPath $_ -PathType Leaf
    } | Select-Object -First 1

    $vcvarsCandidates = @()
    if ($vswhere) {
        $installationPath = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($LASTEXITCODE -eq 0 -and $installationPath) {
            $vcvarsCandidates += (Join-Path ([string]$installationPath.Trim()) 'VC\Auxiliary\Build\vcvars64.bat')
        }
    }
    foreach ($year in @('2022', '2019')) {
        foreach ($edition in @('BuildTools', 'Community', 'Professional', 'Enterprise')) {
            if ($programFilesX86) {
                $candidate = Join-Path $programFilesX86 "Microsoft Visual Studio\$year\$edition\VC\Auxiliary\Build\vcvars64.bat"
                $vcvarsCandidates += $candidate
            }
        }
    }
    $vcvars = $vcvarsCandidates | Where-Object {
        Test-Path -LiteralPath $_ -PathType Leaf
    } | Select-Object -First 1
    if (-not $vcvars) { return $false }

    $environmentLines = & $env:ComSpec /d /s /c ('call "' + $vcvars + '" >nul && set')
    if ($LASTEXITCODE -ne 0) {
        throw "Visual Studio environment initialization failed: $vcvars"
    }
    foreach ($line in $environmentLines) {
        if ($line -match '^([^=][^=]*)=(.*)$') {
            [Environment]::SetEnvironmentVariable($Matches[1], $Matches[2], 'Process')
        }
    }
    return [bool](Get-Command 'cl.exe' -ErrorAction SilentlyContinue)
}

function Invoke-CProgram {
    param(
        [Parameter(Mandatory = $true)][string]$Name,
        [Parameter(Mandatory = $true)][string[]]$Sources,
        [switch]$UsesThreads
    )

    $output = Join-Path $tmp ($Name + '.exe')
    if ($isMsvc) {
        $arguments = @('/nologo', '/std:c11', '/W4', '/WX', '/O2', '/TC',
                       ("/I" + $include), ("/I" + $desktop)) +
                     $Sources + @("/Fo:" + $tmp + "\", ("/Fe:" + $output))
    } else {
        $arguments = @('-std=c11', '-Wall', '-Wextra', '-Werror', '-pedantic',
                       '-O2', ("-I" + $include), ("-I" + $desktop))
        # The DML test supplies Win32 thread wrappers on Windows; no pthread
        # runtime or compiler-specific thread library is needed here.
        $arguments += $Sources
        $arguments += @('-o', $output)
    }

    if ($isZig) {
        & $compilerPath cc @arguments
    } else {
        & $compilerPath @arguments
    }
    if ($LASTEXITCODE -ne 0) {
        throw "Compilation failed for $Name (exit code $LASTEXITCODE)."
    }
    & $output
    if ($LASTEXITCODE -ne 0) {
        throw "$Name failed with exit code $LASTEXITCODE."
    }
    Write-Host "$Name : PASS"
}

try {
    $compiler = $null
    foreach ($candidate in @('cl.exe', 'clang.exe', 'gcc.exe', 'cc.exe')) {
        $found = Get-Command $candidate -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($found) { $compiler = $found; break }
    }
    if (-not $compiler) {
        Write-Host 'No compiler found on PATH; importing the Visual Studio x64 build environment.'
        if (Import-VisualStudioEnvironment) {
            $compiler = Get-Command 'cl.exe' -ErrorAction Stop | Select-Object -First 1
        }
    }

    $isZig = $false
    if (-not $compiler) {
        # Pinned, checksum-verified user-mode compiler fallback. No system install/admin rights.
        $zigVersion = '0.17.0'
        $archiveName = "zig-x86_64-windows-$zigVersion.zip"
        $url = "https://ziglang.org/download/$zigVersion/$archiveName"
        $expectedSha256 = 'b5663f69581dcf391293fbf16c06cb80d81d806545ce618b4d0bab7f0eb8c428'
        $archive = Join-Path $tmp $archiveName
        $extract = Join-Path $tmp 'zig'
        $downloaded = $false
        for ($attempt = 1; $attempt -le 4; $attempt++) {
            try {
                Invoke-WebRequest -Uri $url -OutFile $archive -UseBasicParsing -TimeoutSec 180 -ErrorAction Stop
                $downloaded = $true
                break
            } catch {
                if ($attempt -eq 4) { throw "Pinned Zig download failed: $($_.Exception.Message)" }
                Start-Sleep -Seconds ([Math]::Min(30, 5 * [Math]::Pow(2, $attempt - 1)))
            }
        }
        if (-not $downloaded) { throw 'Pinned Zig compiler download did not complete.' }
        $actual = (Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($actual -ne $expectedSha256) {
            throw "Zig checksum mismatch: expected $expectedSha256, got $actual."
        }
        Expand-Archive -LiteralPath $archive -DestinationPath $extract -Force
        $zig = Get-ChildItem -LiteralPath $extract -Filter 'zig.exe' -File -Recurse | Select-Object -First 1
        if (-not $zig) { throw 'Verified Zig archive did not contain zig.exe.' }
        $compiler = $zig
        $isZig = $true
    }

    if ($compiler -is [System.IO.FileInfo]) {
        $compilerPath = $compiler.FullName
    } else {
        $compilerPath = $compiler.Source
    }
    $isMsvc = [System.IO.Path]::GetFileName($compilerPath) -ieq 'cl.exe'
    Write-Host "Using compiler: $compilerPath"
    Write-Host "Compiler mode: $(if ($isMsvc) { 'MSVC' } elseif ($isZig) { 'Zig' } else { 'GNU/Clang' })"

    Invoke-CProgram 'desktop_abi_test' @((Join-Path $tests 'desktop_abi_test.c'))
    Invoke-CProgram 'desktop_manager_test' @((Join-Path $desktop 'desktop_manager.c'), (Join-Path $tests 'desktop_manager_test.c'))
    Invoke-CProgram 'desktop_runtime_test' @((Join-Path $desktop 'desktop_manager.c'), (Join-Path $desktop 'dml_runtime.c'), (Join-Path $tests 'desktop_runtime_test.c')) -UsesThreads
    Invoke-CProgram 'desktop_catalog_test' @((Join-Path $desktop 'desktop_catalog.c'), (Join-Path $tests 'desktop_catalog_test.c'))
    Invoke-CProgram 'keymap_test' @((Join-Path $desktop 'keymap.c'), (Join-Path $tests 'keymap_test.c'))
    Invoke-CProgram 'window_manager_test' @((Join-Path $desktop 'window_manager.c'), (Join-Path $tests 'window_manager_test.c'))
    Invoke-CProgram 'window_manager_service_test' @(
        (Join-Path $desktop 'window_manager.c'),
        (Join-Path $desktop 'window_manager_service.c'),
        (Join-Path $desktop 'window_manager_input_bridge.c'),
        (Join-Path $desktop 'keymap.c'),
        (Join-Path $desktop 'desktop_manager.c'),
        (Join-Path $desktop 'dml_runtime.c'),
        (Join-Path $tests 'window_manager_service_test.c')
    )

    Write-Host 'OFFICEWINDOWS_DESKTOP_TESTS_PASS'
}
finally {
    Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue
}
