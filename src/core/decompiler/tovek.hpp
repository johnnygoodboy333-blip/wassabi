#pragma once

#include <string>
#include <unordered_map>

namespace Miscellaneous
{
namespace Tovek
{
// Roblox client bytecode: opcodes are stored multiplied by the inverse of this
// key, and the embedded Tovek lifter decodes with it unless told otherwise.
inline constexpr unsigned kEncodeKey = 203;
// Bytecode versions the lifter parses (4..=14).
inline constexpr unsigned char kMinVersion = 4;
inline constexpr unsigned char kMaxVersion = 14;

// Decompiles raw Luau bytecode directly through the Tovek static library
// linked into Module.dll. No helper process, port or HTTP server is used.
// status: 200 = source in the return value, 400 = rejected input / invalid
// options, 500 = internal panic caught by the FFI wrapper, -1 = empty input.
// extraHeaders accepts the same option names the old local server did:
// x-decompile-flags (Tovek EngineOptions flag list or numeric mask) and
// x-dont-reuse-var.
std::string Request(const std::string& bytecode, const std::string& scriptName, int& status,
                    const std::unordered_map<std::string, std::string>& extraHeaders = {});
} // namespace Tovek
} // namespace Miscellaneous
