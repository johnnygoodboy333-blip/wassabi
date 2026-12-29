#include "Bit.hpp"

#include "client/env/env.hpp"

#include <lualib.h>

#include <cstdint>
#include <cstdio>

namespace Bit
{
static inline uint32_t tobit(double x)
{
    return static_cast<uint32_t>(static_cast<int64_t>(x) & 0xFFFFFFFF);
}

static inline double frombit(uint32_t x)
{
    return static_cast<double>(x);
}

static uint32_t checkuint(lua_State* L, int idx)
{
    return tobit(luaL_checknumber(L, idx));
}

template <typename Fn> static int variadic_op(lua_State* L, Fn fn)
{
    int n = lua_gettop(L);
    if (n == 0)
    {
        lua_pushnumber(L, 0);
        return 1;
    }

    uint32_t result = 0;
    bool first = true;
    for (int i = 1; i <= n; i++)
    {
        if (!lua_isnumber(L, i))
            continue;
        uint32_t val = tobit(lua_tonumber(L, i));
        if (first)
        {
            result = val;
            first = false;
        }
        else
        {
            result = fn(result, val);
        }
    }
    lua_pushnumber(L, frombit(result));
    return 1;
}

static uint32_t badd_fn(uint32_t a, uint32_t b)
{
    return a + b;
}
static uint32_t bsub_fn(uint32_t a, uint32_t b)
{
    return a - b;
}
static uint32_t bmul_fn(uint32_t a, uint32_t b)
{
    return a * b;
}
static uint32_t bdiv_fn(uint32_t a, uint32_t b)
{
    return b != 0 ? a / b : 0;
}
static uint32_t band_fn(uint32_t a, uint32_t b)
{
    return a & b;
}
static uint32_t bor_fn(uint32_t a, uint32_t b)
{
    return a | b;
}
static uint32_t bxor_fn(uint32_t a, uint32_t b)
{
    return a ^ b;
}

int badd(lua_State* L)
{
    return variadic_op(L, badd_fn);
}
int bsub(lua_State* L)
{
    return variadic_op(L, bsub_fn);
}
int bmul(lua_State* L)
{
    return variadic_op(L, bmul_fn);
}
int bdiv(lua_State* L)
{
    return variadic_op(L, bdiv_fn);
}
int band(lua_State* L)
{
    return variadic_op(L, band_fn);
}
int bor(lua_State* L)
{
    return variadic_op(L, bor_fn);
}
int bxor(lua_State* L)
{
    return variadic_op(L, bxor_fn);
}

int bnot(lua_State* L)
{
    uint32_t val = checkuint(L, 1);
    lua_pushnumber(L, frombit(~val));
    return 1;
}

int bswap(lua_State* L)
{
    uint32_t val = checkuint(L, 1);
    uint32_t result =
        ((val & 0xFF000000) >> 24) | ((val & 0x00FF0000) >> 8) | ((val & 0x0000FF00) << 8) | ((val & 0x000000FF) << 24);
    lua_pushnumber(L, frombit(result));
    return 1;
}

int ror(lua_State* L)
{
    uint32_t val = checkuint(L, 1);
    int count = static_cast<int>(luaL_checknumber(L, 2)) & 31;
    uint32_t result = count == 0 ? val : ((val >> count) | (val << (32 - count)));
    lua_pushnumber(L, frombit(result));
    return 1;
}

int rol(lua_State* L)
{
    uint32_t val = checkuint(L, 1);
    int count = static_cast<int>(luaL_checknumber(L, 2)) & 31;
    uint32_t result = count == 0 ? val : ((val << count) | (val >> (32 - count)));
    lua_pushnumber(L, frombit(result));
    return 1;
}

int lshift(lua_State* L)
{
    uint32_t val = checkuint(L, 1);
    int count = static_cast<int>(luaL_checknumber(L, 2)) & 31;
    lua_pushnumber(L, frombit(val << count));
    return 1;
}

int rshift(lua_State* L)
{
    uint32_t val = checkuint(L, 1);
    int count = static_cast<int>(luaL_checknumber(L, 2)) & 31;
    lua_pushnumber(L, frombit(val >> count));
    return 1;
}

int arshift(lua_State* L)
{
    int32_t val = static_cast<int32_t>(checkuint(L, 1));
    int count = static_cast<int>(luaL_checknumber(L, 2)) & 31;
    lua_pushnumber(L, frombit(static_cast<uint32_t>(val >> count)));
    return 1;
}

int tohex(lua_State* L)
{
    uint32_t val = checkuint(L, 1);
    int n = static_cast<int>(luaL_optinteger(L, 2, 8));
    const bool upper = n < 0;
    if (upper)
        n = -n;
    if (n < 1)
        n = 1;
    if (n > 8)
        n = 8;
    const char* digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char buf[9]{};
    for (int i = n - 1; i >= 0; --i)
    {
        buf[i] = digits[val & 0xF];
        val >>= 4;
    }
    lua_pushlstring(L, buf, static_cast<size_t>(n));
    return 1;
}

int popcount(lua_State* L)
{
    uint32_t v = checkuint(L, 1);
    int c = 0;
    while (v)
    {
        v &= (v - 1);
        ++c;
    }
    lua_pushinteger(L, c);
    return 1;
}

int clz(lua_State* L)
{
    uint32_t v = checkuint(L, 1);
    if (v == 0)
    {
        lua_pushinteger(L, 32);
        return 1;
    }
    int c = 0;
    while ((v & 0x80000000u) == 0)
    {
        v <<= 1;
        ++c;
    }
    lua_pushinteger(L, c);
    return 1;
}

int ctz(lua_State* L)
{
    uint32_t v = checkuint(L, 1);
    if (v == 0)
    {
        lua_pushinteger(L, 32);
        return 1;
    }
    int c = 0;
    while ((v & 1u) == 0)
    {
        v >>= 1;
        ++c;
    }
    lua_pushinteger(L, c);
    return 1;
}

int extract(lua_State* L)
{
    uint32_t v = checkuint(L, 1);
    const int field = static_cast<int>(luaL_checkinteger(L, 2));
    const int width = static_cast<int>(luaL_optinteger(L, 3, 1));
    if (field < 0 || field > 31 || width < 1 || field + width > 32)
        luaL_argerror(L, 2, "field/width out of range");
    const uint32_t mask = (width == 32) ? 0xFFFFFFFFu : ((1u << width) - 1u);
    lua_pushnumber(L, frombit((v >> field) & mask));
    return 1;
}

int replace_bits(lua_State* L)
{
    uint32_t v = checkuint(L, 1);
    uint32_t r = checkuint(L, 2);
    const int field = static_cast<int>(luaL_checkinteger(L, 3));
    const int width = static_cast<int>(luaL_optinteger(L, 4, 1));
    if (field < 0 || field > 31 || width < 1 || field + width > 32)
        luaL_argerror(L, 3, "field/width out of range");
    const uint32_t mask = (width == 32) ? 0xFFFFFFFFu : ((1u << width) - 1u);
    v = (v & ~(mask << field)) | ((r & mask) << field);
    lua_pushnumber(L, frombit(v));
    return 1;
}

int btest(lua_State* L)
{
    const int n = lua_gettop(L);
    if (n == 0)
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    uint32_t acc = checkuint(L, 1);
    for (int i = 2; i <= n; ++i)
        acc &= checkuint(L, i);
    lua_pushboolean(L, acc != 0);
    return 1;
}

int bset(lua_State* L)
{
    const uint32_t v = checkuint(L, 1);
    const int bitIdx = static_cast<int>(luaL_checkinteger(L, 2));
    if (bitIdx < 0 || bitIdx > 31)
        luaL_argerror(L, 2, "bit index out of range");
    lua_pushnumber(L, frombit(v | (1u << bitIdx)));
    return 1;
}

int bclear(lua_State* L)
{
    const uint32_t v = checkuint(L, 1);
    const int bitIdx = static_cast<int>(luaL_checkinteger(L, 2));
    if (bitIdx < 0 || bitIdx > 31)
        luaL_argerror(L, 2, "bit index out of range");
    lua_pushnumber(L, frombit(v & ~(1u << bitIdx)));
    return 1;
}

int btoggle(lua_State* L)
{
    const uint32_t v = checkuint(L, 1);
    const int bitIdx = static_cast<int>(luaL_checkinteger(L, 2));
    if (bitIdx < 0 || bitIdx > 31)
        luaL_argerror(L, 2, "bit index out of range");
    lua_pushnumber(L, frombit(v ^ (1u << bitIdx)));
    return 1;
}

int bcheck(lua_State* L)
{
    const uint32_t v = checkuint(L, 1);
    const int bitIdx = static_cast<int>(luaL_checkinteger(L, 2));
    if (bitIdx < 0 || bitIdx > 31)
        luaL_argerror(L, 2, "bit index out of range");
    lua_pushboolean(L, (v & (1u << bitIdx)) != 0);
    return 1;
}

int signext(lua_State* L)
{
    uint32_t v = checkuint(L, 1);
    const int width = static_cast<int>(luaL_checkinteger(L, 2));
    if (width < 1 || width > 32)
        luaL_argerror(L, 2, "width out of range");
    if (width < 32)
    {
        const uint32_t signBit = 1u << (width - 1);
        const uint32_t mask = (1u << width) - 1u;
        v &= mask;
        if (v & signBit)
            v |= ~mask;
    }
    lua_pushinteger(L, static_cast<int32_t>(v));
    return 1;
}

int reverse_bits(lua_State* L)
{
    uint32_t v = checkuint(L, 1);
    v = ((v >> 1) & 0x55555555u) | ((v & 0x55555555u) << 1);
    v = ((v >> 2) & 0x33333333u) | ((v & 0x33333333u) << 2);
    v = ((v >> 4) & 0x0F0F0F0Fu) | ((v & 0x0F0F0F0Fu) << 4);
    v = ((v >> 8) & 0x00FF00FFu) | ((v & 0x00FF00FFu) << 8);
    v = (v >> 16) | (v << 16);
    lua_pushnumber(L, frombit(v));
    return 1;
}

int parity(lua_State* L)
{
    uint32_t v = checkuint(L, 1);
    v ^= v >> 16;
    v ^= v >> 8;
    v ^= v >> 4;
    v &= 0xFu;
    lua_pushinteger(L, (0x6996 >> v) & 1);
    return 1;
}

int frombytes(lua_State* L)
{
    const uint32_t b0 = checkuint(L, 1) & 0xFFu;
    const uint32_t b1 = (lua_gettop(L) >= 2 ? checkuint(L, 2) : 0) & 0xFFu;
    const uint32_t b2 = (lua_gettop(L) >= 3 ? checkuint(L, 3) : 0) & 0xFFu;
    const uint32_t b3 = (lua_gettop(L) >= 4 ? checkuint(L, 4) : 0) & 0xFFu;
    lua_pushnumber(L, frombit(b0 | (b1 << 8) | (b2 << 16) | (b3 << 24)));
    return 1;
}

int tobytes(lua_State* L)
{
    const uint32_t v = checkuint(L, 1);
    lua_pushinteger(L, static_cast<int>(v & 0xFFu));
    lua_pushinteger(L, static_cast<int>((v >> 8) & 0xFFu));
    lua_pushinteger(L, static_cast<int>((v >> 16) & 0xFFu));
    lua_pushinteger(L, static_cast<int>((v >> 24) & 0xFFu));
    return 4;
}

int tobit_fn(lua_State* L)
{
    double num = luaL_checknumber(L, 1);
    lua_pushnumber(L, frombit(tobit(num)));
    return 1;
}

void register_lib(lua_State* L)
{
    lua_newtable(L);

    Environment->make_table_function(L, ("badd"), badd, funcnameinc++);
    Environment->make_table_function(L, ("bsub"), bsub, funcnameinc++);
    Environment->make_table_function(L, ("bmul"), bmul, funcnameinc++);
    Environment->make_table_function(L, ("bdiv"), bdiv, funcnameinc++);
    Environment->make_table_function(L, ("band"), band, funcnameinc++);
    Environment->make_table_function(L, ("bor"), bor, funcnameinc++);
    Environment->make_table_function(L, ("bxor"), bxor, funcnameinc++);
    Environment->make_table_function(L, ("bnot"), bnot, funcnameinc++);
    Environment->make_table_function(L, ("bswap"), bswap, funcnameinc++);
    Environment->make_table_function(L, ("ror"), ror, funcnameinc++);
    Environment->make_table_function(L, ("rol"), rol, funcnameinc++);
    Environment->make_table_function(L, ("lshift"), lshift, funcnameinc++);
    Environment->make_table_function(L, ("rshift"), rshift, funcnameinc++);
    Environment->make_table_function(L, ("arshift"), arshift, funcnameinc++);
    Environment->make_table_function(L, ("tohex"), tohex, funcnameinc++);
    Environment->make_table_function(L, ("tobit"), tobit_fn, funcnameinc++);
    Environment->make_table_function(L, ("popcount"), popcount, funcnameinc++);
    Environment->make_table_function(L, ("clz"), clz, funcnameinc++);
    Environment->make_table_function(L, ("ctz"), ctz, funcnameinc++);
    Environment->make_table_function(L, ("extract"), extract, funcnameinc++);
    Environment->make_table_function(L, ("replace"), replace_bits, funcnameinc++);
    Environment->make_table_function(L, ("btest"), btest, funcnameinc++);
    Environment->make_table_function(L, ("bset"), bset, funcnameinc++);
    Environment->make_table_function(L, ("bclear"), bclear, funcnameinc++);
    Environment->make_table_function(L, ("btoggle"), btoggle, funcnameinc++);
    Environment->make_table_function(L, ("bcheck"), bcheck, funcnameinc++);
    Environment->make_table_function(L, ("signext"), signext, funcnameinc++);
    Environment->make_table_function(L, ("reverse"), reverse_bits, funcnameinc++);
    Environment->make_table_function(L, ("parity"), parity, funcnameinc++);
    Environment->make_table_function(L, ("frombytes"), frombytes, funcnameinc++);
    Environment->make_table_function(L, ("tobytes"), tobytes, funcnameinc++);

    lua_setglobal(L, ("bit"));
}
} // namespace Bit
