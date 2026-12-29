#include "Crypt.hpp"

#include "client/env/env.hpp"
#include "client/env/libs/crypt/helpers/blake2b.hpp"
#include "client/env/libs/crypt/helpers/sha3.hpp"

#include <Windows.h>

#include <bcrypt.h>
#include <lapi.h>
#include <ltable.h>
#include <wincrypt.h>
#include <zstd/zstd.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#pragma comment(lib, "Advapi32.lib")
#pragma comment(lib, "Bcrypt.lib")

namespace sha_detail
{
static const uint64_t K384[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL, 0x3956c25bf348b538ULL,
    0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL, 0xd807aa98a3030242ULL, 0x12835b0145706fbeULL,
    0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL, 0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL,
    0xc19bf174cf692694ULL, 0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL, 0x983e5152ee66dfabULL,
    0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL, 0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL,
    0x06ca6351e003826fULL, 0x142929670a0e6e70ULL, 0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL,
    0x53380d139d95b3dfULL, 0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL, 0xd192e819d6ef5218ULL,
    0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL, 0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL,
    0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL, 0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL,
    0x682e6ff3d6b2b8a3ULL, 0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL, 0xca273eceea26619cULL,
    0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL, 0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL,
    0x113f9804bef90daeULL, 0x1b710b35131c471bULL, 0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL,
    0x431d67c49c100d4cULL, 0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};
inline uint64_t rotr64(uint64_t x, int n)
{
    return (x >> n) | (x << (64 - n));
}
inline uint64_t ch(uint64_t e, uint64_t f, uint64_t g)
{
    return (e & f) ^ (~e & g);
}
inline uint64_t maj(uint64_t a, uint64_t b, uint64_t c)
{
    return (a & b) ^ (a & c) ^ (b & c);
}
inline uint64_t s0(uint64_t a)
{
    return rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
}
inline uint64_t s1(uint64_t e)
{
    return rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
}
inline uint64_t o0(uint64_t w)
{
    return rotr64(w, 1) ^ rotr64(w, 8) ^ (w >> 7);
}
inline uint64_t o1(uint64_t w)
{
    return rotr64(w, 19) ^ rotr64(w, 61) ^ (w >> 6);
}
} // namespace sha_detail

inline std::string sha384(const std::string& msg)
{
    using namespace sha_detail;
    uint64_t h[8] = {
        0xcbbb9d5dc1059ed8ULL, 0x629a292a367cd507ULL, 0x9159015a3070dd17ULL, 0x152fecd8f70e5939ULL,
        0x67332667ffc00b31ULL, 0x8eb44a8768581511ULL, 0xdb0c2e0d64f98fa7ULL, 0x47b5481dbefa4fa4ULL,
    };

    uint64_t bitlen = (uint64_t)msg.size() * 8;
    std::vector<uint8_t> data(msg.begin(), msg.end());
    data.push_back(0x80);
    while (data.size() % 128 != 112)
        data.push_back(0x00);
    for (int i = 7; i >= 0; --i)
        data.push_back(0);
    for (int i = 7; i >= 0; --i)
        data.push_back((uint8_t)(bitlen >> (i * 8)));

    for (size_t chunk = 0; chunk < data.size(); chunk += 128)
    {
        uint64_t w[80] = {};
        for (int i = 0; i < 16; ++i)
        {
            w[i] = 0;
            for (int j = 0; j < 8; ++j)
                w[i] = (w[i] << 8) | data[chunk + i * 8 + j];
        }
        for (int i = 16; i < 80; ++i)
            w[i] = o1(w[i - 2]) + w[i - 7] + o0(w[i - 15]) + w[i - 16];

        uint64_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 80; ++i)
        {
            uint64_t t1 = hh + s1(e) + ch(e, f, g) + K384[i] + w[i];
            uint64_t t2 = s0(a) + maj(a, b, c);
            hh = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
        h[5] += f;
        h[6] += g;
        h[7] += hh;
    }

    char buf[97];
    snprintf(buf, sizeof(buf), ("%016llx%016llx%016llx%016llx%016llx%016llx"), (unsigned long long)h[0],
             (unsigned long long)h[1], (unsigned long long)h[2], (unsigned long long)h[3], (unsigned long long)h[4],
             (unsigned long long)h[5]);
    return std::string(buf);
}

namespace Crypt
{
inline bool random_bytes(std::string& out, size_t size)
{
    out.resize(size);
    HCRYPTPROV provider = 0;
    if (!CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT))
        return false;
    const BOOL ok = CryptGenRandom(provider, static_cast<DWORD>(size), reinterpret_cast<BYTE*>(out.data()));
    CryptReleaseContext(provider, 0);
    return ok != FALSE;
}

inline bool cryptoapi_hash(ALG_ID algorithm, const char* data, size_t size, std::string& out)
{
    HCRYPTPROV provider = 0;
    HCRYPTHASH hashHandle = 0;
    if (!CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT))
        return false;
    bool ok = CryptCreateHash(provider, algorithm, 0, 0, &hashHandle) != FALSE;
    ok = ok && CryptHashData(hashHandle, reinterpret_cast<const BYTE*>(data), static_cast<DWORD>(size), 0) != FALSE;
    DWORD hashSize = 0;
    DWORD hashSizeLength = sizeof(hashSize);
    ok = ok &&
         CryptGetHashParam(hashHandle, HP_HASHSIZE, reinterpret_cast<BYTE*>(&hashSize), &hashSizeLength, 0) != FALSE;
    std::vector<BYTE> digest(hashSize);
    ok = ok && CryptGetHashParam(hashHandle, HP_HASHVAL, digest.data(), &hashSize, 0) != FALSE;
    if (ok)
    {
        static const char* hex = ("0123456789abcdef");
        out.resize(hashSize * 2);
        for (DWORD i = 0; i < hashSize; ++i)
        {
            out[i * 2] = hex[digest[i] >> 4];
            out[i * 2 + 1] = hex[digest[i] & 0x0f];
        }
    }
    if (hashHandle)
        CryptDestroyHash(hashHandle);
    CryptReleaseContext(provider, 0);
    return ok;
}

// AES-CTR is AES-ECB over an incrementing counter block, XORed with the data,
// so encrypt and decrypt are the same call. CryptoAPI only offers CBC/ECB, so
// the counter blocks are encrypted here by hand.
inline bool aes_ctr_crypt(std::string& data, const std::string& key, const std::string& iv)
{
    if (key.size() != 32 || iv.size() < 16)
        return false;

    HCRYPTPROV provider = 0;
    HCRYPTKEY cryptoKey = 0;
    if (!CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT))
        return false;

    struct AesKeyBlob
    {
        BLOBHEADER header;
        DWORD keySize;
        BYTE key[32];
    } blob{};
    blob.header.bType = PLAINTEXTKEYBLOB;
    blob.header.bVersion = CUR_BLOB_VERSION;
    blob.header.aiKeyAlg = CALG_AES_256;
    blob.keySize = 32;
    memcpy(blob.key, key.data(), 32);

    bool ok = CryptImportKey(provider, reinterpret_cast<BYTE*>(&blob), sizeof(blob), 0, 0, &cryptoKey) != FALSE;
    DWORD mode = CRYPT_MODE_ECB;
    ok = ok && CryptSetKeyParam(cryptoKey, KP_MODE, reinterpret_cast<BYTE*>(&mode), 0);

    std::string counter(iv.data(), 16);
    size_t offset = 0;

    while (ok && offset < data.size())
    {
        std::string keystream = counter;
        DWORD length = 16;
        if (!CryptEncrypt(cryptoKey, 0, FALSE, 0, reinterpret_cast<BYTE*>(&keystream[0]), &length, 16) || length != 16)
        {
            ok = false;
            break;
        }

        for (size_t i = 0; i < 16 && offset + i < data.size(); ++i)
            data[offset + i] = (char)(data[offset + i] ^ keystream[i]);

        offset += 16;

        // 128-bit big-endian counter increment
        for (int i = 15; i >= 0; --i)
        {
            if (++reinterpret_cast<unsigned char&>(counter[i]) != 0)
                break;
        }
    }

    if (cryptoKey)
        CryptDestroyKey(cryptoKey);
    CryptReleaseContext(provider, 0);
    return ok;
}

