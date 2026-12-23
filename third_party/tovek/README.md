# Tovek V3 (vendored)

Source: https://github.com/Kiet1308/Tovek (commit 1e6f34616cc8b9e8e78726b31e4b8d7dadd3d2a3, V3 Beta).
License: MIT, see LICENSE.txt.

Only the crates needed by the embedded decompiler (`ast`, `cfg`, `luau-lifter`,
`restructure`) and the `tovek-ffi` static-library wrapper are vendored. The
prebuilt `tovek_ffi.lib` is linked directly into `Module.dll`; there is no
separate decompiler executable or HTTP server.

Rebuild the static library after changing Tovek or the wrapper:

```powershell
powershell -ExecutionPolicy Bypass -File toolsuild_tovek.ps1
```

The script uses the pinned nightly toolchain from `rust-toolchain.toml`.
