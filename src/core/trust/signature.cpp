#include "core/trust/signature.hpp"

#include "core/diagnostics/health.hpp"
#include "core/diagnostics/log.hpp"
#include "core/module_info.hpp"
#include "core/trust/build_identity.hpp"
#include "core/trust/orion_pubkey.hpp"

#include <Windows.h>

#include <bcrypt.h>
#include <mbedtls/md.h>
#include <mbedtls/pk.h>
#include <nlohmann/json.hpp>

#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#pragma comment(lib, "bcrypt.lib")

namespace Signature
{
namespace
{
bool HexToBytes(const std::string& hex, std::string& out)
{
    if (hex.empty() || (hex.size() % 2) != 0)
        return false;
    out.clear();
    out.reserve(hex.size() / 2);
    auto nibble = [](char c) -> int
    {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < hex.size(); i += 2)
    {
        const int hi = nibble(hex[i]);
        const int lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0)
            return false;
        out.push_back(static_cast<char>((hi << 4) | lo));
    }
    return true;
}

std::string BytesToLowerHex(const unsigned char* data, size_t size)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(size * 2);
    for (size_t i = 0; i < size; ++i)
    {
        out.push_back(kHex[(data[i] >> 4) & 0xF]);
        out.push_back(kHex[data[i] & 0xF]);
    }
    return out;
}

bool Sha256Hex(const std::string& bytes, std::string& outHex)
{
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
        return false;

    bool ok = false;
    DWORD hashLen = 0;
    DWORD cbData = 0;
    if (BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashLen), sizeof(hashLen), &cbData, 0) ==
            0 &&
        hashLen == 32 && BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0)
    {
        if (BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<char*>(bytes.data())),
                           static_cast<ULONG>(bytes.size()), 0) == 0)
        {
            std::array<unsigned char, 32> digest{};
            if (BCryptFinishHash(hash, digest.data(), hashLen, 0) == 0)
            {
                outHex = BytesToLowerHex(digest.data(), digest.size());
                ok = true;
            }
        }
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

bool ReadWholeFile(const std::filesystem::path& path, std::string& out)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in)
        return false;
    const auto size = in.tellg();
    if (size < 0)
        return false;
    out.assign(static_cast<size_t>(size), '\0');
    in.seekg(0);
    if (size == 0)
        return true;
    return static_cast<bool>(in.read(out.data(), size));
}

std::filesystem::path CurrentModulePath()
{
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&CurrentModulePath), &mod) ||
        !mod)
        return {};
    wchar_t buf[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameW(mod, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH)
        return {};
    return std::filesystem::path(std::wstring(buf, len));
}

bool PublicKeyConfigured()
{
    return OrionTrust::PublicKeyPem[0] != '\0' &&
           std::string(OrionTrust::PublicKeyPem).find("BEGIN PUBLIC KEY") != std::string::npos;
}
} // namespace

bool ParseSidecar(const std::string& jsonText, std::string& outSha256, std::string& outSignatureHex,
                  std::string& outBuildId, std::string& outBrandId, std::string& outError)
{
    try
    {
        const auto doc = nlohmann::json::parse(jsonText);
        if (!doc.is_object())
        {
            outError = "sidecar is not an object";
            return false;
        }
        const std::string algorithm = doc.value("algorithm", "");
        if (algorithm != "ecdsa-p256-sha256")
        {
            outError = "unsupported signature algorithm";
            return false;
        }
        outSha256 = doc.value("sha256", "");
        outSignatureHex = doc.value("signature", "");
        outBuildId = doc.value("build_id", "");
        outBrandId = doc.value("brand_id", "");
        if (outSha256.size() != 64 || outSignatureHex.empty())
        {
            outError = "sidecar missing sha256/signature";
            return false;
        }
        for (char& c : outSha256)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return true;
    }
    catch (const std::exception& ex)
    {
        outError = ex.what();
        return false;
    }
}

bool VerifyDigestHex(const std::string& sha256Hex, const std::string& signatureHex)
{
    std::string hashBytes;
    std::string sigBytes;
    if (!HexToBytes(sha256Hex, hashBytes) || hashBytes.size() != 32)
        return false;
    if (!HexToBytes(signatureHex, sigBytes) || sigBytes.empty())
        return false;
    if (!PublicKeyConfigured())
        return false;

    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    int parseResult = mbedtls_pk_parse_public_key(&pk, reinterpret_cast<const unsigned char*>(OrionTrust::PublicKeyPem),
                                                  std::strlen(OrionTrust::PublicKeyPem) + 1);
    bool ok = false;
    if (parseResult == 0)
    {
        ok = mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, reinterpret_cast<const unsigned char*>(hashBytes.data()),
                               hashBytes.size(), reinterpret_cast<const unsigned char*>(sigBytes.data()),
                               sigBytes.size()) == 0;
    }
    mbedtls_pk_free(&pk);
    return ok;
}