inline bool aes_cbc_crypt(std::string& data, const std::string& key, const std::string& iv, bool encrypting)
{
    if (key.size() != 32 || iv.size() < 16)
        return false;

    HCRYPTPROV provider = 0;
    HCRYPTKEY cryptoKey = 0;
    if (!CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT))
        return false;

    struct AesKeyBlob
    {
        BLOBHEADER header;
        DWORD keySize;
        BYTE key[32];
    } blob{};
    blob.header.bType = PLAINTEXTKEYBLOB;
    blob.header.bVersion = CUR_BLOB_VERSION;
    blob.header.aiKeyAlg = CALG_AES_256;
    blob.keySize = 32;
    memcpy(blob.key, key.data(), 32);

    bool ok = CryptImportKey(provider, reinterpret_cast<BYTE*>(&blob), sizeof(blob), 0, 0, &cryptoKey) != FALSE;
    DWORD mode = CRYPT_MODE_CBC;
    ok = ok && CryptSetKeyParam(cryptoKey, KP_MODE, reinterpret_cast<BYTE*>(&mode), 0);
    ok = ok && CryptSetKeyParam(cryptoKey, KP_IV, reinterpret_cast<const BYTE*>(iv.data()), 0);

    if (ok && encrypting)
    {
        DWORD length = static_cast<DWORD>(data.size());
        DWORD capacity = length + 16;
        data.resize(capacity);
        ok = CryptEncrypt(cryptoKey, 0, TRUE, 0, reinterpret_cast<BYTE*>(data.data()), &length, capacity) != FALSE;
        if (ok)
            data.resize(length);
    }
    else if (ok)
    {
        DWORD length = static_cast<DWORD>(data.size());
        ok = CryptDecrypt(cryptoKey, 0, TRUE, 0, reinterpret_cast<BYTE*>(data.data()), &length) != FALSE;
        if (ok)
            data.resize(length);
    }

    if (cryptoKey)
        CryptDestroyKey(cryptoKey);
    CryptReleaseContext(provider, 0);
    return ok;
}

inline std::string base64_encode_bytes(const uint8_t* data, size_t len)
{
    static const char* alphabet = ("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/");
    std::string out;
    out.reserve(((len + 2) / 3) * 4);

    for (size_t i = 0; i < len; i += 3)
    {
        uint32_t triple = 0;
        int n = 0;

        triple |= uint32_t(data[i]) << 16;
        n = 1;
        if (i + 1 < len)
        {
            triple |= uint32_t(data[i + 1]) << 8;
            n = 2;
        }
        if (i + 2 < len)
        {
            triple |= uint32_t(data[i + 2]);
            n = 3;
        }

        out.push_back(alphabet[(triple >> 18) & 0x3F]);
        out.push_back(alphabet[(triple >> 12) & 0x3F]);
        out.push_back(n >= 2 ? alphabet[(triple >> 6) & 0x3F] : '=');
        out.push_back(n >= 3 ? alphabet[triple & 0x3F] : '=');
    }

    return out;
}

inline bool base64_decode_char(uint8_t& out, char c)
{
    if (c >= 'A' && c <= 'Z')
    {
        out = uint8_t(c - 'A');
        return true;
    }
    if (c >= 'a' && c <= 'z')
    {
        out = uint8_t(c - 'a' + 26);
        return true;
    }
    if (c >= '0' && c <= '9')
    {
        out = uint8_t(c - '0' + 52);
        return true;
    }
    if (c == '+')
    {
        out = 62;
        return true;
    }
    if (c == '/')
    {
        out = 63;
        return true;
    }
    return false;
}

inline bool base64_decode_string(const std::string& in, std::string& out)
{
    out.clear();
    if (in.empty())
        return true;

    if (in.size() % 4 != 0)
        return false;

    out.reserve((in.size() / 4) * 3);

    for (size_t i = 0; i < in.size(); i += 4)
    {
        uint8_t v[4] = {0, 0, 0, 0};
        int pad = 0;

        for (int k = 0; k < 4; k++)
        {
            char c = in[i + k];
            if (c == '=')
            {
                v[k] = 0;
                pad++;
            }
            else
            {
                if (!base64_decode_char(v[k], c))
                    return false;
            }
        }

        uint32_t triple = (uint32_t(v[0]) << 18) | (uint32_t(v[1]) << 12) | (uint32_t(v[2]) << 6) | uint32_t(v[3]);
        out.push_back(char((triple >> 16) & 0xFF));
        if (pad < 2)
            out.push_back(char((triple >> 8) & 0xFF));
        if (pad < 1)
            out.push_back(char(triple & 0xFF));
    }

    return true;
}

inline void lz4_write_len(std::vector<uint8_t>& out, size_t len)
{
    while (len >= 255)
    {
        out.push_back(255);
        len -= 255;
    }
    out.push_back(uint8_t(len));
}

inline std::string lz4_compress_block(const uint8_t* src, size_t srcSize)
{
    const size_t HASH_SIZE = 1u << 16;
    std::vector<int> hash(HASH_SIZE, -1);

    auto read32 = [&](size_t pos) -> uint32_t
    {
        uint32_t v = 0;
        v |= uint32_t(src[pos + 0]) << 0;
        v |= uint32_t(src[pos + 1]) << 8;
        v |= uint32_t(src[pos + 2]) << 16;
        v |= uint32_t(src[pos + 3]) << 24;
        return v;
    };

    auto hash32 = [&](uint32_t v) -> size_t { return (v * 2654435761u) >> (32 - 16); };

    std::vector<uint8_t> out;
    out.reserve(srcSize + srcSize / 8 + 16);

    size_t anchor = 0;
    size_t i = 0;

    while (i + 4 <= srcSize)
    {
        uint32_t seq = read32(i);
        size_t h = hash32(seq);
        int ref = hash[h];
        hash[h] = int(i);

        bool match = false;
        size_t matchPos = 0;

        if (ref >= 0)
        {
            size_t r = size_t(ref);
            if (i > r && (i - r) <= 0xFFFF)
            {
                if (r + 4 <= srcSize && read32(r) == seq)
                {
                    match = true;
                    matchPos = r;
                }
            }
        }

        if (!match)
        {
            i++;
            continue;
        }

        size_t litLen = i - anchor;
        size_t mLen = 4;
        while (i + mLen < srcSize && matchPos + mLen < srcSize && src[i + mLen] == src[matchPos + mLen])
            mLen++;

        uint8_t token = 0;
        uint8_t litNib = uint8_t((std::min)(litLen, size_t(15)));
        uint8_t matchNib = uint8_t((std::min)(mLen - 4, size_t(15)));
        token = uint8_t((litNib << 4) | matchNib);
        out.push_back(token);

        if (litLen >= 15)
            lz4_write_len(out, litLen - 15);

        out.insert(out.end(), src + anchor, src + i);

        uint16_t offset = uint16_t(i - matchPos);
        out.push_back(uint8_t(offset & 0xFF));
        out.push_back(uint8_t((offset >> 8) & 0xFF));

        if (mLen - 4 >= 15)
            lz4_write_len(out, (mLen - 4) - 15);

        i += mLen;
        anchor = i;

        if (i + 4 <= srcSize)
        {
            size_t end = (std::min)(i, srcSize - 4);
            for (size_t p = i - mLen + 1; p <= end; p++)
            {
                size_t hh = hash32(read32(p));
                hash[hh] = int(p);
            }
        }
    }

    if (anchor < srcSize)
    {
        size_t litLen = srcSize - anchor;
        uint8_t token = uint8_t(((std::min)(litLen, size_t(15)) << 4) | 0);
        out.push_back(token);
        if (litLen >= 15)
            lz4_write_len(out, litLen - 15);
        out.insert(out.end(), src + anchor, src + srcSize);
    }

    return std::string(reinterpret_cast<const char*>(out.data()), out.size());
}

