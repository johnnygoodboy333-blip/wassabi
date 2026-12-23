#pragma once

#include <lstate.h>
#include <lualib.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstring>
#include <string>

namespace Miscellaneous
{
struct DecompilerFormatOptions
{
    std::string flags;
    bool dontReuseVar = false;
    int indentWidth = 0;
    int columnLimit = 120;
    bool parenthesizeConditions = false;
    bool appendSemicolons = false;
};

inline void AddDecompilerFlag(DecompilerFormatOptions& options, const char* flag)
{
    if (!flag || !*flag)
        return;
    if (options.flags.empty())
        options.flags = flag;
    else
    {
        options.flags += ",";
        options.flags += flag;
    }
}

inline void ReadDecompilerFormatterLua(lua_State* L, int idx, DecompilerFormatOptions& options)
{
    idx = lua_absindex(L, idx);
    lua_getfield(L, idx, "IndentWidth");
    if (lua_isnumber(L, -1))
        options.indentWidth = std::clamp(static_cast<int>(lua_tonumber(L, -1)), 0, 16);
    lua_pop(L, 1);
    lua_getfield(L, idx, "ColumnLimit");
    if (lua_isnumber(L, -1))
        options.columnLimit = std::clamp(static_cast<int>(lua_tonumber(L, -1)), 0, 1000);
    lua_pop(L, 1);
    lua_getfield(L, idx, "ParenthesizeConditions");
    if (!lua_isnil(L, -1))
        options.parenthesizeConditions = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    lua_getfield(L, idx, "AppendSemicolons");
    if (!lua_isnil(L, -1))
        options.appendSemicolons = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
}

inline void ReadDecompilerOptionsLua(lua_State* L, int idx, DecompilerFormatOptions& options)
{
    idx = lua_absindex(L, idx);
    for (const char* field : {"Flags", "DecompileFlags", "decompile_flags"})
    {
        lua_getfield(L, idx, field);
        if (lua_type(L, -1) == LUA_TSTRING || lua_type(L, -1) == LUA_TNUMBER)
        {
            const char* value = lua_tostring(L, -1);
            options.flags = value ? value : "";
        }
        lua_pop(L, 1);
    }
    for (const char* field : {"DontReuseVar", "dontReuseVar", "dont_reuse_var", "NoReuseVar"})
    {
        lua_getfield(L, idx, field);
        if (!lua_isnil(L, -1))
            options.dontReuseVar = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    }
    lua_getfield(L, idx, "RecoverInlinedCalls");
    if (!lua_isnil(L, -1) && !lua_toboolean(L, -1))
        AddDecompilerFlag(options, "no-deinline");
    lua_pop(L, 1);
    lua_getfield(L, idx, "Formatter");
    if (lua_istable(L, -1))
        ReadDecompilerFormatterLua(L, lua_gettop(L), options);
    lua_pop(L, 1);
}

inline void PushDecompilerFormatterDefaults(lua_State* L)
{
    lua_newtable(L);
    auto setBool = [&](const char* key, bool value)
    {
        lua_pushboolean(L, value ? 1 : 0);
        lua_setfield(L, -2, key);
    };
    auto setNumber = [&](const char* key, int value)
    {
        lua_pushinteger(L, value);
        lua_setfield(L, -2, key);
    };
    auto setString = [&](const char* key, const char* value)
    {
        lua_pushstring(L, value);
        lua_setfield(L, -2, key);
    };
    setNumber("IndentWidth", 0);
    setNumber("ColumnLimit", 120);
    setBool("ParenthesizeConditions", false);
    setBool("AppendSemicolons", false);
    setBool("FunctionMetadataEnabled", false);
    setBool("FunctionMetadataName", true);
    setBool("FunctionMetadataLine", true);
    setBool("FunctionMetadataUpvalues", true);
    setString("FunctionMetadataLayout", "Block");
    setString("FunctionMetadataUpvalueFormat", "KindAndIndex");
    setBool("SeparateStatementGroups", true);
    setBool("EmitParameterTypes", true);
    setBool("ScopedConditionBindings", true);
}

inline void PushDecompilerOptionsDefaults(lua_State* L)
{
    lua_newtable(L);
    auto setBool = [&](const char* key, bool value)
    {
        lua_pushboolean(L, value ? 1 : 0);
        lua_setfield(L, -2, key);
    };
    auto setNumber = [&](const char* key, int value)
    {
        lua_pushinteger(L, value);
        lua_setfield(L, -2, key);
    };
    setBool("SmartVariableRenamer", true);
    setBool("FunctionDeclarations", true);
    setBool("GuardClauses", true);
    setBool("ConstantFolding", true);
    setBool("ConditionalStructurer", true);
    setNumber("DoBlockInsertionThreshold", 170);
    setBool("TypeInference", true);
    setBool("RecoverInlinedCalls", true);
    setBool("Inliner", true);
    setBool("KnownConstants", true);
    setBool("StringInterpolation", true);
    PushDecompilerFormatterDefaults(L);
    lua_setfield(L, -2, "Formatter");
}

inline int decompileroptions_new(lua_State* L)
{
    PushDecompilerOptionsDefaults(L);
    return 1;
}

inline int decompilerformatter_new(lua_State* L)
{
    PushDecompilerFormatterDefaults(L);
    return 1;
}

inline std::string TrimRightDecompiler(const std::string& value)
{
    size_t end = value.find_last_not_of(" \t\r");
    return end == std::string::npos ? std::string() : value.substr(0, end + 1);
}

inline std::string TrimDecompiler(const std::string& value)
{
    size_t begin = value.find_first_not_of(" \t\r");
    if (begin == std::string::npos)
        return std::string();
    size_t end = value.find_last_not_of(" \t\r");
    return value.substr(begin, end - begin + 1);
}

inline bool ParenthesizeConditionLine(std::string& line)
{
    size_t start = 0;
    while (start < line.size() && (line[start] == ' ' || line[start] == '\t'))
        ++start;
    if (start >= line.size() || (line[start] == '-' && start + 1 < line.size() && line[start + 1] == '-'))
        return false;
    size_t end = line.find_last_not_of(" \t\r");
    if (end == std::string::npos)
        return false;
    const std::string body = line.substr(start, end - start + 1);
    const std::string tail = end + 1 < line.size() ? line.substr(end + 1) : std::string();
    auto wrap = [&](const char* keyword, const char* suffix) -> bool
    {
        const size_t keywordLen = std::strlen(keyword);
        const size_t suffixLen = std::strlen(suffix);
        if (body.size() < keywordLen + suffixLen + 2)
            return false;
        if (body.compare(0, keywordLen, keyword) != 0)
            return false;
        if (!std::isspace(static_cast<unsigned char>(body[keywordLen])))
            return false;
        if (body.size() < suffixLen || body.compare(body.size() - suffixLen, suffixLen, suffix) != 0)
            return false;
        if (!std::isspace(static_cast<unsigned char>(body[body.size() - suffixLen - 1])))
            return false;
        std::string condition = TrimDecompiler(body.substr(keywordLen, body.size() - keywordLen - suffixLen));
        if (condition.empty() || condition.find("--") != std::string::npos)
            return false;
        if (condition.front() == '(' && condition.back() == ')')
        {
            int depth = 0;
            bool whole = true;
            for (size_t i = 0; i < condition.size(); ++i)
            {
                if (condition[i] == '(')
                    ++depth;
                else if (condition[i] == ')')
                {
                    --depth;
                    if (depth == 0 && i + 1 != condition.size())
                    {
                        whole = false;
                        break;
                    }
                }
            }
            if (whole && depth == 0)
                return false;
        }
        line = line.substr(0, start) + keyword + " (" + condition + ") " + suffix + tail;
        return true;
    };
    if (wrap("elseif", "then"))
        return true;
    if (wrap("if", "then"))
        return true;
    if (wrap("while", "do"))
        return true;
    if (body.compare(0, 6, "until ") == 0)
    {
        std::string condition = TrimDecompiler(body.substr(6));
        if (!condition.empty() && condition.find("--") == std::string::npos)
        {
            line = line.substr(0, start) + "until (" + condition + ")" + tail;
            return true;
        }
    }
    return false;
}

inline std::string ConvertDecompilerIndent(const std::string& source, int width)
{
    if (width <= 0)
        return source;
    std::string out;
    out.reserve(source.size() + source.size() / 8);
    size_t pos = 0;
    while (pos <= source.size())
    {
        size_t newline = source.find('\n', pos);
        size_t end = newline == std::string::npos ? source.size() : newline;
        std::string line = source.substr(pos, end - pos);
        size_t tabs = 0;
        while (tabs < line.size() && line[tabs] == '\t')
            ++tabs;
        out.append(tabs * static_cast<size_t>(width), ' ');
        out.append(line.begin() + static_cast<std::ptrdiff_t>(tabs), line.end());
        if (newline == std::string::npos)
            break;
        out.push_back('\n');
        pos = newline + 1;
    }
    return out;
}

inline size_t FindDecompilerWrapPosition(const std::string& line, size_t limit)
{
    bool single = false, dbl = false, backtick = false;
    size_t best = std::string::npos;
    size_t leading = 0;
    while (leading < line.size() && (line[leading] == ' ' || line[leading] == '\t'))
        ++leading;
    for (size_t i = 0; i < line.size() && i <= limit + 64; ++i)
    {
        const char c = line[i];
        if (single || dbl || backtick)
        {
            if (c == '\\' && i + 1 < line.size())
            {
                ++i;
                continue;
            }
            if (single && c == '\'')
                single = false;
            else if (dbl && c == '"')
                dbl = false;
            else if (backtick && c == '`')
                backtick = false;
            continue;
        }
        if (c == '-' && i + 1 < line.size() && line[i + 1] == '-')
            break;
        if (c == '\'')
            single = true;
        else if (c == '"')
            dbl = true;
        else if (c == '`')
            backtick = true;
        else if (c == ',')
        {
            size_t candidate = i + 1;
            if (candidate > leading && candidate <= limit)
                best = candidate;
        }
        else if ((c == '+' || c == '-' || c == '*' || c == '/' || c == '%' || c == '^') &&
                 (i == 0 || line[i - 1] != c) && (i + 1 >= line.size() || line[i + 1] != '='))
        {
            size_t candidate = i + 1;
            if (candidate > leading && candidate <= limit)
                best = candidate;
        }
    }
    return best;
}

inline std::string WrapDecompilerLine(const std::string& line, int limit, int indentWidth)
{
    if (limit <= 0 || static_cast<int>(line.size()) <= limit)
        return line;
    if (line.find("--") != std::string::npos || line.find("[[") != std::string::npos ||
        line.find("]]") != std::string::npos)
        return line;
    std::string remaining = line;
    size_t leading = 0;
    while (leading < remaining.size() && (remaining[leading] == ' ' || remaining[leading] == '\t'))
        ++leading;
    const std::string baseIndent = remaining.substr(0, leading);
    const std::string continuation =
        baseIndent + (indentWidth > 0 ? std::string(static_cast<size_t>(indentWidth), ' ') : std::string("\t"));
    std::string result;
    for (int guard = 0; guard < 64; ++guard)
    {
        if (static_cast<int>(remaining.size()) <= limit)
            break;
        size_t split = FindDecompilerWrapPosition(remaining, static_cast<size_t>(limit));
        if (split == std::string::npos || split >= remaining.size())
            break;
        std::string head = TrimRightDecompiler(remaining.substr(0, split));
        if (head.empty())
            break;
        size_t next = split;
        while (next < remaining.size() && (remaining[next] == ' ' || remaining[next] == '\t'))
            ++next;
        if (next >= remaining.size())
            break;
        if (!result.empty())
            result.push_back('\n');
        result += head;
        remaining = continuation + remaining.substr(next);
    }
    if (!result.empty())
        result.push_back('\n');
    result += remaining;
    return result;
}

inline bool EndsWithWord(const std::string& text, const char* word)
{
    const size_t len = std::strlen(word);
    if (text.size() < len)
        return false;
    if (text.compare(text.size() - len, len, word) != 0)
        return false;
    if (text.size() == len)
        return true;
    const char before = text[text.size() - len - 1];
    return !std::isalnum(static_cast<unsigned char>(before)) && before != '_';
}

inline bool ShouldAppendSemicolon(const std::string& trimmed)
{
    if (trimmed.empty() || trimmed.compare(0, 2, "--") == 0)
        return false;
    if (trimmed.find("--") != std::string::npos)
        return false;
    if (trimmed.find("[[") != std::string::npos || trimmed.find("]]") != std::string::npos)
        return false;
    const char last = trimmed.back();
    if (last == ';' || last == ',' || last == '{' || last == '(' || last == '[' || last == '=' || last == '+' ||
        last == '-' || last == '*' || last == '/' || last == '%' || last == '^' || last == '.' || last == ':')
        return false;
    if (EndsWithWord(trimmed, "then") || EndsWithWord(trimmed, "do") || EndsWithWord(trimmed, "else") ||
        EndsWithWord(trimmed, "repeat") || EndsWithWord(trimmed, "function") || EndsWithWord(trimmed, "and") ||
        EndsWithWord(trimmed, "or") || EndsWithWord(trimmed, "not") || EndsWithWord(trimmed, "in"))
        return false;
    const bool functionHeader =
        (trimmed.compare(0, 9, "function ") == 0 || trimmed.compare(0, 15, "local function ") == 0);
    if (trimmed.find("function(") != std::string::npos || trimmed.find("function (") != std::string::npos)
        return false;
    if (functionHeader && trimmed.back() == ')')
        return false;
    return true;
}

inline std::string AppendDecompilerSemicolons(const std::string& source)
{
    std::string out;
    out.reserve(source.size() + source.size() / 10);
    bool blockComment = false;
    bool longString = false;
    size_t pos = 0;
    while (pos <= source.size())
    {
        size_t newline = source.find('\n', pos);
        size_t end = newline == std::string::npos ? source.size() : newline;
        std::string line = source.substr(pos, end - pos);
        const std::string trimmed = TrimDecompiler(line);
        if (blockComment)
        {
            if (trimmed.find("]]") != std::string::npos)
                blockComment = false;
            out += line;
        }
        else if (longString)
        {
            if (trimmed.find("]]") != std::string::npos)
                longString = false;
            out += line;
        }
        else if (trimmed.find("--[[") != std::string::npos)
        {
            if (trimmed.find("]]") == std::string::npos)
                blockComment = true;
            out += line;
        }
        else if (trimmed.find("[[") != std::string::npos)
        {
            if (trimmed.find("]]") == std::string::npos)
                longString = true;
            out += line;
        }
        else if (ShouldAppendSemicolon(trimmed))
        {
            out += trimmed;
            out.push_back(';');
        }
        else
        {
            out += line;
        }
        if (newline == std::string::npos)
            break;
        out.push_back('\n');
        pos = newline + 1;
    }
    return out;
}

inline std::string ApplyDecompilerFormatting(const std::string& source, const DecompilerFormatOptions& options)
{
    std::string out = source;
    if (options.parenthesizeConditions)
    {
        std::string rebuilt;
        rebuilt.reserve(out.size() + out.size() / 16);
        size_t pos = 0;
        while (pos <= out.size())
        {
            size_t newline = out.find('\n', pos);
            size_t end = newline == std::string::npos ? out.size() : newline;
            std::string line = out.substr(pos, end - pos);
            ParenthesizeConditionLine(line);
            rebuilt += line;
            if (newline == std::string::npos)
                break;
            rebuilt.push_back('\n');
            pos = newline + 1;
        }
        out = std::move(rebuilt);
    }
    if (options.indentWidth > 0)
        out = ConvertDecompilerIndent(out, options.indentWidth);
    if (options.columnLimit > 0)
    {
        std::string rebuilt;
        rebuilt.reserve(out.size() + out.size() / 8);
        size_t pos = 0;
        while (pos <= out.size())
        {
            size_t newline = out.find('\n', pos);
            size_t end = newline == std::string::npos ? out.size() : newline;
            std::string line = out.substr(pos, end - pos);
            rebuilt += WrapDecompilerLine(line, options.columnLimit, options.indentWidth);
            if (newline == std::string::npos)
                break;
            rebuilt.push_back('\n');
            pos = newline + 1;
        }
        out = std::move(rebuilt);
    }
    if (options.appendSemicolons)
        out = AppendDecompilerSemicolons(out);
    return out;
}
} // namespace Miscellaneous
