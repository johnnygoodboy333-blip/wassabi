-- Deterministic local smoke suite. No network access, no external downloads.
-- Run in the executor UI or via: python tools/ci_smoke.py --live
-- Writes orion_smoke_result.json into the Orion workspace.

local HttpService = game:GetService("HttpService")

local results = {}
local function check(name, fn)
    local ok, err = pcall(fn)
    results[#results + 1] = {
        name = name,
        pass = ok,
        error = ok and "" or tostring(err),
    }
end

local function assertEqual(actual, expected, label)
    if actual ~= expected then
        error(string.format("%s: expected %s, got %s", label or "value", tostring(expected), tostring(actual)), 2)
    end
end

check("base64 roundtrip", function()
    local payload = "orion\0smoke\255"
    assertEqual(base64decode(base64encode(payload)), payload, "payload")
end)

check("sha256 known vector", function()
    assertEqual(crypt.hash("abc", "sha256"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "digest")
end)

check("lz4 roundtrip", function()
    local payload = string.rep("orion-smoke-", 64)
    local packed = lz4compress(payload)
    assertEqual(lz4decompress(packed, #payload), payload, "payload")
end)

check("zstd roundtrip", function()
    local payload = string.rep("orion-smoke-", 64)
    local packed = zstdcompress(payload)
    assertEqual(zstddecompress(packed), payload, "payload")
end)

check("json roundtrip", function()
    local encoded = HttpService:JSONEncode({ alpha = 1, nested = { value = "ok" } })
    local decoded = HttpService:JSONDecode(encoded)
    assertEqual(decoded.alpha, 1, "alpha")
    assertEqual(decoded.nested.value, "ok", "nested.value")
end)

check("filesystem roundtrip", function()
    local path = "__orion_smoke_tmp.txt"
    writefile(path, "buffer-data")
    assertEqual(isfile(path), true, "isfile")
    assertEqual(readfile(path), "buffer-data", "readfile")
    delfile(path)
    assertEqual(isfile(path), false, "delfile")
end)

check("closures hook and restore", function()
    local function target(x)
        return x + 1
    end
    local original = hookfunction(target, function(x)
        return x * 10
    end)
    assertEqual(type(original), "function", "original handle")
    assertEqual(target(2), 20, "hooked result")
    restorefunction(target)
    assertEqual(target(2), 3, "restored result")
end)

check("getgenv identity", function()
    local env = getgenv()
    assertEqual(type(env), "table", "getgenv type")
    env.__orion_smoke_marker = 4080
    assertEqual(getgenv().__orion_smoke_marker, 4080, "marker")
    env.__orion_smoke_marker = nil
end)

check("instance lookup", function()
    local players = game:GetService("Players")
    assertEqual(players.ClassName, "Players", "Players class")
    local instances = getinstances()
    assertEqual(type(instances), "table", "getinstances type")
    if #instances == 0 then
        error("getinstances returned an empty table")
    end
    local clone = cloneref(players)
    assertEqual(clone.ClassName, "Players", "cloneref class")
end)

check("getperf reports numeric perf counters", function()
    assertEqual(type(getperf), "function", "getperf type")
    local perf = getperf()
    assertEqual(type(perf), "table", "perf table")
    for _, field in ipairs({ "compile_ms", "load_ms", "execute_ms", "total_ms", "source_bytes", "bytecode_bytes", "yields", "memory_bytes" }) do
        assertEqual(type(perf[field]), "number", field)
        if perf[field] < 0 then
            error(field .. " must be non-negative")
        end
    end
    assertEqual(type(perf.cache_hit), "boolean", "cache_hit")
    assertEqual(type(perf.global), "table", "global")
end)

check("getperf_history returns bounded records", function()
    assertEqual(type(getperf_history), "function", "getperf_history type")
    local history = getperf_history(4)
    assertEqual(type(history), "table", "history table")
    for _, entry in ipairs(history) do
        assertEqual(type(entry.execute_ms), "number", "execute_ms")
        assertEqual(type(entry.cache_hit), "boolean", "cache_hit")
        assertEqual(type(entry.yields), "number", "yields")
    end
end)

check("api manifest metadata table is populated", function()
    assertEqual(type(__orion_api_meta), "function", "meta function")
    local meta = __orion_api_meta()
    assertEqual(type(meta.getperf), "table", "getperf metadata")
    assertEqual(type(meta.getperf.signature), "string", "signature")
    assertEqual(type(meta.getperf.description), "string", "description")
end)

check("build identity metadata is exposed", function()
    assertEqual(type(getbuildinfo), "function", "getbuildinfo type")
    local info = getbuildinfo()
    assertEqual(type(info), "table", "build info table")
    assertEqual(type(info.version), "string", "version")
    assertEqual(type(info.version_full), "string", "version_full")
    assertEqual(type(info.build), "string", "build")
    assertEqual(type(info.commit), "string", "commit")
    assertEqual(type(info.brand), "string", "brand")
    assertEqual(type(info.protocol_salt), "number", "protocol_salt")
    assert(info.protocol_salt >= 0 and info.protocol_salt <= 4294967295, "protocol_salt unsigned")
    assertEqual(info.lua_anchor, true, "lua watermark anchor")
    assert(info.trust == "unsigned" or info.trust == "official", "build trust " .. tostring(info.trust))
    assertEqual(info.intact, true, "watermark intact")
    local version = getexecutorversion()
    assertEqual(type(version), "string", "executor version")
    assert(string.find(version, info.build, 1, true) ~= nil, "version includes build id")
end)

check("extended crypt encodings and checksums work", function()
    assertEqual(crypt.hex.decode(crypt.hex.encode("orion173")), "orion173", "hex roundtrip")
    assertEqual(crypt.url.decode(crypt.url.encode("a b+c=1&2")), "a b+c=1&2", "url roundtrip")
    assertEqual(crypt.base32.decode(crypt.base32.encode("hello world")), "hello world", "base32 roundtrip")
    assertEqual(crypt.base85.decode(crypt.base85.encode("hello world!")), "hello world!", "base85 roundtrip")
    assertEqual(crypt.rot13(crypt.rot13("OrionExecutor")), "OrionExecutor", "rot13 roundtrip")
    assertEqual(crypt.xor(crypt.xor("secret", "k1"), "k1"), "secret", "xor roundtrip")
    assertEqual(type(crypt.crc32("abc")), "number", "crc32 type")
    assertEqual(type(crypt.adler32("abc")), "number", "adler32 type")
    assertEqual(type(crypt.xxhash32("abc", 42)), "number", "xxhash32 type")
    assertEqual(type(crypt.murmur3("abc", 42)), "number", "murmur3 type")
    assertEqual(#crypt.fnv1a("abc"), 16, "fnv1a len")
    assertEqual(#crypt.uuid(), 36, "uuid v4 len")
    assertEqual(#crypt.pbkdf2("pw", "salt", 10, 16), 32, "pbkdf2 hex len")
    assertEqual(crypt.constanttimecompare("abc", "abc"), true, "constant time eq")
    assertEqual(crypt.constanttimecompare("abc", "abd"), false, "constant time neq")
end)

check("FilterBase composable filters work", function()
    assertEqual(type(FilterBase), "table", "FilterBase table")
    local tf = TypeFilter.new(1, "string")
    local lf = LengthFilter.new(1, 3, 10)
    local combined = AllFilter.new(tf, lf)
    assertEqual(combined:Matches("hello"), true, "AllFilter match")
    assertEqual(combined:Matches("hi"), false, "AllFilter short fail")
    assertEqual(NotFilter.new(tf):Matches(123), true, "NotFilter match")
    assertEqual(GreaterThanFilter.new(1, 5):Matches(10), true, "GreaterThanFilter")
    assertEqual(LessThanFilter.new(1, 5):Matches(2), true, "LessThanFilter")
    assertEqual(CallableFilter.new(1):Matches(function() end), true, "CallableFilter")
end)

check("closure, debug, and filesystem helpers work", function()
    local function sample(a, b)
        return a + b
    end
    local ci = getclosureinfo(sample)
    assertEqual(ci.is_l, true, "closure is_l")
    assertEqual(ci.nparams, 2, "closure nparams")
    assertEqual(type(isfunctionprotected(sample)), "boolean", "isfunctionprotected")
    assertEqual(debug.getconstantcount(sample) >= 0, true, "getconstantcount")
    assertEqual(debug.getupvaluecount(sample), 0, "getupvaluecount")
    assertEqual(debug.getprotocount(sample), 0, "getprotocount")
    assertEqual(getfileextension("dir/test.lua"), ".lua", "getfileextension")
    assertEqual(getfilename("dir/test.lua"), "test.lua", "getfilename")
    assertEqual(getparentfolder("dir/sub/test.lua"), "dir/sub", "getparentfolder")
    assertEqual(bit.tohex(0xAB, 4), "00ab", "bit.tohex len")
    assertEqual(bit.tohex(0xAB, -4), "00AB", "bit.tohex upper")
    assertEqual(bit.popcount(0b1011), 3, "bit.popcount")
    assertEqual(bit.extract(0b10110, 1, 3), 0b011, "bit.extract")
    assertEqual(bit.btest(0b1010, 0b0010), true, "bit.btest")
    assertEqual(crypt.rc4(crypt.rc4("hello", "k"), "k"), "hello", "rc4 roundtrip")
    assertEqual(crypt.caesar(crypt.caesar("Orion", 5), -5), "Orion", "caesar roundtrip")
    assertEqual(#crypt.siphash("abc", 1, 2), 16, "siphash len")
    assertEqual(type(getosinfo().threads), "number", "getosinfo")
    assertEqual(type(getuptime()), "number", "getuptime")
    assertEqual(type(getmemoryusage().lua_kb), "number", "getmemoryusage")
    assertEqual(bit.bcheck(bit.bset(0, 3), 3), true, "bit.bset/bcheck")
    assertEqual(bit.bcheck(bit.bclear(8, 3), 3), false, "bit.bclear")
    assertEqual(bit.btoggle(0, 2), 4, "bit.btoggle")
    assertEqual(bit.signext(0xFF, 8), -1, "bit.signext")
    assertEqual(bit.frombytes(1, 2, 3, 4), 0x04030201, "bit.frombytes")
    assertEqual(#crypt.sha256("abc"), 64, "crypt.sha256")
    assertEqual(#crypt.md5("abc"), 32, "crypt.md5")
    assertEqual(#crypt.hmac_sha256("abc", "key"), 64, "crypt.hmac_sha256")
    assertEqual(crypt.rle.decode(crypt.rle.encode("aaabbc")), "aaabbc", "rle roundtrip")
    assertEqual(crypt.luhn("79927398713"), true, "luhn valid")
    assertEqual(formatbytes(1536), "1.50 KB", "formatbytes")
    assertEqual(formatduration(3665), "1h 01m 05s", "formatduration")
    local orig = { a = { b = 1 } }
    local cloned = deepclone(orig)
    cloned.a.b = 9
    assertEqual(orig.a.b, 1, "deepclone isolation")
    deepfreeze(cloned)
    assertEqual(isreadonly(cloned) and isreadonly(cloned.a), true, "deepfreeze")
    assertEqual(deepequal({ x = { 1, 2 } }, { x = { 1, 2 } }), true, "deepequal true")
    assertEqual(deepequal({ x = 1 }, { x = 2 }), false, "deepequal false")
    assertEqual(#tablekeys({ a = 1, b = 2, c = 3 }), 3, "tablekeys")
    assertEqual(#tablevalues({ a = 1, b = 2 }), 2, "tablevalues")
    assertEqual(tablecount({ a = 1, b = 2, c = 3, d = 4 }), 4, "tablecount")
    local merged = tablemerge({ a = 1 }, { b = 2 })
    assertEqual(merged.a + merged.b, 3, "tablemerge")
    assertEqual(crypt.binary.decode(crypt.binary.encode("AB")), "AB", "binary roundtrip")
    assertEqual(crypt.atbash(crypt.atbash("Orion")), "Orion", "atbash roundtrip")
    assertEqual(type(getcpucount()), "number", "getcpucount")
    assertEqual(type(getmonitorcount()), "number", "getmonitorcount")
    assertEqual(type(gettimezone().utc_offset_minutes), "number", "gettimezone")
    assertEqual(type(debug.getconstanttypes(function() return 1 end)), "table", "getconstanttypes")
    local inv = tableinvert({ a = "x", b = "y" })
    assertEqual(inv.x, "a", "tableinvert")
    assertEqual(tableisarray({ 10, 20, 30 }), true, "tableisarray true")
    assertEqual(tableisarray({ a = 1 }), false, "tableisarray false")
    assertEqual(tablecontains({ 10, 20, 30 }, 20), true, "tablecontains")
    assertEqual(tablefind({ a = 42, b = 99 }, 42), "a", "tablefind")
    assertEqual(#tableflatten({ 1, { 2, { 3, 4 } } }), 4, "tableflatten")
    assertEqual(#tableunique({ 1, 2, 1, 3, 2 }), 3, "tableunique")
    assertEqual(#tablechunk({ 1, 2, 3, 4, 5 }, 2), 3, "tablechunk")
    assertEqual(strtrim("  orion  "), "orion", "strtrim")
    assertEqual(#strsplit("a,b,c", ","), 3, "strsplit")
    assertEqual(strstartswith("orion_v1", "orion"), true, "strstartswith")
    assertEqual(strendswith("orion_v1", "_v1"), true, "strendswith")
    assertEqual(strreplace("foo bar foo", "foo", "baz"), "baz bar baz", "strreplace")
    assertEqual(#crypt.fnv1a64("orion"), 16, "fnv1a64")
    assertEqual(crypt.vigenere.decode(crypt.vigenere.encode("HelloWorld", "KEY"), "KEY"), "HelloWorld", "vigenere")
    assertEqual(crypt.morse.decode(crypt.morse.encode("SOS 123")), "SOS 123", "morse")
    assertEqual(crypt.railfence.decode(crypt.railfence.encode("WEAREDISCOVERED", 3), 3), "WEAREDISCOVERED", "railfence")
end)

local passed, failed = 0, 0
for _, result in ipairs(results) do
    if result.pass then
        passed = passed + 1
    else
        failed = failed + 1
    end
end

local executorName = "unknown"
if type(identifyexecutor) == "function" then
    local ok, name = pcall(identifyexecutor)
    if ok and name then
        executorName = tostring(name)
    end
end

local report = {
    ok = failed == 0,
    executor = executorName,
    passed = passed,
    failed = failed,
    total = #results,
    results = results,
}
local encoded = HttpService:JSONEncode(report)
writefile("orion_smoke_result.json", encoded)
print(string.format("[orion-smoke] %d/%d passed (%d failed)", passed, #results, failed))