inline bool lz4_read_len(const uint8_t* in, size_t inSize, size_t& ip, size_t& len)
{
    size_t s = 0;
    while (true)
    {
        if (ip >= inSize)
            return false;
        uint8_t v = in[ip++];
        s += v;
        if (v != 255)
            break;
    }
    len += s;
    return true;
}

inline bool lz4_decompress_block(const uint8_t* in, size_t inSize, std::string& out)
{
    constexpr size_t kMaxLz4Output = 256u * 1024u * 1024u;
    std::vector<uint8_t> dst;
    const size_t reserveCap = 16u * 1024u * 1024u;
    dst.reserve(inSize <= reserveCap / 3 ? inSize * 3 : reserveCap);

    size_t ip = 0;
    while (ip < inSize)
    {
        uint8_t token = in[ip++];
        size_t litLen = (token >> 4) & 0xF;
        size_t matchLen = (token & 0xF);

        if (litLen == 15)
        {
            if (!lz4_read_len(in, inSize, ip, litLen))
                return false;
        }

        if (litLen > inSize - ip || litLen > kMaxLz4Output - dst.size())
            return false;

        dst.insert(dst.end(), in + ip, in + ip + litLen);
        ip += litLen;

        if (ip >= inSize)
            break;

        if (inSize - ip < 2)
            return false;

        uint16_t offset = uint16_t(in[ip]) | (uint16_t(in[ip + 1]) << 8);
        ip += 2;
        if (offset == 0 || offset > dst.size())
            return false;

        matchLen += 4;
        if ((token & 0xF) == 15)
        {
            if (!lz4_read_len(in, inSize, ip, matchLen))
                return false;
        }
        if (matchLen > kMaxLz4Output - dst.size())
            return false;

        size_t start = dst.size() - offset;
        for (size_t k = 0; k < matchLen; k++)
            dst.push_back(dst[start + k]);
    }

    out.assign(reinterpret_cast<const char*>(dst.data()), dst.size());
    return true;
}

inline int base64encode(lua_State* L)
{
    size_t len = 0;
    const char* data = luaL_checklstring(L, 1, &len);
    std::string out = base64_encode_bytes(reinterpret_cast<const uint8_t*>(data), len);
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

inline int base64decode(lua_State* L)
{
    size_t len = 0;
    const char* data = luaL_checklstring(L, 1, &len);
    std::string decoded;
    if (!base64_decode_string(std::string(data, len), decoded))
        luaL_error(L, ("invalid base64"));
    lua_pushlstring(L, decoded.data(), decoded.size());
    return 1;
}

inline int base64_encode(lua_State* L)
{
    return base64encode(L);
}

inline int base64_decode(lua_State* L)
{
    return base64decode(L);
}

inline int generatebytes(lua_State* L)
{
    const int size = luaL_checkinteger(L, 1);
    if (size < 0 || size > 512)
        luaL_argerror(L, 1, ("size must be between 0 and 512"));
    std::string bytes;
    if (!random_bytes(bytes, static_cast<size_t>(size)))
        luaL_error(L, ("failed to generate secure random bytes"));
    const std::string encoded = base64_encode_bytes(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
    lua_pushlstring(L, encoded.data(), encoded.size());
    return 1;
}

inline int generatekey(lua_State* L)
{
    lua_pushinteger(L, 32);
    return generatebytes(L);
}

enum class AesMode
{
    CBC,
    ECB,
    CTR,
    CFB,
    OFB,
    GCM,
    Unknown
};

inline AesMode parse_aes_mode(const char* mode)
{
    if (!mode || !mode[0])
        return AesMode::CBC;
    if (_strnicmp(mode, "AES-", 4) == 0 || _strnicmp(mode, "AES_", 4) == 0)
        mode += 4;
    if (_stricmp(mode, "CBC") == 0)
        return AesMode::CBC;
    if (_stricmp(mode, "ECB") == 0)
        return AesMode::ECB;
    if (_stricmp(mode, "CTR") == 0)
        return AesMode::CTR;
    if (_stricmp(mode, "CFB") == 0)
        return AesMode::CFB;
    if (_stricmp(mode, "OFB") == 0)
        return AesMode::OFB;
    if (_stricmp(mode, "GCM") == 0)
        return AesMode::GCM;
    return AesMode::Unknown;
}

inline bool bcrypt_aes_ecb_block(BCRYPT_KEY_HANDLE hKey, const uint8_t in[16], uint8_t out[16])
{
    ULONG cbResult = 0;
    uint8_t tmp[16];
    memcpy(tmp, in, 16);
    NTSTATUS st = BCryptEncrypt(hKey, tmp, 16, nullptr, nullptr, 0, out, 16, &cbResult, 0);
    return BCRYPT_SUCCESS(st) && cbResult == 16;
}

inline bool aes_crypt_bcrypt(AesMode mode, std::string& data, const std::string& key, const std::string& iv,
                             bool encrypting)
{
    if (key.size() != 16 && key.size() != 24 && key.size() != 32)
        return false;

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_AES_ALGORITHM, nullptr, 0)))
        return false;

    auto cleanup = [&]()
    {
        if (hKey)
            BCryptDestroyKey(hKey);
        if (hAlg)
            BCryptCloseAlgorithmProvider(hAlg, 0);
    };

    const wchar_t* chainMode = BCRYPT_CHAIN_MODE_ECB;
    if (mode == AesMode::CBC)
        chainMode = BCRYPT_CHAIN_MODE_CBC;
    else if (mode == AesMode::GCM)
        chainMode = BCRYPT_CHAIN_MODE_GCM;

    if (!BCRYPT_SUCCESS(BCryptSetProperty(hAlg, BCRYPT_CHAINING_MODE,
                                          reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(chainMode)),
                                          static_cast<ULONG>((wcslen(chainMode) + 1) * sizeof(wchar_t)), 0)))
    {
        cleanup();
        return false;
    }

    if (!BCRYPT_SUCCESS(BCryptGenerateSymmetricKey(hAlg, &hKey, nullptr, 0,
                                                   reinterpret_cast<PUCHAR>(const_cast<char*>(key.data())),
                                                   static_cast<ULONG>(key.size()), 0)))
    {
        cleanup();
        return false;
    }

    bool ok = false;
    if (mode == AesMode::CBC || mode == AesMode::ECB)
    {
        std::vector<uint8_t> ivBuf;
        PUCHAR pIv = nullptr;
        ULONG cbIv = 0;
        if (mode == AesMode::CBC)
        {
            if (iv.size() < 16)
            {
                cleanup();
                return false;
            }
            ivBuf.assign(iv.begin(), iv.begin() + 16);
            pIv = ivBuf.data();
            cbIv = 16;
        }

        ULONG cbResult = 0;
        std::vector<uint8_t> out(data.size() + 32);
        NTSTATUS st = 0;
        if (encrypting)
        {
            st = BCryptEncrypt(hKey, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
                               static_cast<ULONG>(data.size()), nullptr, pIv, cbIv, out.data(),
                               static_cast<ULONG>(out.size()), &cbResult, BCRYPT_BLOCK_PADDING);
        }
        else
        {
            st = BCryptDecrypt(hKey, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
                               static_cast<ULONG>(data.size()), nullptr, pIv, cbIv, out.data(),
                               static_cast<ULONG>(out.size()), &cbResult, BCRYPT_BLOCK_PADDING);
        }
        ok = BCRYPT_SUCCESS(st);
        if (ok)
            data.assign(reinterpret_cast<const char*>(out.data()), cbResult);
    }
    else if (mode == AesMode::GCM)
    {
        // Standard AES-GCM uses a 12-byte nonce and a 16-byte authentication tag appended to ciphertext.
        if (iv.size() < 12)
        {
            cleanup();
            return false;
        }
        const ULONG nonceLen = (iv.size() >= 12) ? 12 : static_cast<ULONG>(iv.size());
        uint8_t tag[16] = {};
        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO authInfo;
        BCRYPT_INIT_AUTH_MODE_INFO(authInfo);
        authInfo.pbNonce = reinterpret_cast<PUCHAR>(const_cast<char*>(iv.data()));
        authInfo.cbNonce = nonceLen;
        authInfo.pbTag = tag;
        authInfo.cbTag = sizeof(tag);

        if (encrypting)
        {
            std::vector<uint8_t> out(data.size());
            ULONG cbResult = 0;
            NTSTATUS st =
                BCryptEncrypt(hKey, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
                              static_cast<ULONG>(data.size()), &authInfo, nullptr, 0,
                              out.empty() ? nullptr : out.data(), static_cast<ULONG>(out.size()), &cbResult, 0);
            ok = BCRYPT_SUCCESS(st);
            if (ok)
            {
                std::string combined;
                combined.reserve(cbResult + sizeof(tag));
                if (cbResult > 0)
                    combined.append(reinterpret_cast<const char*>(out.data()), cbResult);
                combined.append(reinterpret_cast<const char*>(tag), sizeof(tag));
                data = std::move(combined);
            }
        }
        else
        {
            if (data.size() < sizeof(tag))
            {
                cleanup();
                return false;
            }
            const size_t ctLen = data.size() - sizeof(tag);
            memcpy(tag, data.data() + ctLen, sizeof(tag));
            std::vector<uint8_t> out(ctLen);
            ULONG cbResult = 0;
            NTSTATUS st = BCryptDecrypt(
                hKey, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())), static_cast<ULONG>(ctLen), &authInfo,
                nullptr, 0, out.empty() ? nullptr : out.data(), static_cast<ULONG>(out.size()), &cbResult, 0);
            ok = BCRYPT_SUCCESS(st);
            if (ok)
                data.assign(reinterpret_cast<const char*>(out.data()), cbResult);
        }
    }
    else if (mode == AesMode::CTR || mode == AesMode::CFB || mode == AesMode::OFB)
    {
        uint8_t state[16] = {};
        const size_t copyLen = (std::min)(iv.size(), size_t(16));
        if (copyLen == 0)
        {
            cleanup();
            return false;
        }
        memcpy(state, iv.data(), copyLen);

        ok = true;
        uint8_t ks[16] = {};
        for (size_t offset = 0; offset < data.size(); offset += 16)
        {
            if (!bcrypt_aes_ecb_block(hKey, state, ks))
            {
                ok = false;
                break;
            }
            const size_t blockLen = (std::min)(size_t(16), data.size() - offset);
            if (mode == AesMode::CTR)
            {
                for (size_t i = 0; i < blockLen; ++i)
                    data[offset + i] = static_cast<char>(static_cast<uint8_t>(data[offset + i]) ^ ks[i]);
                for (int i = 15; i >= 0; --i)
                {
                    if (++state[i] != 0)
                        break;
                }
            }
            else if (mode == AesMode::OFB)
            {
                for (size_t i = 0; i < blockLen; ++i)
                    data[offset + i] = static_cast<char>(static_cast<uint8_t>(data[offset + i]) ^ ks[i]);
                memcpy(state, ks, 16);
            }
            else // CFB-128
            {
                uint8_t nextState[16] = {};
                for (size_t i = 0; i < blockLen; ++i)
                {
                    const uint8_t inByte = static_cast<uint8_t>(data[offset + i]);
                    const uint8_t outByte = inByte ^ ks[i];
                    data[offset + i] = static_cast<char>(outByte);
                    nextState[i] = encrypting ? outByte : inByte;
                }
                memcpy(state, nextState, 16);
            }
        }
    }

    cleanup();
    return ok;
}

