// â”€â”€ Save progress overlay â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
// saveinstance() runs synchronously on Roblox's Lua thread, so the game and the
// ImGui overlay cannot repaint while it works. This small topmost window lives
// on its own thread and keeps updating with live instance / byte counters.
namespace save_progress
{
std::atomic<long long> g_instances{0};
std::atomic<long long> g_bytes{0};
std::atomic<bool> g_cancelled{false};
std::mutex g_mutex;
std::thread g_thread;
HANDLE g_ready = nullptr;
HWND g_hwnd = nullptr;
bool g_class_registered = false;
ULONGLONG g_showTick = 0;
bool g_hoverClose = false;
bool g_trackingMouse = false;
int g_targetX = 0;
int g_targetY = 28;
int g_currentAlpha = 0;
bool g_closing = false;
ULONGLONG g_closeTick = 0;
int g_closeStartAlpha = 0;
constexpr int kSlideInDistance = 26;
constexpr int kSlideInMs = 280;
constexpr int kFadeOutMs = 140;

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_TIMER:
    {
        const ULONGLONG now = GetTickCount64();
        if (g_closing)
        {
            double t = static_cast<double>(now - g_closeTick) / static_cast<double>(kFadeOutMs);
            if (t > 1.0)
                t = 1.0;
            g_currentAlpha = static_cast<int>(g_closeStartAlpha * (1.0 - t));
            if (g_currentAlpha < 0)
                g_currentAlpha = 0;
            SetLayeredWindowAttributes(hwnd, 0, static_cast<BYTE>(g_currentAlpha), LWA_ALPHA);
            if (t >= 1.0)
            {
                KillTimer(hwnd, 1);
                DestroyWindow(hwnd);
                return 0;
            }
        }
        else
        {
            double t = static_cast<double>(now - g_showTick) / static_cast<double>(kSlideInMs);
            if (t > 1.0)
                t = 1.0;
            const double ease = 1.0 - (1.0 - t) * (1.0 - t) * (1.0 - t);
            g_currentAlpha = static_cast<int>(255.0 * ease);
            const int x = g_targetX - static_cast<int>(kSlideInDistance * (1.0 - ease));
            SetWindowPos(hwnd, nullptr, x, g_targetY, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            SetLayeredWindowAttributes(hwnd, 0, static_cast<BYTE>(g_currentAlpha), LWA_ALPHA);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
    {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;

        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, w, h);
        HGDIOBJ oldbmp = SelectObject(mem, bmp);
        SetBkMode(mem, TRANSPARENT);

        // Dark rounded card matching the top-right toast notifications.
        HBRUSH bg = CreateSolidBrush(RGB(17, 17, 20));
        HPEN border = CreatePen(PS_SOLID, 1, RGB(56, 56, 62));
        HGDIOBJ oldPen = SelectObject(mem, border);
        HGDIOBJ oldBrush = SelectObject(mem, bg);
        RoundRect(mem, 0, 0, w, h, 14, 14);
        SelectObject(mem, oldBrush);
        SelectObject(mem, oldPen);
        DeleteObject(bg);
        DeleteObject(border);

        // Status dot with a gently pulsing halo (same visual as toast cards).
        {
            const int dot_x = 22;
            const int dot_y = 19;
            const double pulse = 0.5 + 0.5 * sin(static_cast<double>(GetTickCount64() - g_showTick) / 220.0);
            const int haloR = 5 + static_cast<int>(pulse * 2.0);
            const int haloV = 32 + static_cast<int>(pulse * 10.0);
            HBRUSH haloTrack = CreateSolidBrush(RGB(haloV, haloV + 1, haloV + 5));
            HGDIOBJ hOld = SelectObject(mem, haloTrack);
            HGDIOBJ hPen = SelectObject(mem, GetStockObject(NULL_PEN));
            Ellipse(mem, dot_x - haloR, dot_y - haloR, dot_x + haloR, dot_y + haloR);
            SelectObject(mem, hOld);
            SelectObject(mem, hPen);
            DeleteObject(haloTrack);
            HBRUSH dotBrush = CreateSolidBrush(RGB(224, 226, 232));
            HGDIOBJ dOld = SelectObject(mem, dotBrush);
            HGDIOBJ dPen = SelectObject(mem, GetStockObject(NULL_PEN));
            Ellipse(mem, dot_x - 3, dot_y - 3, dot_x + 3, dot_y + 3);
            SelectObject(mem, dOld);
            SelectObject(mem, dPen);
            DeleteObject(dotBrush);
        }

        // Small muted title.
        HFONT font = CreateFontW(-12, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH,
                                 L"Segoe UI");
        HGDIOBJ oldFont = font ? SelectObject(mem, font) : nullptr;
        SetTextColor(mem, RGB(154, 158, 168));
        RECT title{34, 10, w - 42, 26};
        DrawTextW(mem, L"SAVE INSTANCE", -1, &title, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        if (oldFont)
            SelectObject(mem, oldFont);
        if (font)
            DeleteObject(font);

        // Rounded close/cancel button.
        RECT closeRect{w - 31, 8, w - 9, 30};
        HBRUSH closeBg = CreateSolidBrush(g_hoverClose ? RGB(56, 56, 62) : RGB(32, 33, 38));
        HGDIOBJ cbOld = SelectObject(mem, closeBg);
        HGDIOBJ cbPen = SelectObject(mem, CreatePen(PS_SOLID, 1, RGB(56, 56, 62)));
        RoundRect(mem, closeRect.left, closeRect.top, closeRect.right, closeRect.bottom, 10, 10);
        DeleteObject(SelectObject(mem, cbPen));
        SelectObject(mem, cbOld);
        DeleteObject(closeBg);
        HFONT closeFont = CreateFontW(-11, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH,
                                      L"Segoe UI");
        HGDIOBJ oldCloseFont = closeFont ? SelectObject(mem, closeFont) : nullptr;
        SetTextColor(mem, g_hoverClose ? RGB(255, 255, 255) : RGB(178, 181, 190));
        DrawTextW(mem, L"X", -1, &closeRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (oldCloseFont)
            SelectObject(mem, oldCloseFont);
        if (closeFont)
            DeleteObject(closeFont);

        // Main info line.
        HFONT infoFont = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                     OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH,
                                     L"Segoe UI");
        HGDIOBJ oldInfo = infoFont ? SelectObject(mem, infoFont) : nullptr;
        SetTextColor(mem, RGB(240, 241, 244));
        wchar_t info[160];
        swprintf_s(info, L"Instances: %lld     Written: %.2f MB",
                   static_cast<long long>(g_instances.load(std::memory_order_relaxed)),
                   static_cast<double>(g_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0));
        RECT line{34, 26, w - 18, 48};
        DrawTextW(mem, info, -1, &line, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        if (oldInfo)
            SelectObject(mem, oldInfo);
        if (infoFont)
            DeleteObject(infoFont);

        // Thin rounded progress track near the bottom, like toast progress lines.
        RECT track{18, h - 17, w - 18, h - 13};
        const int trackH = track.bottom - track.top;
        const int trackW = track.right - track.left;
        HBRUSH trackBrush = CreateSolidBrush(RGB(37, 38, 42));
        HGDIOBJ tOld = SelectObject(mem, trackBrush);
        HGDIOBJ tPen = SelectObject(mem, GetStockObject(NULL_PEN));
        RoundRect(mem, track.left, track.top, track.right, track.bottom, trackH, trackH);
        SelectObject(mem, tOld);
        SelectObject(mem, tPen);
        DeleteObject(trackBrush);

        // Smooth left-to-right filling bar (eases out as it approaches full).
        const double elapsed = static_cast<double>(GetTickCount64() - g_showTick) / 1000.0;
        const double progress = 1.0 - exp(-elapsed / 2.2);
        int fillW = static_cast<int>(trackW * progress);
        if (fillW > 0)
        {
            if (fillW < trackH)
                fillW = trackH;
            if (fillW > trackW)
                fillW = trackW;
            HRGN clip = CreateRoundRectRgn(track.left, track.top, track.right + 1, track.bottom + 1, trackH, trackH);
            SelectClipRgn(mem, clip);
            HBRUSH fillBrush = CreateSolidBrush(RGB(224, 226, 232));
            HGDIOBJ fOld = SelectObject(mem, fillBrush);
            HGDIOBJ fPen = SelectObject(mem, GetStockObject(NULL_PEN));
            RoundRect(mem, track.left, track.top, track.left + fillW, track.bottom, trackH, trackH);
            SelectObject(mem, fOld);
            SelectObject(mem, fPen);
            DeleteObject(fillBrush);
            SelectClipRgn(mem, nullptr);
            DeleteObject(clip);
        }

        BitBlt(hdc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
        SelectObject(mem, oldbmp);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_MOUSEMOVE:
    {
        const int x = static_cast<short>(LOWORD(lp));
        const int y = static_cast<short>(HIWORD(lp));
        RECT client{};
        GetClientRect(hwnd, &client);
        const int w = client.right - client.left;
        const bool hover = x >= w - 40 && x <= w - 4 && y >= 4 && y <= 36;
        if (hover != g_hoverClose)
        {
            g_hoverClose = hover;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (!g_trackingMouse)
        {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            g_trackingMouse = true;
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        g_trackingMouse = false;
        if (g_hoverClose)
        {
            g_hoverClose = false;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONDOWN:
    {
        RECT client{};
        GetClientRect(hwnd, &client);
        const int w = client.right - client.left;
        const int x = static_cast<short>(LOWORD(lp));
        const int y = static_cast<short>(HIWORD(lp));
        if (x >= w - 40 && y <= 36)
        {
            g_cancelled.store(true, std::memory_order_release);
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }
        return 0;
    }
    case WM_CLOSE:
        if (!g_closing)
        {
            g_closing = true;
            g_closeTick = GetTickCount64();
            g_closeStartAlpha = g_currentAlpha < 24 ? 24 : g_currentAlpha;
        }
        return 0;
    case WM_DESTROY:
        g_hwnd = nullptr;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void thread_main()
{
    if (!g_class_registered)
    {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = wnd_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"OrionSaveProgress";
        RegisterClassExW(&wc);
        g_class_registered = true;
    }
    const int w = 340, h = 84;
    g_targetX = GetSystemMetrics(SM_CXSCREEN) - w - 28;
    g_targetY = 28;
    const int startX = g_targetX - kSlideInDistance;
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
                                L"OrionSaveProgress", L"", WS_POPUP, startX, g_targetY, w, h, nullptr, nullptr,
                                GetModuleHandleW(nullptr), nullptr);
    g_hwnd = hwnd;
    if (hwnd)
    {
        HRGN region = CreateRoundRectRgn(0, 0, w + 1, h + 1, 14, 14);
        if (region)
            SetWindowRgn(hwnd, region, TRUE);
        g_currentAlpha = 0;
        SetLayeredWindowAttributes(hwnd, 0, 0, LWA_ALPHA);
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        UpdateWindow(hwnd);
        SetTimer(hwnd, 1, 16, nullptr);
    }
    if (g_ready)
        SetEvent(g_ready);
    if (!hwnd)
        return;

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

void show(bool enabled = true)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_thread.joinable())
        return;
    g_instances.store(0, std::memory_order_relaxed);
    g_bytes.store(0, std::memory_order_relaxed);
    g_cancelled.store(false, std::memory_order_release);
    g_showTick = GetTickCount64();
    g_hoverClose = false;
    g_trackingMouse = false;
    g_closing = false;
    g_closeTick = 0;
    g_closeStartAlpha = 0;
    g_currentAlpha = 0;
    if (!enabled)
        return;
    if (g_ready)
    {
        CloseHandle(g_ready);
        g_ready = nullptr;
    }
    g_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_thread = std::thread(thread_main);
    if (g_ready)
        WaitForSingleObject(g_ready, 500);
}

void update(long long instances, size_t bytes)
{
    g_instances.store(instances, std::memory_order_relaxed);
    g_bytes.store(static_cast<long long>(bytes), std::memory_order_relaxed);
}

bool cancelled()
{
    return g_cancelled.load(std::memory_order_acquire);
}

void hide()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_thread.joinable())
        return;
    if (g_hwnd)
        PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
    g_thread.join();
    if (g_ready)
    {
        CloseHandle(g_ready);
        g_ready = nullptr;
    }
}

struct guard
{
    guard() { show(); }
    ~guard() { hide(); }
};
} // namespace save_progress

// â”€â”€ RBXL (XML place) serializer â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
// Produces a real Roblox place XML document that Studio opens directly, so a
// saveinstance() dump can be inspected/edited like any downloaded place.
namespace rbxl
{
enum class Kind
{
    Bool,
    Int,
    Int64,
    Float,
    Double,
    String,
    ProtectedString,
    Content,
    Color3,
    Color3uint8,
    BrickColor,
    Vector2,
    Vector3,
    Vector2int16,
    Vector3int16,
    CFrame,
    UDim,
    UDim2,
    Rect,
    NumberRange,
    Token
};

struct CachedProp
{
    std::string name;     // Lua property name
    std::string xml_name; // property name written into the place XML
    Kind kind;
};

struct ClassInfo
{
    std::vector<CachedProp> props;
};

// Property metadata is resolved once per class (per save call) instead of per
// instance; this is what keeps large places fast.
static thread_local std::unordered_map<uintptr_t, ClassInfo> g_class_cache;
static std::mutex g_type_log_mutex;
static std::unordered_set<std::string> g_logged_types;

static void log_skipped_type(const std::string& type)
{
    if (type.empty())
        return;
    std::lock_guard<std::mutex> lock(g_type_log_mutex);
    if (g_logged_types.insert(type).second)
        LOGF("SaveInstance", "property type '%s' is not serialised", type.c_str());
}

static std::string to_lower_ascii(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

static std::string xml_escape(const std::string& in)
{
    std::string out;
    out.reserve(in.size() + 16);
    for (unsigned char c : in)
    {
        switch (c)
        {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += "&quot;";
            break;
        default:
            if (c == '\n' || c == '\r' || c == '\t' || c >= 0x20)
                out += static_cast<char>(c);
            else
                out += ' ';
            break;
        }
    }
    return out;
}

static std::string fmt_num(double v, bool single)
{
    if (!std::isfinite(v))
        return "0";
    char buf[64];
    if (single)
        snprintf(buf, sizeof(buf), "%.9g", v);
    else
        snprintf(buf, sizeof(buf), "%.17g", v);
    return buf;
}

static bool read_type_name(uintptr_t prop, std::string& out)
{
    const uintptr_t type_info = Reflection::seh_read_ptr(prop + ClientOffsets::Property::TypeInfo);
    if (!type_info)
        return false;
    const char* src = nullptr;
    const uintptr_t name_ptr = Reflection::seh_read_ptr(type_info + ClientOffsets::TypeInfo::Name);
    if (name_ptr && Reflection::can_read(name_ptr, 1))
        src = reinterpret_cast<const char*>(name_ptr);
    else if (Reflection::can_read(type_info + ClientOffsets::TypeInfo::Name, 1))
        src = reinterpret_cast<const char*>(type_info + ClientOffsets::TypeInfo::Name);
    if (!src)
        return false;
    char buf[64] = {};
    size_t len = 0;
    __try
    {
        while (len < 48 && src[len] >= 0x20 && src[len] <= 0x7E)
        {
            buf[len] = src[len];
            ++len;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
    if (len == 0)
        return false;
    out.assign(buf, len);
    return true;
}

// Reads a member from a Lua table / userdata / vector; leaves it on the stack.
// True only while running inside the batch property pcall: direct lookups are
// allowed there because any Lua error unwinds back to that protected call.
static bool g_direct_lookup = false;

static bool push_member(lua_State* L, int idx, const char* key)
{
    idx = lua_absindex(L, idx);
    const int top = lua_gettop(L);
    if (lua_istable(L, idx) || lua_isvector(L, idx))
    {
        lua_getfield(L, idx, key);
    }
    else if (lua_isuserdata(L, idx))
    {
        if (g_direct_lookup)
        {
            lua_getfield(L, idx, key);
        }
        else
        {
            lua_pushcfunction(L, Reflection::protected_getfield, ("saveinstance_getfield"));
            lua_pushvalue(L, idx);
            lua_pushstring(L, key);
            if (lua_pcall(L, 2, 1, 0) != LUA_OK)
            {
                lua_settop(L, top);
                return false;
            }
        }
    }
    else
    {
        return false;
    }
    if (lua_isnil(L, -1))
    {
        lua_settop(L, top);
        return false;
    }
    return true;
}

static bool member_num(lua_State* L, int idx, const char* key, double& out)
{
    if (!push_member(L, idx, key))
        return false;
    const bool ok = lua_isnumber(L, -1) != 0;
    if (ok)
        out = lua_tonumber(L, -1);
    lua_pop(L, 1);
    return ok;
}

static bool get_rgb(lua_State* L, int idx, double& r, double& g, double& b)
{
    return member_num(L, idx, "R", r) && member_num(L, idx, "G", g) && member_num(L, idx, "B", b);
}

static bool read_cframe(lua_State* L, int idx, double c[12])
{
    idx = lua_absindex(L, idx);
    const int top = lua_gettop(L);
    // Preferred: CFrame:GetComponents() -> x,y,z, R00..R22
    if (push_member(L, idx, "GetComponents") && lua_isfunction(L, -1))
    {
        lua_pushvalue(L, idx);
        if (lua_pcall(L, 1, 12, 0) == LUA_OK)
        {
            bool ok = true;
            for (int i = 0; i < 12; ++i)
            {
                if (!lua_isnumber(L, top + 1 + i))
                {
                    ok = false;
                    break;
                }
            }
            if (ok)
            {
                for (int i = 0; i < 12; ++i)
                    c[i] = lua_tonumber(L, top + 1 + i);
                lua_settop(L, top);
                return true;
            }
        }
        lua_settop(L, top);
    }
    // Fallback: X/Y/Z + RightVector/UpVector/LookVector
    double x = 0, y = 0, z = 0;
    if (!member_num(L, idx, "X", x) || !member_num(L, idx, "Y", y) || !member_num(L, idx, "Z", z))
    {
        lua_settop(L, top);
        return false;
    }
    double basis[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    const char* vec_names[3] = {"RightVector", "UpVector", "LookVector"};
    for (int i = 0; i < 3; ++i)
    {
        if (push_member(L, idx, vec_names[i]))
        {
            const int vidx = lua_gettop(L);
            double vx = 0, vy = 0, vz = 0;
            if (member_num(L, vidx, "X", vx) && member_num(L, vidx, "Y", vy) && member_num(L, vidx, "Z", vz))
            {
                const double sign = (i == 2) ? -1.0 : 1.0;
                basis[i * 3 + 0] = vx * sign;
                basis[i * 3 + 1] = vy * sign;
                basis[i * 3 + 2] = vz * sign;
            }
        }
        lua_settop(L, top);
    }
    c[0] = x;
    c[1] = y;
    c[2] = z;
    for (int i = 0; i < 9; ++i)
        c[3 + i] = basis[i];
    return true;
}

static bool classify_kind(const std::string& type, Kind& out)
{
    if (type == "bool")
        out = Kind::Bool;
    else if (type == "int")
        out = Kind::Int;
    else if (type == "int64")
        out = Kind::Int64;
    else if (type == "float")
        out = Kind::Float;
    else if (type == "double")
        out = Kind::Double;
    else if (type == "string")
        out = Kind::String;
    else if (type == "protectedstring")
        out = Kind::ProtectedString;
    else if (type == "content" || type == "contentid")
        out = Kind::Content;
    else if (type == "color3")
        out = Kind::Color3;
    else if (type == "color3uint8")
        out = Kind::Color3uint8;
    else if (type == "brickcolor")
        out = Kind::BrickColor;
    else if (type == "vector2")
        out = Kind::Vector2;
    else if (type == "vector3")
        out = Kind::Vector3;
    else if (type == "vector2int16")
        out = Kind::Vector2int16;
    else if (type == "vector3int16")
        out = Kind::Vector3int16;
    else if (type == "coordinateframe" || type == "cframe")
        out = Kind::CFrame;
    else if (type == "udim")
        out = Kind::UDim;
    else if (type == "udim2")
        out = Kind::UDim2;
    else if (type == "rect" || type == "rect2d")
        out = Kind::Rect;
    else if (type == "numberrange")
        out = Kind::NumberRange;
    else if (type == "token" || type == "enum")
        out = Kind::Token;
    else
        return false;
    return true;
}

static bool is_skipped_type(const std::string& type)
{
    static const std::unordered_set<std::string> kSkip = {
        "ref", "instance", "camera", "terrain", "font", "fontface", "numbersequence", "colorsequence",
        "colorsequencekeypoint", "numbersequencekeypoint", "faces", "axes", "physicalproperties", "ray", "region3",
        "region3int16", "sharedstring", "binarystring", "uniqueid", "soundgroup", "sharedtable", "pathwaypoint",
        "dockwidgetpluginguiinfo", "catalogsearchparams"};
    return kSkip.count(type) != 0;
}

// Read-only, derived or legacy-noise properties that Studio either recomputes
// or ignores; skipping them keeps the file smaller and much faster to write.
// Categories are user-selectable from the internal UI SaveInstance settings.
static bool skip_prop_name(const std::string& name, bool basepart, const SaveOptions& opt)
{
    if (name.empty())
        return true;
    if (opt.skipDerivedProps &&
        (name.rfind("__", 0) == 0 || name.find("_xml") != std::string::npos || name.rfind("Absolute", 0) == 0))
        return true;
    if (opt.extraSkipProps.count(name))
        return true;
    static const std::unordered_set<std::string> kAlways = {"Name",      "Archivable", "Parent",     "ClassName",
                                                            "className", "archivable", "brickColor"};
    if (kAlways.count(name))
        return true;

    if (opt.skipPartNoise)
    {
        if (basepart && (name == "Position" || name == "Orientation" || name == "Rotation" ||
                         name == "Velocity" || name == "RotVelocity"))
            return true;
        static const std::unordered_set<std::string> kPartNoise = {
            "DataCost",         "RobloxLocked",      "Sandboxed",         "SourceAssetId",    "ResizeIncrement",
            "ReceiveAge",       "RootPriority",      "AssemblyMass",      "CenterOfMass",     "ExtentsCFrame",
            "ExtentsSize",      "Mass",              "MaterialVariant",   "SpecificGravity",  "Friction",
            "Elasticity",       "AudioCanCollide",   "BackParamA",        "BackParamB",       "BottomParamA",
            "BottomParamB",     "FrontParamA",       "FrontParamB",       "LeftParamA",       "LeftParamB",
            "RightParamA",      "RightParamB",       "TopParamA",         "TopParamB",        "TopSurfaceInput",
            "BottomSurfaceInput", "FrontSurfaceInput", "BackSurfaceInput", "LeftSurfaceInput", "RightSurfaceInput",
            "DoubleSided",      "HasJointOffset",    "HasSkinnedMesh",    "JointOffset",      "MeshSize",
            "UnscaledCofm",     "UnscaledVolume",    "WorldPivot"};
        if (kPartNoise.count(name))
            return true;
    }

    if (opt.skipLegacyNoise)
    {
        static const std::unordered_set<std::string> kLegacy = {
            "Active",        "Massless",       "Locked",        "CastShadow",    "CanTouch",
            "CanQuery",      "CollisionGroup", "TopSurface",    "BottomSurface", "FrontSurface",
            "BackSurface",   "LeftSurface",    "RightSurface",  "AutoLocalize",  "SelectionGroup",
            "Localize",      "IsNotOccluded",  "Selectable",    "Interactable",  "Draggable"};
        if (kLegacy.count(name))
            return true;
    }

    if (opt.skipUiNoise)
    {
        static const std::unordered_set<std::string> kUi = {
            "FormFactor",      "GuiState",        "InputSink",       "Style",           "TextDirection",
            "BorderMode",      "SizeConstraint",  "AutomaticSize",   "RawRect2D",       "ClippedRect",
            "SelectionRect2D", "TextBounds",      "TotalGroupScale", "SelectionOrder",  "PivotOffset",
            "Reflectance",     "Rotation",        "EnableSkinning",  "IsLoaded",        "TextFits",
            "TextWrap",        "RichText",        "LocalizedText"};
        if (kUi.count(name))
            return true;
    }

    if (opt.skipVisualExtras)
    {
        static const std::unordered_set<std::string> kVisual = {
            "Transparency",          "ZIndex",               "LayoutOrder",           "BorderSizePixel",
            "BackgroundTransparency", "TextTransparency",    "TextStrokeTransparency", "ImageTransparency"};
        if (kVisual.count(name))
            return true;
    }
    return false;
}

static const ClassInfo& class_info(lua_State* L, int instIdx, uintptr_t instAddr, uintptr_t classDesc,
                                   const SaveOptions& opt)
{
    auto it = g_class_cache.find(classDesc);
    if (it != g_class_cache.end())
        return it->second;

    ClassInfo info;
    std::vector<uintptr_t> props;
    if (instAddr)
        props = Reflection::get_all_properties_for_instance(instAddr);

    bool basepart = false;
    for (uintptr_t prop : props)
    {
        const char* raw = Reflection::get_property_name(prop);
        if (raw && std::strcmp(raw, "CFrame") == 0)
        {
            basepart = true;
            break;
        }
    }

    std::unordered_set<std::string> seen_xml;
    info.props.reserve(props.size() / 2);
    for (uintptr_t prop : props)
    {
        const char* raw_name = Reflection::get_property_name(prop);
        if (!raw_name)
            continue;
        const std::string name(raw_name);
        if (skip_prop_name(name, basepart, opt))
            continue;
        // Skip hidden / write-only descriptors: they would only throw and force
        // the slow per-property fallback path during serialization.
        if (!Reflection::read_scriptable_flag(prop) || !Reflection::get_property_getter(prop))
            continue;
        std::string raw_type;
        if (!read_type_name(prop, raw_type) || raw_type.empty())
            continue;
        const std::string type = to_lower_ascii(raw_type);

        std::string xml_name = name;
        if (basepart && (name == "Size" || name == "size"))
            xml_name = "size";
        if (!seen_xml.insert(to_lower_ascii(xml_name)).second)
            continue;

        CachedProp cp;
        cp.name = name;
        cp.xml_name = xml_name;
        if (classify_kind(type, cp.kind))
        {
            if (cp.kind == Kind::Content && name == "LinkedSource")
                continue; // legacy / empty on client scripts
            info.props.push_back(std::move(cp));
            continue;
        }
        if (is_skipped_type(type))
            continue;

        // Enum properties expose an EnumItem userdata with a numeric Value;
        // their reflection type name is the enum's own name (e.g. "material").
        const int top = lua_gettop(L);
        bool is_enum = false;
        if (push_member(L, instIdx, name.c_str()))
        {
            const int v = lua_gettop(L);
            if (lua_isuserdata(L, v) && push_member(L, v, "Value"))
            {
                is_enum = lua_isnumber(L, -1) != 0;
                lua_pop(L, 1);
            }
        }
        lua_settop(L, top);
        if (is_enum)
        {
            cp.kind = Kind::Token;
            info.props.push_back(std::move(cp));
            continue;
        }
        log_skipped_type(type);
    }
    auto inserted = g_class_cache.emplace(classDesc, std::move(info));
    return inserted.first->second;
}

// Appends "<tag name=\"prop\">...</tag>" for one property value.
static bool append_property(lua_State* L, int valIdx, const std::string& xmlName, Kind kind, std::string& out)
{
    valIdx = lua_absindex(L, valIdx);
    const int top = lua_gettop(L);

    auto open = [&](const char* tag)
    {
        out += '<';
        out += tag;
        out += " name=\"";
        out += xmlName;
        out += "\">";
    };
    auto close = [&](const char* tag)
    {
        out += "</";
        out += tag;
        out += ">";
    };

    switch (kind)
    {
    case Kind::Bool:
        open("bool");
        out += lua_toboolean(L, valIdx) ? "true" : "false";
        close("bool");
        return true;
    case Kind::Int:
    case Kind::Int64:
    case Kind::Token:
    {
        double v = 0;
        bool ok = false;
        if (lua_isnumber(L, valIdx))
        {
            v = lua_tonumber(L, valIdx);
            ok = true;
        }
        else if (lua_isboolean(L, valIdx))
        {
            v = lua_toboolean(L, valIdx) ? 1.0 : 0.0;
            ok = true;
        }
        else if (push_member(L, valIdx, "Value"))
        {
            if (lua_isnumber(L, -1))
            {
                v = lua_tonumber(L, -1);
                ok = true;
            }
            lua_pop(L, 1);
        }
        lua_settop(L, top);
        if (!ok)
            return false;
        const char* tag = kind == Kind::Int ? "int" : (kind == Kind::Int64 ? "int64" : "token");
        open(tag);
        out += std::to_string(static_cast<long long>(v));
        close(tag);
        return true;
    }
    case Kind::Float:
    case Kind::Double:
    {
        if (!lua_isnumber(L, valIdx))
            return false;
        const char* tag = kind == Kind::Float ? "float" : "double";
        open(tag);
        out += fmt_num(lua_tonumber(L, valIdx), kind == Kind::Float);
        close(tag);
        return true;
    }
    case Kind::String:
    case Kind::ProtectedString:
    case Kind::Content:
    {
        std::string text;
        if (lua_isnumber(L, valIdx))
        {
            lua_pushvalue(L, valIdx);
            const char* s = lua_tostring(L, -1);
            text = s ? s : "";
            lua_settop(L, top);
        }
        else if (lua_isstring(L, valIdx))
        {
            size_t len = 0;
            const char* s = lua_tolstring(L, valIdx, &len);
            text.assign(s ? s : "", len);
        }
        else
        {
            return false;
        }
        const bool is_content = (kind == Kind::Content);
        if (is_content && text.empty())
            return false;
        const char* tag = kind == Kind::ProtectedString ? "ProtectedString" : (is_content ? "Content" : "string");
        open(tag);
        if (is_content)
            out += "<url>" + xml_escape(text) + "</url>";
        else
            out += xml_escape(text);
        close(tag);
        return true;
    }
    case Kind::Color3:
    {
        double r = 0, g = 0, b = 0;
        if (!get_rgb(L, valIdx, r, g, b))
            return false;
        open("Color3");
        out += "<R>" + fmt_num(r, true) + "</R><G>" + fmt_num(g, true) + "</G><B>" + fmt_num(b, true) + "</B>";
        close("Color3");
        return true;
    }
    case Kind::Color3uint8:
    {
        double r = 0, g = 0, b = 0;
        if (!get_rgb(L, valIdx, r, g, b))
            return false;
        auto to8 = [](double v)
        {
            if (!std::isfinite(v))
                return 0u;
            const double clamped = v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v);
            return static_cast<uint32_t>(clamped * 255.0 + 0.5);
        };
        const uint32_t packed = 0xFF000000u | (to8(r) << 16) | (to8(g) << 8) | to8(b);
        open("Color3uint8");
        out += std::to_string(packed);
        close("Color3uint8");
        return true;
    }
    case Kind::BrickColor:
    {
        double number = 0;
        if (!member_num(L, valIdx, "Number", number))
            return false;
        open("BrickColor");
        out += std::to_string(static_cast<long long>(number));
        close("BrickColor");
        return true;
    }
    case Kind::Vector2:
    case Kind::Vector3:
    case Kind::Vector2int16:
    case Kind::Vector3int16:
    {
        double x = 0, y = 0, z = 0;
        if (!member_num(L, valIdx, "X", x) || !member_num(L, valIdx, "Y", y))
            return false;
        const bool three = (kind == Kind::Vector3 || kind == Kind::Vector3int16);
        if (three && !member_num(L, valIdx, "Z", z))
            return false;
        const char* tag = kind == Kind::Vector2       ? "Vector2"
                          : kind == Kind::Vector3     ? "Vector3"
                          : kind == Kind::Vector2int16 ? "Vector2int16"
                                                       : "Vector3int16";
        open(tag);
        out += "<X>" + fmt_num(x, true) + "</X><Y>" + fmt_num(y, true) + "</Y>";
        if (three)
            out += "<Z>" + fmt_num(z, true) + "</Z>";
        close(tag);
        return true;
    }
    case Kind::CFrame:
    {
        double c[12] = {};
        if (!read_cframe(L, valIdx, c))
            return false;
        open("CoordinateFrame");
        out += "<X>" + fmt_num(c[0], true) + "</X><Y>" + fmt_num(c[1], true) + "</Y><Z>" + fmt_num(c[2], true) + "</Z>";
        const char* rnames[9] = {"R00", "R01", "R02", "R10", "R11", "R12", "R20", "R21", "R22"};
        for (int i = 0; i < 9; ++i)
            out += std::string("<") + rnames[i] + ">" + fmt_num(c[3 + i], true) + "</" + rnames[i] + ">";
        close("CoordinateFrame");
        return true;
    }
    case Kind::UDim:
    {
        double s = 0, o = 0;
        if (!member_num(L, valIdx, "Scale", s) || !member_num(L, valIdx, "Offset", o))
            return false;
        open("UDim");
        out += "<S>" + fmt_num(s, true) + "</S><O>" + fmt_num(o, true) + "</O>";
        close("UDim");
        return true;
    }
    case Kind::UDim2:
    {
        double xs = 0, xo = 0, ys = 0, yo = 0;
        if (push_member(L, valIdx, "X"))
        {
            const int xidx = lua_gettop(L);
            const bool ok = member_num(L, xidx, "Scale", xs) && member_num(L, xidx, "Offset", xo);
            lua_pop(L, 1);
            if (!ok)
            {
                lua_settop(L, top);
                return false;
            }
        }
        else
        {
            lua_settop(L, top);
            return false;
        }
        if (push_member(L, valIdx, "Y"))
        {
            const int yidx = lua_gettop(L);
            const bool ok = member_num(L, yidx, "Scale", ys) && member_num(L, yidx, "Offset", yo);
            lua_pop(L, 1);
            if (!ok)
            {
                lua_settop(L, top);
                return false;
            }
        }
        else
        {
            lua_settop(L, top);
            return false;
        }
        open("UDim2");
        out += "<XS>" + fmt_num(xs, true) + "</XS><XO>" + fmt_num(xo, true) + "</XO><YS>" + fmt_num(ys, true) +
               "</YS><YO>" + fmt_num(yo, true) + "</YO>";
        close("UDim2");
        return true;
    }
    case Kind::Rect:
    {
        double minx = 0, miny = 0, maxx = 0, maxy = 0;
        if (!push_member(L, valIdx, "Min"))
        {
            lua_settop(L, top);
            return false;
        }
        const int minidx = lua_gettop(L);
        const bool min_ok = member_num(L, minidx, "X", minx) && member_num(L, minidx, "Y", miny);
        lua_pop(L, 1);
        if (!min_ok || !push_member(L, valIdx, "Max"))
        {
            lua_settop(L, top);
            return false;
        }
        const int maxidx = lua_gettop(L);
        const bool max_ok = member_num(L, maxidx, "X", maxx) && member_num(L, maxidx, "Y", maxy);
        lua_pop(L, 1);
        if (!max_ok)
            return false;
        open("Rect");
        out += "<min><X>" + fmt_num(minx, true) + "</X><Y>" + fmt_num(miny, true) + "</Y></min><max><X>" +
               fmt_num(maxx, true) + "</X><Y>" + fmt_num(maxy, true) + "</Y></max>";
        close("Rect");
        return true;
    }
    case Kind::NumberRange:
    {
        double mn = 0, mx = 0;
        if (!member_num(L, valIdx, "Min", mn) || !member_num(L, valIdx, "Max", mx))
            return false;
        open("NumberRange");
        out += "<Min>" + fmt_num(mn, true) + "</Min><Max>" + fmt_num(mx, true) + "</Max>";
        close("NumberRange");
        return true;
    }
    }
    return false;
}
} // namespace rbxl

static bool rbxl_string_prop(lua_State* L, int instIdx, const char* key, std::string& out)
{
    const int top = lua_gettop(L);
    instIdx = lua_absindex(L, instIdx);
    if (!lua_isuserdata(L, instIdx))
        return false;
    // Only used for core Instance metadata (ClassName / Name); safe directly.
    lua_getfield(L, instIdx, key);
    bool ok = false;
    if (lua_isstring(L, -1))
    {
        size_t len = 0;
        const char* s = lua_tolstring(L, -1, &len);
        out.assign(s ? s : "", len);
        ok = true;
    }
    lua_settop(L, top);
    return ok;
}

static bool rbxl_bool_prop(lua_State* L, int instIdx, const char* key, bool default_value)
{
    const int top = lua_gettop(L);
    instIdx = lua_absindex(L, instIdx);
    if (!lua_isuserdata(L, instIdx))
        return default_value;
    lua_getfield(L, instIdx, key);
    bool value = lua_toboolean(L, -1) != 0;
    lua_settop(L, top);
    return value;
}

static bool rbxl_service_whitelisted(const std::string& className)
{
    static const std::unordered_set<std::string> kServices = {
        "Workspace",       "Players",         "Lighting",        "ReplicatedFirst", "ReplicatedStorage",
        "ServerScriptService", "ServerStorage", "StarterGui",     "StarterPack",     "StarterPlayer",
        "Teams",           "SoundService",    "Chat",            "TextChatService", "LocalizationService",
        "MaterialService"};
    return kServices.count(className) != 0;
}

static void rbxl_serialize_node(lua_State* L, int instanceIdx, int depth, std::string& out);

static void rbxl_serialize_children(lua_State* L, int instanceIdx, int depth, std::string& out)
{
    instanceIdx = lua_absindex(L, instanceIdx);
    const int top = lua_gettop(L);
    if (depth > 512)
        return;
    lua_getfield(L, instanceIdx, "GetChildren");
    if (!lua_isfunction(L, -1))
    {
        lua_settop(L, top);
        return;
    }
    lua_pushvalue(L, instanceIdx);
    if (lua_pcall(L, 1, 1, 0) != LUA_OK || !lua_istable(L, -1))
    {
        lua_settop(L, top);
        return;
    }
    const int tableIdx = lua_gettop(L);
    const int len = static_cast<int>(lua_objlen(L, tableIdx));
    for (int i = 1; i <= len; ++i)
    {
        if (save_progress::cancelled())
            break;
        lua_rawgeti(L, tableIdx, i);
        if (lua_isuserdata(L, -1))
            rbxl_serialize_node(L, lua_gettop(L), depth + 1, out);
        lua_pop(L, 1);
    }
    lua_settop(L, top);
}

static void rbxl_serialize_node(lua_State* L, int instanceIdx, int depth, std::string& out)
{
    instanceIdx = lua_absindex(L, instanceIdx);
    if (!lua_isuserdata(L, instanceIdx))
        return;
    if (save_progress::cancelled())
        return;
    const auto nodeStart = std::chrono::steady_clock::now();
    const int timeoutSetting = g_save.instanceTimeoutMs < 50 ? 50 : g_save.instanceTimeoutMs;
    const auto instanceTimeout = std::chrono::milliseconds(timeoutSetting);

    std::string className;
    if (!rbxl_string_prop(L, instanceIdx, "ClassName", className) || className.empty())
        return;
    if (g_save.noscripts && className.find("Script") != std::string::npos)
        return;
    if (!g_save.ignoreClasses.empty() && g_save.ignoreClasses.count(className))
        return;

    std::string rawName;
    rbxl_string_prop(L, instanceIdx, "Name", rawName);
    if (!g_save.ignoreList.empty() && g_save.ignoreList.count(rawName))
        return;

    uintptr_t instAddr = 0;
    if (Reflection::can_read(reinterpret_cast<uintptr_t>(lua_touserdata(L, instanceIdx)), sizeof(uintptr_t)))
        instAddr = *reinterpret_cast<uintptr_t*>(lua_touserdata(L, instanceIdx));
    if (!instAddr)
        return;
    if (!g_save.savePlayerCharacters && !g_save.playerCharacters.empty() && g_save.playerCharacters.count(instAddr))
        return;
    const bool archivable = rbxl_bool_prop(L, instanceIdx, "Archivable", true);
    if (g_save.ignoreArchivable && !archivable)
        return;

    const std::string classLower = rbxl::to_lower_ascii(className);
    const bool looks_like_script = classLower.find("script") != std::string::npos;

    std::string script_source;
    bool has_script_source = false;
    if (g_save.decompileScripts && looks_like_script)
    {
        if (g_save.decompileLimit > 0 && g_save.decompiled < g_save.decompileLimit)
        {
            std::string bytecode;
            std::string readError;
            if (BytecodeFromInstance(L, instanceIdx, bytecode, readError) && !bytecode.empty())
            {
                int status = 0;
                std::string source = Tovek::Request(bytecode, rawName, status, g_save.decompilerHeaders);
                ++g_save.decompiled;
                if (status == 200)
                {
                    has_script_source = true;
                    script_source = ApplyDecompilerFormatting(source, g_save.decompileFormatting);
                }
            }
        }
    }

    const std::string indent(static_cast<size_t>(depth) * 2, ' ');
    const uint64_t referent = ++g_save.referent_counter;
    char header[128];
    snprintf(header, sizeof(header), " referent=\"RBX%llX\">\n", static_cast<unsigned long long>(referent));

    out += indent;
    out += "<Item class=\"";
    out += className;
    out += "\"";
    out += header;
    out += indent;
    out += "  <Properties>\n";

    const uintptr_t classDesc = Reflection::seh_read_ptr(instAddr + ClientOffsets::Instance::ClassDescriptor);
    const rbxl::ClassInfo* classInfo =
        classDesc ? &rbxl::class_info(L, instanceIdx, instAddr, classDesc, g_save) : nullptr;

    const std::string pindent = indent + "    ";
    auto emit_text = [&](const char* tag, const std::string& name, const std::string& value)
    {
        out += pindent;
        out += '<';
        out += tag;
        out += " name=\"";
        out += name;
        out += "\">";
        out += value;
        out += "</";
        out += tag;
        out += ">\n";
    };

    emit_text("string", "Name", rbxl::xml_escape(rawName));
    emit_text("bool", "Archivable", archivable ? "true" : "false");

    bool timedOut = false;
    if (classInfo)
    {
        for (const rbxl::CachedProp& cp : classInfo->props)
        {
            if (save_progress::cancelled())
                return;
            if (std::chrono::steady_clock::now() - nodeStart > instanceTimeout)
            {
                timedOut = true;
                break;
            }
            if (looks_like_script && cp.xml_name == "Source" && has_script_source)
            {
                emit_text("ProtectedString", "Source", rbxl::xml_escape(script_source));
                continue;
            }
            const int top = lua_gettop(L);
            if (!rbxl::push_member(L, instanceIdx, cp.name.c_str()))
            {
                lua_settop(L, top);
                continue;
            }
            std::string serialised;
            if (rbxl::append_property(L, lua_gettop(L), cp.xml_name, cp.kind, serialised) && !serialised.empty())
            {
                out += pindent;
                out += serialised;
                out += '\n';
            }
            lua_settop(L, top);
        }
    }
    if (!timedOut && std::chrono::steady_clock::now() - nodeStart > instanceTimeout)
        timedOut = true;
    out += indent;
    out += "  </Properties>\n";

    if (timedOut)
        LOGF("SaveInstance", "skipped slow instance %s (%s)", rawName.c_str(), className.c_str());
    if (!timedOut && !save_progress::cancelled())
        rbxl_serialize_children(L, instanceIdx, depth, out);

    out += indent;
    out += "</Item>\n";

    const long long done = ++g_save.savedInstances;
    if ((done & 31) == 0)
        save_progress::update(done, out.size());
}

// Serialises the children of the DataModel as top-level place items.
static void rbxl_serialize_game(lua_State* L, int gameIdx, std::string& out)
{
    gameIdx = lua_absindex(L, gameIdx);
    const int top = lua_gettop(L);
    lua_getfield(L, gameIdx, "GetChildren");
    if (!lua_isfunction(L, -1))
    {
        lua_settop(L, top);
        return;
    }
    lua_pushvalue(L, gameIdx);
    if (lua_pcall(L, 1, 1, 0) != LUA_OK || !lua_istable(L, -1))
    {
        lua_settop(L, top);
        return;
    }
    const int tableIdx = lua_gettop(L);
    const int len = static_cast<int>(lua_objlen(L, tableIdx));
    for (int i = 1; i <= len; ++i)
    {
        if (save_progress::cancelled())
            break;
        lua_rawgeti(L, tableIdx, i);
        const int childIdx = lua_gettop(L);
        if (lua_isuserdata(L, childIdx))
        {
            std::string className;
            if (rbxl_string_prop(L, childIdx, "ClassName", className))
            {
                bool skip = false;
                if (className == "CoreGui" || className == "CorePackages")
                    skip = true;
                if (className == "Players" && !g_save.savePlayers)
                    skip = true;
                if (!g_save.ignoreClasses.empty() && g_save.ignoreClasses.count(className))
                    skip = true;
                if (!rbxl_service_whitelisted(className))
                {
                    skip = true;
                    static std::mutex m;
                    static std::unordered_set<std::string> logged;
                    std::lock_guard<std::mutex> lock(m);
                    if (logged.insert(className).second)
                        LOGF("SaveInstance", "skipping non-place service '%s'", className.c_str());
                }
                if (!skip)
                    rbxl_serialize_node(L, childIdx, 1, out);
            }
        }
        lua_pop(L, 1);
    }
    lua_settop(L, top);
}

// Serialises nil-parented instances passed from getnilinstances().
static void rbxl_serialize_nil_instances(lua_State* L, std::string& out)
{
    const int nilTop = lua_gettop(L);
    lua_getglobal(L, ("getnilinstances"));
    if (lua_isfunction(L, -1) && lua_pcall(L, 0, 1, 0) == LUA_OK && lua_istable(L, -1))
    {
        const int listIdx = lua_gettop(L);
        const int count = static_cast<int>(lua_objlen(L, listIdx));
        for (int i = 1; i <= count; ++i)
        {
            if (save_progress::cancelled())
                break;
            lua_rawgeti(L, listIdx, i);
            const int instIdx = lua_gettop(L);
            if (lua_isuserdata(L, instIdx))
                rbxl_serialize_node(L, instIdx, 1, out);
            lua_pop(L, 1);
        }
    }
    lua_settop(L, nilTop);
}

// Cooperative asynchronous serializer: walks the tree one frame at a time on
// Roblox's main Lua thread so rendering and input keep running while saving.
struct SaveWalkFrame
{
    int instRef = LUA_NOREF;
    int childrenRef = LUA_NOREF;
    int nextChild = 1;
    int childCount = 0;
    int depth = 1;
    std::string indent;
    bool opened = false;
};

struct AsyncSaveTask
{
    SaveOptions options;
    uint64_t generation = 0;
    lua_State* workerThread = nullptr;
    int workerRef = LUA_NOREF;
    int gameRef = LUA_NOREF;
    lua_State* callerThread = nullptr;
    int callerThreadRef = LUA_NOREF;
    uintptr_t scriptContext = 0;
    bool initialized = false;
    bool finished = false;
    bool cancelled = false;
    bool resultIsString = false;
    bool resultBool = false;
    int chunkCount = 0;
    std::string resultString;
    std::string relativePath;
    std::string checkpointKey;
    std::wstring targetFullPath;
    std::wstring checkpointBase;
    std::wstring partPath;
    std::wstring checkpointPath;
    size_t checkpointedRoots = 0;
    double lastCheckpointMs = 0.0;
    bool checkpointEnabled = false;
    std::string output;
    std::vector<int> pendingRefs;
    size_t nextPending = 0;
    std::vector<SaveWalkFrame> stack;
};

// Root-level checkpointing: a .part file holds the XML written so far and a
// .checkpoint.json records how many top-level roots are complete. Resuming
// restores both, so an interrupted save continues from the last whole root
// instead of restarting the walk.
static void rbxl_prepare_checkpoint_paths(AsyncSaveTask& task)
{
    if (task.targetFullPath.empty())
        return;
    const std::wstring& base = task.checkpointBase.empty() ? task.targetFullPath : task.checkpointBase;
    task.partPath = base + L".part";
    task.checkpointPath = base + L".checkpoint.json";
    task.checkpointEnabled = task.options.resume;
}

static void rbxl_ensure_parent_directory(const std::wstring& filePath)
{
    wchar_t parentDir[MAX_PATH] = {};
    wcscpy_s(parentDir, MAX_PATH, filePath.c_str());
    if (wchar_t* slash = wcsrchr(parentDir, L'\\'))
    {
        *slash = L'\0';
        if (parentDir[0])
            SHCreateDirectoryExW(NULL, parentDir, nullptr);
    }
}

static void rbxl_clear_checkpoint(AsyncSaveTask& task)
{
    if (!task.checkpointEnabled)
        return;
    DeleteFileW(task.partPath.c_str());
    DeleteFileW(task.checkpointPath.c_str());
}

static void rbxl_write_checkpoint(AsyncSaveTask& task)
{
    if (!task.checkpointEnabled || task.targetFullPath.empty())
        return;
    rbxl_ensure_parent_directory(task.partPath);
    task.lastCheckpointMs = static_cast<double>(GetTickCount64());

    {
        std::ofstream part(task.partPath.c_str(), std::ios::binary | std::ios::trunc);
        if (part.is_open())
            part.write(task.output.data(), static_cast<std::streamsize>(task.output.size()));
    }
    nlohmann::json j;
    j["version"] = 1;
    j["relative_path"] = task.relativePath;
    j["checkpoint_key"] = task.checkpointKey;
    j["format"] = task.options.outputFormat;
    j["roots"] = task.nextPending;
    j["saved_instances"] = task.options.savedInstances;
    j["bytes"] = task.output.size();
    j["generation"] = task.generation;
    const std::string dumped = j.dump(2);
    std::ofstream meta(task.checkpointPath.c_str(), std::ios::binary | std::ios::trunc);
    if (meta.is_open())
        meta.write(dumped.data(), static_cast<std::streamsize>(dumped.size()));
    task.checkpointedRoots = task.nextPending;
}

static bool rbxl_try_resume(AsyncSaveTask& task)
{
    if (!task.checkpointEnabled || task.targetFullPath.empty())
        return false;
    try
    {
        std::ifstream meta(task.checkpointPath.c_str(), std::ios::binary);
        if (!meta)
            return false;
        const nlohmann::json j = nlohmann::json::parse(meta);
        if (!j.is_object() || j.value("version", 0) != 1)
            return false;
        const std::string expectedKey = task.checkpointKey.empty() ? task.relativePath : task.checkpointKey;
        const std::string storedKey =
            j.contains("checkpoint_key") ? j.value("checkpoint_key", std::string()) : j.value("relative_path", std::string());
        if (storedKey != expectedKey)
            return false;
        if (j.value("format", std::string("rbxl")) != task.options.outputFormat)
            return false;
        const size_t roots = j.value("roots", static_cast<size_t>(0));
        if (roots == 0 || roots > task.pendingRefs.size())
            return false;

        std::ifstream part(task.partPath.c_str(), std::ios::binary);
        if (!part)
            return false;
        std::string loaded((std::istreambuf_iterator<char>(part)), std::istreambuf_iterator<char>());
        if (loaded.empty())
            return false;
        if (loaded.find("<roblox") == std::string::npos)
            return false;

        task.output = std::move(loaded);
        task.options.savedInstances = j.value("saved_instances", static_cast<long long>(0));
        task.nextPending = roots;
        for (size_t i = 0; i < roots; ++i)
            lua_unref(task.workerThread, task.pendingRefs[i]);
        task.checkpointedRoots = roots;
        LOGF("Misc", "saveinstance: resuming after %zu/%zu roots (%lld instances)", roots, task.pendingRefs.size(),
             task.options.savedInstances);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

static void rbxl_collect_roots_async(lua_State* W, AsyncSaveTask& task)
{
    const int top = lua_gettop(W);
    lua_getref(W, task.gameRef);
    const int gameIdx = lua_gettop(W);
    if (lua_isuserdata(W, gameIdx))
    {
        lua_getfield(W, gameIdx, "GetChildren");
        if (lua_isfunction(W, -1))
        {
            lua_pushvalue(W, gameIdx);
            if (lua_pcall(W, 1, 1, 0) == LUA_OK && lua_istable(W, -1))
            {
                const int tableIdx = lua_gettop(W);
                const int len = static_cast<int>(lua_objlen(W, tableIdx));
                for (int i = 1; i <= len; ++i)
                {
                    if (save_progress::cancelled())
                    {
                        task.cancelled = true;
                        break;
                    }
                    lua_rawgeti(W, tableIdx, i);
                    const int childIdx = lua_gettop(W);
                    if (lua_isuserdata(W, childIdx))
                    {
                        std::string className;
                        if (rbxl_string_prop(W, childIdx, "ClassName", className))
                        {
                            bool skip = false;
                            if (className == "CoreGui" || className == "CorePackages")
                                skip = true;
                            if (className == "Players" && !task.options.savePlayers)
                                skip = true;
                            if (!task.options.ignoreClasses.empty() &&
                                task.options.ignoreClasses.count(className))
                                skip = true;
                            if (!rbxl_service_whitelisted(className))
                                skip = true;
                            if (!skip)
                            {
                                const int ref = lua_ref(W, childIdx);
                                if (ref != LUA_NOREF)
                                    task.pendingRefs.push_back(ref);
                            }
                        }
                    }
                    lua_pop(W, 1);
                }
            }
        }
    }
    lua_settop(W, top);

    if (!task.cancelled && task.options.saveNilInstances)
    {
        const int nilTop = lua_gettop(W);
        lua_getglobal(W, ("getnilinstances"));
        if (lua_isfunction(W, -1) && lua_pcall(W, 0, 1, 0) == LUA_OK && lua_istable(W, -1))
        {
            const int listIdx = lua_gettop(W);
            const int count = static_cast<int>(lua_objlen(W, listIdx));
            for (int i = 1; i <= count; ++i)
            {
                lua_rawgeti(W, listIdx, i);
                if (lua_isuserdata(W, -1))
                {
                    const int ref = lua_ref(W, -1);
                    if (ref != LUA_NOREF)
                        task.pendingRefs.push_back(ref);
                }
                lua_pop(W, 1);
            }
        }
        lua_settop(W, nilTop);
    }
}

struct BatchPropertyContext
{
    const rbxl::ClassInfo* classInfo = nullptr;
    std::string* out = nullptr;
    const std::string* pindent = nullptr;
    bool looksLikeScript = false;
    bool hasScriptSource = false;
    const std::string* scriptSource = nullptr;
    std::string serialised;
};

// Reads all properties of one instance inside a single Lua protected call.
// This replaces hundreds of per-property protected_getfield pcalls with plain
// field lookups; on error the caller falls back to the safe per-property loop.
static int rbxl_read_properties_batch(lua_State* L)
{
    auto* ctx = static_cast<BatchPropertyContext*>(lua_touserdata(L, 2));
    if (!ctx || !ctx->classInfo || !ctx->out || !ctx->pindent || !lua_isuserdata(L, 1))
        return 0;
    const int instIdx = 1;
    rbxl::g_direct_lookup = true;
    for (const rbxl::CachedProp& cp : ctx->classInfo->props)
    {
        if (ctx->looksLikeScript && cp.xml_name == "Source" && ctx->hasScriptSource)
        {
            ctx->out->append(*ctx->pindent);
            ctx->out->append("<ProtectedString name=\"Source\">");
            ctx->out->append(rbxl::xml_escape(*ctx->scriptSource));
            ctx->out->append("</ProtectedString>\n");
            continue;
        }
        lua_getfield(L, instIdx, cp.name.c_str());
        if (!lua_isnil(L, -1))
        {
            ctx->serialised.clear();
            if (rbxl::append_property(L, lua_gettop(L), cp.xml_name, cp.kind, ctx->serialised) &&
                !ctx->serialised.empty())
            {
                ctx->out->append(*ctx->pindent);
                ctx->out->append(ctx->serialised);
                ctx->out->push_back('\n');
            }
        }
        lua_pop(L, 1);
    }
    rbxl::g_direct_lookup = false;
    return 0;
}

static bool rbxl_open_frame_async(lua_State* W, AsyncSaveTask& task, SaveWalkFrame& frame)
{
    lua_settop(W, 0);
    lua_getref(W, frame.instRef);
    const int instIdx = lua_gettop(W);
    if (!lua_isuserdata(W, instIdx))
    {
        lua_settop(W, 0);
        return false;
    }

    std::string className;
    if (!rbxl_string_prop(W, instIdx, "ClassName", className) || className.empty())
    {
        lua_settop(W, 0);
        return false;
    }
    SaveOptions& opt = task.options;
    if (opt.noscripts && className.find("Script") != std::string::npos)
    {
        lua_settop(W, 0);
        return false;
    }
    if (!opt.ignoreClasses.empty() && opt.ignoreClasses.count(className))
    {
        lua_settop(W, 0);
        return false;
    }

    std::string rawName;
    rbxl_string_prop(W, instIdx, "Name", rawName);
    if (!opt.ignoreList.empty() && opt.ignoreList.count(rawName))
    {
        lua_settop(W, 0);
        return false;
    }

    uintptr_t instAddr = 0;
    if (Reflection::can_read(reinterpret_cast<uintptr_t>(lua_touserdata(W, instIdx)), sizeof(uintptr_t)))
        instAddr = *reinterpret_cast<uintptr_t*>(lua_touserdata(W, instIdx));
    if (!instAddr)
    {
        lua_settop(W, 0);
        return false;
    }
    if (!opt.savePlayerCharacters && !opt.playerCharacters.empty() && opt.playerCharacters.count(instAddr))
    {
        lua_settop(W, 0);
        return false;
    }
    const bool archivable = rbxl_bool_prop(W, instIdx, "Archivable", true);
    if (opt.ignoreArchivable && !archivable)
    {
        lua_settop(W, 0);
        return false;
    }

    const std::string classLower = rbxl::to_lower_ascii(className);
    const bool looks_like_script = classLower.find("script") != std::string::npos;

    std::string script_source;
    bool has_script_source = false;
    if (opt.decompileScripts && looks_like_script && opt.decompileLimit > 0 &&
        opt.decompiled < opt.decompileLimit)
    {
        std::string bytecode;
        std::string readError;
        if (BytecodeFromInstance(W, instIdx, bytecode, readError) && !bytecode.empty())
        {
            int status = 0;
            std::string source = Tovek::Request(bytecode, rawName, status, opt.decompilerHeaders);
            ++opt.decompiled;
            if (status == 200)
            {
                has_script_source = true;
                script_source = ApplyDecompilerFormatting(source, opt.decompileFormatting);
            }
        }
    }

    const std::string indent(static_cast<size_t>(frame.depth) * 2, ' ');
    const uint64_t referent = ++opt.referent_counter;
    char header[128];
    snprintf(header, sizeof(header), " referent=\"RBX%llX\">\n", static_cast<unsigned long long>(referent));

    std::string& out = task.output;
    out += indent;
    out += "<Item class=\"";
    out += className;
    out += "\"";
    out += header;
    out += indent;
    out += "  <Properties>\n";

    const uintptr_t classDesc = Reflection::seh_read_ptr(instAddr + ClientOffsets::Instance::ClassDescriptor);
    const rbxl::ClassInfo* classInfo =
        classDesc ? &rbxl::class_info(W, instIdx, instAddr, classDesc, opt) : nullptr;

    const std::string pindent = indent + "    ";
    auto emit_text = [&](const char* tag, const std::string& name, const std::string& value)
    {
        out += pindent;
        out += '<';
        out += tag;
        out += " name=\"";
        out += name;
        out += "\">";
        out += value;
        out += "</";
        out += tag;
        out += ">\n";
    };

    emit_text("string", "Name", rbxl::xml_escape(rawName));
    emit_text("bool", "Archivable", archivable ? "true" : "false");

    const auto nodeStart = std::chrono::steady_clock::now();
    const int timeoutSetting = opt.instanceTimeoutMs < 50 ? 50 : opt.instanceTimeoutMs;
    const auto instanceTimeout = std::chrono::milliseconds(timeoutSetting);
    bool timedOut = false;
    if (save_progress::cancelled())
        task.cancelled = true;
    if (classInfo && !task.cancelled)
    {
        const size_t propsStart = out.size();
        BatchPropertyContext bctx;
        bctx.classInfo = classInfo;
        bctx.out = &out;
        bctx.pindent = &pindent;
        bctx.looksLikeScript = looks_like_script;
        bctx.hasScriptSource = has_script_source;
        bctx.scriptSource = &script_source;
        lua_rawcheckstack(W, 4);
        lua_pushcfunction(W, rbxl_read_properties_batch, "rbxl_props_batch");
        lua_pushvalue(W, instIdx);
        lua_pushlightuserdata(W, &bctx);
        const int batchStatus = lua_pcall(W, 2, 0, 0);
        rbxl::g_direct_lookup = false;
        if (batchStatus != LUA_OK)
        {
            lua_pop(W, 1);
            out.resize(propsStart);
            // Fallback: per-property protected lookup for unusual descriptors.
            for (const rbxl::CachedProp& cp : classInfo->props)
            {
                if (save_progress::cancelled())
                {
                    task.cancelled = true;
                    break;
                }
                if (std::chrono::steady_clock::now() - nodeStart > instanceTimeout)
                {
                    timedOut = true;
                    break;
                }
                if (looks_like_script && cp.xml_name == "Source" && has_script_source)
                {
                    emit_text("ProtectedString", "Source", rbxl::xml_escape(script_source));
                    continue;
                }
                const int top = lua_gettop(W);
                if (!rbxl::push_member(W, instIdx, cp.name.c_str()))
                {
                    lua_settop(W, top);
                    continue;
                }
                std::string serialised;
                if (rbxl::append_property(W, lua_gettop(W), cp.xml_name, cp.kind, serialised) &&
                    !serialised.empty())
                {
                    out += pindent;
                    out += serialised;
                    out += '\n';
                }
                lua_settop(W, top);
            }
        }
        else if (save_progress::cancelled())
        {
            task.cancelled = true;
        }
    }
    if (task.cancelled)
    {
        lua_settop(W, 0);
        return false;
    }
    if (!timedOut && std::chrono::steady_clock::now() - nodeStart > instanceTimeout)
        timedOut = true;
    out += indent;
    out += "  </Properties>\n";
    if (timedOut)
        LOGF("SaveInstance", "skipped slow instance %s (%s)", rawName.c_str(), className.c_str());

    frame.childrenRef = LUA_NOREF;
    frame.childCount = 0;
    frame.nextChild = 1;
    if (!timedOut)
    {
        lua_getfield(W, instIdx, "GetChildren");
        if (lua_isfunction(W, -1))
        {
            lua_pushvalue(W, instIdx);
            if (lua_pcall(W, 1, 1, 0) == LUA_OK && lua_istable(W, -1))
            {
                frame.childCount = static_cast<int>(lua_objlen(W, -1));
                if (frame.childCount > 0)
                    frame.childrenRef = lua_ref(W, -1);
            }
        }
    }
    lua_settop(W, 0);
    frame.opened = true;
    ++opt.savedInstances;
    if ((opt.savedInstances & 15) == 0)
        save_progress::update(opt.savedInstances, out.size());
    return true;
}

static void rbxl_advance_save(AsyncSaveTask& task, std::chrono::steady_clock::time_point deadline)
{
    lua_State* W = task.workerThread;
    if (!task.initialized)
    {
        task.initialized = true;
        rbxl::g_class_cache.clear();
        task.options.referent_counter = 0;
        task.options.savedInstances = 0;
        task.options.decompiled = 0;
        task.output.clear();
        task.output.reserve(1024 * 1024);
        task.output += "<roblox xmlns:xmime=\"http://www.w3.org/2005/05/xmlmime\" ";
        task.output += "xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\" ";
        task.output += "xsi:noNamespaceSchemaLocation=\"http://www.roblox.com/roblox.xsd\" version=\"4\">\n";
        task.output += "  <External>null</External>\n";
        task.output += "  <External>nil</External>\n";
        rbxl_collect_roots_async(W, task);
        rbxl_prepare_checkpoint_paths(task);
        if (!task.cancelled)
            rbxl_try_resume(task);
    }

    while (!task.finished)
    {
        if (task.cancelled || save_progress::cancelled())
        {
            task.cancelled = true;
            task.finished = true;
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline)
            break;

        if (task.stack.empty())
        {
            if (task.checkpointEnabled && task.nextPending > task.checkpointedRoots)
                rbxl_write_checkpoint(task);
            while (task.nextPending < task.pendingRefs.size())
            {
                const int ref = task.pendingRefs[task.nextPending++];
                SaveWalkFrame root;
                root.instRef = ref;
                root.depth = 1;
                root.indent = "  ";
                task.stack.push_back(std::move(root));
                break;
            }
            if (task.stack.empty())
            {
                task.output += "</roblox>\n";
                task.finished = true;
                break;
            }
        }

        if (!task.stack.back().opened)
        {
            if (!rbxl_open_frame_async(W, task, task.stack.back()))
            {
                lua_unref(W, task.stack.back().instRef);
                if (task.stack.back().childrenRef != LUA_NOREF)
                    lua_unref(W, task.stack.back().childrenRef);
                task.stack.pop_back();
            }
            continue;
        }

        if (task.stack.back().nextChild <= task.stack.back().childCount)
        {
            const int ci = task.stack.back().nextChild++;
            int childRef = LUA_NOREF;
            lua_settop(W, 0);
            lua_getref(W, task.stack.back().childrenRef);
            lua_rawgeti(W, -1, ci);
            if (lua_isuserdata(W, -1))
                childRef = lua_ref(W, -1);
            lua_settop(W, 0);
            if (childRef != LUA_NOREF)
            {
                SaveWalkFrame child;
                child.instRef = childRef;
                child.depth = task.stack.back().depth + 1;
                child.indent = task.stack.back().indent + "  ";
                task.stack.push_back(std::move(child));
            }
            continue;
        }

        const int depth = task.stack.back().depth;
        task.output.append(static_cast<size_t>(depth) * 2, ' ');
        task.output += "</Item>\n";
        if (task.stack.back().childrenRef != LUA_NOREF)
            lua_unref(W, task.stack.back().childrenRef);
        lua_unref(W, task.stack.back().instRef);
        task.stack.pop_back();
        if ((task.options.savedInstances & 15) == 0)
            save_progress::update(task.options.savedInstances, task.output.size());
    }

    if (task.finished)
    {
        save_progress::update(task.options.savedInstances, task.output.size());
        task.resultIsString = false;
        task.resultBool = false;
        if (task.cancelled && task.stack.empty())
            rbxl_write_checkpoint(task);
        if (!task.cancelled)
        {
            if (task.options.copyToClipboard)
            {
                task.resultBool = set_clipboard_text(task.output);
            }
            else if (!task.targetFullPath.empty())
            {
                wchar_t parentDir[MAX_PATH] = {};
                wcscpy_s(parentDir, MAX_PATH, task.targetFullPath.c_str());
                if (wchar_t* slash = wcsrchr(parentDir, L'\\'))
                    *slash = L'\0';
                SHCreateDirectoryExW(NULL, parentDir, nullptr);
                std::ofstream file(task.targetFullPath.c_str(), std::ios::binary);
                if (file.is_open())
                {
                    file.write(task.output.data(), static_cast<std::streamsize>(task.output.size()));
                    file.close();
                    task.resultIsString = true;
                    task.resultString = task.relativePath;
                    if (task.options.openFolderAfterSave)
                        ShellExecuteW(nullptr, L"open", parentDir, nullptr, nullptr, SW_SHOWNORMAL);
                }
            }
            if (task.resultIsString || task.options.copyToClipboard)
                rbxl_clear_checkpoint(task);
        }
        if (task.workerThread)
        {
            for (size_t i = task.nextPending; i < task.pendingRefs.size(); ++i)
                lua_unref(task.workerThread, task.pendingRefs[i]);
            task.pendingRefs.clear();
            for (SaveWalkFrame& f : task.stack)
            {
                if (f.instRef != LUA_NOREF)
                    lua_unref(task.workerThread, f.instRef);
                if (f.childrenRef != LUA_NOREF)
                    lua_unref(task.workerThread, f.childrenRef);
            }
            task.stack.clear();
            if (task.gameRef != LUA_NOREF)
            {
                lua_unref(task.workerThread, task.gameRef);
                task.gameRef = LUA_NOREF;
            }
            if (task.workerRef != LUA_NOREF)
            {
                lua_unref(task.workerThread, task.workerRef);
                task.workerRef = LUA_NOREF;
            }
            task.workerThread = nullptr;
        }
    }
}

static void rbxl_run_chunk_async(std::shared_ptr<AsyncSaveTask> task)
{
    if (!task)
        return;
    if (task->generation != Shared::StateGeneration.load())
    {
        save_progress::hide();
        g_saveActive.store(false);
        return;
    }
    // Frame budgets come from the internal UI SaveInstance performance settings
    // (default: prioritize finishing quickly, 10 ms start + 2 ms/chunk up to 56 ms).
    const int startMs = task->options.chunkStartMs < 4 ? 4 : task->options.chunkStartMs;
    const int stepMs = task->options.chunkStepMs < 0 ? 0 : task->options.chunkStepMs;
    const int maxMs = task->options.chunkMaxMs < 8 ? 8 : task->options.chunkMaxMs;
    int budgetMs = startMs + task->chunkCount * stepMs;
    if (budgetMs > maxMs)
        budgetMs = maxMs;
    ++task->chunkCount;
    rbxl_advance_save(*task, std::chrono::steady_clock::now() + std::chrono::milliseconds(budgetMs));
    if (!task->finished)
    {
        std::lock_guard<std::mutex> lock(Shared::YieldQueueMutex);
        Shared::YieldQueue.emplace([task]() { rbxl_run_chunk_async(task); });
        return;
    }

    lua_State* L = task->callerThread;
    g_saveActive.store(false);
    if (task->resultIsString)
        lua_pushlstring(L, task->resultString.data(), task->resultString.size());
    else
        lua_pushboolean(L, task->resultBool ? 1 : 0);

    RBX::LiveThreadRef liveObject{};
    liveObject.thread = L;
    liveObject.thread_ref = task->callerThreadRef;
    RBX::LiveThreadRef* live = &liveObject;
    RBX::debugger_result_t state{};
    Roblox::ScriptContextResume(task->scriptContext + Offsets::ExtraSpace::ScriptContextToResume, &state, &live, 1,
                                false, nullptr);
    lua_unref(L, task->callerThreadRef);
    task->callerThreadRef = LUA_NOREF;
    save_progress::hide();
}
