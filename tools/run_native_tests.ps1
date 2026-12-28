$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($vsPath)) { throw "Visual Studio C++ build tools not found" }
$vsPath = ($vsPath | Select-Object -First 1).Trim()
$vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
$outDir = Join-Path $root "build\native_tests"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null
$tests = @(
    @{ name = "test_orion_once"; sources = @("tests\native\test_orion_once.cpp") },
    @{ name = "test_orion_fls"; sources = @("tests\native\test_orion_fls.cpp", "src\core\runtime\orion_fls.cpp") }
)
foreach ($test in $tests) {
    $exe = Join-Path $outDir ($test.name + ".exe")
    $bat = Join-Path $outDir ($test.name + ".build.cmd")
    $sources = ($test.sources | ForEach-Object { ' "' + (Join-Path $root $_) + '"' }) -join ""
    $lines = @(
        "@echo off",
        "call `"$vcvars`" >nul",
        "if errorlevel 1 exit /b 1",
        "del /q `"$outDir\*.obj`" >nul 2>nul",
        "cl /nologo /std:c++20 /EHsc /W4 /WX /DORION_NATIVE_TEST /I`"$root`" /I`"$root\src`"$sources /Fe`"$exe`" /Fo`"$outDir\\`"",
        "exit /b %ERRORLEVEL%"
    )
    Set-Content -LiteralPath $bat -Value $lines -Encoding ASCII
    & cmd.exe /d /c "`"$bat`""
    if ($LASTEXITCODE -ne 0) { throw "Failed to compile $($test.name)" }
    & $exe
    if ($LASTEXITCODE -ne 0) { throw "$($test.name) failed (exit $LASTEXITCODE)" }
}