inline int crypt_encrypt(lua_State* L)
{
    size_t dataLength = 0, keyLength = 0;
    const char* rawData = luaL_checklstring(L, 1, &dataLength);
    const char* encodedKey = luaL_checklstring(L, 2, &keyLength);
    const char* modeStr = luaL_optstring(L, 4, ("CBC"));
    const AesMode mode = parse_aes_mode(modeStr);
    if (mode == AesMode::Unknown)
        luaL_argerror(L, 4, ("unsupported cipher mode"));

    std::string key;
    if (!base64_decode_string(std::string(encodedKey, keyLength), key) || key.size() != 32)
        luaL_argerror(L, 2, ("key must be a base64 encoded 32-byte AES key"));

    const size_t defaultIvLen = (mode == AesMode::GCM) ? 12 : 16;
    std::string iv;
    if (lua_isnoneornil(L, 3))
    {
        if (!random_bytes(iv, defaultIvLen))
            luaL_error(L, ("failed to generate an IV"));
    }
    else
    {
        size_t ivLength = 0;
        const char* encodedIv = luaL_checklstring(L, 3, &ivLength);
        if (!base64_decode_string(std::string(encodedIv, ivLength), iv))
            luaL_argerror(L, 3, ("IV is not valid base64"));
        if (mode != AesMode::ECB && iv.size() < (mode == AesMode::GCM ? 12 : 16))
        {
            if (mode == AesMode::CTR || mode == AesMode::CFB || mode == AesMode::OFB)
            {
                if (iv.empty())
                    luaL_argerror(L, 3, ("IV cannot be empty"));
            }
            else
            {
                luaL_argerror(L, 3, ("IV is too short for the selected mode"));
            }
        }
    }

    std::string encrypted(rawData, dataLength);
    if (!aes_crypt_bcrypt(mode, encrypted, key, iv, true))
        luaL_error(L, ("AES encryption failed"));

    const std::string encoded =
        base64_encode_bytes(reinterpret_cast<const uint8_t*>(encrypted.data()), encrypted.size());
    const std::string encodedIv = base64_encode_bytes(reinterpret_cast<const uint8_t*>(iv.data()), iv.size());
    lua_pushlstring(L, encoded.data(), encoded.size());
    lua_pushlstring(L, encodedIv.data(), encodedIv.size());
    return 2;
}

