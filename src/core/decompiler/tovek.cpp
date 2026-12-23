#include "core/decompiler/tovek.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>

extern "C"
{
    uint8_t* orion_tovek_decompile(const uint8_t* bytecode, size_t bytecode_len, uint8_t encode_key,
                                   const uint8_t* script_name, size_t script_name_len, const uint8_t* flags,
                                   size_t flags_len, int dont_reuse_var, size_t* out_len, int* out_status);
    void orion_tovek_free(uint8_t* ptr, size_t len);
}

namespace Miscellaneous
{
namespace Tovek
{
namespace
{
std::string LowerAscii(std::string value)
{
    for (char& c : value)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return value;
}

bool ParseBoolHeader(const std::string& raw, bool& value)
{
    std::string s = raw;
    s.erase(std::remove_if(s.begin(), s.end(), [](unsigned char c) { return std::isspace(c) != 0; }), s.end());
    s = LowerAscii(std::move(s));
    if (s == "1" || s == "true" || s == "yes" || s == "on")
    {
        value = true;
        return true;
    }
    if (s == "0" || s == "false" || s == "no" || s == "off")
    {
        value = false;
        return true;
    }
    return false;
}

std::string CallTovek(const std::string& payload, const std::string& scriptName, unsigned encodeKey,
                      const std::string& flags, bool dontReuseVar, int& status)
{
    size_t outLen = 0;
    int outStatus = 0;
    const uint8_t* namePtr = scriptName.empty() ? nullptr : reinterpret_cast<const uint8_t*>(scriptName.data());
    const uint8_t* flagsPtr = flags.empty() ? nullptr : reinterpret_cast<const uint8_t*>(flags.data());
    uint8_t* result = orion_tovek_decompile(reinterpret_cast<const uint8_t*>(payload.data()), payload.size(),
                                            static_cast<uint8_t>(encodeKey), namePtr, scriptName.size(), flagsPtr,
                                            flags.size(), dontReuseVar ? 1 : 0, &outLen, &outStatus);
    status = outStatus;
    if (!result)
    {
        status = -1;
        return "decompiler returned no result";
    }
    std::string output;
    if (outLen > 0)
        output.assign(reinterpret_cast<const char*>(result), outLen);
    orion_tovek_free(result, outLen);
    return output;
}
} // namespace

std::string Request(const std::string& bytecode, const std::string& scriptName, int& status,
                    const std::unordered_map<std::string, std::string>& extraHeaders)
{
    status = 0;
    if (bytecode.empty())
    {
        status = -1;
        return "empty bytecode";
    }

    std::string flags;
    bool dontReuseVar = false;
    for (const auto& [rawName, value] : extraHeaders)
    {
        const std::string name = LowerAscii(rawName);
        if (name == "x-decompile-flags")
        {
            flags = value;
        }
        else if (name == "x-dont-reuse-var")
        {
            bool parsed = false;
            if (!ParseBoolHeader(value, parsed))
            {
                status = 400;
                return "x-dont-reuse-var must be a boolean (true/false)";
            }
            dontReuseVar = dontReuseVar || parsed;
        }
    }

    std::string result;
    int finalStatus = 0;
    bool done = false;
    std::string shapeError;
    int shapeErrorStatus = 0;
    auto tryVariant = [&](const std::string& payload, unsigned encodeKey)
    {
        if (done)
            return;
        int attemptStatus = 0;
        std::string body = CallTovek(payload, scriptName, encodeKey, flags, dontReuseVar, attemptStatus);
        if (attemptStatus == 200)
        {
            done = true;
            finalStatus = 200;
            result = std::move(body);
            return;
        }
        if (attemptStatus == 400 && body.find("deserialize") != std::string::npos)
        {
            if (shapeError.empty())
            {
                shapeError = std::move(body);
                shapeErrorStatus = attemptStatus;
            }
            return;
        }
        done = true;
        finalStatus = attemptStatus;
        result = std::move(body);
    };

    // 1. as stored by Roblox (opcode-encoded, key 203), then plain.
    tryVariant(bytecode, kEncodeKey);
    tryVariant(bytecode, 1);
    // 2. Byte 0 of a fetched script gets rewritten to the executor's compiler
    // version before it reaches us, which desyncs a v10-v14 chunk. Restoring it
    // is a one-byte fix, so sweep every version the lifter understands.
    if (!done && !shapeError.empty())
    {
        const unsigned char original = static_cast<unsigned char>(bytecode[0]);
        for (const unsigned encodeKey : {kEncodeKey, 1u})
        {
            for (unsigned char version = kMinVersion; version <= kMaxVersion; ++version)
            {
                if (version == original)
                    continue;
                std::string fixed = bytecode;
                fixed[0] = static_cast<char>(version);
                tryVariant(fixed, encodeKey);
                if (done)
                    break;
            }
            if (done)
                break;
        }
    }
    if (!done)
    {
        finalStatus = shapeErrorStatus;
        result = shapeError;
    }
    status = finalStatus;
    return result;
}
} // namespace Tovek
} // namespace Miscellaneous
