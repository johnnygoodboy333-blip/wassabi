# Rebuilds the embedded Tovek V3 decompiler static library linked into Module.dll.
# Requires the Rust toolchain pinned by third_party/tovek/rust-toolchain.toml.
$ErrorActionPreference = 'Stop'
$moduleRoot = Split-Path -Parent $PSScriptRoot
$tovek = Join-Path $moduleRoot 'third_party\tovek'
Push-Location $tovek
try {
    cargo build --release -p tovek-ffi
    if ($LASTEXITCODE -ne 0) { throw "cargo build failed with exit code $LASTEXITCODE" }
    Copy-Item (Join-Path $tovek 'target\release\tovek_ffi.lib') (Join-Path $tovek 'tovek_ffi.lib') -Force
    Write-Host "tovek_ffi.lib updated"
}
finally {
    Pop-Location
}