inline int crypt_decrypt(lua_State* L)
{
    size_t encryptedLength = 0, keyLength = 0, ivLength = 0;
    const char* encodedData = luaL_checklstring(L, 1, &encryptedLength);
    const char* encodedKey = luaL_checklstring(L, 2, &keyLength);
    const char* modeStr = luaL_optstring(L, 4, ("CBC"));
    const AesMode mode = parse_aes_mode(modeStr);
    if (mode == AesMode::Unknown)
        luaL_argerror(L, 4, ("unsupported cipher mode"));

    std::string encrypted, key, iv;
    if (!base64_decode_string(std::string(encodedData, encryptedLength), encrypted))
        luaL_argerror(L, 1, ("encrypted data is not valid base64"));
    if (!base64_decode_string(std::string(encodedKey, keyLength), key) || key.size() != 32)
        luaL_argerror(L, 2, ("key must be a base64 encoded 32-byte AES key"));

    if (!lua_isnoneornil(L, 3))
    {
        const char* encodedIv = luaL_checklstring(L, 3, &ivLength);
        if (ivLength > 0 && !base64_decode_string(std::string(encodedIv, ivLength), iv))
            luaL_argerror(L, 3, ("IV is not valid base64"));
    }

    if (mode != AesMode::ECB)
    {
        const size_t minIv = (mode == AesMode::GCM) ? 12 : ((mode == AesMode::CBC) ? 16 : 1);
        if (iv.size() < minIv)
            luaL_argerror(L, 3, ("IV is too short for the selected mode"));
    }

    if (!aes_crypt_bcrypt(mode, encrypted, key, iv, false))
        luaL_error(L, ("AES decryption failed"));
    lua_pushlstring(L, encrypted.data(), encrypted.size());
    return 1;
}

inline bool software_sha3(const char* variant, const char* data, size_t dataLen, std::string& out)
{
    if (strcmp(variant, ("224")) == 0)
        out = sha3_impl::sha3(224, data, dataLen);
    else if (strcmp(variant, ("256")) == 0)
        out = sha3_impl::sha3(256, data, dataLen);
    else if (strcmp(variant, ("384")) == 0)
        out = sha3_impl::sha3(384, data, dataLen);
    else if (strcmp(variant, ("512")) == 0)
        out = sha3_impl::sha3(512, data, dataLen);
    else
        return false;
    return true;
}

inline std::string bytes_to_hex(const uint8_t* data, size_t len)
{
    static const char* hex = ("0123456789abcdef");
    std::string out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; ++i)
    {
        out[i * 2] = hex[data[i] >> 4];
        out[i * 2 + 1] = hex[data[i] & 0x0f];
    }
    return out;
}

