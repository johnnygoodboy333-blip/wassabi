#pragma once

#include "core/roblox/security/xorstr.hpp"

#ifndef ORION_VERSION
#define ORION_VERSION "1.5.10"
#endif

namespace ModuleInfo
{
// Executor & branding identity
inline const char* ExecutorName = XORSTR_STATIC("SherSploitt");
inline constexpr const wchar_t* ExecutorNameW = L"SherSploitt";
inline const char* BrandTitle = XORSTR_STATIC("SHERSPLOITT");
inline constexpr const char* Version = ORION_VERSION;
inline constexpr const char* VersionLabel = "v" ORION_VERSION;

// Roblox client this offset set was dumped against (see offsets/client.hpp).
// VersionGuard compares RobloxPlayerBeta.exe's file version against this value
// before the scheduler initializes the game environment.
inline constexpr const char* SupportedClientVersion = "0.751.0.7511602";
inline constexpr const char* SupportedClientTag = "version-c1f9d027352b4852";

// Build & release artifacts
inline constexpr const char* ModuleAssetName = "Module.dll";
inline constexpr const wchar_t* ModuleFileNameW = L"Module.dll";
inline constexpr const char* DecompilerAssetName = "decompiler.exe";
inline constexpr const wchar_t* DecompilerFileNameW = L"decompiler.exe";
inline constexpr const char* ChecksumsAssetName = "SHA256SUMS.txt";

// Auto-update configuration
inline const char* RepoSlug = XORSTR_STATIC("johnnygoodboy333-blip/wassabi");
inline const char* AutoUpdateUrl =
    XORSTR_STATIC("https://api.github.com/repos/johnnygoodboy333-blip/wassabi/releases/latest");
inline const char* UpdaterUserAgent = XORSTR_STATIC("SherSploitt-Updater");

// HTTP identity headers
inline const char* ExecutorUserAgent = XORSTR_STATIC("SherSploitt/1.0");
inline const char* FingerprintHeader = XORSTR_STATIC("SherSploitt-Fingerprint");
inline const char* UserIdentifierHeader = XORSTR_STATIC("SherSploitt-User-Identifier");

// Local services & endpoints
inline constexpr const char* CommHost = "127.0.0.1";
inline constexpr const char* CommPort = "6969";
inline constexpr const char* DecompilerUrl = "http://127.0.0.1:3000/decompile/raw";
inline constexpr const char* DecompilerProbeUrl = "http://127.0.0.1:3000/";

// Environment & paths
// Name of the shared data folder (Roblox/Versions/<DataDirName>: Workspace, Scripts, settings). Kept separate from
// ExecutorName on purpose.
inline const char* DataDirName = XORSTR_STATIC("shersploitt.gg");
inline const char* HiddenGuiName = XORSTR_STATIC("SherSploittHiddenGui");
inline constexpr const char* WorkspaceSubdir = "workspace";
inline constexpr const char* AutoExecSubdir = "autoexec";
} // namespace ModuleInfo