VerificationResult VerifyFileWithSidecar(const std::string& fileBytes, const std::string& sidecarText)
{
    VerificationResult result;
    result.configured = PublicKeyConfigured();
    if (!result.configured)
    {
        result.reason = "public key not configured";
        return result;
    }
    if (sidecarText.empty())
    {
        result.reason = "sidecar not found";
        return result;
    }
    result.sidecarFound = true;

    std::string sidecarSha;
    std::string sidecarSig;
    std::string sidecarBuildId;
    std::string sidecarBrandId;
    std::string error;
    if (!ParseSidecar(sidecarText, sidecarSha, sidecarSig, sidecarBuildId, sidecarBrandId, error))
    {
        result.reason = error;
        return result;
    }
    result.buildId = sidecarBuildId;
    result.brandId = sidecarBrandId;
    if (!sidecarBrandId.empty() && sidecarBrandId != BuildIdentity::BrandId())
    {
        result.reason = "brand mismatch";
        return result;
    }

    std::string actualSha;
    if (!Sha256Hex(fileBytes, actualSha))
    {
        result.reason = "sha256 failed";
        return result;
    }
    result.sha256 = actualSha;
    if (actualSha != sidecarSha)
    {
        result.reason = "sha256 mismatch";
        return result;
    }
    if (!VerifyDigestHex(actualSha, sidecarSig))
    {
        result.reason = "signature invalid";
        return result;
    }
    result.valid = true;
    result.reason = "ok";
    return result;
}

void StartBackgroundVerify()
{
    if (!PublicKeyConfigured())
        return;

    std::thread(
        []()
        {
            try
            {
                if (!BuildIdentity::Anchors::Signature())
                {
                    LOG_ERROR("Signature", "Watermark signature anchor failed; marking build tampered");
                    BuildIdentity::SetSignatureStatus(BuildIdentity::TrustStatus::Tampered);
                    Health::SetState(Health::State::Degraded, "watermark signature anchor failed");
                    return;
                }
                const std::filesystem::path dllPath = CurrentModulePath();
                if (dllPath.empty())
                {
                    // Manual-mapped loads have no module entry on disk to verify.
                    LOG_INFO("Signature", "Module path unavailable (manual map); skipping signature verification");
                    return;
                }
                const std::filesystem::path sidecarPath = dllPath.wstring() + L".sig";

                std::string dllBytes;
                if (!ReadWholeFile(dllPath, dllBytes))
                {
                    LOG_WARN("Signature", "Could not read module file for verification");
                    return;
                }
                std::string sidecarText;
                const bool hasSidecar = ReadWholeFile(sidecarPath, sidecarText);
                if (!hasSidecar)
                {
                    LOGF("Signature", "No sidecar signature at %s; running unsigned", sidecarPath.string().c_str());
                    return;
                }

                const VerificationResult result = VerifyFileWithSidecar(dllBytes, sidecarText);
                if (!result.valid)
                {
                    LOG_ERROR("Signature", "Module signature verification failed: %s", result.reason.c_str());
                    BuildIdentity::SetSignatureStatus(BuildIdentity::TrustStatus::Tampered);
                    Health::SetState(Health::State::Degraded, "module signature invalid");
                    return;
                }
                if (!result.buildId.empty() && result.buildId != BuildIdentity::BuildId())
                {
                    LOG_ERROR("Signature", "Signature build_id mismatch (sidecar=%s local=%s)", result.buildId.c_str(),
                              BuildIdentity::BuildId().c_str());
                    BuildIdentity::SetSignatureStatus(BuildIdentity::TrustStatus::Tampered);
                    Health::SetState(Health::State::Degraded, "signature build id mismatch");
                    return;
                }
                LOG_INFO("Signature", "Module release signature verified; official build");
                BuildIdentity::SetSignatureStatus(BuildIdentity::TrustStatus::Official);
            }
            catch (...)
            {
                LOG_ERROR("Signature", "Unhandled exception during module verification");
            }
        })
        .detach();
}
} // namespace Signature