inline bool hex_to_bytes(const std::string& hex, std::vector<uint8_t>& out)
{
    if (hex.size() % 2 != 0)
        return false;
    out.clear();
    out.resize(hex.size() / 2);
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
    for (size_t i = 0; i < out.size(); ++i)
    {
        const int hi = nibble(hex[i * 2]);
        const int lo = nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0)
            return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

inline bool raw_hash_algorithm(const char* algorithm, const char* data, size_t dataLength, std::vector<uint8_t>& out)
{
    if (!algorithm)
        return false;
    if (_stricmp(algorithm, ("blake2b")) == 0 || _stricmp(algorithm, ("blake2b-512")) == 0)
    {
        out.resize(64);
        blake2b_impl::hash(reinterpret_cast<const uint8_t*>(data), dataLength, out.data());
        return true;
    }

    std::string digest;
    if (_stricmp(algorithm, ("md5")) == 0)
    {
        if (!cryptoapi_hash(CALG_MD5, data, dataLength, digest))
            return false;
    }
    else if (_stricmp(algorithm, ("sha1")) == 0)
    {
        if (!cryptoapi_hash(CALG_SHA1, data, dataLength, digest))
            return false;
    }
    else if (_stricmp(algorithm, ("sha224")) == 0)
    {
        digest = sha224_impl::sha224(data, dataLength);
    }
    else if (_stricmp(algorithm, ("sha256")) == 0)
    {
        if (!cryptoapi_hash(CALG_SHA_256, data, dataLength, digest))
            return false;
    }
    else if (_stricmp(algorithm, ("sha384")) == 0)
    {
        digest = sha384(std::string(data, dataLength));
    }
    else if (_stricmp(algorithm, ("sha512")) == 0)
    {
        if (!cryptoapi_hash(CALG_SHA_512, data, dataLength, digest))
            return false;
    }
    else if (_stricmp(algorithm, ("sha3-224")) == 0 || _stricmp(algorithm, ("sha3_224")) == 0)
    {
        digest = sha3_impl::sha3(224, data, dataLength);
    }
    else if (_stricmp(algorithm, ("sha3-256")) == 0 || _stricmp(algorithm, ("sha3_256")) == 0)
    {
        digest = sha3_impl::sha3(256, data, dataLength);
    }
    else if (_stricmp(algorithm, ("sha3-384")) == 0 || _stricmp(algorithm, ("sha3_384")) == 0)
    {
        digest = sha3_impl::sha3(384, data, dataLength);
    }
    else if (_stricmp(algorithm, ("sha3-512")) == 0 || _stricmp(algorithm, ("sha3_512")) == 0)
    {
        digest = sha3_impl::sha3(512, data, dataLength);
    }
    else
    {
        return false;
    }
    return hex_to_bytes(digest, out);
}

inline int hash(lua_State* L)
{
    size_t dataLength = 0;
    const char* data = luaL_checklstring(L, 1, &dataLength);
    const char* algorithm = luaL_checkstring(L, 2);

    if (_stricmp(algorithm, ("blake2b")) == 0 || _stricmp(algorithm, ("blake2b-512")) == 0)
    {
        const char* key = nullptr;
        size_t keyLength = 0;
        if (!lua_isnoneornil(L, 3))
            key = luaL_checklstring(L, 3, &keyLength);
        if (keyLength > 64)
            luaL_argerror(L, 3, ("BLAKE2B key must be at most 64 bytes"));
        uint8_t digest[64];
        blake2b_impl::hash(reinterpret_cast<const uint8_t*>(data), dataLength, digest,
                           reinterpret_cast<const uint8_t*>(key), keyLength);
        const std::string hex = bytes_to_hex(digest, sizeof(digest));
        lua_pushlstring(L, hex.data(), hex.size());
        return 1;
    }

    std::vector<uint8_t> digest;
    if (!raw_hash_algorithm(algorithm, data, dataLength, digest))
        luaL_argerror(L, 2, ("unsupported hash algorithm"));
    const std::string hex = bytes_to_hex(digest.data(), digest.size());
    lua_pushlstring(L, hex.data(), hex.size());
    return 1;
}

inline int lz4compress(lua_State* L)
{
    size_t len = 0;
    const char* data = luaL_checklstring(L, 1, &len);
    std::string out = lz4_compress_block(reinterpret_cast<const uint8_t*>(data), len);
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

inline int lz4decompress(lua_State* L)
{
    size_t len = 0;
    const char* data = luaL_checklstring(L, 1, &len);
    const bool hasSize = lua_gettop(L) >= 2 && !lua_isnil(L, 2);
    lua_Integer targetSize = 0;
    if (hasSize)
    {
        targetSize = luaL_checkinteger(L, 2);
        if (targetSize < 0)
            luaL_argerror(L, 2, ("size must be non-negative"));
    }
    std::string out;
    if (!lz4_decompress_block(reinterpret_cast<const uint8_t*>(data), len, out))
        luaL_error(L, ("invalid lz4 data"));
    if (hasSize && static_cast<size_t>(targetSize) < out.size())
        luaL_error(L, ("lz4decompress: decompressed size exceeds target size"));
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

inline int zstdcompress(lua_State* L)
{
    size_t len = 0;
    const char* data = luaL_checklstring(L, 1, &len);
    const int level = lua_isnumber(L, 2) ? static_cast<int>(lua_tointeger(L, 2)) : ZSTD_CLEVEL_DEFAULT;
    const size_t bound = ZSTD_compressBound(len);
    std::string out(bound, '\0');
    const size_t written = ZSTD_compress(out.data(), out.size(), data, len, level);
    if (ZSTD_isError(written))
        luaL_error(L, ("zstdcompress failed: %s"), ZSTD_getErrorName(written));
    lua_pushlstring(L, out.data(), written);
    return 1;
}

inline int zstddecompress(lua_State* L)
{
    size_t len = 0;
    const char* data = luaL_checklstring(L, 1, &len);
    const unsigned long long frameSize = ZSTD_getFrameContentSize(data, len);
    constexpr unsigned long long kMaxDecompressed = 256ull * 1024ull * 1024ull;

    if (frameSize == ZSTD_CONTENTSIZE_ERROR)
        luaL_error(L, ("invalid zstd data"));

    if (frameSize != ZSTD_CONTENTSIZE_UNKNOWN)
    {
        if (frameSize > kMaxDecompressed)
            luaL_error(L, ("zstd payload too large"));
        std::string out(static_cast<size_t>(frameSize), '\0');
        const size_t written = ZSTD_decompress(out.data(), out.size(), data, len);
        if (ZSTD_isError(written))
            luaL_error(L, ("invalid zstd data"));
        lua_pushlstring(L, out.data(), written);
        return 1;
    }

    ZSTD_DStream* ds = ZSTD_createDStream();
    if (!ds)
        luaL_error(L, ("zstddecompress out of memory"));

    ZSTD_initDStream(ds);
    ZSTD_inBuffer inBuf{data, len, 0};
    std::string out;
    std::vector<char> chunk(ZSTD_DStreamOutSize());
    while (inBuf.pos < inBuf.size)
    {
        ZSTD_outBuffer outBuf{chunk.data(), chunk.size(), 0};
        const size_t ret = ZSTD_decompressStream(ds, &outBuf, &inBuf);
        if (ZSTD_isError(ret))
        {
            ZSTD_freeDStream(ds);
            luaL_error(L, ("invalid zstd data"));
        }
        if (out.size() + outBuf.pos > kMaxDecompressed)
        {
            ZSTD_freeDStream(ds);
            luaL_error(L, ("zstd payload too large"));
        }
        out.append(chunk.data(), outBuf.pos);
    }
    ZSTD_freeDStream(ds);
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

std::size_t calculateProtoBytesSize(const Proto* proto)
{
    std::size_t size = 2 * sizeof(std::byte);

    for (auto i = 0; i < proto->sizek; i++)
    {
        switch (const auto currentConstant = &proto->k[i]; currentConstant->tt)
        {
        case LUA_TNIL:
            size += 1;
            break;
        case LUA_TSTRING:
        {
            const auto currentConstantString = &currentConstant->value.gc->ts;
            size += currentConstantString->len;
            break;
        }
        case LUA_TNUMBER:
        {
            size += sizeof(lua_Number);
            break;
        }
        case LUA_TBOOLEAN:
            size += sizeof(int);
            break;
        case LUA_TVECTOR:
            size += sizeof(float) * 3;
            break;
        case LUA_TTABLE:
        {
            const auto currentConstantTable = &currentConstant->value.gc->h;
            if (currentConstantTable->node != &luaH_dummynode)
            {
                for (int nodeI = 0; nodeI < sizenode(currentConstantTable); nodeI++)
                {
                    const auto currentNode = &currentConstantTable->node[nodeI];
                    if (currentNode->key.tt != LUA_TSTRING)
                        continue;
                    const auto nodeString = &currentNode->key.value.gc->ts;
                    size += nodeString->len;
                }
            }
            break;
        }
        case LUA_TFUNCTION:
        {
            const auto constantFunction = &currentConstant->value.gc->cl;
            if (constantFunction->isC)
            {
                size += 1;
                break;
            }
            size += calculateProtoBytesSize(constantFunction->l.p);
            break;
        }
        default:
            break;
        }
    }

    for (auto i = 0; i < proto->sizep; i++)
        size += calculateProtoBytesSize(proto->p[i]);

    size += proto->sizecode * sizeof(Instruction);

    return size;
}

void appendProtoBytes(const Proto* proto, std::vector<unsigned char>& protoBytes)
{
    if (!proto)
        return;
    protoBytes.push_back(proto->is_vararg);
    protoBytes.push_back(proto->numparams);

    for (auto i = 0; i < proto->sizek; i++)
    {
        switch (const auto currentConstant = &proto->k[i]; currentConstant->tt)
        {
        case LUA_TNIL:
            protoBytes.push_back(0);
            break;
        case LUA_TSTRING:
        {
            const auto currentConstantString = &currentConstant->value.gc->ts;
            protoBytes.insert(protoBytes.end(), reinterpret_cast<const unsigned char*>(currentConstantString->data),
                              reinterpret_cast<const unsigned char*>(currentConstantString->data) +
                                  currentConstantString->len);
            break;
        }
        case LUA_TNUMBER:
        {
            const lua_Number* n = &currentConstant->value.n;
            protoBytes.insert(protoBytes.end(), reinterpret_cast<const unsigned char*>(n),
                              reinterpret_cast<const unsigned char*>(n) + sizeof(lua_Number));
            break;
        }
        case LUA_TBOOLEAN:
            protoBytes.push_back(currentConstant->value.b);
            break;
        case LUA_TVECTOR:
            protoBytes.push_back(reinterpret_cast<int*>(currentConstant->value.v)[0] & 0xff000000);
            protoBytes.push_back(reinterpret_cast<int*>(currentConstant->value.v)[0] & 0x00ff0000);
            protoBytes.push_back(reinterpret_cast<int*>(currentConstant->value.v)[0] & 0x0000ff00);
            protoBytes.push_back(reinterpret_cast<int*>(currentConstant->value.v)[0] & 0x000000ff);
            protoBytes.push_back(reinterpret_cast<int*>(currentConstant->value.v)[1] & 0xff000000);
            protoBytes.push_back(reinterpret_cast<int*>(currentConstant->value.v)[1] & 0x00ff0000);
            protoBytes.push_back(reinterpret_cast<int*>(currentConstant->value.v)[1] & 0x0000ff00);
            protoBytes.push_back(reinterpret_cast<int*>(currentConstant->value.v)[1] & 0x000000ff);
            protoBytes.push_back(currentConstant->extra[0] & 0xff000000);
            protoBytes.push_back(currentConstant->extra[0] & 0x00ff0000);
            protoBytes.push_back(currentConstant->extra[0] & 0x0000ff00);
            protoBytes.push_back(currentConstant->extra[0] & 0x000000ff);
            break;
        case LUA_TTABLE:
        {
            const auto currentConstantTable = &currentConstant->value.gc->h;
            if (currentConstantTable->node != &luaH_dummynode)
            {
                for (int nodeI = 0; nodeI < sizenode(currentConstantTable); nodeI++)
                {
                    const auto currentNode = &currentConstantTable->node[nodeI];
                    if (currentNode->key.tt != LUA_TSTRING)
                        continue;
                    const auto nodeString = &currentNode->key.value.gc->ts;
                    protoBytes.insert(protoBytes.end(), reinterpret_cast<const unsigned char*>(nodeString->data),
                                      reinterpret_cast<const unsigned char*>(nodeString->data) + nodeString->len);
                }
            }
            break;
        }
        case LUA_TFUNCTION:
        {
            const auto constantFunction = &currentConstant->value.gc->cl;
            if (constantFunction->isC)
            {
                protoBytes.push_back('C');
                break;
            }

            appendProtoBytes(constantFunction->l.p, protoBytes);
            break;
        }
        default:
            break;
        }
    }

    for (auto i = 0; i < proto->sizep; i++)
        appendProtoBytes(proto->p[i], protoBytes);

    if (proto->code && proto->sizecode > 0)
    {
        protoBytes.insert(protoBytes.end(), reinterpret_cast<const unsigned char*>(proto->code),
                          reinterpret_cast<const unsigned char*>(proto->code) + proto->sizecode * sizeof(Instruction));
    }
}

std::vector<unsigned char> getProtoBytes(const Proto* proto)
{
    std::vector<unsigned char> protoBytes{};
    auto protoBytesSize = calculateProtoBytesSize(proto);
    protoBytes.reserve(protoBytesSize);
    appendProtoBytes(proto, protoBytes);
    return protoBytes;
}

inline int random(lua_State* L)
{
    int n = (int)luaL_checknumber(L, 1);
    if (n < 0 || n > 512)
        luaL_argerror(L, 1, ("size must be between 0 and 512"));
    if (n == 0)
    {
        lua_pushlstring(L, (""), 0);
        return 1;
    }
    std::vector<BYTE> buf(n);
    if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, buf.data(), (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
        luaL_error(L, ("failed to generate random bytes"));
    lua_pushlstring(L, reinterpret_cast<const char*>(buf.data()), n);
    return 1;
}

inline bool hmac_digest(const char* algorithm, const char* key, size_t keyLen, const char* data, size_t dataLen,
                        std::vector<uint8_t>& out)
{
    size_t blockSize = 0;
    if (_stricmp(algorithm, ("md5")) == 0 || _stricmp(algorithm, ("sha1")) == 0 ||
        _stricmp(algorithm, ("sha224")) == 0 || _stricmp(algorithm, ("sha256")) == 0)
        blockSize = 64;
    else if (_stricmp(algorithm, ("sha384")) == 0 || _stricmp(algorithm, ("sha512")) == 0)
        blockSize = 128;
    else if (_stricmp(algorithm, ("sha3-224")) == 0 || _stricmp(algorithm, ("sha3_224")) == 0)
        blockSize = 144;
    else if (_stricmp(algorithm, ("sha3-256")) == 0 || _stricmp(algorithm, ("sha3_256")) == 0)
        blockSize = 136;
    else if (_stricmp(algorithm, ("sha3-384")) == 0 || _stricmp(algorithm, ("sha3_384")) == 0)
        blockSize = 104;
    else if (_stricmp(algorithm, ("sha3-512")) == 0 || _stricmp(algorithm, ("sha3_512")) == 0)
        blockSize = 72;
    else if (_stricmp(algorithm, ("blake2b")) == 0 || _stricmp(algorithm, ("blake2b-512")) == 0)
        blockSize = 128;
    else
        return false;

    std::vector<uint8_t> keyBytes;
    if (keyLen > blockSize)
    {
        if (!raw_hash_algorithm(algorithm, key, keyLen, keyBytes))
            return false;
    }
    else
    {
        keyBytes.assign(reinterpret_cast<const uint8_t*>(key), reinterpret_cast<const uint8_t*>(key) + keyLen);
    }
    keyBytes.resize(blockSize, 0);

    std::vector<uint8_t> innerInput(blockSize + dataLen);
    std::vector<uint8_t> opad(blockSize);
    for (size_t i = 0; i < blockSize; ++i)
    {
        innerInput[i] = static_cast<uint8_t>(keyBytes[i] ^ 0x36);
        opad[i] = static_cast<uint8_t>(keyBytes[i] ^ 0x5c);
    }
    if (dataLen > 0)
        std::memcpy(innerInput.data() + blockSize, data, dataLen);

    std::vector<uint8_t> innerHash;
    if (!raw_hash_algorithm(algorithm, reinterpret_cast<const char*>(innerInput.data()), innerInput.size(), innerHash))
        return false;

    std::vector<uint8_t> outerInput;
    outerInput.reserve(blockSize + innerHash.size());
    outerInput.insert(outerInput.end(), opad.begin(), opad.end());
    outerInput.insert(outerInput.end(), innerHash.begin(), innerHash.end());
    return raw_hash_algorithm(algorithm, reinterpret_cast<const char*>(outerInput.data()), outerInput.size(), out);
}

inline int hmac(lua_State* L)
{
    size_t keyLen = 0, dataLen = 0;
    const char* key = luaL_checklstring(L, 1, &keyLen);
    const char* data = luaL_checklstring(L, 2, &dataLen);
    const char* algorithm = luaL_checkstring(L, 3);

    std::vector<uint8_t> digest;
    if (!hmac_digest(algorithm, key, keyLen, data, dataLen, digest))
        luaL_argerror(L, 3, ("unsupported hmac algorithm"));

    const std::string b64 = base64_encode_bytes(digest.data(), digest.size());
    lua_pushlstring(L, b64.data(), b64.size());
    return 1;
}

int getfunctionhash(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);

    const auto closure = clvalue(index2addr(L, 1));

    if (closure->isC)
    {
        luaL_argerror(L, 1, ("lua function expected, got C closure"));
        return 0;
    }

    const Proto* proto = closure->l.p;

    std::vector<unsigned char> protoBytes = getProtoBytes(proto);

    std::string dataToHash(protoBytes.begin(), protoBytes.end());

    std::string hashResult = sha384(dataToHash);

    lua_pushlstring(L, hashResult.c_str(), hashResult.size());
    return 1;
}

// Returns the raw serialized proto of a Lua closure. debUNC uses this to
// confirm the executor can reach a function's bytecode the same way it can
// reach a script's. C closures have no proto, so they report nil.
int getfunctionbytecode(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);

    const auto closure = clvalue(index2addr(L, 1));

    if (!closure || closure->isC)
    {
        lua_pushnil(L);
        return 1;
    }

    const Proto* proto = closure->l.p;
    if (!proto)
    {
        lua_pushnil(L);
        return 1;
    }

    std::vector<unsigned char> protoBytes = getProtoBytes(proto);
    lua_pushlstring(L, reinterpret_cast<const char*>(protoBytes.data()), protoBytes.size());
    return 1;
}

void ResetLibraryState()
{
    // Crypt has no mutable global state to reset
}

int hexencode(lua_State* L)
{
    size_t len = 0;
    const char* data = luaL_checklstring(L, 1, &len);
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; ++i)
    {
        const unsigned char b = static_cast<unsigned char>(data[i]);
        out[i * 2] = kHex[b >> 4];
        out[i * 2 + 1] = kHex[b & 0x0F];
    }
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

int hexdecode(lua_State* L)
{
    size_t len = 0;
    const char* data = luaL_checklstring(L, 1, &len);
    if (len % 2 != 0)
        luaL_error(L, "invalid hex string length");
    auto hexVal = [](unsigned char c) -> int
    {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F')
            return 10 + (c - 'A');
        return -1;
    };
    std::string out;
    out.resize(len / 2);
    for (size_t i = 0; i < len; i += 2)
    {
        const int hi = hexVal(static_cast<unsigned char>(data[i]));
        const int lo = hexVal(static_cast<unsigned char>(data[i + 1]));
        if (hi < 0 || lo < 0)
            luaL_error(L, "invalid hex character");
        out[i / 2] = static_cast<char>((hi << 4) | lo);
    }
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

int urlencode(lua_State* L)
{
    size_t len = 0;
    const char* data = luaL_checklstring(L, 1, &len);
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i)
    {
        const unsigned char c = static_cast<unsigned char>(data[i]);
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~')
        {
            out.push_back(static_cast<char>(c));
        }
        else
        {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

int urldecode(lua_State* L)
{
    size_t len = 0;
    const char* data = luaL_checklstring(L, 1, &len);
    auto hexVal = [](unsigned char c) -> int
    {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F')
            return 10 + (c - 'A');
        return -1;
    };
    std::string out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i)
    {
        if (data[i] == '%' && i + 2 < len)
        {
            const int hi = hexVal(static_cast<unsigned char>(data[i + 1]));
            const int lo = hexVal(static_cast<unsigned char>(data[i + 2]));
            if (hi >= 0 && lo >= 0)
            {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        else if (data[i] == '+')
        {
            out.push_back(' ');
            continue;
        }
        out.push_back(data[i]);
    }
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

int crc32(lua_State* L)
{
    size_t len = 0;
    const char* data = luaL_checklstring(L, 1, &len);
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i)
    {
        crc ^= static_cast<unsigned char>(data[i]);
        for (int b = 0; b < 8; ++b)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    lua_pushnumber(L, static_cast<double>(~crc));
    return 1;
}

void register_lib(lua_State* L)
{
    funcnameinc = 0;

    Environment->make_global(L, ("getfunctionhash"), getfunctionhash, funcnameinc++);
    Environment->make_global(L, ("getfunctionbytecode"), getfunctionbytecode, funcnameinc++);
    Environment->make_global(L, ("base64encode"), base64encode, funcnameinc++);
    Environment->make_global(L, ("base64decode"), base64decode, funcnameinc++);
    Environment->make_global(L, ("base64_encode"), base64_encode, funcnameinc++);
    Environment->make_global(L, ("base64_decode"), base64_decode, funcnameinc++);
    Environment->make_global(L, ("lz4compress"), lz4compress, funcnameinc++);
    Environment->make_global(L, ("lz4decompress"), lz4decompress, funcnameinc++);
    Environment->make_global(L, ("zstdcompress"), zstdcompress, funcnameinc++);
    Environment->make_global(L, ("zstddecompress"), zstddecompress, funcnameinc++);

    lua_newtable(L);
    lua_setreadonly(L, -1, false);
    Environment->make_table_function(L, ("encode"), base64encode, funcnameinc++);
    Environment->make_table_function(L, ("decode"), base64decode, funcnameinc++);
    lua_setreadonly(L, -1, true);
    lua_setglobal(L, ("base64"));

    lua_newtable(L);
    lua_setreadonly(L, -1, false);
    Environment->make_table_function(
        L, ("sha256"),
        [](lua_State* L) -> int
        {
            lua_pushstring(L, "sha256");
            return hash(L);
        },
        funcnameinc++);
    Environment->make_table_function(
        L, ("sha1"),
        [](lua_State* L) -> int
        {
            lua_pushstring(L, "sha1");
            return hash(L);
        },
        funcnameinc++);
    Environment->make_table_function(
        L, ("md5"),
        [](lua_State* L) -> int
        {
            lua_pushstring(L, "md5");
            return hash(L);
        },
        funcnameinc++);
    Environment->make_table_function(
        L, ("sha384"),
        [](lua_State* L) -> int
        {
            lua_pushstring(L, "sha384");
            return hash(L);
        },
        funcnameinc++);
    Environment->make_table_function(
        L, ("sha512"),
        [](lua_State* L) -> int
        {
            lua_pushstring(L, "sha512");
            return hash(L);
        },
        funcnameinc++);
    lua_setreadonly(L, -1, true);
    lua_setglobal(L, ("hash"));

    lua_newtable(L);
    lua_setreadonly(L, -1, false);
    Environment->make_table_function(L, ("base64encode"), base64encode, funcnameinc++);
    Environment->make_table_function(L, ("base64decode"), base64decode, funcnameinc++);
    Environment->make_table_function(L, ("base64_encode"), base64_encode, funcnameinc++);
    Environment->make_table_function(L, ("base64_decode"), base64_decode, funcnameinc++);
    Environment->make_table_function(L, ("encrypt"), crypt_encrypt, funcnameinc++);
    Environment->make_table_function(L, ("decrypt"), crypt_decrypt, funcnameinc++);
    Environment->make_table_function(L, ("generatebytes"), generatebytes, funcnameinc++);
    Environment->make_table_function(L, ("generatekey"), generatekey, funcnameinc++);
    Environment->make_table_function(L, ("hash"), hash, funcnameinc++);
    Environment->make_table_function(L, ("hmac"), hmac, funcnameinc++);
    Environment->make_table_function(L, ("random"), random, funcnameinc++);
    Environment->make_table_function(L, ("lz4compress"), lz4compress, funcnameinc++);
    Environment->make_table_function(L, ("lz4decompress"), lz4decompress, funcnameinc++);
    Environment->make_table_function(L, ("zstdcompress"), zstdcompress, funcnameinc++);
    Environment->make_table_function(L, ("zstddecompress"), zstddecompress, funcnameinc++);
    Environment->make_table_function(L, ("hexencode"), hexencode, funcnameinc++);
    Environment->make_table_function(L, ("hexdecode"), hexdecode, funcnameinc++);
    Environment->make_table_function(L, ("urlencode"), urlencode, funcnameinc++);
    Environment->make_table_function(L, ("urldecode"), urldecode, funcnameinc++);
    Environment->make_table_function(L, ("crc32"), crc32, funcnameinc++);

    lua_newtable(L);
    lua_setreadonly(L, -1, false);
    Environment->make_table_function(L, ("encode"), hexencode, funcnameinc++);
    Environment->make_table_function(L, ("decode"), hexdecode, funcnameinc++);
    lua_setreadonly(L, -1, true);
    lua_setfield(L, -2, ("hex"));

    lua_newtable(L);
    lua_setreadonly(L, -1, false);
    Environment->make_table_function(L, ("encode"), urlencode, funcnameinc++);
    Environment->make_table_function(L, ("decode"), urldecode, funcnameinc++);
    lua_setreadonly(L, -1, true);
    lua_setfield(L, -2, ("url"));

    lua_newtable(L);
    lua_setreadonly(L, -1, false);
    Environment->make_table_function(L, ("encode"), base64encode, funcnameinc++);
    Environment->make_table_function(L, ("decode"), base64decode, funcnameinc++);
    Environment->make_table_function(L, ("lz4compress"), lz4compress, funcnameinc++);
    Environment->make_table_function(L, ("lz4decompress"), lz4decompress, funcnameinc++);
    Environment->make_table_function(L, ("zstdcompress"), zstdcompress, funcnameinc++);
    Environment->make_table_function(L, ("zstddecompress"), zstddecompress, funcnameinc++);
    Environment->make_table_function(L, ("hexencode"), hexencode, funcnameinc++);
    Environment->make_table_function(L, ("hexdecode"), hexdecode, funcnameinc++);
    Environment->make_table_function(L, ("urlencode"), urlencode, funcnameinc++);
    Environment->make_table_function(L, ("urldecode"), urldecode, funcnameinc++);
    Environment->make_table_function(L, ("crc32"), crc32, funcnameinc++);

    lua_newtable(L);
    lua_setreadonly(L, -1, false);
    Environment->make_table_function(L, ("encode"), hexencode, funcnameinc++);
    Environment->make_table_function(L, ("decode"), hexdecode, funcnameinc++);
    lua_setreadonly(L, -1, true);
    lua_setfield(L, -2, ("hex"));

    lua_newtable(L);
    lua_setreadonly(L, -1, false);
    Environment->make_table_function(L, ("encode"), urlencode, funcnameinc++);
    Environment->make_table_function(L, ("decode"), urldecode, funcnameinc++);
    lua_setreadonly(L, -1, true);
    lua_setfield(L, -2, ("url"));
    lua_setreadonly(L, -1, true);
    lua_setfield(L, -2, ("base64"));

    lua_setreadonly(L, -1, true);
    lua_setglobal(L, ("crypt"));
}
} // namespace Crypt
