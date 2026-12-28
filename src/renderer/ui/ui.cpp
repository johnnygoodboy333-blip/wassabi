#include "renderer/ui/ui.hpp"

#include "client/env/hooks/hooks.hpp"
#include "client/env/libs/drawing/drawing.hpp"
#include "client/env/libs/misc/misc.hpp"
#include "client/env/libs/script/script.hpp"
#include "core/autoexec/autoexec.hpp"
#include "core/diagnostics/log.hpp"
#include "core/embed/embedded_scripts.hpp"
#include "core/emulator/emu_bridge.hpp"
#include "core/features/feature_gates.hpp"
#include "core/globals.hpp"
#include "core/instances/instance_manager.hpp"
#include "core/mcp/mcp_server.hpp"
#include "core/module_info.hpp"
#include "core/remotespy/remotespy.hpp"
#include "core/roblox/offsets/client.hpp"
#include "core/saveinstance_config.hpp"
#include "core/scheduler/scheduler.hpp"
#include "core/updater/updater.hpp"
#include "renderer/anti_afk.hpp"
#include "renderer/graphics.hpp"
#include "renderer/ui/blaze_theme.hpp"
#include "renderer/ui/explorer_scan.hpp"

#include <Windows.h>

#include <shellapi.h>
#include <winhttp.h>
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "winhttp.lib")

#include <commdlg.h>
#include <cpr/cpr.h>
#include <imgui/addons/imgui_notify.h>
#include <imgui/imgui.h>
#include <imgui/imgui_internal.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

std::deque<module::core::graphics::ui::ui_instruction_t> module::core::graphics::ui::ui_queue;
std::mutex module::core::graphics::ui::ui_queue_mutex;

namespace
{
bool ui_panel_shown()
{
    return std::atomic_ref<bool>(module::core::graphics::c_graphics::show_ui).load(std::memory_order_acquire);
}

void set_ui_panel_shown(bool value)
{
    std::atomic_ref<bool>(module::core::graphics::c_graphics::show_ui).store(value, std::memory_order_release);
}

float ui_dpi_scale_value()
{
    return std::atomic_ref<float>(module::core::graphics::c_graphics::dpi_scale).load(std::memory_order_acquire);
}

constexpr int kSnapKeys = 512;
uint64_t g_keysDown[kSnapKeys / 64] = {};
uint64_t g_keysPressed[kSnapKeys / 64] = {};
uint64_t g_keysReleased[kSnapKeys / 64] = {};
uint64_t g_keysRepeated[kSnapKeys / 64] = {};
std::atomic<float> g_availX{0.f}, g_availY{0.f};
std::atomic<float> g_cursorX{0.f}, g_cursorY{0.f};
std::atomic<float> g_cursorScreenX{0.f}, g_cursorScreenY{0.f};
std::atomic<int> g_keyGeneration{0};
std::atomic<bool> g_mouseState[5][5]; // [kind][button]

bool bit_get(const uint64_t* bits, int key)
{
    if (key < 0 || key >= kSnapKeys)
        return false;
    return (bits[key / 64] >> (key % 64)) & 1u;
}

bool key_query(const uint64_t* bits, int key)
{
    // Torn reads across a snapshot are harmless: a key state is one bit and
    // the generation retry below settles the frame boundary.
    const int before = g_keyGeneration.load(std::memory_order_acquire);
    const bool v = bit_get(bits, key);
    const int after = g_keyGeneration.load(std::memory_order_acquire);
    if (before == after)
        return v;
    return bit_get(bits, key);
}
} // namespace

void module::core::graphics::ui::snapshot_lua_frame_state()
{
    using namespace ImGui;
    ImGuiIO& io = GetIO();
    uint64_t down[kSnapKeys / 64] = {};
    uint64_t repeated[kSnapKeys / 64] = {};
    int keyCount = ImGuiKey_COUNT;
    if (keyCount > kSnapKeys)
        keyCount = kSnapKeys;
    for (int i = 0; i < keyCount; ++i)
    {
        bool isDown = io.KeysDown[i];
        if (i < ImGuiKey_KeysData_SIZE)
            isDown = isDown || io.KeysData[i].Down;
        if (isDown)
        {
            down[i / 64] |= 1ull << (i % 64);
            // Same repeat logic the ImGui API exposes (key-repeat delay/rate).
            // Only query keys that are actually down: calling IsKeyPressed for
            // every one of the ~512 slots each frame was wasted work.
            if (ImGui::IsKeyPressed(i, true))
                repeated[i / 64] |= 1ull << (i % 64);
        }
    }
    g_keyGeneration.fetch_add(1, std::memory_order_acq_rel);
    for (int i = 0; i < kSnapKeys / 64; ++i)
    {
        g_keysPressed[i] = down[i] & ~g_keysDown[i];
        g_keysReleased[i] = ~down[i] & g_keysDown[i];
        g_keysRepeated[i] = repeated[i];
        g_keysDown[i] = down[i];
    }
    g_keyGeneration.fetch_add(1, std::memory_order_acq_rel);
    for (int b = 0; b < 5; ++b)
    {
        g_mouseState[0][b].store(ImGui::IsMouseDown(b), std::memory_order_relaxed);
        g_mouseState[1][b].store(ImGui::IsMouseClicked(b), std::memory_order_relaxed);
        g_mouseState[2][b].store(ImGui::IsMouseReleased(b), std::memory_order_relaxed);
        g_mouseState[3][b].store(ImGui::IsMouseDoubleClicked(b), std::memory_order_relaxed);
        g_mouseState[4][b].store(ImGui::IsMouseDragging(b), std::memory_order_relaxed);
    }
}

void module::core::graphics::ui::snapshot_lua_window_state()
{
    using namespace ImGui;
    const ImVec2 avail = GetContentRegionAvail();
    const ImVec2 cursor = GetCursorPos();
    const ImVec2 screen = GetCursorScreenPos();
    g_availX.store(avail.x, std::memory_order_relaxed);
    g_availY.store(avail.y, std::memory_order_relaxed);
    g_cursorX.store(cursor.x, std::memory_order_relaxed);
    g_cursorY.store(cursor.y, std::memory_order_relaxed);
    g_cursorScreenX.store(screen.x, std::memory_order_relaxed);
    g_cursorScreenY.store(screen.y, std::memory_order_relaxed);
}

module::core::graphics::ui::TextureResolverFn module::core::graphics::ui::resolve_texture_ref = nullptr;

namespace
{
std::mutex g_popupMutex;
std::unordered_map<std::string, bool> g_popupOpen;
std::unordered_map<std::string, uint32_t> g_ids;
float g_styleColors[ImGuiCol_COUNT][4] = {};
std::unordered_map<std::string, std::string> g_payloads;
std::unordered_map<std::string, std::pair<float, float>> g_textSizes;
std::mutex g_itemMutex;
struct ItemState
{
    float minX = 0.f, minY = 0.f, maxX = 0.f, maxY = 0.f;
    uint8_t hover = 0, active = 0, clicked = 0, edited = 0, focused = 0, visible = 0;
    uint8_t activated = 0, deactivated = 0, deactivatedAfterEdit = 0, toggledOpen = 0;
};
std::unordered_map<std::string, std::vector<ItemState>> g_items;
struct WindowState
{
    bool focused = false;
    bool hovered = false;
    bool appearing = false;
    bool collapsed = false;
};
std::unordered_map<std::string, WindowState> g_windowState;
std::atomic<int> g_mouseCursor{0};
std::atomic<float> g_fontSize{0.f};
std::atomic<float> g_textLineHeight{0.f};
std::atomic<float> g_winPosX{0.f}, g_winPosY{0.f}, g_winW{0.f}, g_winH{0.f};
std::atomic<float> g_scrollX{0.f}, g_scrollY{0.f};
std::atomic<float> g_contentMaxX{0.f}, g_contentMaxY{0.f}, g_cursorStartX{0.f}, g_cursorStartY{0.f};
std::atomic<float> g_scrollMaxX{0.f}, g_scrollMaxY{0.f};
std::atomic<float> g_frameH{0.f}, g_frameHS{0.f}, g_textLineSpacing{0.f};
std::atomic<int> g_anyItem[3];
} // namespace

bool module::core::graphics::ui::lua_any_item(int which)
{
    if (which < 0 || which > 2)
        return false;
    return g_anyItem[which].load(std::memory_order_relaxed) != 0;
}

void module::core::graphics::ui::lua_frame_metrics(float& frameHeight, float& frameHeightSpacing,
                                                   float& textLineSpacing)
{
    frameHeight = g_frameH.load(std::memory_order_relaxed);
    frameHeightSpacing = g_frameHS.load(std::memory_order_relaxed);
    textLineSpacing = g_textLineSpacing.load(std::memory_order_relaxed);
}

void module::core::graphics::ui::lua_window_metrics(float& contentMaxX, float& contentMaxY, float& cursorStartX,
                                                    float& cursorStartY, float& scrollMaxX, float& scrollMaxY)
{
    contentMaxX = g_contentMaxX.load(std::memory_order_relaxed);
    contentMaxY = g_contentMaxY.load(std::memory_order_relaxed);
    cursorStartX = g_cursorStartX.load(std::memory_order_relaxed);
    cursorStartY = g_cursorStartY.load(std::memory_order_relaxed);
    scrollMaxX = g_scrollMaxX.load(std::memory_order_relaxed);
    scrollMaxY = g_scrollMaxY.load(std::memory_order_relaxed);
}

void module::core::graphics::ui::lua_window_pos(float& x, float& y)
{
    x = g_winPosX.load(std::memory_order_relaxed);
    y = g_winPosY.load(std::memory_order_relaxed);
}

void module::core::graphics::ui::lua_window_size(float& w, float& h)
{
    w = g_winW.load(std::memory_order_relaxed);
    h = g_winH.load(std::memory_order_relaxed);
}

void module::core::graphics::ui::lua_scroll_pos(float& x, float& y)
{
    x = g_scrollX.load(std::memory_order_relaxed);
    y = g_scrollY.load(std::memory_order_relaxed);
}

bool module::core::graphics::ui::lua_window_focused(const char* window)
{
    std::lock_guard<std::mutex> lock(g_itemMutex);
    auto it = window ? g_windowState.find(window) : g_windowState.end();
    return it != g_windowState.end() && it->second.focused;
}

bool module::core::graphics::ui::lua_window_hovered(const char* window)
{
    std::lock_guard<std::mutex> lock(g_itemMutex);
    auto it = window ? g_windowState.find(window) : g_windowState.end();
    return it != g_windowState.end() && it->second.hovered;
}

bool module::core::graphics::ui::lua_window_appearing(const char* window)
{
    std::lock_guard<std::mutex> lock(g_itemMutex);
    auto it = window ? g_windowState.find(window) : g_windowState.end();
    return it != g_windowState.end() && it->second.appearing;
}

bool module::core::graphics::ui::lua_window_collapsed(const char* window)
{
    std::lock_guard<std::mutex> lock(g_itemMutex);
    auto it = window ? g_windowState.find(window) : g_windowState.end();
    return it != g_windowState.end() && it->second.collapsed;
}

int module::core::graphics::ui::lua_mouse_cursor()
{
    return g_mouseCursor.load(std::memory_order_relaxed);
}

void module::core::graphics::ui::lua_item_rect(const char* window, int ordinal, float& minX, float& minY, float& maxX,
                                               float& maxY)
{
    minX = minY = maxX = maxY = 0.f;
    if (!window || ordinal < 1)
        return;
    std::lock_guard<std::mutex> lock(g_itemMutex);
    auto it = g_items.find(window);
    if (it == g_items.end() || ordinal > (int)it->second.size())
        return;
    const ItemState& r = it->second[ordinal - 1];
    minX = r.minX;
    minY = r.minY;
    maxX = r.maxX;
    maxY = r.maxY;
}

int module::core::graphics::ui::lua_item_flag(const char* window, int ordinal, int which)
{
    if (!window || ordinal < 1)
        return 0;
    std::lock_guard<std::mutex> lock(g_itemMutex);
    auto it = g_items.find(window);
    if (it == g_items.end() || ordinal > (int)it->second.size())
        return 0;
    const ItemState& r = it->second[ordinal - 1];
    switch (which)
    {
    case 0:
        return r.hover;
    case 1:
        return r.active;
    case 2:
        return r.clicked;
    case 3:
        return r.edited;
    case 4:
        return r.focused;
    case 5:
        return r.visible;
    case 6:
        return r.activated;
    case 7:
        return r.deactivated;
    case 8:
        return r.deactivatedAfterEdit;
    case 9:
        return r.toggledOpen;
    default:
        return 0;
    }
}

float module::core::graphics::ui::lua_font_size()
{
    return g_fontSize.load(std::memory_order_relaxed);
}

float module::core::graphics::ui::lua_text_line_height()
{
    return g_textLineHeight.load(std::memory_order_relaxed);
}

namespace
{
struct TableState
{
    int columnCount = 0;
    int currentColumn = -1;
    int rowIndex = -1;
    int columnFlags = 0;
    std::vector<std::string> columnNames;
    std::vector<int> columnFlagsList;
};
std::mutex g_tableStateMutex;
std::unordered_map<std::string, TableState> g_tableState;
TableState table_state_copy(const char* window)
{
    if (!window)
        return {};
    std::lock_guard<std::mutex> lock(g_tableStateMutex);
    auto it = g_tableState.find(window);
    return it == g_tableState.end() ? TableState{} : it->second;
}
} // namespace

int module::core::graphics::ui::lua_table_column_count(const char* window)
{
    return table_state_copy(window).columnCount;
}

int module::core::graphics::ui::lua_table_column_index(const char* window)
{
    return table_state_copy(window).currentColumn + 1;
}

int module::core::graphics::ui::lua_table_row_index(const char* window)
{
    return table_state_copy(window).rowIndex;
}

int module::core::graphics::ui::lua_table_column_flags(const char* window, int column)
{
    const TableState st = table_state_copy(window);
    if (column > 0 && column <= (int)st.columnFlagsList.size())
        return st.columnFlagsList[column - 1];
    return st.columnFlags;
}

int module::core::graphics::ui::lua_table_column_name(const char* window, int column, char* out, size_t outSize)
{
    if (!out || outSize == 0)
        return 0;
    out[0] = '\0';
    const TableState state = table_state_copy(window);
    if (column < 1 || column > (int)state.columnNames.size())
        return 0;
    const std::string& name = state.columnNames[column - 1];
    strncpy_s(out, outSize, name.c_str(), _TRUNCATE);
    return (int)name.size();
}

bool module::core::graphics::ui::lua_item_hovered(const char* window, int ordinal)
{
    return lua_item_flag(window, ordinal, 0) != 0;
}

bool module::core::graphics::ui::lua_popup_open(const char* name)
{
    if (!name)
        return false;
    std::lock_guard<std::mutex> lock(g_popupMutex);
    auto it = g_popupOpen.find(name);
    return it != g_popupOpen.end() && it->second;
}

uint32_t module::core::graphics::ui::lua_get_id(const char* name)
{
    if (!name)
        return 0;
    std::lock_guard<std::mutex> lock(g_popupMutex);
    auto it = g_ids.find(name);
    return it == g_ids.end() ? 0 : it->second;
}

bool module::core::graphics::ui::lua_text_size(const char* text, float& x, float& y)
{
    x = y = 0.f;
    if (!text)
        return false;
    std::lock_guard<std::mutex> lock(g_popupMutex);
    auto it = g_textSizes.find(text);
    if (it == g_textSizes.end())
        return false;
    x = it->second.first;
    y = it->second.second;
    return true;
}

bool module::core::graphics::ui::lua_drag_source_open(const char* window)
{
    if (!window)
        return false;
    std::lock_guard<std::mutex> lock(g_popupMutex);
    auto it = g_popupOpen.find(std::string("drag:") + window);
    return it != g_popupOpen.end() && it->second;
}

bool module::core::graphics::ui::lua_drag_target_open(const char* window)
{
    if (!window)
        return false;
    std::lock_guard<std::mutex> lock(g_popupMutex);
    auto it = g_popupOpen.find(std::string("target:") + window);
    return it != g_popupOpen.end() && it->second;
}

bool module::core::graphics::ui::lua_accept_payload(const char* type, char* out, size_t outSize)
{
    if (!type || !out || outSize == 0)
        return false;
    out[0] = '\0';
    std::lock_guard<std::mutex> lock(g_popupMutex);
    auto it = g_payloads.find(type);
    if (it == g_payloads.end())
        return false;
    strncpy_s(out, outSize, it->second.c_str(), _TRUNCATE);
    return true;
}

bool module::core::graphics::ui::lua_style_color(int index, float& r, float& g, float& b, float& a)
{
    r = g = b = a = 0.f;
    if (index < 0 || index >= ImGuiCol_COUNT)
        return false;
    std::lock_guard<std::mutex> lock(g_popupMutex);
    r = g_styleColors[index][0];
    g = g_styleColors[index][1];
    b = g_styleColors[index][2];
    a = g_styleColors[index][3];
    return true;
}

bool module::core::graphics::ui::lua_key_down(int key)
{
    return key_query(g_keysDown, key);
}

bool module::core::graphics::ui::lua_key_pressed(int key)
{
    return key_query(g_keysPressed, key);
}

bool module::core::graphics::ui::lua_key_released(int key)
{
    return key_query(g_keysReleased, key);
}

bool module::core::graphics::ui::lua_key_repeated(int key)
{
    return key_query(g_keysRepeated, key);
}

bool module::core::graphics::ui::lua_mouse_state(int kind, int button)
{
    if (kind < 0 || kind > 4 || button < 0 || button > 4)
        return false;
    return g_mouseState[kind][button].load(std::memory_order_relaxed);
}

void module::core::graphics::ui::lua_content_avail(float& x, float& y)
{
    x = g_availX.load(std::memory_order_relaxed);
    y = g_availY.load(std::memory_order_relaxed);
}

void module::core::graphics::ui::lua_cursor_pos(float& x, float& y)
{
    x = g_cursorX.load(std::memory_order_relaxed);
    y = g_cursorY.load(std::memory_order_relaxed);
}

void module::core::graphics::ui::lua_cursor_screen_pos(float& x, float& y)
{
    x = g_cursorScreenX.load(std::memory_order_relaxed);
    y = g_cursorScreenY.load(std::memory_order_relaxed);
}

static std::unordered_map<std::string, bool> checkbox_states;
static std::unordered_map<std::string, float> slider_states;
static std::unordered_map<std::string, int> slider_int_states;
static std::unordered_map<std::string, int> combo_states;
static std::unordered_map<std::string, int> listbox_states;

std::vector<module::core::graphics::ui::editor_tab_t> module::core::graphics::ui::c_ui::editor_tabs;
int module::core::graphics::ui::c_ui::active_tab = 0;
int module::core::graphics::ui::c_ui::tab_counter = 0;
int module::core::graphics::ui::c_ui::current_script = 0;
float module::core::graphics::ui::c_ui::ui_alpha = 0.0f;

static const char* script_labels[] = {"Infinite Yield.lua",  "UNC Check.lua", "Vuln Test.lua",   "Unnamed ESP.lua",
                                      "Myriad.lua",          "sUNC.lua",      "Cobalt.lua",      "Dex.lua",
                                      "Executor Tester.lua", "debUNC.lua",    "Thoroughtest.lua"};

static const char* script_sources[] = {
    ("loadstring(game:HttpGet(\"https://raw.githubusercontent.com/EdgeIY/infiniteyield/master/source\"))()"),
    ("loadstring(game:HttpGet(\"https://raw.githubusercontent.com/unified-naming-convention/NamingStandard/refs/heads/"
     "main/UNCCheckEnv.lua\"))()"),
    ("loadstring(game:HttpGet(\"https://raw.githubusercontent.com/zryr/Vulnerability-Check/refs/heads/main/"
     "Script\"))()"),
    ("pcall(function() "
     "loadstring(game:HttpGet('https://raw.githubusercontent.com/ic3w0lf22/Unnamed-ESP/master/UnnamedESP.lua'))() "
     "end)"),
    ("loadstring(game:HttpGetAsync(\"https://github.com/Proton-Utilities/Myriad/releases/latest/download/"
     "myriad.luau\"))()"),
    ("getgenv().sUNCDebug = {[\"printcheckpoints\"] = false, [\"delaybetweentests\"] = 0, [\"printtesttimetaken\"] = "
     "false} loadstring(game:HttpGet(\"https://script.sunc.su/\"))()"),
    ("loadstring(game:HttpGet(\"https://raw.githubusercontent.com/Wortexios/CobaltSpy/refs/heads/main/Cobalt\"))()"),
    ("loadstring(game:HttpGet(\"https://raw.githubusercontent.com/infyiff/backup/main/dex.lua\"))()"),
    ("loadstring(game:HttpGet(\"https://raw.githubusercontent.com/GmilerlolYT/ExecutorTester/refs/heads/main/"
     "Hi\"))()"),
    ("loadstring(game:HttpGet(\"https://github.com/alyssagithub/debUNC/raw/main/debUNC.luau\"))()"),
    ("loadstring(game:HttpGet(\"https://thoroughtest.lol/script\"))()")};

namespace
{
void seed_builtin_script(const std::filesystem::path& folder, const char* name, const char* source)
{
    if (!name || !name[0] || !source)
        return;
    std::error_code ec;
    const std::filesystem::path path = folder / name;
    if (std::filesystem::exists(path, ec) && !ec)
        return;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return;
    out << source << '\n';
}
} // namespace

void module::core::graphics::ui::ensure_builtin_scripts()
{
    if (Shared::scripts_folder.empty())
        return;
    std::error_code ec;
    std::filesystem::create_directories(Shared::scripts_folder, ec);
    if (ec)
        return;
    for (int i = 0; i < IM_ARRAYSIZE(script_labels) && i < IM_ARRAYSIZE(script_sources); ++i)
        seed_builtin_script(Shared::scripts_folder, script_labels[i], script_sources[i]);
}

namespace
{
constexpr size_t kMaxQueuedCallbacks = 512;
constexpr size_t kMaxQueuedToasts = 32;

std::mutex& callback_mutex()
{
    static std::mutex mutex;
    return mutex;
}

std::deque<std::function<void(lua_State*)>>& callback_queue()
{
    static std::deque<std::function<void(lua_State*)>> queue;
    return queue;
}

struct pending_toast_t
{
    std::string title;
    std::string content;
};

std::mutex& toast_mutex()
{
    static std::mutex mutex;
    return mutex;
}

std::deque<pending_toast_t>& toast_queue()
{
    static std::deque<pending_toast_t> queue;
    return queue;
}

// Cheap cross-thread hint so the renderer can skip locking the toast queue on
// frames where no toast was queued.
std::atomic_bool g_toast_pending{false};
} // namespace

void module::core::graphics::ui::c_ui::queue_callback(std::function<void(lua_State*)> callback)
{
    if (!callback)
        return;
    std::lock_guard<std::mutex> lock(callback_mutex());
    // Drop the oldest when the game thread is not draining, so a stalled
    // scheduler cannot grow this without bound.
    if (callback_queue().size() >= kMaxQueuedCallbacks)
        callback_queue().pop_front();
    callback_queue().push_back(std::move(callback));
}

void module::core::graphics::ui::c_ui::run_pending_callbacks(lua_State* L)
{
    std::deque<std::function<void(lua_State*)>> batch;
    {
        std::lock_guard<std::mutex> lock(callback_mutex());
        batch.swap(callback_queue());
    }

    if (!L)
        return;

    for (auto& callback : batch)
        callback(L);
}

void module::core::graphics::ui::c_ui::queue_toast(const std::string& title, const std::string& content)
{
    std::lock_guard<std::mutex> lock(toast_mutex());
    if (!toast_queue().empty())
    {
        const pending_toast_t& last = toast_queue().back();
        if (last.title == title && last.content == content)
            return;
    }
    if (toast_queue().size() >= kMaxQueuedToasts)
        toast_queue().pop_front();
    toast_queue().push_back({title, content});
    g_toast_pending.store(true, std::memory_order_release);
}

void module::core::graphics::ui::c_ui::flush_toasts()
{
    if (!g_toast_pending.exchange(false, std::memory_order_acq_rel))
        return;

    std::deque<pending_toast_t> batch;
    {
        std::lock_guard<std::mutex> lock(toast_mutex());
        batch.swap(toast_queue());
    }

    for (auto& toast : batch)
    {
        bool duplicate = false;
        for (auto& active : ImGui::notifications)
        {
            if (active.get_phase() == ImGuiToastPhase_Expired)
                continue;
            const char* at = active.get_title();
            const char* ac = active.get_content();
            if (toast.title == (at ? at : "") && toast.content == (ac ? ac : ""))
            {
                duplicate = true;
                break;
            }
        }
        if (duplicate)
            continue;
        ImGuiToast entry(ImGuiToastType_Info, 4000);
        entry.set_title("%s", toast.title.c_str());
        entry.set_content("%s", toast.content.c_str());
        ImGui::InsertNotification(entry);
    }
}

void module::core::graphics::ui::c_ui::fire_callback_void(int ref)
{
    if (ref == LUA_NOREF || ref == LUA_REFNIL)
        return;
    queue_callback(
        [ref](lua_State* L)
        {
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            if (!lua_isfunction(L, -1))
            {
                lua_pop(L, 1);
                return;
            }
            lua_pcall(L, 0, 0, 0);
        });
}

void module::core::graphics::ui::c_ui::fire_callback_bool(int ref, bool val)
{
    if (ref == LUA_NOREF || ref == LUA_REFNIL)
        return;
    queue_callback(
        [ref, val](lua_State* L)
        {
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            if (!lua_isfunction(L, -1))
            {
                lua_pop(L, 1);
                return;
            }
            lua_pushboolean(L, val);
            lua_pcall(L, 1, 0, 0);
        });
}

void module::core::graphics::ui::c_ui::fire_callback_float(int ref, float val)
{
    if (ref == LUA_NOREF || ref == LUA_REFNIL)
        return;
    queue_callback(
        [ref, val](lua_State* L)
        {
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            if (!lua_isfunction(L, -1))
            {
                lua_pop(L, 1);
                return;
            }
            lua_pushnumber(L, val);
            lua_pcall(L, 1, 0, 0);
        });
}

void module::core::graphics::ui::c_ui::fire_callback_str(int ref, const std::string& val)
{
    if (ref == LUA_NOREF || ref == LUA_REFNIL)
        return;
    queue_callback(
        [ref, val](lua_State* L)
        {
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            if (!lua_isfunction(L, -1))
            {
                lua_pop(L, 1);
                return;
            }
            lua_pushstring(L, val.c_str());
            lua_pcall(L, 1, 0, 0);
        });
}

void module::core::graphics::ui::c_ui::fire_callback_int(int ref, int val)
{
    if (ref == LUA_NOREF || ref == LUA_REFNIL)
        return;
    queue_callback(
        [ref, val](lua_State* L)
        {
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            if (!lua_isfunction(L, -1))
            {
                lua_pop(L, 1);
                return;
            }
            lua_pushinteger(L, val);
            lua_pcall(L, 1, 0, 0);
        });
}

void module::core::graphics::ui::c_ui::fire_callback_color(int ref, float r, float g, float b, float a)
{
    if (ref == LUA_NOREF || ref == LUA_REFNIL)
        return;
    queue_callback(
        [ref, r, g, b, a](lua_State* L)
        {
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            if (!lua_isfunction(L, -1))
            {
                lua_pop(L, 1);
                return;
            }
            lua_pushnumber(L, r);
            lua_pushnumber(L, g);
            lua_pushnumber(L, b);
            lua_pushnumber(L, a);
            lua_pcall(L, 4, 0, 0);
        });
}

namespace
{
void apply_oled_lua_palette(TextEditor& editor)
{
    editor.SetLanguageDefinition(TextEditor::Lua());
    editor.SetShowWhitespaces(false);
    editor.SetTabSize(4);

    // Syntax colors follow Roblox Studio's default dark "Luau" scheme
    // (RobloxDefault preset): pink keywords, green strings, cyan builtins,
    // yellow function names, blue properties and orange numbers/literals.
    TextEditor::Palette pal = TextEditor::GetDarkPalette();
    pal[static_cast<int>(TextEditor::PaletteIndex::Default)] = IM_COL32(204, 204, 204, 255);         // #CCCCCC
    pal[static_cast<int>(TextEditor::PaletteIndex::Keyword)] = IM_COL32(248, 109, 124, 255);         // #F86D7C
    pal[static_cast<int>(TextEditor::PaletteIndex::Number)] = IM_COL32(255, 198, 0, 255);            // #FFC600
    pal[static_cast<int>(TextEditor::PaletteIndex::String)] = IM_COL32(173, 241, 149, 255);          // #ADF195
    pal[static_cast<int>(TextEditor::PaletteIndex::CharLiteral)] = IM_COL32(173, 241, 149, 255);     // #ADF195
    pal[static_cast<int>(TextEditor::PaletteIndex::Punctuation)] = IM_COL32(204, 204, 204, 255);     // #CCCCCC
    pal[static_cast<int>(TextEditor::PaletteIndex::Preprocessor)] = IM_COL32(204, 204, 204, 255);    // #CCCCCC
    pal[static_cast<int>(TextEditor::PaletteIndex::Identifier)] = IM_COL32(204, 204, 204, 255);      // #CCCCCC
    pal[static_cast<int>(TextEditor::PaletteIndex::KnownIdentifier)] = IM_COL32(132, 214, 247, 255); // #84D6F7
    pal[static_cast<int>(TextEditor::PaletteIndex::PreprocIdentifier)] = IM_COL32(204, 204, 204, 255);
    pal[static_cast<int>(TextEditor::PaletteIndex::Comment)] = IM_COL32(102, 102, 102, 255);          // #666666
    pal[static_cast<int>(TextEditor::PaletteIndex::MultiLineComment)] = IM_COL32(102, 102, 102, 255); // #666666
    pal[static_cast<int>(TextEditor::PaletteIndex::FunctionName)] = IM_COL32(253, 251, 172, 255);     // #FDFBAC
    pal[static_cast<int>(TextEditor::PaletteIndex::Builtin)] = IM_COL32(132, 214, 247, 255);          // #84D6F7
    pal[static_cast<int>(TextEditor::PaletteIndex::Property)] = IM_COL32(97, 161, 241, 255);          // #61A1F1
    pal[static_cast<int>(TextEditor::PaletteIndex::Literal)] = IM_COL32(255, 198, 0, 255);            // #FFC600
    pal[static_cast<int>(TextEditor::PaletteIndex::Background)] = IM_COL32(9, 9, 10, 255);
    pal[static_cast<int>(TextEditor::PaletteIndex::Cursor)] = IM_COL32(255, 255, 255, 255);
    pal[static_cast<int>(TextEditor::PaletteIndex::Selection)] = IM_COL32(255, 255, 255, 46);
    pal[static_cast<int>(TextEditor::PaletteIndex::ErrorMarker)] = IM_COL32(255, 0, 0, 180);
    pal[static_cast<int>(TextEditor::PaletteIndex::Breakpoint)] = IM_COL32(255, 68, 68, 128);
    pal[static_cast<int>(TextEditor::PaletteIndex::LineNumber)] = IM_COL32(102, 102, 102, 255); // #666666
    pal[static_cast<int>(TextEditor::PaletteIndex::CurrentLineFill)] = IM_COL32(18, 18, 21, 255);
    pal[static_cast<int>(TextEditor::PaletteIndex::CurrentLineFillInactive)] = IM_COL32(9, 9, 10, 255);
    pal[static_cast<int>(TextEditor::PaletteIndex::CurrentLineEdge)] = IM_COL32(33, 33, 37, 255);
    editor.SetPalette(pal);
}
} // namespace

namespace
{
// Preserve the existing execution target selection (all instances by default).
Instances::DispatchMode g_execute_mode = Instances::DispatchMode::All;
std::unordered_set<std::string> g_selected_instance_ids;
bool g_tabs_dirty = false;
std::chrono::steady_clock::time_point g_tabs_dirty_since{};

std::filesystem::path get_tabs_state_path()
{
    if (!Shared::workspace_folder.empty())
        return Shared::workspace_folder.parent_path() / "tabs.json";
    return {};
}

static std::atomic<bool> g_tabs_save_in_flight{false};

void save_editor_tabs_async()
{
    bool expected = false;
    if (!g_tabs_save_in_flight.compare_exchange_strong(expected, true))
        return;

    const auto path = get_tabs_state_path();
    if (path.empty())
    {
        g_tabs_save_in_flight.store(false);
        return;
    }

    struct TabSnapshot
    {
        std::string name;
        std::string content;
    };
    std::vector<TabSnapshot> snapshot;
    snapshot.reserve(module::core::graphics::ui::c_ui::editor_tabs.size());
    for (const auto& tab : module::core::graphics::ui::c_ui::editor_tabs)
        snapshot.push_back({tab.name, tab.editor.GetText()});
    const int active = module::core::graphics::ui::c_ui::active_tab;
    g_tabs_dirty = false;

    std::thread(
        [path, active, snap = std::move(snapshot)]()
        {
            try
            {
                nlohmann::json root;
                root["active_tab"] = active;
                nlohmann::json arr = nlohmann::json::array();
                for (const auto& tab : snap)
                {
                    nlohmann::json item;
                    item["name"] = tab.name;
                    item["content"] = tab.content;
                    arr.push_back(std::move(item));
                }
                root["tabs"] = std::move(arr);

                std::error_code ec;
                std::filesystem::create_directories(path.parent_path(), ec);
                std::ofstream out(path, std::ios::binary | std::ios::trunc);
                if (out)
                {
                    const std::string dumped = root.dump();
                    out.write(dumped.data(), static_cast<std::streamsize>(dumped.size()));
                }
            }
            catch (...)
            {
            }
            g_tabs_save_in_flight.store(false);
        })
        .detach();
}

void save_editor_tabs_now()
{
    const auto path = get_tabs_state_path();
    if (path.empty())
        return;
    try
    {
        nlohmann::json root;
        root["active_tab"] = module::core::graphics::ui::c_ui::active_tab;
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& tab : module::core::graphics::ui::c_ui::editor_tabs)
        {
            nlohmann::json item;
            item["name"] = tab.name;
            item["content"] = tab.editor.GetText();
            arr.push_back(std::move(item));
        }
        root["tabs"] = std::move(arr);

        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (out)
        {
            const std::string dumped = root.dump();
            out.write(dumped.data(), static_cast<std::streamsize>(dumped.size()));
        }
    }
    catch (...)
    {
    }
    g_tabs_dirty = false;
}

void mark_tabs_dirty()
{
    g_tabs_dirty = true;
    g_tabs_dirty_since = std::chrono::steady_clock::now();
}

void maybe_autosave_editor_tabs()
{
    if (!g_tabs_dirty)
        return;
    if (std::chrono::steady_clock::now() - g_tabs_dirty_since >= std::chrono::milliseconds(1500))
        save_editor_tabs_async();
}

bool load_editor_tabs_from_disk()
{
    const auto path = get_tabs_state_path();
    if (path.empty())
        return false;
    try
    {
        std::ifstream in(path, std::ios::binary);
        if (!in)
            return false;
        std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (raw.empty())
            return false;
        const auto root = nlohmann::json::parse(raw);
        if (!root.is_object() || !root.contains("tabs") || !root["tabs"].is_array() || root["tabs"].empty())
            return false;

        module::core::graphics::ui::c_ui::editor_tabs.clear();
        for (const auto& item : root["tabs"])
        {
            if (!item.is_object())
                continue;
            const std::string name = item.value("name", std::string("Untitled"));
            const std::string content = item.value("content", std::string{});
            module::core::graphics::ui::c_ui::editor_tabs.emplace_back(name);
            apply_oled_lua_palette(module::core::graphics::ui::c_ui::editor_tabs.back().editor);
            if (!content.empty())
                module::core::graphics::ui::c_ui::editor_tabs.back().editor.SetText(content);
            ++module::core::graphics::ui::c_ui::tab_counter;
        }
        if (module::core::graphics::ui::c_ui::editor_tabs.empty())
            return false;
        int saved_active = root.value("active_tab", 0);
        if (saved_active < 0 || saved_active >= static_cast<int>(module::core::graphics::ui::c_ui::editor_tabs.size()))
            saved_active = 0;
        module::core::graphics::ui::c_ui::active_tab = saved_active;
        return true;
    }
    catch (...)
    {
        return false;
    }
}

const char* dispatch_mode_label(Instances::DispatchMode mode)
{
    switch (mode)
    {
    case Instances::DispatchMode::All:
        return "Execute All";
    case Instances::DispatchMode::Selected:
        return "Execute Selected";
    case Instances::DispatchMode::Current:
    default:
        return "Execute Current";
    }
}
} // namespace

void module::core::graphics::ui::c_ui::add_tab(const std::string& name, const std::string& content)
{
    tab_counter++;
    std::string tab_name = name.empty() ? ("Untitled " + std::to_string(tab_counter)) : name;
    editor_tabs.emplace_back(tab_name);
    apply_oled_lua_palette(editor_tabs.back().editor);
    if (!content.empty())
        editor_tabs.back().editor.SetText(content);
    active_tab = static_cast<int>(editor_tabs.size()) - 1;
    save_editor_tabs_now();
}

void module::core::graphics::ui::c_ui::close_tab(int index)
{
    if (index < 0 || index >= (int)editor_tabs.size())
        return;
    if (editor_tabs.size() <= 1)
        return;
    editor_tabs.erase(editor_tabs.begin() + index);
    if (index < active_tab)
        --active_tab;
    if (active_tab >= (int)editor_tabs.size())
        active_tab = (int)editor_tabs.size() - 1;
    if (active_tab < 0)
        active_tab = 0;
    save_editor_tabs_now();
}

// ── LocalPlayer profile (real DisplayName/@username + Roblox API avatar) ──
std::mutex g_localplayer_mutex;
std::string g_localplayer_name = "Player";
std::string g_localplayer_display = "Player";
uint64_t g_localplayer_userid = 0;
std::atomic<bool> g_localplayer_fetch_busy{false};
std::atomic<uint64_t> g_localplayer_avatar_userid{0};
std::atomic<bool> g_avatar_fetch_busy{false};
std::atomic<uint64_t> g_avatar_next_try_tick{0};
std::atomic<uint32_t> g_avatar_fail_count{0};
std::atomic<uint64_t> g_avatar_fail_uid{0};
std::mutex g_avatar_pending_mutex;
std::string g_avatar_pending_bytes;
uint64_t g_avatar_pending_uid = 0;

bool winhttp_get_bytes(const std::string& url, std::string& out, size_t max_bytes = 4 * 1024 * 1024)
{
    out.clear();
    const size_t scheme_end = url.find("://");
    if (scheme_end == std::string::npos)
        return false;
    const bool https = url.compare(0, scheme_end, "https") == 0;
    const size_t host_start = scheme_end + 3;
    const size_t path_start = url.find('/', host_start);
    const std::string host =
        url.substr(host_start, path_start == std::string::npos ? std::string::npos : path_start - host_start);
    const std::string path = path_start == std::string::npos ? "/" : url.substr(path_start);
    const std::wstring whost(host.begin(), host.end());
    const std::wstring wpath(path.begin(), path.end());
    HINTERNET session = WinHttpOpen(L"OrionExecutor/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session)
        return false;
    WinHttpSetTimeouts(session, 5000, 5000, 8000, 8000);
    HINTERNET connect =
        WinHttpConnect(session, whost.c_str(), https ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT, 0);
    bool ok = false;
    if (connect)
    {
        HINTERNET request = WinHttpOpenRequest(connect, L"GET", wpath.c_str(), nullptr, WINHTTP_NO_REFERER,
                                               WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0);
        if (request)
        {
            if (WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(request, nullptr))
            {
                DWORD status = 0;
                DWORD status_size = sizeof(status);
                WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size, WINHTTP_NO_HEADER_INDEX);
                if (status >= 200 && status < 300)
                {
                    ok = true;
                    DWORD available = 0;
                    while (WinHttpQueryDataAvailable(request, &available) && available > 0)
                    {
                        std::string chunk(available, '\0');
                        DWORD read = 0;
                        if (!WinHttpReadData(request, chunk.data(), available, &read) || read == 0)
                        {
                            ok = false;
                            break;
                        }
                        chunk.resize(read);
                        if (out.size() + read > max_bytes)
                        {
                            ok = false;
                            break;
                        }
                        out += chunk;
                    }
                }
            }
            WinHttpCloseHandle(request);
        }
        WinHttpCloseHandle(connect);
    }
    WinHttpCloseHandle(session);
    return ok;
}

// The in-game LocalPlayer is only reachable while a Roblox session exists, so the last seen profile
// (UserId, @username, display name) and avatar are cached next to the data folders and shown on the home menu.
std::filesystem::path profile_cache_root()
{
    if (Shared::scripts_folder.empty())
        return {};
    return Shared::scripts_folder.parent_path();
}

void save_profile_cache(uint64_t uid, const std::string& name, const std::string& display)
{
    const auto root = profile_cache_root();
    if (root.empty() || uid == 0)
        return;
    std::ofstream f(root / "profile.cache", std::ios::binary | std::ios::trunc);
    if (f)
        f << uid << '\n' << name << '\n' << display << '\n';
}

void save_avatar_cache(uint64_t uid, const std::string& bytes)
{
    const auto root = profile_cache_root();
    if (root.empty() || uid == 0 || bytes.size() < 16)
        return;
    std::ofstream f(root / "avatar.cache", std::ios::binary | std::ios::trunc);
    if (f)
    {
        f << uid << '\n';
        f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
}

void discover_profile_from_logs();

void load_profile_cache_once()
{
    static bool loaded = false;
    if (loaded)
        return;
    const auto root = profile_cache_root();
    if (root.empty())
        return; // data folders not initialised yet; try again next frame
    loaded = true;
    uint64_t uid = 0;
    {
        std::ifstream f(root / "profile.cache", std::ios::binary);
        std::string uid_line, name, display;
        if (f && std::getline(f, uid_line) && std::getline(f, name) && std::getline(f, display))
        {
            uid = std::strtoull(uid_line.c_str(), nullptr, 10);
            std::lock_guard<std::mutex> lock(g_localplayer_mutex);
            if (uid != 0 && g_localplayer_userid == 0)
            {
                g_localplayer_userid = uid;
                if (!name.empty())
                    g_localplayer_name = name;
                if (!display.empty())
                    g_localplayer_display = display;
            }
            else
                uid = 0;
        }
    }
    if (uid == 0)
    {
        discover_profile_from_logs();
        return;
    }
    std::ifstream a(root / "avatar.cache", std::ios::binary);
    std::string uid_line;
    if (a && std::getline(a, uid_line) && std::strtoull(uid_line.c_str(), nullptr, 10) == uid)
    {
        std::string bytes((std::istreambuf_iterator<char>(a)), std::istreambuf_iterator<char>());
        if (bytes.size() >= 16 && bytes.size() <= 4 * 1024 * 1024)
        {
            std::lock_guard<std::mutex> lock(g_avatar_pending_mutex);
            if (g_avatar_pending_bytes.empty())
            {
                g_avatar_pending_bytes = std::move(bytes);
                g_avatar_pending_uid = uid;
            }
        }
    }
}

// Returns true when image bytes were queued for the render thread. The thumbnail API answers
// "Pending" for avatars it has not rendered yet and rate-limits bursts, so callers retry with backoff.
bool fetch_localplayer_avatar(uint64_t userid)
{
    if (userid == 0)
        return false;
    std::string bytes;
    std::string json;
    const std::string api = "https://thumbnails.roblox.com/v1/users/avatar-headshot?userIds=" + std::to_string(userid) +
                            "&size=150x150&format=Png&isCircular=false";
    if (winhttp_get_bytes(api, json, 256 * 1024) && json.find("Completed") != std::string::npos)
    {
        const size_t pos = json.find("\"imageUrl\"");
        size_t url_start = std::string::npos;
        if (pos != std::string::npos)
        {
            const size_t colon = json.find(':', pos);
            const size_t quote = colon == std::string::npos ? colon : json.find('"', colon);
            if (quote != std::string::npos)
                url_start = quote + 1;
        }
        if (url_start != std::string::npos)
        {
            const size_t url_end = json.find('"', url_start);
            if (url_end != std::string::npos && url_end > url_start)
            {
                std::string clean;
                for (size_t i = url_start; i < url_end; ++i)
                {
                    if (json[i] == '\\' && i + 1 < url_end && json[i + 1] == '/')
                    {
                        clean.push_back('/');
                        ++i;
                    }
                    else
                        clean.push_back(json[i]);
                }
                if (clean.rfind("https://", 0) != 0 || !winhttp_get_bytes(clean, bytes, 4 * 1024 * 1024))
                    bytes.clear();
            }
        }
    }
    if (bytes.empty())
    {
        // Redirecting endpoint that serves the same headshot; WinHTTP follows the redirect itself.
        const std::string legacy = "https://www.roblox.com/headshot-thumbnail/image?userId=" + std::to_string(userid) +
                                   "&width=150&height=150&format=png";
        if (!winhttp_get_bytes(legacy, bytes, 4 * 1024 * 1024))
            bytes.clear();
    }
    if (bytes.size() < 16)
    {
        LOGF("Profile", "avatar fetch failed for user %llu (api reply: %.120s)",
             static_cast<unsigned long long>(userid), json.c_str());
        return false;
    }
    LOGF("Profile", "avatar downloaded for user %llu (%zu bytes)", static_cast<unsigned long long>(userid),
         bytes.size());
    save_avatar_cache(userid, bytes);
    // Never touch the D3D11 device from this worker thread. The render thread
    // uploads the pending bytes on its next frame.
    std::lock_guard<std::mutex> lock(g_avatar_pending_mutex);
    g_avatar_pending_bytes = std::move(bytes);
    g_avatar_pending_uid = userid;
    return true;
}

// Starts (at most one) background avatar download for the given UserId, with backoff after failures.
void maybe_fetch_avatar(uint64_t uid)
{
    if (uid == 0 || g_localplayer_avatar_userid.load(std::memory_order_acquire) == uid)
        return;
    if (g_avatar_fail_uid.exchange(uid, std::memory_order_acq_rel) != uid)
    {
        g_avatar_fail_count.store(0, std::memory_order_release);
        g_avatar_next_try_tick.store(0, std::memory_order_release);
    }
    if (GetTickCount64() < g_avatar_next_try_tick.load(std::memory_order_acquire) ||
        g_avatar_fetch_busy.exchange(true, std::memory_order_acq_rel))
        return;
    std::thread(
        [uid]()
        {
            const bool ok = fetch_localplayer_avatar(uid);
            const uint32_t fails = ok ? 0 : g_avatar_fail_count.fetch_add(1, std::memory_order_acq_rel) + 1;
            g_avatar_fail_count.store(fails, std::memory_order_release);
            // Success: leave time for the render thread to upload before any re-fetch.
            const uint64_t wait_ms = ok ? 15000ull : ((std::min<uint64_t>)(60000ull, 2000ull << (std::min)(fails, 5u)));
            g_avatar_next_try_tick.store(GetTickCount64() + wait_ms, std::memory_order_release);
            g_avatar_fetch_busy.store(false, std::memory_order_release);
        })
        .detach();
}

// First launch with no cache: the Roblox client writes the signed-in account into its own logs
// (%LOCALAPPDATA%\Roblox\logs). Heuristic, verified only against the formats listed in
// scan_text_for_user_ids; the public users API then supplies the name and display name.
struct LogUserIds
{
    uint64_t join_id = 0;                        // last "UserId":N next to "UserName": (join ticket JSON)
    std::unordered_map<uint64_t, int> id_counts; // "userid: N" occurrences
};

void scan_text_for_user_ids(const std::string& raw, LogUserIds& out)
{
    std::string t(raw);
    for (char& c : t)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    auto parse_digits = [&](size_t pos, uint64_t& value) -> bool
    {
        while (pos < t.size() && (t[pos] == ' ' || t[pos] == '"'))
            ++pos;
        uint64_t v = 0;
        size_t n = 0;
        while (pos < t.size() && t[pos] >= '0' && t[pos] <= '9' && n < 16)
        {
            v = v * 10 + static_cast<uint64_t>(t[pos] - '0');
            ++pos;
            ++n;
        }
        if (n == 0 || v == 0 || v > (1ull << 53))
            return false;
        value = v;
        return true;
    };
    // Join ticket JSON: "UserId":123,"UserName":"..." (also URL-encoded as %22UserId%22%3a123).
    for (const char* needle : {"\"userid\":", "%22userid%22%3a"})
    {
        const size_t len = std::strlen(needle);
        for (size_t pos = t.find(needle); pos != std::string::npos; pos = t.find(needle, pos + len))
        {
            uint64_t v = 0;
            const std::string window = t.substr(pos, 160);
            if (parse_digits(pos + len, v) && (window.find("\"username\"") != std::string::npos ||
                                               window.find("%22username%22") != std::string::npos))
                out.join_id = v;
        }
    }
    for (size_t pos = t.find("userid:"); pos != std::string::npos; pos = t.find("userid:", pos + 7))
    {
        uint64_t v = 0;
        if (parse_digits(pos + 7, v))
            ++out.id_counts[v];
    }
}

void discover_profile_from_logs()
{
    std::thread(
        []()
        {
            char local[MAX_PATH]{};
            if (!GetEnvironmentVariableA("LOCALAPPDATA", local, MAX_PATH))
                return;
            const std::filesystem::path dir = std::filesystem::path(local) / "Roblox" / "logs";
            std::error_code ec;
            std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> files;
            for (const auto& e : std::filesystem::directory_iterator(dir, ec))
            {
                std::error_code fe;
                if (!e.is_regular_file(fe))
                    continue;
                const auto ext = e.path().extension().string();
                if (ext == ".log" || ext == ".txt")
                    files.emplace_back(e.last_write_time(fe), e.path());
            }
            std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            if (files.size() > 4)
                files.resize(4);
            LogUserIds ids;
            for (const auto& f : files)
            {
                std::ifstream in(f.second, std::ios::binary);
                if (!in)
                    continue;
                constexpr std::streamoff kChunk = 1024 * 1024;
                in.seekg(0, std::ios::end);
                const std::streamoff size = in.tellg();
                std::string head(static_cast<size_t>((std::min)(size, kChunk)), '\0');
                in.seekg(0);
                in.read(head.data(), static_cast<std::streamsize>(head.size()));
                head.resize(static_cast<size_t>(in.gcount()));
                scan_text_for_user_ids(head, ids);
                if (size > kChunk)
                {
                    std::string tail(static_cast<size_t>((std::min)(size - kChunk, kChunk)), '\0');
                    in.clear();
                    in.seekg(size - static_cast<std::streamoff>(tail.size()));
                    in.read(tail.data(), static_cast<std::streamsize>(tail.size()));
                    tail.resize(static_cast<size_t>(in.gcount()));
                    scan_text_for_user_ids(tail, ids);
                }
                if (ids.join_id != 0)
                    break; // newest file with a join ticket wins
            }
            uint64_t uid = ids.join_id;
            if (uid == 0)
            {
                int best = 0;
                for (const auto& [id, count] : ids.id_counts)
                    if (count > best)
                    {
                        best = count;
                        uid = id;
                    }
            }
            if (uid == 0)
            {
                LOGF("Profile", "no signed-in UserId found in %zu Roblox log file(s)", files.size());
                return;
            }
            LOGF("Profile", "UserId %llu taken from the Roblox logs (%s)", static_cast<unsigned long long>(uid),
                 ids.join_id ? "join ticket" : "most frequent userid");
            std::string body;
            std::string name, display;
            if (winhttp_get_bytes("https://users.roblox.com/v1/users/" + std::to_string(uid), body, 64 * 1024))
            {
                const auto j = nlohmann::json::parse(body, nullptr, false);
                if (j.is_object())
                {
                    name = j.value("name", "");
                    display = j.value("displayName", "");
                }
            }
            if (name.empty())
            {
                LOGF("Profile", "users API gave no name for %llu", static_cast<unsigned long long>(uid));
                return;
            }
            {
                std::lock_guard<std::mutex> lock(g_localplayer_mutex);
                if (g_localplayer_userid != 0)
                    return; // a live session already supplied the profile
                g_localplayer_userid = uid;
                g_localplayer_name = name;
                g_localplayer_display = display.empty() ? name : display;
            }
            save_profile_cache(uid, name, display.empty() ? name : display);
            maybe_fetch_avatar(uid);
        })
        .detach();
}

void request_localplayer_profile()
{
    if (g_localplayer_fetch_busy.exchange(true, std::memory_order_acq_rel))
        return;
    module::core::graphics::ui::c_ui::queue_callback(
        [](lua_State* L)
        {
            g_localplayer_fetch_busy.store(false, std::memory_order_release);
            if (!L)
                return;
            const int top = lua_gettop(L);
            lua_getglobal(L, "loadstring");
            if (lua_isfunction(L, -1))
            {
                static const char* kSrc =
                    "local ok, plr = pcall(function() return game:GetService('Players').LocalPlayer end)\n"
                    "if not ok or not plr then return nil end\n"
                    "return plr.UserId, plr.Name, plr.DisplayName\n";
                lua_pushstring(L, kSrc);
                lua_pushstring(L, "orion_localplayer_profile");
                if (lua_pcall(L, 2, 1, 0) == LUA_OK && lua_isfunction(L, -1))
                {
                    if (lua_pcall(L, 0, 3, 0) == LUA_OK && lua_isnumber(L, -3))
                    {
                        // lua_tointeger is 32-bit in Luau; UserIds above 2^31 must go through the double.
                        const double uid_num = lua_tonumber(L, -3);
                        const uint64_t uid = uid_num > 0 ? static_cast<uint64_t>(uid_num) : 0;
                        const char* name = lua_isstring(L, -2) ? lua_tostring(L, -2) : nullptr;
                        const char* disp = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr;
                        uint64_t previous = 0;
                        bool changed = false;
                        {
                            std::lock_guard<std::mutex> lock(g_localplayer_mutex);
                            previous = g_localplayer_userid;
                            g_localplayer_userid = uid;
                            if (name && name[0] && g_localplayer_name != name)
                            {
                                g_localplayer_name = name;
                                changed = true;
                            }
                            if (disp && disp[0] && g_localplayer_display != disp)
                            {
                                g_localplayer_display = disp;
                                changed = true;
                            }
                            changed = changed || uid != previous;
                        }
                        if (changed)
                            save_profile_cache(uid, name ? name : "", disp ? disp : "");
                        maybe_fetch_avatar(uid);
                    }
                }
            }
            lua_settop(L, top);
        });
}

namespace
{
void apply_theme_palette();
}

void module::core::graphics::ui::c_ui::apply_blaze_style()
{
    apply_theme_palette();
    ImGuiStyle& style = ImGui::GetStyle();
    const auto& d = blaze::g;
    style.WindowRounding = 14.0f;
    style.ChildRounding = 12.0f;
    style.FrameRounding = 7.0f;
    style.PopupRounding = 12.0f;
    style.GrabRounding = 7.0f;
    style.ScrollbarRounding = 6.0f;
    style.TabRounding = 8.0f;
    style.FramePadding = ImVec2(10.0f, 5.0f);
    style.ItemSpacing = ImVec2(10.0f, 8.0f);
    style.WindowPadding = ImVec2(12.0f, 10.0f);
    ImVec4* c = style.Colors;
    auto col = [](ImU32 v) { return ImVec4(ImGui::ColorConvertU32ToFloat4(v)); };
    c[ImGuiCol_Text] = col(d.text);
    c[ImGuiCol_TextDisabled] = col(d.muted);
    c[ImGuiCol_WindowBg] = col(d.side);
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = col(d.popup);
    c[ImGuiCol_Border] = col(d.border_popup);
    c[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_FrameBg] = col(d.bg_control);
    c[ImGuiCol_FrameBgHovered] = col(d.bg_control_hover);
    c[ImGuiCol_FrameBgActive] = col(d.bg_row_active);
    c[ImGuiCol_TitleBg] = col(d.main);
    c[ImGuiCol_TitleBgActive] = col(d.main);
    c[ImGuiCol_TitleBgCollapsed] = col(d.main);
    c[ImGuiCol_MenuBarBg] = col(d.side);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = col(d.bg_control_hover);
    c[ImGuiCol_ScrollbarGrabHovered] = col(d.border_control);
    c[ImGuiCol_ScrollbarGrabActive] = col(d.accent);
    c[ImGuiCol_CheckMark] = col(d.accent);
    c[ImGuiCol_SliderGrab] = col(d.accent);
    c[ImGuiCol_SliderGrabActive] = col(d.accent_hover);
    c[ImGuiCol_Button] = col(d.bg_control);
    c[ImGuiCol_ButtonHovered] = col(d.bg_control_hover);
    c[ImGuiCol_ButtonActive] = col(d.bg_row_active);
    c[ImGuiCol_Header] = col(d.bg_control);
    c[ImGuiCol_HeaderHovered] = col(d.bg_row_hover);
    c[ImGuiCol_HeaderActive] = col(d.bg_row_active);
    c[ImGuiCol_Separator] = col(d.border_subtle);
    c[ImGuiCol_SeparatorHovered] = col(d.border_control);
    c[ImGuiCol_SeparatorActive] = col(d.accent);
    c[ImGuiCol_ResizeGrip] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_Tab] = col(d.bg_control);
    c[ImGuiCol_TabHovered] = col(d.bg_control_hover);
    c[ImGuiCol_TabActive] = col(d.bg_row_active);
    c[ImGuiCol_TableHeaderBg] = col(d.bg_control);
    c[ImGuiCol_TableBorderStrong] = col(d.border_control);
    c[ImGuiCol_TableBorderLight] = col(d.border_subtle);
    c[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.025f);
    c[ImGuiCol_TextSelectedBg] = col(d.accent_soft);
    c[ImGuiCol_DragDropTarget] = col(d.accent);
    c[ImGuiCol_DockingPreview] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_DockingEmptyBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_NavHighlight] = col(d.accent);
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(8.0f / 255.0f, 8.0f / 255.0f, 12.0f / 255.0f, 0.52f);
}

void module::core::graphics::ui::c_ui::initialize()
{
    blaze::load();
    apply_blaze_style();
    if (!load_editor_tabs_from_disk())
        add_tab("Untitled tab", "print(\"SherSploitt ready\")");
}

// Game console (LogService output shown under the editor)
struct game_console_entry_t
{
    std::string kind; // print, warn, error, info, attach, exec, system
    std::string text;
    std::string time;
};

std::mutex g_game_console_mutex;
std::vector<game_console_entry_t> g_game_console_entries;
uint64_t g_game_console_since = 0;
std::atomic_bool g_game_console_fetching{false};
std::atomic_bool g_game_console_clearing{false};
std::atomic<uint64_t> g_game_console_epoch{0};
uint64_t g_game_console_last_poll = 0;
bool g_game_console_collapsed = false;

std::string game_console_clock()
{
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
    return buf;
}

std::string game_console_lower(std::string value)
{
    for (char& c : value)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return value;
}

std::string game_console_kind(const std::string& type)
{
    const std::string lower = game_console_lower(type);
    if (lower.find("error") != std::string::npos)
        return "error";
    if (lower.find("warn") != std::string::npos)
        return "warn";
    if (lower.find("info") != std::string::npos || lower.find("hint") != std::string::npos)
        return "info";
    return "print";
}

void game_console_trim_locked()
{
    constexpr size_t kMaxEntries = 800;
    if (g_game_console_entries.size() > kMaxEntries)
        g_game_console_entries.erase(g_game_console_entries.begin(),
                                     g_game_console_entries.end() - static_cast<std::ptrdiff_t>(kMaxEntries));
}

void add_game_console_notice(const std::string& kind, const std::string& text)
{
    std::lock_guard<std::mutex> lock(g_game_console_mutex);
    g_game_console_entries.push_back({kind, text, game_console_clock()});
    game_console_trim_locked();
}

bool parse_game_console_response(const std::string& text, uint64_t request_since, uint64_t epoch)
{
    const nlohmann::json parsed = nlohmann::json::parse(text, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object())
        return false;
    const uint64_t latest_seq = parsed.value("latest_seq", static_cast<uint64_t>(0));
    std::vector<game_console_entry_t> added;
    if (parsed.contains("entries") && parsed["entries"].is_array())
    {
        for (const auto& item : parsed["entries"])
        {
            if (!item.is_object())
                continue;
            const uint64_t seq = item.value("seq", static_cast<uint64_t>(0));
            if (seq == 0 || seq <= request_since)
                continue;
            const std::string type = item.value("type", std::string("Output"));
            std::string body = item.value("text", std::string());
            const std::string kind = game_console_kind(type);
            added.push_back({kind, std::move(body), game_console_clock()});
            if (added.size() >= 500)
                break;
        }
    }
    std::lock_guard<std::mutex> lock(g_game_console_mutex);
    if (g_game_console_epoch.load(std::memory_order_acquire) != epoch)
        return false;
    if (latest_seq < g_game_console_since)
        g_game_console_since = 0;
    for (auto& entry : added)
        g_game_console_entries.push_back(std::move(entry));
    if (latest_seq > g_game_console_since)
        g_game_console_since = latest_seq;
    game_console_trim_locked();
    return true;
}

void game_console_poll_async()
{
    if (!ui_panel_shown())
        return;
    if (g_game_console_clearing.load(std::memory_order_acquire))
        return;
    const uint64_t now = GetTickCount64();
    if (now - g_game_console_last_poll < 1000)
        return;
    bool expected = false;
    if (!g_game_console_fetching.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return;
    g_game_console_last_poll = now;
    if (!Shared::IsInitializedOnGame.load(std::memory_order_acquire))
    {
        g_game_console_fetching.store(false, std::memory_order_release);
        return;
    }
    uint64_t since = 0;
    uint64_t epoch = 0;
    {
        std::lock_guard<std::mutex> lock(g_game_console_mutex);
        since = g_game_console_since;
        epoch = g_game_console_epoch.load(std::memory_order_acquire);
    }
    std::thread(
        [since, epoch]()
        {
            const std::string args = nlohmann::json{{"since", since}, {"limit", 200}}.dump();
            std::string text;
            if (Mcp::RunToolDirect("get_console", args, text))
                parse_game_console_response(text, since, epoch);
            g_game_console_fetching.store(false, std::memory_order_release);
        })
        .detach();
}

void game_console_clear_async()
{
    const uint64_t epoch = g_game_console_epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
    {
        std::lock_guard<std::mutex> lock(g_game_console_mutex);
        g_game_console_entries.clear();
    }
    g_game_console_clearing.store(true, std::memory_order_release);
    if (!Shared::IsInitializedOnGame.load(std::memory_order_acquire))
    {
        g_game_console_clearing.store(false, std::memory_order_release);
        return;
    }
    std::thread(
        [epoch]()
        {
            std::string text;
            if (!Mcp::RunToolDirect("get_console", "{\"since\":0,\"limit\":1}", text))
            {
                g_game_console_clearing.store(false, std::memory_order_release);
                return;
            }
            const nlohmann::json parsed = nlohmann::json::parse(text, nullptr, false);
            if (parsed.is_discarded() || !parsed.is_object())
            {
                g_game_console_clearing.store(false, std::memory_order_release);
                return;
            }
            const uint64_t latest = parsed.value("latest_seq", static_cast<uint64_t>(0));
            {
                std::lock_guard<std::mutex> lock(g_game_console_mutex);
                if (g_game_console_epoch.load(std::memory_order_acquire) == epoch)
                {
                    g_game_console_since = latest;
                    g_game_console_entries.clear();
                }
            }
            g_game_console_clearing.store(false, std::memory_order_release);
        })
        .detach();
}

static void execute_script(const std::string& src)
{
    if (src.empty())
    {
        module::core::graphics::ui::c_ui::queue_toast("Editor", "Nothing to execute");
        return;
    }
    if (g_execute_mode == Instances::DispatchMode::Selected)
    {
        std::vector<std::string> ids(g_selected_instance_ids.begin(), g_selected_instance_ids.end());
        if (ids.empty())
        {
            module::core::graphics::ui::c_ui::queue_toast("Instances",
                                                          "No instances selected - select targets in Instances tab");
            add_game_console_notice("error", "Execution failed - no instances selected");
            return;
        }
        if (Instances::DispatchScriptToTargets(src, ids) != 0)
        {
            module::core::graphics::ui::c_ui::queue_toast("Editor", "Script dispatched");
            add_game_console_notice("exec", std::string("Script executed - ") + std::to_string(ids.size()) +
                                                " selected target(s) - " + std::to_string(src.size()) + " bytes");
        }
        else
        {
            module::core::graphics::ui::c_ui::queue_toast("Editor", "No execution target available");
            add_game_console_notice("error", "Execution failed - no execution target");
        }
        return;
    }
    if (Instances::DispatchScript(src, g_execute_mode) != 0)
    {
        module::core::graphics::ui::c_ui::queue_toast("Editor", "Script dispatched");
        const char* target_label = g_execute_mode == Instances::DispatchMode::All ? "all targets" : "current instance";
        add_game_console_notice("exec", std::string("Script executed - ") + target_label + " - " +
                                            std::to_string(src.size()) + " bytes");
    }
    else
    {
        module::core::graphics::ui::c_ui::queue_toast("Editor", "No execution target available");
        add_game_console_notice("error", "Execution failed - no execution target");
    }
}

// Begin* pairs return whether their End* may run; calling End* anyway
// corrupts the ImGui window stack. One replay of a window's instruction list
// runs per frame, so the stacks are reset in draw_lua_ui before each window.
namespace
{
std::vector<bool> g_menuOpen;
std::vector<bool> g_tableOpen;
std::vector<bool> g_popupOpenStack;
std::vector<bool> g_listBoxOpenStack;
std::vector<bool> g_comboOpenStack;
std::vector<bool> g_dragSourceStack;
std::vector<bool> g_dragTargetStack;
bool g_menuBarOpen = false;
bool g_mainMenuBarOpen = false;
} // namespace

static void render_instruction(module::core::graphics::ui::ui_instruction_t* inst, const std::string& window_name)
{
    using namespace ImGui;
    switch (inst->type)
    {
    case module::core::graphics::ui::ui_instruction_t::TEXT_COLORED:
    {
        TextColored(ImVec4(inst->color[0], inst->color[1], inst->color[2], inst->color[3]), ("%s"),
                    inst->text_content.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TEXT_WRAPPED:
    {
        TextWrapped(("%s"), inst->text_content.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TEXT_DISABLED:
    {
        TextDisabled(("%s"), inst->text_content.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BULLET:
    {
        Bullet();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BULLET_TEXT:
    {
        BulletText(("%s"), inst->text_content.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TEXT:
    {
        if (!inst->text_title.empty() && !inst->text_content.empty())
            Text((("%s %s")), inst->text_title.c_str(), inst->text_content.c_str());
        else if (!inst->text_content.empty())
            Text((("%s")), inst->text_content.c_str());
        else
            Text((("%s")), inst->text_title.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BUTTON:
    {
        if (Button(inst->button_title.c_str()))
            module::core::graphics::ui::c_ui::fire_callback_void(inst->button_callback);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::CHECKBOX:
    {
        std::string id = window_name + ("/") + inst->checkbox_title;
        auto it = checkbox_states.find(id);
        if (it == checkbox_states.end())
            it = checkbox_states.emplace(id, inst->checkbox_value).first;
        if (Checkbox(inst->checkbox_title.c_str(), &it->second))
            module::core::graphics::ui::c_ui::fire_callback_bool(inst->checkbox_callback, it->second);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::INPUT:
    {
        if (!inst->input_title.empty())
            Text((("%s")), inst->input_title.c_str());
        char buf[512];
        strncpy_s(buf, inst->input_text.c_str(), sizeof(buf) - 1);
        std::string label = (("##input") + std::to_string(reinterpret_cast<uintptr_t>(inst)));
        if (InputText(label.c_str(), buf, sizeof(buf), ImGuiInputTextFlags_EnterReturnsTrue))
        {
            inst->input_text = buf;
            module::core::graphics::ui::c_ui::fire_callback_str(inst->input_callback, inst->input_text);
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SLIDER:
    {
        std::string id = window_name + ("/") + inst->slider_title;
        if (inst->slider_int)
        {
            auto it = slider_int_states.find(id);
            if (it == slider_int_states.end())
                it = slider_int_states.emplace(id, static_cast<int>(inst->slider_value)).first;
            if (SliderInt(inst->slider_title.c_str(), &it->second, static_cast<int>(inst->slider_min),
                          static_cast<int>(inst->slider_max)))
                module::core::graphics::ui::c_ui::fire_callback_float(inst->slider_callback,
                                                                      static_cast<float>(it->second));
        }
        else
        {
            auto it = slider_states.find(id);
            if (it == slider_states.end())
                it = slider_states.emplace(id, inst->slider_value).first;
            if (SliderFloat(inst->slider_title.c_str(), &it->second, inst->slider_min, inst->slider_max))
                module::core::graphics::ui::c_ui::fire_callback_float(inst->slider_callback, it->second);
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::LISTBOX:
    {
        std::string id = window_name + ("/") + inst->listbox_title;
        if (!listbox_states.count(id))
            listbox_states[id] = inst->current_item - 1;
        int& sel = listbox_states[id];
        if (BeginListBox(inst->listbox_title.c_str(), ImVec2(200, 100)))
        {
            for (int i = 0; i < (int)inst->items.size(); i++)
            {
                if (Selectable(inst->items[i].c_str(), sel == i))
                {
                    sel = i;
                    module::core::graphics::ui::c_ui::fire_callback_int(inst->listbox_callback, sel + 1);
                }
                if (sel == i)
                    SetItemDefaultFocus();
            }
            EndListBox();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::COMBO:
    {
        std::string id = window_name + ("/") + inst->combo_title;
        if (!combo_states.count(id))
            combo_states[id] = inst->current_item - 1;
        int& sel = combo_states[id];
        std::vector<const char*> items_c;
        for (auto& item : inst->items)
            items_c.push_back(item.c_str());
        if (!items_c.empty())
        {
            if (Combo(inst->combo_title.c_str(), &sel, items_c.data(), (int)items_c.size()))
                module::core::graphics::ui::c_ui::fire_callback_int(inst->combo_callback, sel + 1);
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::COLOR_EDIT3:
    {
        if (ColorEdit3(inst->text_title.c_str(), inst->color))
            module::core::graphics::ui::c_ui::fire_callback_color(inst->color_callback, inst->color[0], inst->color[1],
                                                                  inst->color[2], inst->color[3]);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::COLOR_PICKER3:
    {
        if (ColorPicker3(inst->text_title.c_str(), inst->color))
            module::core::graphics::ui::c_ui::fire_callback_color(inst->color_callback, inst->color[0], inst->color[1],
                                                                  inst->color[2], inst->color[3]);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TREE_NODE_EX:
    {
        if (TreeNodeEx(inst->treename_title.c_str(), inst->table_flags))
        {
            module::core::graphics::ui::c_ui::fire_callback_void(inst->treenode_callback);
            TreePop();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::COLOR_PICKER:
    {
        if (ColorEdit4(inst->text_title.c_str(), inst->color))
            module::core::graphics::ui::c_ui::fire_callback_color(inst->color_callback, inst->color[0], inst->color[1],
                                                                  inst->color[2], inst->color[3]);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PROGRESS_BAR:
    {
        std::string overlay = std::to_string((int)(inst->progress_value * 100)) + ("%");
        ProgressBar(inst->progress_value, ImVec2(-1, 0), overlay.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SEPARATOR:
    {
        Separator();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SAME_LINE:
    {
        SameLine();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SPACING:
    {
        Spacing();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TREE_NODE:
    {
        if (TreeNode(inst->treename_title.c_str()))
        {
            module::core::graphics::ui::c_ui::fire_callback_void(inst->treenode_callback);
            TreePop();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TOOLTIP:
    {
        if (IsItemHovered())
        {
            BeginTooltip();
            Text(("%s"), inst->tooltip_text.c_str());
            EndTooltip();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::COLUMNS:
    {
        Columns(inst->columns_count);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::NEXT_COLUMN:
    {
        NextColumn();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SELECTABLE:
    {
        if (Selectable(inst->selectable_title.c_str(), inst->selectable_selected,
                       (ImGuiSelectableFlags)inst->selectable_flags))
            module::core::graphics::ui::c_ui::fire_callback_void(inst->selectable_callback);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_CURSOR_POS:
    {
        SetCursorPos(ImVec2(inst->window_pos[0], inst->window_pos[1]));
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_SCROLL_X:
    {
        SetScrollX(inst->float_value);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_SCROLL_Y:
    {
        SetScrollY(inst->float_value);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::IMAGE:
    case module::core::graphics::ui::ui_instruction_t::IMAGE_BUTTON:
    {
        // texture_ref is a registry-independent token; the resolver never
        // touches a lua_State. Passing nullptr enforces that contract.
        void* tex = module::core::graphics::ui::resolve_texture_ref
                        ? module::core::graphics::ui::resolve_texture_ref(nullptr, inst->texture_ref)
                        : nullptr;
        if (!tex)
            break;
        const ImVec2 size(inst->image_size[0], inst->image_size[1]);
        const ImVec2 uv0(inst->uv0[0], inst->uv0[1]);
        const ImVec2 uv1(inst->uv1[0], inst->uv1[1]);
        const ImVec4 tint(inst->tint[0], inst->tint[1], inst->tint[2], inst->tint[3]);
        const ImVec4 border(inst->border[0], inst->border[1], inst->border[2], inst->border[3]);
        if (inst->type == module::core::graphics::ui::ui_instruction_t::IMAGE)
        {
            Image(reinterpret_cast<ImTextureID>(tex), size, uv0, uv1, tint, border);
        }
        else if (ImageButton(reinterpret_cast<ImTextureID>(tex), size, uv0, uv1, -1, border, tint))
        {
            module::core::graphics::ui::c_ui::fire_callback_void(inst->button_callback);
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SMALL_BUTTON:
    {
        if (SmallButton(inst->button_title.c_str()))
            module::core::graphics::ui::c_ui::fire_callback_void(inst->button_callback);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::ARROW_BUTTON:
    {
        ArrowButton(inst->menu_title.c_str(), (ImGuiDir)inst->style_index);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::INVISIBLE_BUTTON:
    {
        if (InvisibleButton(inst->child_id.c_str(), ImVec2(inst->image_size[0], inst->image_size[1])))
            module::core::graphics::ui::c_ui::fire_callback_void(inst->button_callback);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_ITEM_TOOLTIP:
    {
        if (IsItemHovered())
        {
            BeginTooltip();
            TextUnformatted(inst->tooltip_text.c_str());
            EndTooltip();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_SET_BG_COLOR:
    {
        TableSetBgColor((ImGuiTableBgTarget)inst->table_flags,
                        GetColorU32(ImVec4(inst->color[0], inst->color[1], inst->color[2], inst->color[3])),
                        inst->columns_count);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_SET_COLUMN_ENABLED:
    {
        TableSetColumnEnabled(inst->columns_count, inst->window_flag);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_HEADER:
    {
        TableHeader(inst->menu_title.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_NEXT_ROW_FLAGS:
    {
        TableNextRow((ImGuiTableRowFlags)inst->table_flags, inst->float_value);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TAB_ITEM_BUTTON:
    {
        if (TabItemButton(inst->menu_title.c_str(), (ImGuiTabItemFlags)inst->table_flags))
            module::core::graphics::ui::c_ui::fire_callback_void(inst->button_callback);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BUTTON_EX:
    {
        if (ButtonEx(inst->button_title.c_str(), ImVec2(inst->image_size[0], inst->image_size[1]),
                     (ImGuiButtonFlags)inst->table_flags))
            module::core::graphics::ui::c_ui::fire_callback_void(inst->button_callback);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::ARROW_BUTTON_EX:
    {
        ArrowButtonEx(inst->menu_title.c_str(), (ImGuiDir)inst->style_index,
                      ImVec2(inst->image_size[0], inst->image_size[1]), (ImGuiButtonFlags)inst->table_flags);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_TOOLTIP_EX:
    {
        BeginTooltipEx((ImGuiTooltipFlags)inst->table_flags, (ImGuiWindowFlags)inst->style_index);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_GROUP:
    {
        BeginGroup();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_GROUP:
    {
        EndGroup();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_LIST_BOX:
    {
        g_listBoxOpenStack.push_back(
            BeginListBox(inst->menu_title.c_str(), ImVec2(inst->child_size[0], inst->child_size[1])));
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_LIST_BOX:
    {
        if (!g_listBoxOpenStack.empty())
        {
            if (g_listBoxOpenStack.back())
                EndListBox();
            g_listBoxOpenStack.pop_back();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_TOOLTIP:
    {
        BeginTooltip();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_TOOLTIP:
    {
        EndTooltip();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_ITEM_ALLOW_OVERLAP:
    {
        SetItemAllowOverlap();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_CURSOR_SCREEN_POS:
    {
        SetCursorScreenPos(ImVec2(inst->window_pos[0], inst->window_pos[1]));
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::OPEN_POPUP_ON_ITEM_CLICK:
    {
        OpenPopupOnItemClick(inst->menu_title.empty() ? nullptr : inst->menu_title.c_str(),
                             (ImGuiPopupFlags)inst->table_flags);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_TAB_ITEM_CLOSED:
    {
        SetTabItemClosed(inst->menu_title.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_DRAG_SOURCE:
    {
        const bool open = BeginDragDropSource(inst->table_flags);
        g_dragSourceStack.push_back(open);
        {
            std::lock_guard<std::mutex> lock(g_popupMutex);
            g_popupOpen[std::string("drag:") + window_name] = open;
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_DRAG_SOURCE:
    {
        if (!g_dragSourceStack.empty())
        {
            if (g_dragSourceStack.back())
                EndDragDropSource();
            g_dragSourceStack.pop_back();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_DRAG_PAYLOAD:
    {
        if (!g_dragSourceStack.empty() && g_dragSourceStack.back())
            SetDragDropPayload(inst->menu_title.c_str(), inst->text_content.data(), inst->text_content.size());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_DRAG_TARGET:
    {
        const bool open = BeginDragDropTarget();
        g_dragTargetStack.push_back(open);
        {
            std::lock_guard<std::mutex> lock(g_popupMutex);
            g_popupOpen[std::string("target:") + window_name] = open;
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_DRAG_TARGET:
    {
        if (!g_dragTargetStack.empty())
        {
            if (g_dragTargetStack.back())
                EndDragDropTarget();
            g_dragTargetStack.pop_back();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::ALIGN_TEXT:
    {
        AlignTextToFramePadding();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SLIDER_ANGLE:
    {
        std::string id = window_name + ("/angle/") + inst->slider_title;
        float& rad = slider_states[id];
        if (SliderAngle(inst->slider_title.c_str(), &rad, inst->slider_min, inst->slider_max))
            module::core::graphics::ui::c_ui::fire_callback_float(inst->slider_callback, rad);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::CALC_TEXT_SIZE:
    {
        const ImVec2 sz = CalcTextSize(inst->text_content.c_str());
        std::lock_guard<std::mutex> lock(g_popupMutex);
        g_textSizes[inst->text_content] = {sz.x, sz.y};
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::DRAW_CIRCLE:
    case module::core::graphics::ui::ui_instruction_t::DRAW_CIRCLE_FILLED:
    {
        ImDrawList* dl = GetWindowDrawList();
        const ImVec2 center(inst->window_pos[0], inst->window_pos[1]);
        const ImU32 col = GetColorU32(ImVec4(inst->color[0], inst->color[1], inst->color[2], inst->color[3]));
        if (inst->type == module::core::graphics::ui::ui_instruction_t::DRAW_CIRCLE)
            dl->AddCircle(center, inst->float_value, col, 0, 1.5f);
        else
            dl->AddCircleFilled(center, inst->float_value, col);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::DRAW_LINE:
    {
        ImDrawList* dl = GetWindowDrawList();
        const ImU32 col = GetColorU32(ImVec4(inst->color[0], inst->color[1], inst->color[2], inst->color[3]));
        dl->AddLine(ImVec2(inst->window_pos[0], inst->window_pos[1]), ImVec2(inst->image_size[0], inst->image_size[1]),
                    col, 1.5f);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::DRAW_RECT:
    case module::core::graphics::ui::ui_instruction_t::DRAW_RECT_FILLED:
    {
        ImDrawList* dl = GetWindowDrawList();
        const ImU32 col = GetColorU32(ImVec4(inst->color[0], inst->color[1], inst->color[2], inst->color[3]));
        const ImVec2 p1(inst->window_pos[0], inst->window_pos[1]);
        const ImVec2 p2(inst->image_size[0], inst->image_size[1]);
        if (inst->type == module::core::graphics::ui::ui_instruction_t::DRAW_RECT)
            dl->AddRect(p1, p2, col, 0.f, 0, 1.5f);
        else
            dl->AddRectFilled(p1, p2, col);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::DRAW_TEXT:
    {
        ImDrawList* dl = GetWindowDrawList();
        const ImU32 col = GetColorU32(ImVec4(inst->color[0], inst->color[1], inst->color[2], inst->color[3]));
        dl->AddText(ImVec2(inst->window_pos[0], inst->window_pos[1]), col, inst->text_content.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::DOCK_SPACE:
    {
        DockSpace(GetID(inst->menu_title.c_str()), ImVec2(inst->window_size[0], inst->window_size[1]),
                  (ImGuiDockNodeFlags)inst->table_flags);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::ACCEPT_DRAG_PAYLOAD:
    {
        const ImGuiPayload* payload = AcceptDragDropPayload(inst->menu_title.c_str(), inst->table_flags);
        if (payload && payload->Data && payload->DataSize > 0)
        {
            std::lock_guard<std::mutex> lock(g_popupMutex);
            g_payloads[inst->menu_title] =
                std::string(static_cast<const char*>(payload->Data), (size_t)payload->DataSize);
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::GET_STYLE_COLOR:
    {
        if (inst->style_index >= 0 && inst->style_index < ImGuiCol_COUNT)
        {
            const ImVec4 col = GetStyleColorVec4((ImGuiCol)inst->style_index);
            std::lock_guard<std::mutex> lock(g_popupMutex);
            g_styleColors[inst->style_index][0] = col.x;
            g_styleColors[inst->style_index][1] = col.y;
            g_styleColors[inst->style_index][2] = col.z;
            g_styleColors[inst->style_index][3] = col.w;
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::INPUT_MULTILINE:
    {
        char buf[512];
        strncpy_s(buf, inst->input_text.c_str(), sizeof(buf) - 1);
        if (InputTextMultiline(inst->input_title.c_str(), buf, sizeof(buf), ImVec2(0, 0)))
        {
            inst->input_text = buf;
            module::core::graphics::ui::c_ui::fire_callback_str(inst->input_callback, inst->input_text);
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::INPUT_WITH_HINT:
    {
        char buf[512] = {};
        if (InputTextWithHint(inst->input_title.c_str(), inst->text_title.c_str(), buf, sizeof(buf)))
            module::core::graphics::ui::c_ui::fire_callback_str(inst->input_callback, buf);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::COLOR_BUTTON:
    {
        if (ColorButton(inst->text_title.c_str(),
                        ImVec4(inst->color[0], inst->color[1], inst->color[2], inst->color[3])))
            module::core::graphics::ui::c_ui::fire_callback_void(inst->button_callback);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SEPARATOR_TEXT:
    {
        // This ImGui version has no SeparatorText: draw the text and a
        // separator instead of silently dropping the instruction.
        TextUnformatted(inst->text_title.c_str());
        Separator();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::INDENT:
    {
        Indent();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::UNINDENT:
    {
        Unindent();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_NEXT_ITEM_OPEN:
    {
        SetNextItemOpen(inst->window_flag);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_SCROLL_HERE_Y:
    {
        SetScrollHereY(inst->float_value);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_ITEM_DEFAULT_FOCUS:
    {
        SetItemDefaultFocus();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::STYLE_COLORS:
    {
        switch (inst->style_index)
        {
        case 0:
            StyleColorsDark();
            break;
        case 1:
            StyleColorsClassic();
            break;
        case 2:
            StyleColorsLight();
            break;
        default:
            break;
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::RADIO:
    {
        if (RadioButton(inst->radio_title.c_str(), inst->radio_selected))
            module::core::graphics::ui::c_ui::fire_callback_void(inst->radio_callback);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PLOT_LINES:
    {
        if (!inst->plot_values.empty())
            PlotLines(inst->plot_title.c_str(), inst->plot_values.data(), (int)inst->plot_values.size(), 0, nullptr,
                      inst->plot_min, inst->plot_max);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PLOT_HISTOGRAM:
    {
        if (!inst->plot_values.empty())
            PlotHistogram(inst->plot_title.c_str(), inst->plot_values.data(), (int)inst->plot_values.size(), 0, nullptr,
                          inst->plot_min, inst->plot_max);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PUSH_FONT:
    {
        ImFont* f = inst->font_ptr ? static_cast<ImFont*>(inst->font_ptr) : nullptr;
        ImFontAtlas* fonts = GetIO().Fonts;
        if (!f && fonts && !inst->font_name.empty())
        {
            for (int i = 0; i < fonts->Fonts.Size; ++i)
            {
                ImFont* candidate = fonts->Fonts[i];
                if (candidate && candidate->ConfigData && candidate->ConfigData->Name[0] &&
                    inst->font_name == candidate->ConfigData->Name)
                {
                    f = candidate;
                    break;
                }
            }
        }
        if (!f && fonts && inst->font_index >= 0 && inst->font_index < fonts->Fonts.Size)
            f = fonts->Fonts[inst->font_index];
        if (f)
            PushFont(f);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::POP_FONT:
    {
        PopFont();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PUSH_STYLE_COLOR:
    {
        PushStyleColor(inst->style_index,
                       ImVec4(inst->style_color[0], inst->style_color[1], inst->style_color[2], inst->style_color[3]));
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::POP_STYLE_COLOR:
    {
        PopStyleColor(inst->pop_count);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_CHILD:
    {
        BeginChild(inst->child_id.c_str(), ImVec2(inst->child_size[0], inst->child_size[1]), inst->child_border,
                   (ImGuiWindowFlags)inst->child_flags);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_CHILD:
    {
        EndChild();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PUSH_ITEM_WIDTH:
    {
        PushItemWidth(inst->item_width);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::POP_ITEM_WIDTH:
    {
        PopItemWidth();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_NEXT_ITEM_WIDTH:
    {
        SetNextItemWidth(inst->item_width);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_MENU_BAR:
    {
        g_menuBarOpen = BeginMenuBar();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_MENU_BAR:
    {
        if (g_menuBarOpen)
            EndMenuBar();
        g_menuBarOpen = false;
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_MENU:
    {
        g_menuOpen.push_back(ImGui::BeginMenu(inst->menu_title.c_str()));
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_MENU:
    {
        // Qualified: user32 also exports EndMenu, which makes an unqualified
        // call ambiguous under `using namespace ImGui`.
        if (!g_menuOpen.empty())
        {
            if (g_menuOpen.back())
                ImGui::EndMenu();
            g_menuOpen.pop_back();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::MENU_ITEM:
    {
        if (MenuItem(inst->menu_title.c_str()))
            module::core::graphics::ui::c_ui::fire_callback_void(inst->button_callback);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_TABLE:
    {
        const bool open = BeginTable(inst->table_id.c_str(), inst->table_columns, (ImGuiTableFlags)inst->table_flags);
        g_tableOpen.push_back(open);
        if (open)
        {
            std::lock_guard<std::mutex> lock(g_tableStateMutex);
            TableState& st = g_tableState[window_name];
            st.columnCount = inst->table_columns;
            st.currentColumn = -1;
            st.rowIndex = -1;
            st.columnNames.clear();
            st.columnFlagsList.clear();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_TABLE:
    {
        if (!g_tableOpen.empty())
        {
            if (g_tableOpen.back())
                EndTable();
            g_tableOpen.pop_back();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_NEXT_ROW:
    {
        TableNextRow();
        std::lock_guard<std::mutex> lock(g_tableStateMutex);
        TableState& st = g_tableState[window_name];
        ++st.rowIndex;
        st.currentColumn = -1;
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_NEXT_COLUMN:
    {
        TableNextColumn();
        std::lock_guard<std::mutex> lock(g_tableStateMutex);
        TableState& st = g_tableState[window_name];
        ++st.currentColumn;
        st.columnFlags = (int)TableGetColumnFlags();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_SET_COLUMN_INDEX:
    {
        TableSetColumnIndex((int)inst->style_index);
        std::lock_guard<std::mutex> lock(g_tableStateMutex);
        TableState& st = g_tableState[window_name];
        st.currentColumn = (int)inst->style_index;
        st.columnFlags = (int)TableGetColumnFlags();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_SETUP_SCROLL_FREEZE:
    {
        TableSetupScrollFreeze(inst->columns_count, inst->table_columns);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PUSH_CLIP_RECT:
    {
        PushClipRect(ImVec2(inst->window_pos[0], inst->window_pos[1]),
                     ImVec2(inst->window_size[0], inst->window_size[1]), inst->window_flag);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::POP_CLIP_RECT:
    {
        PopClipRect();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_SCROLL_HERE_X:
    {
        SetScrollHereX(inst->float_value);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PUSH_ALLOW_KEYBOARD_FOCUS:
    {
        PushAllowKeyboardFocus(inst->window_flag);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::POP_ALLOW_KEYBOARD_FOCUS:
    {
        PopAllowKeyboardFocus();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_SETUP_COLUMN:
    {
        TableSetupColumn(inst->column_name.c_str(), (ImGuiTableColumnFlags)inst->table_flags, inst->float_value);
        std::lock_guard<std::mutex> lock(g_tableStateMutex);
        TableState& st = g_tableState[window_name];
        st.columnNames.push_back(inst->column_name);
        st.columnFlagsList.push_back((int)TableGetColumnFlags((int)st.columnNames.size()));
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_HEADERS_ROW:
    {
        TableHeadersRow();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::OPEN_POPUP:
    {
        OpenPopup(inst->menu_title.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_POPUP:
    {
        const bool open = BeginPopup(inst->menu_title.c_str());
        g_popupOpenStack.push_back(open);
        {
            std::lock_guard<std::mutex> lock(g_popupMutex);
            g_popupOpen[inst->menu_title] = open;
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_POPUP:
    {
        if (!g_popupOpenStack.empty())
        {
            if (g_popupOpenStack.back())
                EndPopup();
            g_popupOpenStack.pop_back();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::CLOSE_CURRENT_POPUP:
    {
        CloseCurrentPopup();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PUSH_TEXT_WRAP:
    {
        PushTextWrapPos(inst->float_value);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::POP_TEXT_WRAP:
    {
        PopTextWrapPos();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::KEYBOARD_FOCUS:
    {
        SetKeyboardFocusHere();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::DRAG_FLOAT:
    {
        std::string id = window_name + ("/drag/") + inst->slider_title;
        float& v = slider_states[id];
        if (DragFloat(inst->slider_title.c_str(), &v, 0.1f, inst->slider_min, inst->slider_max))
            module::core::graphics::ui::c_ui::fire_callback_float(inst->slider_callback, v);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::DRAG_INT:
    {
        std::string id = window_name + ("/dragi/") + inst->slider_title;
        int& v = combo_states[id];
        if (DragInt(inst->slider_title.c_str(), &v, 1, (int)inst->slider_min, (int)inst->slider_max))
            module::core::graphics::ui::c_ui::fire_callback_int(inst->slider_callback, v);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::INPUT_FLOAT:
    {
        std::string id = window_name + ("/inf/") + inst->input_title;
        float& v = slider_states[id];
        if (InputFloat(inst->input_title.c_str(), &v))
            module::core::graphics::ui::c_ui::fire_callback_float(inst->input_callback, v);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::INPUT_INT:
    {
        std::string id = window_name + ("/ini/") + inst->input_title;
        int& v = combo_states[id];
        if (InputInt(inst->input_title.c_str(), &v))
            module::core::graphics::ui::c_ui::fire_callback_int(inst->input_callback, v);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::GET_ID:
    {
        const uint32_t id = GetID(inst->menu_title.c_str());
        std::lock_guard<std::mutex> lock(g_popupMutex);
        g_ids[inst->menu_title] = id;
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TEXT_EX:
    {
        TextUnformatted(inst->text_title.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_POPUP_CONTEXT:
    {
        const char* id = inst->menu_title.empty() ? nullptr : inst->menu_title.c_str();
        bool open = false;
        if (inst->style_index == 1)
            open = BeginPopupContextWindow(id, (ImGuiPopupFlags)inst->table_flags);
        else if (inst->style_index == 2)
            open = BeginPopupContextVoid(id, (ImGuiPopupFlags)inst->table_flags);
        else
            open = BeginPopupContextItem(id, (ImGuiPopupFlags)inst->table_flags);
        g_popupOpenStack.push_back(open);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_COMBO:
    {
        const bool open = BeginCombo(inst->menu_title.c_str(), inst->text_title.c_str());
        g_comboOpenStack.push_back(open);
        {
            std::lock_guard<std::mutex> lock(g_popupMutex);
            g_popupOpen[("combo:") + inst->menu_title] = open;
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_COMBO:
    {
        if (!g_comboOpenStack.empty())
        {
            if (g_comboOpenStack.back())
                EndCombo();
            g_comboOpenStack.pop_back();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PUSH_ITEM_FLAG:
    {
        PushItemFlag((ImGuiItemFlags)inst->style_index, inst->window_flag);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::POP_ITEM_FLAG:
    {
        PopItemFlag();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_MOUSE_CURSOR:
    {
        SetMouseCursor((ImGuiMouseCursor)inst->style_index);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_POPUP_MODAL:
    {
        bool open = inst->window_flag;
        const bool shown = BeginPopupModal(inst->menu_title.c_str(), &open);
        g_popupOpenStack.push_back(shown);
        {
            std::lock_guard<std::mutex> lock(g_popupMutex);
            g_popupOpen[inst->menu_title] = shown;
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_MAIN_MENU_BAR:
    {
        g_mainMenuBarOpen = BeginMainMenuBar();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_MAIN_MENU_BAR:
    {
        if (g_mainMenuBarOpen)
            EndMainMenuBar();
        g_mainMenuBarOpen = false;
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PUSH_STYLE_VAR:
    {
        if (inst->style_var_is_vec)
            PushStyleVar((ImGuiStyleVar)inst->style_var_index, ImVec2(inst->style_var_vec[0], inst->style_var_vec[1]));
        else
            PushStyleVar((ImGuiStyleVar)inst->style_var_index, inst->style_var_value);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::POP_STYLE_VAR:
    {
        PopStyleVar(inst->pop_count);
        break;
    }
    default:
        break;
    }

    // Per-item hover state for ImGui.IsItemHovered: only item-producing
    // instructions get an entry, and entries are ordinal-matched with the
    // Lua build order (one-frame stale by design).
    bool isItem = false;
    switch (inst->type)
    {
    case module::core::graphics::ui::ui_instruction_t::BUTTON:
    case module::core::graphics::ui::ui_instruction_t::CHECKBOX:
    case module::core::graphics::ui::ui_instruction_t::INPUT:
    case module::core::graphics::ui::ui_instruction_t::SLIDER:
    case module::core::graphics::ui::ui_instruction_t::LISTBOX:
    case module::core::graphics::ui::ui_instruction_t::COMBO:
    case module::core::graphics::ui::ui_instruction_t::COLOR_PICKER:
    case module::core::graphics::ui::ui_instruction_t::SELECTABLE:
    case module::core::graphics::ui::ui_instruction_t::RADIO:
    case module::core::graphics::ui::ui_instruction_t::MENU_ITEM:
    case module::core::graphics::ui::ui_instruction_t::TABITEM:
    case module::core::graphics::ui::ui_instruction_t::DRAG_FLOAT:
    case module::core::graphics::ui::ui_instruction_t::DRAG_INT:
    case module::core::graphics::ui::ui_instruction_t::INPUT_FLOAT:
    case module::core::graphics::ui::ui_instruction_t::INPUT_INT:
    case module::core::graphics::ui::ui_instruction_t::IMAGE_BUTTON:
    case module::core::graphics::ui::ui_instruction_t::TAB_ITEM_BUTTON:
    case module::core::graphics::ui::ui_instruction_t::SMALL_BUTTON:
    case module::core::graphics::ui::ui_instruction_t::ARROW_BUTTON:
    case module::core::graphics::ui::ui_instruction_t::INVISIBLE_BUTTON:
        isItem = true;
        break;
    default:
        break;
    }
    if (isItem)
    {
        ItemState st;
        const ImVec2 mn = GetItemRectMin();
        const ImVec2 mx = GetItemRectMax();
        st.minX = mn.x;
        st.minY = mn.y;
        st.maxX = mx.x;
        st.maxY = mx.y;
        st.hover = IsItemHovered() ? 1 : 0;
        st.active = IsItemActive() ? 1 : 0;
        st.clicked = IsItemClicked() ? 1 : 0;
        st.edited = IsItemEdited() ? 1 : 0;
        st.focused = IsItemFocused() ? 1 : 0;
        st.visible = IsItemVisible() ? 1 : 0;
        st.activated = IsItemActivated() ? 1 : 0;
        st.deactivated = IsItemDeactivated() ? 1 : 0;
        st.deactivatedAfterEdit = IsItemDeactivatedAfterEdit() ? 1 : 0;
        st.toggledOpen = IsItemToggledOpen() ? 1 : 0;
        std::lock_guard<std::mutex> lock(g_itemMutex);
        g_items[window_name].push_back(st);
    }
}

bool module::core::graphics::ui::c_ui::has_lua_ui_windows()
{
    std::lock_guard<std::mutex> lock(module::core::graphics::ui::ui_queue_mutex);
    return !module::core::graphics::ui::ui_queue.empty();
}

void module::core::graphics::ui::c_ui::draw_lua_ui()
{
    using namespace ImGui;
    std::lock_guard<std::mutex> queueLock(module::core::graphics::ui::ui_queue_mutex);
    if (module::core::graphics::ui::ui_queue.empty())
        return;
    std::unordered_map<std::string, std::vector<module::core::graphics::ui::ui_instruction_t*>> window_map;
    for (auto& inst : ui_queue)
        window_map[inst.ui_title].push_back(&inst);
    for (auto& [window_name, instructions] : window_map)
    {
        g_menuOpen.clear();
        g_tableOpen.clear();
        g_popupOpenStack.clear();
        g_listBoxOpenStack.clear();
        g_comboOpenStack.clear();
        g_dragSourceStack.clear();
        g_dragTargetStack.clear();
        g_menuBarOpen = false;
        g_mainMenuBarOpen = false;
        {
            std::lock_guard<std::mutex> itemLock(g_itemMutex);
            g_items[window_name].clear();
            WindowState ws;
            ws.focused = IsWindowFocused();
            ws.hovered = IsWindowHovered();
            ws.appearing = IsWindowAppearing();
            ws.collapsed = IsWindowCollapsed();
            g_windowState[window_name] = ws;
        }
        g_fontSize.store(GetFontSize(), std::memory_order_relaxed);
        g_textLineHeight.store(GetTextLineHeight(), std::memory_order_relaxed);
        {
            const ImVec2 wp = GetWindowPos();
            const ImVec2 ws = GetWindowSize();
            g_winPosX.store(wp.x, std::memory_order_relaxed);
            g_winPosY.store(wp.y, std::memory_order_relaxed);
            g_winW.store(ws.x, std::memory_order_relaxed);
            g_winH.store(ws.y, std::memory_order_relaxed);
        }
        // Window-level settings must be applied before Begin.
        for (auto* pre : instructions)
        {
            if (pre->type == module::core::graphics::ui::ui_instruction_t::SET_WINDOW_SIZE)
                SetNextWindowSize(ImVec2(pre->window_size[0], pre->window_size[1]), (ImGuiCond)pre->window_cond);
            else if (pre->type == module::core::graphics::ui::ui_instruction_t::SET_WINDOW_POS)
                SetNextWindowPos(ImVec2(pre->window_pos[0], pre->window_pos[1]), (ImGuiCond)pre->window_cond,
                                 ImVec2(pre->window_pivot[0], pre->window_pivot[1]));
            else if (pre->type == module::core::graphics::ui::ui_instruction_t::SET_WINDOW_COLLAPSED)
                SetNextWindowCollapsed(pre->window_flag);
            else if (pre->type == module::core::graphics::ui::ui_instruction_t::SET_WINDOW_FOCUS)
                SetNextWindowFocus();
            else if (pre->type == module::core::graphics::ui::ui_instruction_t::SET_WINDOW_BG_ALPHA)
                SetNextWindowBgAlpha(pre->float_value);
            else if (pre->type == module::core::graphics::ui::ui_instruction_t::SET_WINDOW_CONTENT_SIZE)
                SetNextWindowContentSize(ImVec2(pre->window_size[0], pre->window_size[1]));
            else if (pre->type == module::core::graphics::ui::ui_instruction_t::SET_NEXT_WINDOW_SCROLL)
                SetNextWindowScroll(ImVec2(pre->window_pos[0], pre->window_pos[1]));
            else if (pre->type == module::core::graphics::ui::ui_instruction_t::SET_WINDOW_SIZE_CONSTRAINTS)
                SetNextWindowSizeConstraints(ImVec2(pre->window_pos[0], pre->window_pos[1]),
                                             ImVec2(pre->window_size[0], pre->window_size[1]), nullptr, nullptr);
        }
        if (!Begin(window_name.c_str()))
        {
            End();
            continue;
        }
        snapshot_lua_window_state();
        // Sequential replay: tab bars open in place, and only the selected
        // tab's content renders. A closed popup's contents are skipped until
        // their matching EndPopup.
        using Type = module::core::graphics::ui::ui_instruction_t::Type;
        int popupSkip = 0;
        int collapseSkip = 0;
        bool tabBarOpen = false;
        bool tabOpen = false;
        bool tabSelected = false;
        for (auto* inst : instructions)
        {
            if (inst->type == Type::TABBAR)
            {
                if (tabOpen)
                {
                    EndTabItem();
                    tabOpen = false;
                }
                if (tabBarOpen)
                    EndTabBar();
                tabBarOpen = BeginTabBar(inst->tabbar_title.c_str());
                tabSelected = false;
                continue;
            }
            if (inst->type == Type::TABITEM)
            {
                if (!tabBarOpen)
                    continue;
                if (tabOpen)
                {
                    EndTabItem();
                    tabOpen = false;
                }
                tabOpen = BeginTabItem(inst->tabitem_title.c_str()) != 0;
                tabSelected = tabOpen;
                continue;
            }
            if (tabBarOpen && !tabSelected)
                continue; // content of a tab that is not selected

            const bool isPopupBegin = inst->type == Type::BEGIN_POPUP || inst->type == Type::BEGIN_POPUP_MODAL ||
                                      inst->type == Type::BEGIN_POPUP_CONTEXT;
            const bool isBlockBegin = isPopupBegin || inst->type == Type::BEGIN_COMBO;
            const bool isBlockEnd = inst->type == Type::END_POPUP || inst->type == Type::END_COMBO;
            if (popupSkip > 0)
            {
                if (isBlockBegin)
                    ++popupSkip;
                else if (isBlockEnd)
                {
                    --popupSkip;
                    if (popupSkip == 0)
                        render_instruction(inst, window_name);
                }
                continue;
            }
            if (inst->type == Type::TREE_NODE_BEGIN)
            {
                if (collapseSkip > 0)
                {
                    ++collapseSkip;
                }
                else if (!TreeNode(inst->treename_title.c_str()))
                {
                    collapseSkip = 1;
                }
                continue;
            }
            if (inst->type == Type::TREE_NODE_END)
            {
                if (collapseSkip > 1)
                    --collapseSkip;
                else if (collapseSkip == 1)
                    collapseSkip = 0;
                else
                    TreePop();
                continue;
            }
            if (collapseSkip > 0)
                continue;
            render_instruction(inst, window_name);
            if (isPopupBegin && !g_popupOpenStack.empty() && !g_popupOpenStack.back())
                popupSkip = 1;
            else if (inst->type == Type::BEGIN_COMBO && !g_comboOpenStack.empty() && !g_comboOpenStack.back())
                popupSkip = 1;
        }
        if (tabOpen)
            EndTabItem();
        if (tabBarOpen)
            EndTabBar();
        g_scrollX.store(GetScrollX(), std::memory_order_relaxed);
        g_scrollY.store(GetScrollY(), std::memory_order_relaxed);
        {
            const ImVec2 cm = GetContentRegionMax();
            const ImVec2 cs = GetCursorStartPos();
            g_contentMaxX.store(cm.x, std::memory_order_relaxed);
            g_contentMaxY.store(cm.y, std::memory_order_relaxed);
            g_cursorStartX.store(cs.x, std::memory_order_relaxed);
            g_cursorStartY.store(cs.y, std::memory_order_relaxed);
            g_scrollMaxX.store(GetScrollMaxX(), std::memory_order_relaxed);
            g_scrollMaxY.store(GetScrollMaxY(), std::memory_order_relaxed);
        }
        End();
    }

    g_frameH.store(GetFrameHeight(), std::memory_order_relaxed);
    g_frameHS.store(GetFrameHeightWithSpacing(), std::memory_order_relaxed);
    g_textLineSpacing.store(GetTextLineHeightWithSpacing(), std::memory_order_relaxed);
    g_anyItem[0].store(IsAnyItemHovered() ? 1 : 0, std::memory_order_relaxed);
    g_anyItem[1].store(IsAnyItemActive() ? 1 : 0, std::memory_order_relaxed);
    g_anyItem[2].store(IsAnyItemFocused() ? 1 : 0, std::memory_order_relaxed);
    g_mouseCursor.store((int)GetMouseCursor(), std::memory_order_relaxed);
}

namespace ImGui::notify_host
{
float g_scale = 1.0f;
// Legacy main-panel rect fields, kept so existing wiring stays valid; toast
// placement uses the viewport rect only (see imgui_notify.h).
float g_win_x = 0.0f, g_win_y = 0.0f, g_win_w = 0.0f, g_win_h = 0.0f;
DrawIconFn g_draw_icon = nullptr;
int g_icon_info = 0, g_icon_success = 0, g_icon_warn = 0, g_icon_error = 0;
} // namespace ImGui::notify_host

namespace
{
using namespace module::core::graphics::ui;
// BlazeUI palette — runtime theme globals updated by apply_theme_palette().
ImU32 kBgBlack = IM_COL32(14, 15, 19, 255);
ImU32 kBgSurface = IM_COL32(14, 15, 19, 255);
ImU32 kBgActive = IM_COL32(58, 59, 64, 255);
ImU32 kBgHover = IM_COL32(45, 46, 52, 255);
ImU32 kBgPrimary = IM_COL32(255, 255, 255, 255);
ImU32 kBgPrimaryHover = IM_COL32(228, 230, 239, 255);
ImU32 kBorder = IM_COL32(43, 44, 48, 255);
ImU32 kBorderStrong = IM_COL32(50, 51, 56, 255);
ImU32 kTextPrimary = IM_COL32(255, 255, 255, 255);
ImU32 kTextSecondary = IM_COL32(210, 211, 220, 255);
ImU32 kTextMuted = IM_COL32(142, 144, 156, 255);
ImU32 kBlue = IM_COL32(255, 255, 255, 255);
ImU32 kGreen = IM_COL32(74, 222, 128, 255);
ImU32 kRed = IM_COL32(240, 106, 120, 255);
ImU32 kAccent = IM_COL32(255, 255, 255, 255);
ImU32 kAccentHover = IM_COL32(228, 230, 239, 255);
ImU32 kAccentPressed = IM_COL32(224, 224, 224, 255);
ImU32 kAccentSoft = IM_COL32(58, 59, 64, 255);
ImU32 kAccentDim = IM_COL32(140, 141, 150, 255);
ImU32 kAccentSubtle = IM_COL32(58, 59, 64, 255);
ImU32 kAccentBorder = IM_COL32(255, 255, 255, 255);
ImU32 kOnAccent = IM_COL32(17, 18, 24, 255);
ImU32 kTitlebar = IM_COL32(14, 15, 19, 255);
ImU32 kExecTop = IM_COL32(255, 255, 255, 255);
ImU32 kExecBottom = IM_COL32(255, 255, 255, 255);
ImU32 kExecHoverTop = IM_COL32(228, 230, 239, 255);
ImU32 kExecHoverBottom = IM_COL32(228, 230, 239, 255);
ImU32 kExecActiveTop = IM_COL32(224, 224, 224, 255);
ImU32 kExecActiveBottom = IM_COL32(224, 224, 224, 255);

// Shell / card surfaces.
ImU32 kShellTop = IM_COL32(14, 15, 19, 255);
ImU32 kShellBottom = IM_COL32(14, 15, 19, 255);
ImU32 kPaneBg = IM_COL32(14, 15, 19, 255);
ImU32 kSidebarBg = IM_COL32(21, 22, 28, 255);
ImU32 kCardBg = IM_COL32(11, 12, 15, 255);
ImU32 kEditorBg = IM_COL32(9, 10, 13, 255);
ImU32 kInputBg = IM_COL32(34, 36, 44, 255);
ImU32 kRaisedBg = IM_COL32(44, 46, 56, 255);
ImU32 kToggleOff = IM_COL32(35, 36, 42, 255);
ImU32 kToggleKnobOff = IM_COL32(93, 95, 107, 255);
ImU32 kToggleKnobOn = IM_COL32(255, 255, 255, 255);
// Frosted glass surface colors (with alpha from tokens.json -> glass).
ImU32 kGlassShell = IM_COL32(11, 12, 15, 158);
ImU32 kGlassMain = IM_COL32(14, 15, 19, 194);
ImU32 kGlassSidebar = IM_COL32(21, 22, 28, 214);
ImU32 kGlassDrawer = IM_COL32(18, 19, 24, 199);
ImU32 kGlassCard = IM_COL32(11, 12, 15, 209);
ImU32 kGlassEditor = IM_COL32(9, 10, 13, 219);
ImU32 kGlassControl = IM_COL32(34, 36, 44, 224);
ImU32 kGlassPopup = IM_COL32(25, 26, 34, 224);
// BlazeUI extras (tokens.json colors + derived surfaces).
ImU32 kRowLine = IM_COL32(32, 33, 41, 255);
ImU32 kPanelHeadBg = IM_COL32(34, 35, 43, 184);
ImU32 kAccentLight = IM_COL32(255, 255, 255, 255);
ImU32 kSliderTrack = IM_COL32(43, 44, 56, 255);
ImU32 kToggleTrackOn = IM_COL32(45, 41, 82, 255);
ImU32 kSecHead = IM_COL32(168, 171, 185, 255);
ImU32 kTextDim = IM_COL32(90, 93, 107, 255);
constexpr ImU32 kBlazeDanger = IM_COL32(0xF0, 0x6A, 0x78, 0xFF);
constexpr ImU32 kBlazeDangerBg = IM_COL32(0x35, 0x23, 0x2C, 0xFF);
constexpr ImU32 kBlazeDangerBgHover = IM_COL32(0x43, 0x2A, 0x35, 0xFF);
constexpr ImU32 kBlazeSuccess = IM_COL32(0x4A, 0xDE, 0x80, 0xFF);
constexpr ImU32 kBlazeWarn = IM_COL32(0xF5, 0xB9, 0x4C, 0xFF);
constexpr ImU32 kBlazeTeal = IM_COL32(0x4F, 0xD1, 0xC5, 0xFF);
constexpr ImU32 kBlazeWarnBg = IM_COL32(0x35, 0x2D, 0x1F, 0xFF);
constexpr ImU32 kBlazeErrorBg = IM_COL32(0x38, 0x22, 0x2B, 0xFF);
constexpr ImU32 kBlazeOkBg = IM_COL32(0x1E, 0x33, 0x2B, 0xFF);
constexpr ImU32 kBlazeKeyBg = IM_COL32(0x38, 0x2C, 0x22, 0xFF);

inline ImU32 mix_color(ImU32 a, ImU32 b, float t)
{
    t = ImClamp(t, 0.0f, 1.0f);
    const int ar = (a >> IM_COL32_R_SHIFT) & 0xFF, ag = (a >> IM_COL32_G_SHIFT) & 0xFF,
              ab = (a >> IM_COL32_B_SHIFT) & 0xFF, aa = (a >> IM_COL32_A_SHIFT) & 0xFF;
    const int br = (b >> IM_COL32_R_SHIFT) & 0xFF, bg = (b >> IM_COL32_G_SHIFT) & 0xFF,
              bb = (b >> IM_COL32_B_SHIFT) & 0xFF, ba = (b >> IM_COL32_A_SHIFT) & 0xFF;
    return IM_COL32(static_cast<int>(ar + (br - ar) * t + 0.5f), static_cast<int>(ag + (bg - ag) * t + 0.5f),
                    static_cast<int>(ab + (bb - ab) * t + 0.5f), static_cast<int>(aa + (ba - aa) * t + 0.5f));
}

inline ImU32 with_alpha(ImU32 c, float a)
{
    const int alpha = static_cast<int>(((c >> IM_COL32_A_SHIFT) & 0xFF) * ImClamp(a, 0.0f, 1.0f) + 0.5f);
    return (c & ~IM_COL32_A_MASK) | (static_cast<ImU32>(alpha) << IM_COL32_A_SHIFT);
}

void apply_theme_palette()
{
    const auto& d = blaze::g;
    kBgBlack = d.card_dark;
    kBgSurface = d.main;
    kBgActive = d.bg_row_active;
    kBgHover = d.bg_row_hover;
    kBgPrimary = d.accent;
    kBgPrimaryHover = d.accent_hover;
    kBorder = d.border_subtle;
    kBorderStrong = d.border_control;
    kTextPrimary = d.text;
    kTextSecondary = d.secondary;
    kTextMuted = d.muted;
    kBlue = d.accent_light;
    kAccent = d.accent;
    kAccentHover = d.accent_hover;
    kAccentPressed = d.accent_pressed;
    kAccentSoft = d.accent_soft;
    kAccentDim = mix_color(d.accent, d.side, 0.45f);
    kAccentSubtle = d.accent_soft;
    kAccentBorder = d.accent;
    kOnAccent = d.on_accent;
    kTitlebar = d.main;
    kExecTop = d.accent;
    kExecBottom = d.accent;
    kExecHoverTop = d.accent_hover;
    kExecHoverBottom = d.accent_hover;
    kExecActiveTop = d.accent_pressed;
    kExecActiveBottom = d.accent_pressed;
    kShellTop = d.main;
    kShellBottom = d.main;
    kPaneBg = d.main;
    kSidebarBg = d.side;
    kCardBg = d.card_dark;
    kEditorBg = d.editor_dark;
    kInputBg = d.bg_control;
    kRaisedBg = d.bg_control_hover;
    kToggleOff = d.toggle_track_off;
    kToggleKnobOff = d.toggle_knob_off;
    kToggleKnobOn = d.accent;
    kGlassShell = d.shell_glass;
    kGlassMain = d.main_glass;
    kGlassSidebar = d.sidebar_glass;
    kGlassDrawer = d.drawer_glass;
    kGlassCard = d.card_glass;
    kGlassEditor = d.editor_glass;
    kGlassControl = d.control_glass;
    kGlassPopup = d.popup_glass;
    kRowLine = d.row_line;
    kPanelHeadBg = with_alpha(d.bg_control, 0.72f);
    kAccentLight = d.accent_light;
    kSliderTrack = d.slider_track;
    kToggleTrackOn = d.accent_track;
    kSecHead = mix_color(d.secondary, d.muted, 0.55f);
    kTextDim = mix_color(d.muted, d.main, 0.42f);
}

// Id-keyed eased scalar backing every hover / toggle animation so the UI
// glides between states instead of snapping.
float smooth_value(const char* id, float target, float speed)
{
    static std::unordered_map<std::string, float> values;
    const std::string key(id);
    auto it = values.find(key);
    float current = it == values.end() ? target : it->second;
    current += (target - current) * ImMin(1.0f, ImGui::GetIO().DeltaTime * speed);
    values[key] = current;
    return current;
}

// Same easing keyed by an ImGuiID, so widgets inside PushID scopes animate independently.
float smooth_value_key(ImGuiID id, float target, float speed)
{
    static std::unordered_map<ImGuiID, float> values;
    auto it = values.find(id);
    float current = it == values.end() ? target : it->second;
    current += (target - current) * ImMin(1.0f, ImGui::GetIO().DeltaTime * speed);
    values[id] = current;
    return current;
}

// Rounded vertical gradient: ImGui 1.88's AddRectFilledMultiColor cannot round
// corners, so caps are drawn rounded and the body is filled with thin strips.
void gradient_round_rect(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 top, ImU32 bottom, float rounding)
{
    const float h = b.y - a.y;
    const float r = ImMin(rounding, h * 0.5f);
    if (r <= 0.5f)
    {
        dl->AddRectFilledMultiColor(a, b, top, top, bottom, bottom);
        return;
    }
    dl->AddRectFilled(a, ImVec2(b.x, a.y + r), top, r, ImDrawFlags_RoundCornersTop);
    dl->AddRectFilled(ImVec2(a.x, b.y - r), b, bottom, r, ImDrawFlags_RoundCornersBottom);
    constexpr int strips = 40;
    const float y0 = a.y + r;
    const float y1 = b.y - r;
    const float step = (y1 - y0) / static_cast<float>(strips);
    for (int i = 0; i < strips; ++i)
    {
        const float t = (static_cast<float>(i) + 0.5f) / static_cast<float>(strips);
        dl->AddRectFilled(ImVec2(a.x, y0 + step * static_cast<float>(i)),
                          ImVec2(b.x, y0 + step * static_cast<float>(i + 1) + 0.5f), mix_color(top, bottom, t));
    }
}

struct pending_file_open_t
{
    std::string name;
    std::string content;
};

std::mutex& file_open_mutex()
{
    static std::mutex m;
    return m;
}

std::deque<pending_file_open_t>& file_open_queue()
{
    static std::deque<pending_file_open_t> q;
    return q;
}

void launch_open_file_dialog()
{
    std::thread(
        []()
        {
            wchar_t path[MAX_PATH] = {};
            OPENFILENAMEW ofn{};
            ofn.lStructSize = sizeof(ofn);
            ofn.lpstrFilter = L"Lua Scripts (*.lua;*.luau;*.txt)\0*.lua;*.luau;*.txt\0All Files (*.*)\0*.*\0";
            ofn.lpstrFile = path;
            ofn.nMaxFile = MAX_PATH;
            ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
            if (!GetOpenFileNameW(&ofn))
                return;

            std::ifstream in(path, std::ios::binary);
            if (!in)
                return;
            std::ostringstream ss;
            ss << in.rdbuf();
            std::filesystem::path p(path);
            std::lock_guard<std::mutex> lk(file_open_mutex());
            file_open_queue().push_back({p.filename().string(), ss.str()});
        })
        .detach();
}

enum class SaveFileKind
{
    Lua = 0,
    Log = 1,
    Html = 2,
};

void launch_save_file_dialog(std::string default_name, std::string content, SaveFileKind kind = SaveFileKind::Lua)
{
    std::thread(
        [name = std::move(default_name), data = std::move(content), kind]()
        {
            wchar_t path[MAX_PATH] = {};
            std::wstring wname(name.begin(), name.end());
            wcsncpy_s(path, wname.c_str(), _TRUNCATE);

            OPENFILENAMEW ofn{};
            ofn.lStructSize = sizeof(ofn);
            ofn.lpstrFilter = kind == SaveFileKind::Log    ? L"Log Files (*.log)\0*.log\0All Files (*.*)\0*.*\0"
                              : kind == SaveFileKind::Html ? L"HTML Files (*.html)\0*.html\0All Files (*.*)\0*.*\0"
                                                           : L"Lua Scripts (*.lua)\0*.lua\0All Files (*.*)\0*.*\0";
            ofn.lpstrDefExt = kind == SaveFileKind::Log ? L"log" : (kind == SaveFileKind::Html ? L"html" : L"lua");
            ofn.lpstrFile = path;
            ofn.nMaxFile = MAX_PATH;
            ofn.Flags = OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR;
            if (!GetSaveFileNameW(&ofn))
                return;

            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            if (out)
                out.write(data.data(), static_cast<std::streamsize>(data.size()));
        })
        .detach();
}

bool contains_icase(const std::string& haystack, const char* needle)
{
    if (!needle || needle[0] == '\0')
        return true;
    const size_t nlen = std::strlen(needle);
    if (nlen > haystack.size())
        return false;
    for (size_t i = 0; i + nlen <= haystack.size(); ++i)
    {
        bool match = true;
        for (size_t j = 0; j < nlen; ++j)
        {
            if (std::tolower(static_cast<unsigned char>(haystack[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j])))
            {
                match = false;
                break;
            }
        }
        if (match)
            return true;
    }
    return false;
}

void draw_lua_logo(ImDrawList* dl, ImVec2 center, float radius, ImU32 color)
{
    dl->AddCircleFilled(ImVec2(center.x - radius * 0.08f, center.y + radius * 0.08f), radius * 0.78f, color, 20);
    dl->AddCircleFilled(ImVec2(center.x + radius * 0.25f, center.y - radius * 0.24f), radius * 0.23f, kBgBlack, 12);
    dl->AddCircleFilled(ImVec2(center.x + radius * 0.76f, center.y - radius * 0.74f), radius * 0.21f, color, 12);
}

void draw_solar_icon(ImDrawList* dl, int icon, ImVec2 center, float size, ImU32 col)
{
    using namespace module::core::graphics::ui;
    void* atlas = c_ui::icon_atlas;
    if (!atlas || icon < 0 || icon >= ICON_COUNT)
        return;

    const int c = icon % 8;
    const int r = icon / 8;
    const float u0 = static_cast<float>(c * icon_atlas_cell) / static_cast<float>(icon_atlas_width);
    const float v0 = static_cast<float>(r * icon_atlas_cell) / static_cast<float>(icon_atlas_height);
    const float u1 = static_cast<float>((c + 1) * icon_atlas_cell) / static_cast<float>(icon_atlas_width);
    const float v1 = static_cast<float>((r + 1) * icon_atlas_cell) / static_cast<float>(icon_atlas_height);
    const float h = size * 0.5f;
    dl->AddImage(reinterpret_cast<ImTextureID>(atlas), ImVec2(center.x - h, center.y - h),
                 ImVec2(center.x + h, center.y + h), ImVec2(u0, v0), ImVec2(u1, v1), col);
}

void draw_atlas_icon(int icon, ImVec2 center, float size, ImU32 tint)
{
    draw_solar_icon(ImGui::GetWindowDrawList(), icon, center, size, tint);
}

bool atlas_square_btn(const char* id, int icon, float size, bool active, const char* tooltip)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(size, size));
    const bool hovered = ImGui::IsItemHovered();

    if (active)
        dl->AddRectFilled(p, ImVec2(p.x + size, p.y + size), kBgActive, 8.0f);
    else if (hovered)
        dl->AddRectFilled(p, ImVec2(p.x + size, p.y + size), kBgHover, 8.0f);

    if (active)
        dl->AddRect(p, ImVec2(p.x + size, p.y + size), kBorderStrong, 8.0f);

    const ImU32 tint = (active || hovered) ? IM_COL32(250, 252, 255, 255) : IM_COL32(185, 192, 204, 255);
    draw_atlas_icon(icon, ImVec2(p.x + size * 0.5f, p.y + size * 0.5f), size * 0.70f, tint);

    if (hovered && tooltip && tooltip[0] != '\0')
        ImGui::SetTooltip("%s", tooltip);
    return clicked;
}

enum class vec_icon
{
    terminal,
    pulse,
    settings,
    minimize,
    close,
    play,
    trash,
    clipboard,
    folder,
    save,
    plug,
    search,
    browse,
    refresh,
    copy,
    explorer
};

void draw_vec_icon(ImDrawList* dl, vec_icon icon, ImVec2 c, float s, ImU32 col)
{
    using namespace module::core::graphics::ui;
    int id = ICON_CLOSE;
    switch (icon)
    {
    case vec_icon::terminal:
        id = ICON_TERMINAL;
        break;
    case vec_icon::pulse:
        id = ICON_PULSE;
        break;
    case vec_icon::settings:
        id = ICON_SETTINGS;
        break;
    case vec_icon::minimize:
        id = ICON_MINIMIZE;
        break;
    case vec_icon::close:
        id = ICON_CLOSE;
        break;
    case vec_icon::play:
        id = ICON_PLAY;
        break;
    case vec_icon::trash:
        id = ICON_DELETE;
        break;
    case vec_icon::clipboard:
        id = ICON_CLIPBOARD;
        break;
    case vec_icon::folder:
        id = ICON_FOLDER;
        break;
    case vec_icon::save:
        id = ICON_SAVE;
        break;
    case vec_icon::plug:
        id = ICON_PLUG;
        break;
    case vec_icon::search:
        id = ICON_SEARCH;
        break;
    case vec_icon::browse:
        id = ICON_GLOBE;
        break;
    case vec_icon::refresh:
        id = ICON_REFRESH;
        break;
    case vec_icon::copy:
        id = ICON_COPY;
        break;
    case vec_icon::explorer:
        id = ICON_TREE;
        break;
    }
    draw_solar_icon(dl, id, c, s, col);
}

bool icon_square_btn(const char* id, vec_icon icon, float size, bool active, const char* tooltip, bool outlined = true,
                     ImU32 forced_tint = 0)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(size, size));
    const bool hovered = ImGui::IsItemHovered();

    if (active)
        dl->AddRectFilled(p, ImVec2(p.x + size, p.y + size), kBgActive, 8.0f);
    else if (hovered)
        dl->AddRectFilled(p, ImVec2(p.x + size, p.y + size), kBgHover, 8.0f);
    else if (outlined)
        dl->AddRectFilled(p, ImVec2(p.x + size, p.y + size), kBgSurface, 8.0f);

    if (active || outlined)
        dl->AddRect(p, ImVec2(p.x + size, p.y + size), (active || hovered) ? kBorderStrong : kBorder, 8.0f);

    ImU32 tint = forced_tint ? forced_tint : ((active || hovered) ? kTextPrimary : kTextSecondary);
    draw_vec_icon(dl, icon, ImVec2(p.x + size * 0.5f, p.y + size * 0.5f), size * 0.52f, tint);

    if (hovered && tooltip && tooltip[0] != '\0')
        ImGui::SetTooltip("%s", tooltip);
    return clicked;
}

bool execute_primary_btn(const char* id, float height, float scale)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const char* label = "Execute";
    const ImVec2 text_sz = ImGui::CalcTextSize(label);
    const float icon_sz = 12.0f * scale;
    const float pad_x = 11.0f * scale;
    const float gap = 6.0f * scale;
    const float width = pad_x + icon_sz + gap + text_sz.x + pad_x;

    ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(width, height));
    const bool hovered = ImGui::IsItemHovered();

    gradient_round_rect(dl, p, ImVec2(p.x + width, p.y + height), hovered ? kExecHoverTop : kExecTop,
                        hovered ? kExecHoverBottom : kExecBottom, 8.0f);
    dl->AddRect(p, ImVec2(p.x + width, p.y + height), kAccentBorder, 8.0f);

    draw_vec_icon(dl, vec_icon::play, ImVec2(p.x + pad_x + icon_sz * 0.5f, p.y + height * 0.5f), icon_sz, kOnAccent);
    dl->AddText(ImVec2(p.x + pad_x + icon_sz + gap, p.y + (height - text_sz.y) * 0.5f), kOnAccent, label);
    return clicked;
}

struct explorer_entry_t
{
    std::string name;
    std::string source;
    std::filesystem::path disk_path;
    bool from_scripts = false;
};

std::vector<explorer_entry_t> collect_explorer_scripts()
{
    std::vector<explorer_entry_t> out;
    auto scan_folder = [&](const std::filesystem::path& folder, bool from_scripts)
    {
        if (folder.empty())
            return;
        std::error_code ec;
        if (!std::filesystem::exists(folder, ec) || ec)
            return;
        std::vector<explorer_entry_t> local;
        for (const auto& entry : std::filesystem::directory_iterator(folder, ec))
        {
            if (ec)
                break;
            std::error_code entry_ec;
            if (!entry.is_regular_file(entry_ec) || entry_ec)
                continue;
            std::string ext = entry.path().extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (ext != ".lua" && ext != ".luau" && !(from_scripts && ext == ".txt"))
                continue;
            local.push_back({entry.path().filename().string(), {}, entry.path(), from_scripts});
        }
        std::sort(local.begin(), local.end(),
                  [](const explorer_entry_t& a, const explorer_entry_t& b) { return a.name < b.name; });
        out.insert(out.end(), local.begin(), local.end());
    };
    scan_folder(Shared::workspace_folder, false);
    scan_folder(Shared::scripts_folder, true);
    return out;
}

// ── Script browser (ScriptBlox) ─────────────────────────────────────────────
// Provider queries run on detached worker threads; results are published into
// a mutex-guarded snapshot that the render thread copies once per frame.
struct browser_script_t
{
    std::string title;
    std::string game;
    std::string author;
    std::string slug;
    std::string source;
    std::string image_url;
    int views = 0;
    int likes = 0;
    int executes = 0;
    std::string description;
    std::string created_at;
    std::string provider;
    std::string source_url;
    bool verified = false;
    bool key = false;
    bool keyless = false;
    bool patched = false;
};

struct browser_state_t
{
    std::mutex mutex;
    std::vector<browser_script_t> items;
    bool loading = false;
    std::string error;
    unsigned long long generation = 0;
    std::string query;
    int next_page = 1;
    int total_pages = 1;
    std::unordered_map<std::string, bool> seen;
};

browser_state_t& browser_state()
{
    static browser_state_t state;
    return state;
}

std::string browser_url_encode(const std::string& value)
{
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (const unsigned char c : value)
    {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~')
            out.push_back(static_cast<char>(c));
        else
        {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out;
}

bool browser_http_get(const std::string& url, std::string& body, std::string& error)
{
    const cpr::Response response = cpr::Get(
        cpr::Url{url},
        cpr::Header{{"User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) "
                                   "Chrome/131.0.0.0 Safari/537.36"},
                    {"Accept", "application/json,text/html;q=0.9,*/*;q=0.8"},
                    {"Accept-Language", "en-US,en;q=0.9"}},
        cpr::Timeout{20000});
    if (response.status_code != 200)
    {
        error = "HTTP " + std::to_string(response.status_code);
        return false;
    }
    body = response.text;
    return true;
}

struct browser_thumb_t
{
    void* srv = nullptr;
    int width = 0;
    int height = 0;
    int state = 0; // 1 = loading, 2 = ready, 3 = failed
};

std::mutex& browser_thumb_mutex()
{
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<std::string, browser_thumb_t>& browser_thumbs()
{
    static std::unordered_map<std::string, browser_thumb_t> cache;
    return cache;
}

bool browser_thumb_ready(const std::string& url, void*& srv, int& w, int& h)
{
    w = h = 0;
    if (url.empty())
        return false;
    std::lock_guard<std::mutex> lock(browser_thumb_mutex());
    const auto it = browser_thumbs().find(url);
    if (it == browser_thumbs().end() || it->second.state != 2 || !it->second.srv)
        return false;
    srv = it->second.srv;
    w = it->second.width;
    h = it->second.height;
    return true;
}

bool browser_thumb_ready(const std::string& url, void*& srv)
{
    int w = 0, h = 0;
    return browser_thumb_ready(url, srv, w, h);
}

void browser_fetch_thumbnails(std::vector<std::string> urls)
{
    // One blocking HTTP round-trip per image serially made a page of banners
    // trickle in over tens of seconds; run a small worker pool instead. This
    // function already runs on a detached thread, so joining workers is fine.
    auto fetch_one = [](const std::string& url)
    {
        {
            std::lock_guard<std::mutex> lock(browser_thumb_mutex());
            if (browser_thumbs().size() >= 120)
                return;
            const auto inserted = browser_thumbs().emplace(url, browser_thumb_t{});
            if (!inserted.second)
                return;
            inserted.first->second.state = 1;
        }

        std::string body;
        std::string error;
        void* srv = nullptr;
        int width = 0;
        int height = 0;
        if (browser_http_get(url, body, error) && !body.empty() && Drawing::g_UploadImageFn)
            srv = Drawing::g_UploadImageFn(body.data(), body.size(), &width, &height);

        std::lock_guard<std::mutex> lock(browser_thumb_mutex());
        const auto it = browser_thumbs().find(url);
        if (it == browser_thumbs().end())
        {
            if (srv && Drawing::g_ReleaseImageFn)
                Drawing::g_ReleaseImageFn(srv);
            return;
        }
        it->second.srv = srv;
        it->second.width = width;
        it->second.height = height;
        it->second.state = srv ? 2 : 3;
    };

    const size_t workers = ImMin<size_t>(urls.size(), 6);
    if (workers <= 1)
    {
        for (const std::string& url : urls)
            fetch_one(url);
        return;
    }
    std::vector<std::thread> pool;
    pool.reserve(workers);
    for (size_t w = 0; w < workers; ++w)
        pool.emplace_back(
            [&urls, &fetch_one, w, workers]()
            {
                for (size_t i = w; i < urls.size(); i += workers)
                    fetch_one(urls[i]);
            });
    for (auto& t : pool)
        t.join();
}

std::string browser_json_string(const nlohmann::json& object, const char* key)
{
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string())
        return {};
    return it->get<std::string>();
}

int browser_json_int(const nlohmann::json& object, const char* key)
{
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number())
        return 0;
    return it->get<int>();
}

bool browser_json_bool(const nlohmann::json& object, const char* key)
{
    const auto it = object.find(key);
    if (it == object.end() || !it->is_boolean())
        return false;
    return it->get<bool>();
}

std::string browser_count_label(int value)
{
    char buffer[32];
    if (value >= 1000000)
        snprintf(buffer, sizeof(buffer), "%.1fM", static_cast<double>(value) / 1000000.0);
    else if (value >= 1000)
        snprintf(buffer, sizeof(buffer), "%.1fK", static_cast<double>(value) / 1000.0);
    else
        snprintf(buffer, sizeof(buffer), "%d", value);
    return buffer;
}

std::string browser_tab_name(const std::string& title)
{
    std::string name;
    name.reserve(title.size());
    for (const char c : title)
    {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|' ||
            c == '\n' || c == '\r' || c == '\t')
            name.push_back('_');
        else
            name.push_back(c);
        if (name.size() >= 48)
            break;
    }
    while (!name.empty() && name.back() == ' ')
        name.pop_back();
    if (name.empty())
        name = "script";
    return name + ".lua";
}

std::string browser_time_ago(const std::string& iso)
{
    if (iso.size() < 19)
        return {};
    int year = 0, mon = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (sscanf(iso.c_str(), "%d-%d-%dT%d:%d:%d", &year, &mon, &day, &hour, &minute, &second) != 6)
        return {};
    std::tm tm{};
    tm.tm_year = year - 1900;
    tm.tm_mon = mon - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = minute;
    tm.tm_sec = second;
    const long long then = static_cast<long long>(_mkgmtime(&tm));
    if (then <= 0)
        return {};
    const long long now = static_cast<long long>(std::time(nullptr));
    long long delta = now - then;
    if (delta < 0)
        delta = 0;
    if (delta < 60)
        return std::to_string(delta) + " seconds ago";
    if (delta < 3600)
        return std::to_string(delta / 60) + " minutes ago";
    if (delta < 86400)
        return std::to_string(delta / 3600) + " hours ago";
    if (delta < 86400 * 30)
        return std::to_string(delta / 86400) + " days ago";
    if (delta < 86400LL * 365)
        return std::to_string(delta / (86400 * 30)) + " months ago";
    return std::to_string(delta / (86400 * 365)) + " years ago";
}

std::vector<browser_script_t> browser_parse_scriptblox(const std::string& body, std::string& error, int& total_pages)
{
    total_pages = 1;
    const nlohmann::json root = nlohmann::json::parse(body, nullptr, false);
    if (root.is_discarded())
    {
        error = "Invalid ScriptBlox response";
        return {};
    }

    const auto result = root.find("result");
    if (result == root.end() || !result->is_object())
    {
        error = "ScriptBlox returned no results";
        return {};
    }
    const auto scripts = result->find("scripts");
    if (scripts == result->end() || !scripts->is_array())
    {
        error = "ScriptBlox returned no results";
        return {};
    }

    const auto total = result->find("totalPages");
    if (total != result->end() && total->is_number())
        total_pages = (std::max)(1, total->get<int>());

    std::vector<browser_script_t> out;
    out.reserve(scripts->size());
    for (const auto& item : *scripts)
    {
        if (!item.is_object())
            continue;
        browser_script_t script;
        script.provider = "ScriptBlox";
        script.title = browser_json_string(item, "title");
        if (script.title.empty())
            script.title = "Untitled";
        script.slug = browser_json_string(item, "slug");
        const auto game = item.find("game");
        if (game != item.end() && game->is_object())
            script.game = browser_json_string(*game, "name");
        script.views = browser_json_int(item, "views");
        script.likes = browser_json_int(item, "likeCount");
        script.executes = browser_json_int(item, "executes");
        script.description = browser_json_string(item, "description");
        script.created_at = browser_json_string(item, "createdAt");
        script.executes = browser_json_int(item, "executes");
        script.description = browser_json_string(item, "description");
        script.created_at = browser_json_string(item, "createdAt");
        script.verified = browser_json_bool(item, "verified");
        script.key = browser_json_bool(item, "key");
        script.patched = browser_json_bool(item, "isPatched");
        script.keyless = browser_json_bool(item, "keyless") || !script.key;
        script.source = browser_json_string(item, "script");

        std::string image = browser_json_string(item, "image");
        if (image.empty() && game != item.end() && game->is_object())
            image = browser_json_string(*game, "imageUrl");
        if (!image.empty())
        {
            if (image.rfind("http", 0) == 0)
                script.image_url = image;
            else if (image[0] == '/')
                script.image_url = "https://scriptblox.com" + image;
            else
                script.image_url = "https://scriptblox.com/" + image;
        }

        const auto credits = item.find("credits");
        if (credits != item.end() && credits->is_array() && !credits->empty() && (*credits)[0].is_string())
            script.author = (*credits)[0].get<std::string>();
        if (script.source.empty() && !script.slug.empty())
            script.source = "loadstring(game:HttpGet(\"https://scriptblox.com/raw/" + script.slug + "\"))()";
        out.push_back(std::move(script));
    }
    return out;
}

std::vector<browser_script_t> browser_parse_rscripts(const std::string& body, std::string& error, int& total_pages)
{
    total_pages = 1;
    const nlohmann::json root = nlohmann::json::parse(body, nullptr, false);
    if (root.is_discarded() || !root.is_object())
    {
        error = "Invalid RScripts response";
        return {};
    }
    const auto info = root.find("info");
    if (info != root.end() && info->is_object())
        total_pages = (std::max)(1, browser_json_int(*info, "totalPages"));
    const auto scripts = root.find("scripts");
    if (scripts == root.end() || !scripts->is_array())
    {
        error = "RScripts returned no results";
        return {};
    }
    std::vector<browser_script_t> out;
    for (const auto& item : *scripts)
    {
        if (!item.is_object())
            continue;
        browser_script_t script;
        script.provider = "RScripts";
        script.title = browser_json_string(item, "title");
        if (script.title.empty())
            script.title = "Untitled";
        script.slug = browser_json_string(item, "slug");
        script.description = browser_json_string(item, "description");
        script.created_at = browser_json_string(item, "createdAt");
        script.views = browser_json_int(item, "views");
        script.likes = browser_json_int(item, "likes");
        script.key = browser_json_bool(item, "keySystem");
        script.keyless = !script.key;
        const auto game = item.find("game");
        if (game != item.end() && game->is_object())
        {
            script.game = browser_json_string(*game, "title");
            std::string gameImg = browser_json_string(*game, "imgurl");
            if (script.image_url.empty() && !gameImg.empty())
                script.image_url = gameImg;
        }
        const auto user = item.find("user");
        if (user != item.end() && user->is_object())
        {
            script.author = browser_json_string(*user, "username");
            script.verified = browser_json_bool(*user, "verified");
        }
        script.image_url = browser_json_string(item, "image");
        if (script.image_url.empty() && game != item.end() && game->is_object())
            script.image_url = browser_json_string(*game, "imgurl");
        script.source_url = browser_json_string(item, "rawScript");
        if (script.source_url.find("http") != 0)
            script.source_url.clear();
        if (!script.source_url.empty())
            script.source = "loadstring(game:HttpGet(\"" + script.source_url + "\"))()";
        out.push_back(std::move(script));
    }
    return out;
}

std::vector<browser_script_t> browser_parse_haxhell(const std::string& body, std::string& error, int& total_pages)
{
    total_pages = 1;
    const nlohmann::json root = nlohmann::json::parse(body, nullptr, false);
    if (root.is_discarded() || !root.is_object())
    {
        error = "Invalid HaxHell response";
        return {};
    }
    const auto pagination = root.find("pagination");
    if (pagination != root.end() && pagination->is_object())
        total_pages = (std::max)(1, browser_json_int(*pagination, "totalPages"));
    const auto data = root.find("data");
    if (data == root.end() || !data->is_array())
    {
        error = "HaxHell returned no results";
        return {};
    }
    std::vector<browser_script_t> out;
    for (const auto& item : *data)
    {
        if (!item.is_object())
            continue;
        browser_script_t script;
        script.provider = "HaxHell";
        script.title = browser_json_string(item, "title");
        if (script.title.empty())
            script.title = "Untitled";
        script.slug = browser_json_string(item, "slug");
        script.description = browser_json_string(item, "description");
        script.created_at = browser_json_string(item, "createdAt");
        const auto game = item.find("game");
        if (game != item.end() && game->is_object())
            script.game = browser_json_string(*game, "name");
        const auto author = item.find("author");
        if (author != item.end() && author->is_object())
            script.author = browser_json_string(*author, "username");
        const auto stats = item.find("stats");
        if (stats != item.end() && stats->is_object())
        {
            script.views = browser_json_int(*stats, "views");
            script.likes = browser_json_int(*stats, "likes");
        }
        const auto flags = item.find("flags");
        if (flags != item.end() && flags->is_object())
        {
            script.key = browser_json_bool(*flags, "keySystem");
            script.verified = browser_json_bool(*flags, "verified");
            script.patched = browser_json_bool(*flags, "patched");
        }
        script.keyless = !script.key;
        const auto media = item.find("media");
        if (media != item.end() && media->is_object())
            script.image_url = browser_json_string(*media, "thumbnailUrl");
        if (!script.slug.empty())
        {
            script.source_url = "https://haxhell.com/api/raw/" + script.slug;
            script.source = "loadstring(game:HttpGet(\"" + script.source_url + "\"))()";
        }
        out.push_back(std::move(script));
    }
    return out;
}

std::vector<browser_script_t> browser_fetch(const std::string& query, int page, std::string& error, int& total_pages)
{
    total_pages = 1;
    std::vector<browser_script_t> merged;
    std::string lastError;

    auto append = [&](std::vector<browser_script_t> part, int pages)
    {
        total_pages = (std::max)(total_pages, pages);
        for (auto& item : part)
            merged.push_back(std::move(item));
    };

    {
        std::string body;
        std::string err;
        std::string url;
        if (query.empty())
            url = "https://scriptblox.com/api/script/fetch?page=" + std::to_string(page);
        else
            url = "https://scriptblox.com/api/script/search?q=" + browser_url_encode(query) +
                  "&page=" + std::to_string(page) + "&mode=free";
        int pages = 1;
        if (browser_http_get(url, body, err))
            append(browser_parse_scriptblox(body, err, pages), pages);
        else
            lastError = err;
    }
    {
        std::string body;
        std::string err;
        std::string url =
            "https://rscripts.net/api/v2/scripts?page=" + std::to_string(page) + "&orderBy=date&sort=desc";
        if (!query.empty())
            url += "&search=" + browser_url_encode(query);
        int pages = 1;
        if (browser_http_get(url, body, err))
            append(browser_parse_rscripts(body, err, pages), pages);
        else if (lastError.empty())
            lastError = err;
    }
    {
        std::string body;
        std::string err;
        std::string url = "https://haxhell.com/api/v1/scripts?page=" + std::to_string(page);
        if (!query.empty())
            url += "&search=" + browser_url_encode(query);
        int pages = 1;
        if (browser_http_get(url, body, err))
            append(browser_parse_haxhell(body, err, pages), pages);
        else if (lastError.empty())
            lastError = err;
    }
    if (merged.empty() && !lastError.empty())
        error = lastError;
    return merged;
}

bool browser_fetch_source_text(const browser_script_t& item, std::string& out)
{
    if (!item.source_url.empty())
    {
        std::string body;
        std::string err;
        if (browser_http_get(item.source_url, body, err))
        {
            out = std::move(body);
            return true;
        }
    }
    if (!item.source.empty())
    {
        out = item.source;
        return true;
    }
    return false;
}

void browser_start_search(std::string query)
{
    browser_state_t& state = browser_state();
    unsigned long long generation = 0;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        generation = ++state.generation;
        state.loading = true;
        state.error.clear();
        state.items.clear();
        state.seen.clear();
        state.query = query;
        state.next_page = 1;
        state.total_pages = 1;
    }

    std::thread(
        [query = std::move(query), generation]()
        {
            std::string error;
            int total_pages = 1;
            std::vector<browser_script_t> items = browser_fetch(query, 1, error, total_pages);

            std::vector<std::string> images;
            images.reserve(items.size());
            for (const auto& item : items)
                if (!item.image_url.empty())
                    images.push_back(item.image_url);

            browser_state_t& state = browser_state();
            {
                std::lock_guard<std::mutex> lock(state.mutex);
                if (generation != state.generation)
                    return;
                state.items = std::move(items);
                for (const auto& item : state.items)
                    if (!item.slug.empty())
                        state.seen[item.slug] = true;
                state.error = std::move(error);
                state.loading = false;
                state.next_page = 2;
                state.total_pages = total_pages;
            }

            if (!images.empty())
                std::thread([images = std::move(images)]() { browser_fetch_thumbnails(std::move(images)); }).detach();
        })
        .detach();
}

void browser_start_load_more()
{
    browser_state_t& state = browser_state();
    std::string query;
    unsigned long long generation = 0;
    int page = 1;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.loading || state.next_page > state.total_pages)
            return;
        state.loading = true;
        query = state.query;
        generation = state.generation;
        page = state.next_page;
    }

    std::thread(
        [query = std::move(query), generation, page]()
        {
            std::string error;
            int total_pages = 1;
            std::vector<browser_script_t> fetched = browser_fetch(query, page, error, total_pages);

            std::vector<std::string> images;
            browser_state_t& state = browser_state();
            {
                std::lock_guard<std::mutex> lock(state.mutex);
                if (generation != state.generation)
                    return;
                for (auto& item : fetched)
                {
                    if (!item.slug.empty() && state.seen.find(item.slug) != state.seen.end())
                        continue;
                    if (!item.slug.empty())
                        state.seen[item.slug] = true;
                    if (!item.image_url.empty())
                        images.push_back(item.image_url);
                    state.items.push_back(std::move(item));
                }
                state.next_page = page + 1;
                state.total_pages = total_pages;
                if (state.items.empty() && !error.empty())
                    state.error = std::move(error);
                state.loading = false;
            }

            if (!images.empty())
                std::thread([images = std::move(images)]() { browser_fetch_thumbnails(std::move(images)); }).detach();
        })
        .detach();
}

float browser_badge(ImDrawList* dl, ImVec2 pos, const char* text, ImU32 fg, ImU32 bg, float scale)
{
    const ImVec2 size = ImGui::CalcTextSize(text);
    const float h = 17.0f * scale;
    const float w = size.x + 12.0f * scale;
    dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), bg, 6.0f);
    dl->AddText(ImVec2(pos.x + 6.0f * scale, pos.y + (h - size.y) * 0.5f), fg, text);
    return w + 5.0f * scale;
}

bool browser_button(const char* id, const char* label, float w, float h, bool primary, bool enabled = true)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered() && enabled;
    const bool held = ImGui::IsItemActive() && enabled;
    const float t = smooth_value(id, hovered ? 1.0f : 0.0f, 22.0f);
    const float scale = ui_dpi_scale_value();
    const float round = ImMin(9.0f * scale, h * 0.5f);

    if (primary && enabled)
    {
        const ImU32 bg = held ? kAccentPressed : mix_color(kAccent, kAccentHover, t);
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), bg, round);
    }
    else
    {
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), enabled ? mix_color(kInputBg, kRaisedBg, t) : kInputBg, round);
    }

    const ImVec2 text = ImGui::CalcTextSize(label);
    const ImU32 fg = !enabled ? kTextMuted : primary ? kOnAccent : mix_color(kTextPrimary, kTextPrimary, t);
    dl->AddText(ImVec2(p.x + (w - text.x) * 0.5f, p.y + (h - text.y) * 0.5f), fg, label);
    return clicked && enabled;
}

// ── BlazeUI widget kit — 1:1 with mockups/blaze-redesign/styles.css ─────────
int g_blaze_popup_frame = -1;

ImFont* blaze_reg_font()
{
    auto& f = ImGui::GetIO().Fonts->Fonts;
    return f.Size > 3 ? f[3] : ImGui::GetFont();
}
ImFont* blaze_bold_font()
{
    auto& f = ImGui::GetIO().Fonts->Fonts;
    return f.Size > 2 ? f[2] : ImGui::GetFont();
}
ImFont* blaze_brand_font()
{
    auto& f = ImGui::GetIO().Fonts->Fonts;
    return f.Size > 4 ? f[4] : ImGui::GetFont();
}
ImFont* blaze_mono_font()
{
    auto& f = ImGui::GetIO().Fonts->Fonts;
    return f.Size > 1 ? f[1] : ImGui::GetFont();
}

float blaze_text_tracked(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, ImU32 col, const char* text,
                         float tracking)
{
    float x = pos.x;
    for (const char* p = text; *p; ++p)
    {
        char ch[2] = {*p, 0};
        dl->AddText(font, size, ImVec2(x, pos.y), col, ch);
        x += font->CalcTextSizeA(size, FLT_MAX, 0.0f, ch).x + tracking;
    }
    return x - pos.x;
}

// .icon-btn — 36x36 (small 30x30) rounded 10/8, bg-control, 17px Solar icon.
bool blaze_icon_btn(const char* id, int icon, float scale, bool active = false, const char* tooltip = nullptr,
                    bool compact = false, bool outlined = false)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float size = (compact ? 30.0f : 36.0f) * scale;
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(size, size));
    const bool hovered = ImGui::IsItemHovered();
    const float t = smooth_value(id, hovered ? 1.0f : 0.0f, 22.0f);
    const float round = (compact ? 8.0f : 10.0f) * scale;
    const ImVec2 a = p;
    const ImVec2 b = ImVec2(p.x + size, p.y + size);
    if (active)
    {
        dl->AddRectFilled(a, b, kAccentSoft, round);
        dl->AddRect(a, b, kAccent, round, 0, 1.0f);
    }
    else
    {
        dl->AddRectFilled(a, b, mix_color(kInputBg, kRaisedBg, t), round);
        if (outlined)
            dl->AddRect(a, b, kBorder, round, 0, 1.0f);
    }
    const ImU32 fg = active ? kAccentLight : mix_color(kTextMuted, kTextPrimary, t);
    draw_solar_icon(dl, icon, ImVec2(p.x + size * 0.5f, p.y + size * 0.5f), (compact ? 15.0f : 17.0f) * scale, fg);
    if (hovered && tooltip && tooltip[0])
        ImGui::SetTooltip("%s", tooltip);
    return clicked;
}

enum class blaze_btn_kind
{
    normal,
    primary,
    ghost,
    danger
};

float blaze_btn_width(const char* label, float scale, int icon = -1)
{
    return 28.0f * scale + ImGui::CalcTextSize(label).x + (icon >= 0 ? 23.0f * scale : 0.0f);
}

// .btn — 34h (pass height), radius 9, pad 14, gap 8, icon 15.
bool blaze_btn(const char* id, const char* label, float height, float scale,
               blaze_btn_kind kind = blaze_btn_kind::normal, int icon = -1, bool enabled = true)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float pad = 14.0f * scale;
    const float icon_sz = 15.0f * scale;
    const float gap = 8.0f * scale;
    const ImVec2 ts = ImGui::CalcTextSize(label);
    const float w = pad * 2.0f + ts.x + (icon >= 0 ? icon_sz + gap : 0.0f);
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, height));
    const bool hovered = ImGui::IsItemHovered() && enabled;
    const bool held = ImGui::IsItemActive() && enabled;
    const float t = smooth_value(id, hovered ? 1.0f : 0.0f, 22.0f);
    const float round = 9.0f * scale;
    ImU32 fg = kTextPrimary;
    if (kind == blaze_btn_kind::primary)
    {
        const ImU32 bg = !enabled ? kInputBg : (held ? kAccentPressed : mix_color(kAccent, kAccentHover, t));
        fg = enabled ? kOnAccent : kTextMuted;
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + height), bg, round);
    }
    else if (kind == blaze_btn_kind::danger)
    {
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + height), mix_color(kBlazeDangerBg, kBlazeDangerBgHover, t), round);
        fg = kBlazeDanger;
    }
    else if (kind == blaze_btn_kind::ghost)
    {
        if (t > 0.01f)
            dl->AddRectFilled(p, ImVec2(p.x + w, p.y + height), with_alpha(kInputBg, t), round);
        fg = mix_color(kTextMuted, kTextPrimary, t);
    }
    else
    {
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + height), enabled ? mix_color(kInputBg, kRaisedBg, t) : kInputBg,
                          round);
        fg = enabled ? kTextPrimary : kTextMuted;
    }
    float tx = p.x + pad;
    if (icon >= 0)
    {
        draw_solar_icon(dl, icon, ImVec2(tx + icon_sz * 0.5f, p.y + height * 0.5f), icon_sz, fg);
        tx += icon_sz + gap;
    }
    dl->AddText(ImVec2(tx, p.y + (height - ts.y) * 0.5f), fg, label);
    return clicked && enabled;
}

// .dd-pill — 26h radius 7, pad 10/9, 12px label + 12px chevron.
float blaze_pill_width(const char* label, float scale)
{
    return ImGui::CalcTextSize(label).x + 38.0f * scale;
}

bool blaze_dd_pill(const char* id, const char* label, float scale, bool open = false, float height = 26.0f,
                   bool enabled = true)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImVec2 ts = ImGui::CalcTextSize(label);
    const float w = blaze_pill_width(label, scale);
    const float h = height * scale;
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered() && enabled;
    const float t = smooth_value(id, (hovered || open) ? 1.0f : 0.0f, 22.0f);
    const float round = 7.0f * scale;
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), mix_color(kInputBg, kRaisedBg, t), round);
    const ImU32 fg = enabled ? mix_color(kTextSecondary, kTextPrimary, t) : kTextMuted;
    dl->AddText(ImVec2(p.x + 10.0f * scale, p.y + (h - ts.y) * 0.5f), fg, label);
    draw_solar_icon(dl, ICON_CHEV_DOWN, ImVec2(p.x + w - 9.0f * scale - 6.0f * scale, p.y + h * 0.5f), 12.0f * scale,
                    open ? kAccentLight : kTextMuted);
    return clicked && enabled;
}

// Dropdown pill + BlazeUI popup menu with left checkmarks. Returns true when selection changed.
bool blaze_dropdown(const char* id, const char* current, const char* const* items, int count, int* selected,
                    float scale, float height = 26.0f, bool enabled = true)
{
    bool changed = false;
    ImGui::PushID(id);
    const ImVec2 pill_pos = ImGui::GetCursorScreenPos();
    const bool clicked = blaze_dd_pill("##pill", current, scale, ImGui::IsPopupOpen("##popup"), height, enabled);
    if (clicked)
        ImGui::OpenPopup("##popup");
    if (ImGui::BeginPopup("##popup"))
    {
        g_blaze_popup_frame = ImGui::GetFrameCount();
        float max_w = 0.0f;
        ImFont* f = blaze_reg_font();
        const float ts = 13.5f * scale;
        for (int i = 0; i < count; ++i)
            max_w = ImMax(max_w, f->CalcTextSizeA(ts, FLT_MAX, 0.0f, items[i]).x);
        const float pad = 5.0f * scale;
        const float row_h = 31.0f * scale;
        const float row_w = ImMax(156.0f * scale, max_w + (10.0f + 13.0f + 9.0f + 10.0f) * scale) - pad * 2.0f;
        const float popup_w = row_w + pad * 2.0f;
        const float popup_h = count * row_h + pad * 2.0f;
        ImDrawList* pdl = ImGui::GetWindowDrawList();
        for (int i = 0; i < count; ++i)
        {
            char rid[24];
            snprintf(rid, sizeof(rid), "##ddi_%d", i);
            const ImVec2 rp = ImGui::GetCursorScreenPos();
            const bool row_clicked = ImGui::InvisibleButton(rid, ImVec2(row_w, row_h));
            const bool hov = ImGui::IsItemHovered();
            const bool sel = *selected == i;
            if (sel)
                pdl->AddRectFilled(rp, ImVec2(rp.x + row_w, rp.y + row_h), kBgActive, 7.0f * scale);
            else if (hov)
                pdl->AddRectFilled(rp, ImVec2(rp.x + row_w, rp.y + row_h), IM_COL32(0x28, 0x2A, 0x35, 255),
                                   7.0f * scale);
            if (sel)
                draw_solar_icon(pdl, ICON_CHECK, ImVec2(rp.x + 10.0f * scale + 6.5f * scale, rp.y + row_h * 0.5f),
                                13.0f * scale, kTextPrimary);
            const float th = f->CalcTextSizeA(ts, FLT_MAX, 0.0f, items[i]).y;
            pdl->AddText(f, ts, ImVec2(rp.x + (10.0f + 13.0f + 9.0f) * scale, rp.y + (row_h - th) * 0.5f),
                         sel ? kTextPrimary : kTextSecondary, items[i]);
            if (row_clicked)
            {
                *selected = i;
                changed = true;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndPopup();
        (void)pill_pos;
        (void)popup_w;
        (void)popup_h;
    }
    ImGui::PopID();
    return changed;
}

// .toggle — 32x18 track radius 9, 14px knob at 2px inset.
bool blaze_toggle(const char* id, bool* value, float scale)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = 32.0f * scale;
    const float h = 18.0f * scale;
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    if (clicked)
        *value = !*value;
    const float t = smooth_value_key(ImGui::GetID(id), *value ? 1.0f : 0.0f, 18.0f);
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), mix_color(kToggleOff, kToggleTrackOn, t), h * 0.5f);
    const float kd = 14.0f * scale;
    const float kx = p.x + 2.0f * scale + (w - 4.0f * scale - kd) * t;
    const float ky = p.y + 2.0f * scale;
    dl->AddCircleFilled(ImVec2(kx + kd * 0.5f, ky + kd * 0.5f), kd * 0.5f, mix_color(kToggleKnobOff, kToggleKnobOn, t),
                        20);
    return clicked;
}

// .slider-wrap — value label + 96x16 track (4px rail, accent fill, 13px white knob).
bool blaze_slider(const char* id, float* value, float min_v, float max_v, float scale, const char* suffix = "",
                  int decimals = 0, float step = 0.0f, bool enabled = true)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float track_w = 96.0f * scale;
    const float track_h = 16.0f * scale;
    const float val_w = 44.0f * scale;
    const float gap = 10.0f * scale;
    const ImVec2 start = ImGui::GetCursorScreenPos();
    char val_buf[32];
    if (decimals > 0)
        snprintf(val_buf, sizeof(val_buf), "%.*f%s", decimals, *value, suffix);
    else
        snprintf(val_buf, sizeof(val_buf), "%.0f%s", *value, suffix);
    const ImVec2 vts = ImGui::CalcTextSize(val_buf);
    dl->AddText(ImVec2(start.x + val_w - vts.x, start.y + (track_h - vts.y) * 0.5f),
                enabled ? kTextPrimary : kTextMuted, val_buf);
    const ImVec2 track_min(start.x + val_w + gap, start.y);
    const ImVec2 hit_min(track_min.x - 6.0f * scale, start.y - 2.0f * scale);
    ImGui::SetCursorScreenPos(hit_min);
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(track_w + 12.0f * scale, track_h + 4.0f * scale));
    (void)clicked;
    const bool active = enabled && ImGui::IsItemActive();
    const bool hovered = enabled && ImGui::IsItemHovered();
    bool changed = false;
    if (active)
    {
        const float mx = ImGui::GetIO().MousePos.x - (track_min.x + 6.0f * scale);
        const float t = ImClamp(mx / track_w, 0.0f, 1.0f);
        float nv = min_v + (max_v - min_v) * t;
        if (step > 0.0f)
            nv = min_v + std::floor((nv - min_v) / step + 0.5f) * step;
        nv = ImClamp(nv, min_v, max_v);
        if (nv != *value)
        {
            *value = nv;
            changed = true;
        }
    }
    const float t = max_v > min_v ? ImClamp((*value - min_v) / (max_v - min_v), 0.0f, 1.0f) : 0.0f;
    const float rail_y = start.y + track_h * 0.5f;
    const float rail_h = 4.0f * scale;
    dl->AddRectFilled(ImVec2(track_min.x, rail_y - rail_h * 0.5f),
                      ImVec2(track_min.x + track_w, rail_y + rail_h * 0.5f), kSliderTrack, rail_h * 0.5f);
    const float fill_w = track_w * t;
    if (fill_w > 0.5f)
        dl->AddRectFilled(ImVec2(track_min.x, rail_y - rail_h * 0.5f),
                          ImVec2(track_min.x + ImMax(fill_w, rail_h), rail_y + rail_h * 0.5f), kAccent, rail_h * 0.5f);
    const float kx = track_min.x + fill_w;
    const float kd = 13.0f * scale;
    dl->AddCircleFilled(ImVec2(kx, rail_y + 0.6f * scale), kd * 0.5f + 0.8f * scale, IM_COL32(0, 0, 0, 70), 20);
    dl->AddCircleFilled(ImVec2(kx, rail_y), kd * 0.5f, IM_COL32(255, 255, 255, 255), 20);
    if (hovered || active)
        dl->AddCircle(ImVec2(kx, rail_y), kd * 0.5f + 2.5f * scale, with_alpha(kAccent, 0.45f), 20, 1.5f * scale);
    ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + track_h));
    return changed;
}

// .search-box — 310x36 radius 10, bg-input, border-control, 16px magnifier, 13px regular input.
bool blaze_search_box(const char* id, char* buf, size_t buf_sz, const char* hint, float width, float height,
                      float scale, bool* out_submit = nullptr)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float round = 10.0f * scale;
    dl->AddRectFilled(p, ImVec2(p.x + width, p.y + height), kInputBg, round);
    dl->AddRect(p, ImVec2(p.x + width, p.y + height), kBorderStrong, round, 0, 1.0f);
    draw_solar_icon(dl, ICON_SEARCH, ImVec2(p.x + 20.0f * scale, p.y + height * 0.5f), 16.0f * scale, kTextMuted);
    const float text_x = p.x + 38.0f * scale;
    const float text_w = width - 38.0f * scale - 10.0f * scale;
    ImGui::PushID(id);
    ImGui::PushFont(blaze_reg_font());
    const float fh = ImGui::GetFontSize();
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, (height - fh) * 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kTextPrimary));
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, ImGui::ColorConvertU32ToFloat4(kTextMuted));
    ImGui::SetCursorScreenPos(ImVec2(text_x, p.y));
    ImGui::SetNextItemWidth(text_w);
    const bool changed = ImGui::InputTextWithHint("##input", hint, buf, buf_sz, ImGuiInputTextFlags_EnterReturnsTrue);
    const bool active = ImGui::IsItemActive();
    const bool hovered = ImGui::IsItemHovered();
    if (out_submit)
        *out_submit = changed;
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar(2);
    ImGui::PopFont();
    ImGui::PopID();
    if (active || hovered)
        dl->AddRect(p, ImVec2(p.x + width, p.y + height), active ? kAccent : kBorderStrong, round, 0, 1.0f);
    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + height));
    return changed;
}

// .mini-badge — 10px semibold, pad 1/6, radius 5.
float blaze_badge(ImDrawList* dl, ImVec2 pos, const char* text, ImU32 fg, ImU32 bg, float scale)
{
    ImFont* font = ImGui::GetFont();
    const float sz = 13.0f * scale;
    const ImVec2 ts = font->CalcTextSizeA(sz, FLT_MAX, 0.0f, text);
    const float h = 19.0f * scale;
    const float w = ts.x + 12.0f * scale;
    dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), bg, 5.0f * scale);
    dl->AddText(font, sz, ImVec2(pos.x + 6.0f * scale, pos.y + (h - ts.y) * 0.5f), fg, text);
    return w;
}

float blaze_badge_width(const char* text, float scale)
{
    return ImGui::GetFont()->CalcTextSizeA(13.0f * scale, FLT_MAX, 0.0f, text).x + 12.0f * scale;
}

// .panel-card + .panel-head (34h). Call blaze_panel_head after blaze_panel_card.
void blaze_panel_card(ImDrawList* dl, ImVec2 a, ImVec2 b, float scale)
{
    dl->AddRectFilled(a, b, kGlassCard, 12.0f * scale);
    dl->AddRect(a, b, IM_COL32(255, 255, 255, 14), 12.0f * scale, 0, 1.0f);
}

void blaze_panel_head(ImDrawList* dl, ImVec2 a, ImVec2 b, const char* title, float scale, float head_h = 34.0f)
{
    const float h = head_h * scale;
    dl->AddRectFilled(a, ImVec2(b.x, a.y + h), kPanelHeadBg, 12.0f * scale, ImDrawFlags_RoundCornersTop);
    dl->AddLine(ImVec2(a.x + 1.0f, a.y + h - 0.5f), ImVec2(b.x - 1.0f, a.y + h - 0.5f), kRowLine, 1.0f);
    const float tsz = 13.5f * scale;
    blaze_text_tracked(dl, ImGui::GetFont(), tsz, ImVec2(a.x + 12.0f * scale, a.y + (h - tsz) * 0.5f), kTextMuted,
                       title, 1.0f * scale);
}

// ── New monochrome widgets ──────────────────────────────────────────────────

// Pill switch with an eased knob. Off: charcoal track with a grey knob.
// On: accent track with a white knob.
bool draw_toggle(const char* id, bool* value, float scale)
{
    return blaze_toggle(id, value, scale);
}

float accent_btn_width(const char* label, float scale, bool with_icon = false)
{
    return 14.0f * scale * 2.0f + ImGui::CalcTextSize(label).x + (with_icon ? 12.0f * scale + 7.0f * scale : 0.0f);
}

// Primary action button: accent surface with white content.
bool accent_btn(const char* id, const char* label, float height, float scale, bool with_icon = false,
                bool enabled = true)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float pad = 14.0f * scale;
    const float icon_sz = 15.0f * scale;
    const float gap = 8.0f * scale;
    const ImVec2 ts = ImGui::CalcTextSize(label);
    const float w = pad * 2.0f + ts.x + (with_icon ? icon_sz + gap : 0.0f);
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, height));
    const bool hovered = ImGui::IsItemHovered() && enabled;
    const bool held = ImGui::IsItemActive() && enabled;
    const float t = smooth_value(id, hovered ? 1.0f : 0.0f, 22.0f);
    const float round = 9.0f * scale;
    if (enabled)
    {
        const ImU32 bg = held ? kAccentPressed : mix_color(kAccent, kAccentHover, t);
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + height), bg, round);
    }
    else
    {
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + height), kInputBg, round);
    }
    const ImU32 fg = enabled ? kOnAccent : kTextMuted;
    float tx = p.x + pad;
    if (with_icon)
    {
        draw_solar_icon(dl, ICON_PLAY, ImVec2(tx + icon_sz * 0.5f, p.y + height * 0.5f), icon_sz, fg);
        tx += icon_sz + gap;
    }
    dl->AddText(ImVec2(tx, p.y + (height - ts.y) * 0.5f), fg, label);
    return clicked && enabled;
}

float ghost_btn_width(const char* label, float scale)
{
    return 10.0f * scale + 15.0f * scale + 7.0f * scale + ImGui::CalcTextSize(label).x + 10.0f * scale;
}

// Icon + label toolbar button; stays quiet until hovered.
bool ghost_btn(const char* id, vec_icon icon, const char* label, float scale, bool danger = false)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImVec2 ts = ImGui::CalcTextSize(label);
    const float pad = 10.0f * scale;
    const float icon_sz = 15.0f * scale;
    const float gap = 7.0f * scale;
    const float w = pad + icon_sz + gap + ts.x + pad;
    const float h = 30.0f * scale;
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered();
    const float t = smooth_value(id, hovered ? 1.0f : 0.0f, 20.0f);

    if (t > 0.01f)
    {
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), mix_color(kRaisedBg, kBgHover, t), 8.0f * scale);
        dl->AddRect(p, ImVec2(p.x + w, p.y + h), kBorder, 8.0f * scale);
    }

    const ImU32 base = danger ? kRed : kTextSecondary;
    const ImU32 hot = danger ? IM_COL32(248, 132, 122, 255) : kTextPrimary;
    const ImU32 tint = mix_color(base, hot, t);
    draw_vec_icon(dl, icon, ImVec2(p.x + pad + icon_sz * 0.5f, p.y + h * 0.5f), icon_sz, tint);
    dl->AddText(ImVec2(p.x + pad + icon_sz + gap, p.y + (h - ts.y) * 0.5f), tint, label);
    return clicked;
}

bool ghost_icon_btn(const char* id, vec_icon icon, float size, float scale, const char* tip)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(size, size));
    const bool hovered = ImGui::IsItemHovered();
    const float t = smooth_value(id, hovered ? 1.0f : 0.0f, 20.0f);
    if (t > 0.01f)
        dl->AddRectFilled(p, ImVec2(p.x + size, p.y + size), IM_COL32(255, 255, 255, static_cast<int>(10 * t)),
                          8.0f * scale);
    draw_vec_icon(dl, icon, ImVec2(p.x + size * 0.5f, p.y + size * 0.5f), 15.0f * scale,
                  mix_color(kTextSecondary, kTextPrimary, t));
    if (hovered && tip && tip[0])
        ImGui::SetTooltip("%s", tip);
    return clicked;
}

float chip_btn_width(const char* label, float scale)
{
    return ImGui::CalcTextSize(label).x + 24.0f * scale;
}

// Compact labelled action used inside cards and output toolbars.
bool chip_btn(const char* id, const char* label, float scale, bool primary = false, bool danger = false,
              bool enabled = true)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImVec2 ts = ImGui::CalcTextSize(label);
    const float w = ts.x + 24.0f * scale;
    const float h = 28.0f * scale;
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered() && enabled;
    const float t = smooth_value(id, hovered ? 1.0f : 0.0f, 20.0f);
    const float round = h * 0.5f;

    if (primary && enabled)
    {
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), kAccentSubtle, round);
        dl->AddRect(p, ImVec2(p.x + w, p.y + h), kAccentBorder, round);
    }
    else if (danger && enabled)
    {
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h),
                          mix_color(IM_COL32(46, 16, 32, 255), IM_COL32(70, 24, 40, 255), t), round);
        dl->AddRect(p, ImVec2(p.x + w, p.y + h), with_alpha(kRed, 0.45f + 0.35f * t), round);
    }
    else
    {
        const ImU32 bg = enabled ? mix_color(kInputBg, kRaisedBg, t) : IM_COL32(14, 14, 14, 255);
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), bg, round);
        dl->AddRect(p, ImVec2(p.x + w, p.y + h), mix_color(kBorder, kAccentBorder, t), round);
    }

    const ImU32 fg = !enabled  ? kTextMuted
                     : primary ? kAccent
                     : danger  ? mix_color(kRed, IM_COL32(255, 160, 160, 255), t)
                               : mix_color(kTextSecondary, kTextPrimary, t);
    dl->AddText(ImVec2(p.x + (w - ts.x) * 0.5f, p.y + (h - ts.y) * 0.5f), fg, label);
    return clicked && enabled;
}

// Subtle square icon button with an outlined surface (refresh, etc.).
bool tile_icon_btn(const char* id, vec_icon icon, float size, float scale, const char* tip)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(size, size));
    const bool hovered = ImGui::IsItemHovered();
    const float t = smooth_value(id, hovered ? 1.0f : 0.0f, 20.0f);
    if (t > 0.01f)
    {
        dl->AddRectFilled(p, ImVec2(p.x + size, p.y + size), mix_color(kRaisedBg, kBgHover, t), 8.0f * scale);
        dl->AddRect(p, ImVec2(p.x + size, p.y + size), kBorder, 8.0f * scale);
    }
    draw_vec_icon(dl, icon, ImVec2(p.x + size * 0.5f, p.y + size * 0.5f), 15.0f * scale,
                  mix_color(kTextSecondary, kTextPrimary, t));
    if (hovered && tip && tip[0])
        ImGui::SetTooltip("%s", tip);
    return clicked;
}

float nav_btn_width(const char* label, float scale)
{
    return 12.0f * scale * 2.0f + 15.0f * scale + 6.0f * scale + ImGui::CalcTextSize(label).x;
}

bool nav_pill_btn(const char* id, bool atlas, int atlas_icon, vec_icon v_icon, const char* label, float height,
                  float scale, bool active)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float pad = 12.0f * scale;
    const float icon_sz = 15.0f * scale;
    const float gap = 6.0f * scale;
    const ImVec2 ts = ImGui::CalcTextSize(label);
    const float w = pad * 2.0f + icon_sz + gap + ts.x;
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, height));
    const bool hovered = ImGui::IsItemHovered();
    const float t = smooth_value(id, hovered && !active ? 1.0f : 0.0f, 18.0f);
    const ImU32 tint = active ? kTextPrimary : mix_color(kTextMuted, kTextSecondary, t);
    const ImU32 icon_col = active ? kTextPrimary : tint;
    const ImVec2 c(p.x + pad + icon_sz * 0.5f, p.y + height * 0.5f);
    if (atlas)
        draw_atlas_icon(atlas_icon, c, icon_sz, icon_col);
    else
        draw_vec_icon(dl, v_icon, c, icon_sz * 0.95f, icon_col);
    dl->AddText(ImVec2(p.x + pad + icon_sz + gap, p.y + (height - ts.y) * 0.5f), tint, label);
    return clicked;
}
struct tree_node_t
{
    int parent = -1;
    int depth = 0;
    std::vector<int> children;
    std::string name;
    std::string class_name;
    std::string path;     // unique internal key (clean path + instance id)
    std::string lua_path; // clean Luau path shown/copied by the UI
    uint64_t instance_id = 0;
    uintptr_t address = 0; // direct-memory scan only; used to materialize Lua refs lazily
    bool truncated = false;
};

struct tree_snapshot_t
{
    std::vector<tree_node_t> nodes;
    bool valid = false;
    bool truncated = false;
    std::string error;
    uint64_t fetched_tick = 0;
    uint64_t build_ms = 0;
    uint64_t generation = 0;
};

std::mutex g_tree_snapshot_mutex;
std::shared_ptr<const tree_snapshot_t> g_tree_snapshot;
std::atomic_bool g_tree_refresh_pending{false};
std::atomic_bool g_tree_force_refresh{false};
std::atomic_bool g_tree_memory_scan_running{false};
std::atomic_bool g_tree_scan_cancel{false};
std::thread g_tree_scan_thread;
// Join the scan worker on module teardown so the walk cannot keep reading
// addresses after the DLL's code is unmapped.
struct tree_scan_join_guard_t
{
    ~tree_scan_join_guard_t()
    {
        g_tree_scan_cancel.store(true, std::memory_order_release);
        if (g_tree_scan_thread.joinable())
            g_tree_scan_thread.join();
    }
};
tree_scan_join_guard_t g_tree_scan_join_guard;
std::atomic<uint64_t> g_explorer_refs_built_generation{0};
std::shared_ptr<tree_snapshot_t> g_tree_build_candidate;
int g_tree_step_ref = LUA_NOREF;
int g_tree_result_ref = LUA_NOREF;
int g_tree_refs_ref = LUA_NOREF;
lua_State* g_tree_step_owner = nullptr;
uint64_t g_tree_build_started_tick = 0;
int g_tree_parse_index = 1;
int g_tree_parse_count = 0;
bool g_tree_result_truncated = false;
uint64_t g_tree_lua_calls = 0;
uint64_t g_tree_lua_ms = 0;
uint64_t g_tree_parse_calls = 0;
uint64_t g_tree_parse_ms = 0;

// Instance references for the current snapshot live in the Lua registry as a
// table keyed by 1-based tree node id. The generation guards against callbacks
// resolving a node id against a newer tree.
char g_explorer_ref_key = 0;
char g_explorer_inst_state_key = 0;
std::atomic<uint64_t> g_explorer_generation{0};

struct prop_entry_t
{
    std::string name;
    std::string text;    // canonical Luau expression, used when editing
    std::string display; // friendly label shown in the pane (Dex-style)
    int kind = 0;        // 0 = readonly, 1 = expression, 2 = string expression, 3 = boolean
    bool bool_value = false;
};

struct props_snapshot_t
{
    uint64_t generation = 0;
    int node_id = -1;
    std::string path;
    bool valid = false;
    std::string error;
    uint64_t fetched_tick = 0;
    uint64_t serial = 0;
    std::vector<prop_entry_t> props;
};

std::mutex g_props_snapshot_mutex;
std::unordered_map<std::string, std::shared_ptr<const props_snapshot_t>> g_props_snapshots;
std::atomic_bool g_props_request_pending{false};
std::atomic<uint64_t> g_props_serial{0};

struct explorer_script_result_t
{
    std::string key;
    std::string tab_name;
    std::string source;
    std::string error;
    uint64_t tick = 0;
    bool cleanup_only = false;
};

struct script_viewer_window_t
{
    std::string title;
    std::string key;
    int id = 0;
    TextEditor editor;
    bool open = true;
    bool placed = false;
    bool focus = false;
    ImVec2 pos = ImVec2(0.0f, 0.0f);
    script_viewer_window_t(std::string t, std::string k, int window_id)
        : title(std::move(t)), key(std::move(k)), id(window_id)
    {
    }
};

std::vector<script_viewer_window_t> g_script_windows;
std::atomic<int> g_script_window_count{0};

// Floating Properties windows (one per instance).
struct property_window_t
{
    std::string path;
    std::string lua_path;
    int id = 0;
    bool open = true;
    bool placed = false;
    bool focus = false;
    ImVec2 pos = ImVec2(0.0f, 0.0f);
    char filter[64] = {};
    std::string owner;
    std::string active_key;
    std::unordered_map<std::string, std::string> buffers;
    std::unordered_map<std::string, bool> bool_overrides;
    std::unordered_set<std::string> expanded_props;
    uint64_t snapshot_seen = 0;
    uint64_t bool_click_tick = 0;
    uint64_t req_generation = 0;
    int req_node = -1;
    std::string req_path;
    uint64_t force_epoch_seen = 0;
    property_window_t(std::string p, int window_id) : path(std::move(p)), id(window_id) {}
};

std::vector<property_window_t> g_property_windows;
std::atomic<int> g_property_window_count{0};
std::atomic<uint64_t> g_props_force_epoch{0};

enum class editor_tool_t
{
    select = 0,
    move = 1,
    rotate = 2,
    scale = 3,
    none = 4
};

struct tool_overlay_state_t
{
    bool has_target = false;
    bool on_screen = false;
    bool picked = false;
    std::string full_name;
    std::string class_name;
    float sx = 0.0f;
    float sy = 0.0f;
    float ax[3] = {0.0f, 0.0f, 0.0f};
    float ay[3] = {0.0f, 0.0f, 0.0f};
    float ring_x[3][16] = {};
    float ring_y[3][16] = {};
    float world_len = 1.0f;
    uint64_t instance_id = 0;
};

editor_tool_t g_editor_tool = editor_tool_t::none;
char g_tool_selected_key = 0;
char g_tool_highlight_key = 0;
char g_tool_script_keys[6] = {};
std::mutex g_tool_state_mutex;
tool_overlay_state_t g_tool_state;
std::atomic_bool g_tool_poll_pending{false};
std::atomic_bool g_tool_select_pending{false};
std::atomic_bool g_tool_select_failed{false};
std::atomic<uint64_t> g_tool_selection_epoch{0};
std::mutex g_tool_pick_mutex;
std::string g_tool_pick_full_name;
uint64_t g_tool_pick_instance_id = 0;
uint64_t g_tool_pick_serial = 0;

std::atomic<bool> g_external_ui_mode{false};
std::atomic<int> g_external_tool_request{4};
std::mutex g_external_selected_mutex;
std::string g_external_selected_full;

std::mutex g_explorer_script_mutex;
std::deque<explorer_script_result_t> g_explorer_script_results;
std::unordered_set<std::string> g_explorer_decompiling;

std::shared_ptr<const tree_snapshot_t> tree_get_snapshot();

// A queued action can outlive the tree snapshot it was captured from (the
// explorer rescans every few seconds). Re-resolve the node by its stable path
// against the current snapshot instead of failing on a stale generation.
bool explorer_resolve_ref(uint64_t& generation, int& node_id, const std::string& path)
{
    auto snap = tree_get_snapshot();
    if (!snap || !snap->valid)
        return false;
    if (generation == snap->generation && node_id >= 0 && node_id < static_cast<int>(snap->nodes.size()) &&
        snap->nodes[node_id].path == path)
        return true;
    for (int i = 0; i < static_cast<int>(snap->nodes.size()); ++i)
    {
        if (snap->nodes[i].path == path)
        {
            generation = snap->generation;
            node_id = i;
            return true;
        }
    }
    return false;
}

uintptr_t explorer_safe_read_ptr(uintptr_t address) noexcept
{
    if (address < 0x10000 || address > 0x7FFFFFFFFFFFULL)
        return 0;
    __try
    {
        return *reinterpret_cast<const uintptr_t*>(address);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}

bool explorer_push_ref(lua_State* L, uint64_t generation, int node_id)
{
    if (generation == 0 || g_explorer_generation.load(std::memory_order_acquire) != generation)
        return false;
    lua_pushlightuserdata(L, &g_explorer_ref_key);
    lua_gettable(L, LUA_REGISTRYINDEX);
    bool fresh_table = !lua_istable(L, -1);
    if (!fresh_table && g_explorer_refs_built_generation.load(std::memory_order_acquire) != generation)
    {
        // The snapshot came from the direct-memory scanner, which cannot touch
        // the Lua VM from its worker thread; drop the previous generation's
        // refs instead of resolving node ids against stale userdata.
        lua_pop(L, 1);
        fresh_table = true;
    }
    int table_idx = -1;
    if (fresh_table)
    {
        lua_newtable(L);
        table_idx = lua_gettop(L);
        lua_pushlightuserdata(L, &g_explorer_ref_key);
        lua_pushvalue(L, -2);
        lua_settable(L, LUA_REGISTRYINDEX);
        g_explorer_refs_built_generation.store(generation, std::memory_order_release);
    }
    else
    {
        table_idx = lua_gettop(L);
    }
    lua_rawgeti(L, table_idx, node_id + 1);
    if (lua_isnil(L, -1))
    {
        lua_pop(L, 1);
        auto snap = tree_get_snapshot();
        if (!snap || !snap->valid || snap->generation != generation || node_id < 0 ||
            node_id >= static_cast<int>(snap->nodes.size()) || snap->nodes[node_id].address == 0)
        {
            lua_pop(L, 1);
            return false;
        }
        const tree_node_t& node = snap->nodes[node_id];
        // Reject an address that has been recycled between scan and action.
        const uintptr_t descriptor = explorer_safe_read_ptr(node.address + Offsets::Instance::ClassDescriptor);
        if (!descriptor)
        {
            lua_pop(L, 1);
            return false;
        }
        // A non-null descriptor is not enough: the slot can be reused by a new
        // instance of another class. Re-read the class name through the same
        // SEH-guarded path the scanner used and require it to match the snapshot.
        if (node.class_name.empty() || !explorer_verify_class(static_cast<uint64_t>(node.address), node.class_name))
        {
            lua_pop(L, 1);
            return false;
        }
        Roblox::PushInstance(L, reinterpret_cast<void*>(node.address));
        if (!lua_isuserdata(L, -1))
        {
            lua_pop(L, 2);
            return false;
        }
        lua_pushvalue(L, -1);
        lua_rawseti(L, table_idx, node_id + 1);
    }
    lua_remove(L, table_idx);
    return true;
}

bool explorer_is_script_class(const std::string& cls)
{
    return cls == "Script" || cls == "LocalScript" || cls == "ModuleScript";
}

bool explorer_is_script_container(const std::string& cls)
{
    return cls == "PlayerScripts" || cls == "StarterPlayerScripts" || cls == "CoreScripts";
}

std::string tree_lua_field(lua_State* L, int idx, const char* field)
{
    lua_getfield(L, idx, field);
    std::string out;
    if (lua_isstring(L, -1))
    {
        size_t len = 0;
        const char* str = lua_tolstring(L, -1, &len);
        if (str)
            out.assign(str, len);
    }
    lua_pop(L, 1);
    return out;
}

bool tree_is_identifier(const std::string& value)
{
    if (value.empty())
        return false;
    const unsigned char first = static_cast<unsigned char>(value[0]);
    if (!(std::isalpha(first) || first == '_'))
        return false;
    for (size_t i = 1; i < value.size(); ++i)
    {
        const unsigned char ch = static_cast<unsigned char>(value[i]);
        if (!(std::isalnum(ch) || ch == '_'))
            return false;
    }
    return true;
}

std::string tree_escape_name(const std::string& value)
{
    std::string out;
    out.reserve(value.size() + 4);
    for (char ch : value)
    {
        if (ch == '\\' || ch == '"')
            out.push_back('\\');
        out.push_back(ch);
    }
    return out;
}

std::string tree_child_path(const std::string& parent, const std::string& name, int depth)
{
    const std::string escaped = tree_escape_name(name);
    if (depth == 1)
        return "game:GetService(\"" + escaped + "\")";
    if (tree_is_identifier(name))
        return parent + "." + name;
    return parent + "[\"" + escaped + "\"]";
}

bool explorer_push_instance_state(lua_State* L)
{
    lua_pushlightuserdata(L, &g_explorer_inst_state_key);
    lua_gettable(L, LUA_REGISTRYINDEX);
    if (lua_istable(L, -1))
        return true;
    lua_pop(L, 1);
    lua_newtable(L); // state
    lua_newtable(L); // ids
    lua_newtable(L); // ids metatable
    lua_pushstring(L, "k");
    lua_setfield(L, -2, "__mode");
    lua_setmetatable(L, -2);
    lua_setfield(L, -2, "ids");
    lua_pushinteger(L, 1);
    lua_setfield(L, -2, "next_id");
    lua_pushlightuserdata(L, &g_explorer_inst_state_key);
    lua_pushvalue(L, -2);
    lua_settable(L, LUA_REGISTRYINDEX);
    return true;
}

static std::string tree_lua_error(lua_State* L, const char* fallback)
{
    if (!lua_isstring(L, -1))
        return fallback;
    size_t len = 0;
    const char* text = lua_tolstring(L, -1, &len);
    if (!text || len == 0)
        return fallback;
    return std::string(text, len);
}

void tree_reset_build(lua_State* L)
{
    if (L && g_tree_step_owner == L)
    {
        if (g_tree_step_ref != LUA_NOREF)
            lua_unref(L, g_tree_step_ref);
        if (g_tree_result_ref != LUA_NOREF)
            lua_unref(L, g_tree_result_ref);
        if (g_tree_refs_ref != LUA_NOREF)
            lua_unref(L, g_tree_refs_ref);
    }
    g_tree_step_ref = LUA_NOREF;
    g_tree_result_ref = LUA_NOREF;
    g_tree_refs_ref = LUA_NOREF;
    g_tree_step_owner = nullptr;
    g_tree_build_candidate.reset();
    g_tree_parse_index = 1;
    g_tree_parse_count = 0;
    g_tree_result_truncated = false;
    g_tree_lua_calls = 0;
    g_tree_lua_ms = 0;
    g_tree_parse_calls = 0;
    g_tree_parse_ms = 0;
}

void tree_publish_failure(lua_State* L, int top, const std::string& message)
{
    auto snap = std::make_shared<tree_snapshot_t>();
    snap->fetched_tick = g_tree_build_started_tick ? g_tree_build_started_tick : GetTickCount64();
    snap->build_ms = GetTickCount64() - snap->fetched_tick;
    snap->valid = false;
    snap->error = message.empty() ? "Explorer scan failed" : message;
    {
        std::lock_guard<std::mutex> lock(g_tree_snapshot_mutex);
        g_tree_snapshot = snap;
    }
    tree_reset_build(L);
    g_tree_refresh_pending.store(false);
    lua_settop(L, top);
}

void tree_step_lua(lua_State* L)
{
    const int top = lua_gettop(L);
    if (g_tree_step_owner != L)
    {
        g_tree_step_ref = LUA_NOREF;
        g_tree_result_ref = LUA_NOREF;
        g_tree_refs_ref = LUA_NOREF;
        g_tree_step_owner = nullptr;
        g_tree_build_candidate.reset();
        g_tree_parse_index = 1;
        g_tree_parse_count = 0;
        g_tree_result_truncated = false;
    }

    auto queue_next = []()
    {
        if (g_tree_refresh_pending.load(std::memory_order_acquire))
            module::core::graphics::ui::c_ui::queue_callback([](lua_State* next) { tree_step_lua(next); });
    };

    if (g_tree_result_ref == LUA_NOREF)
    {
        if (g_tree_step_ref == LUA_NOREF)
        {
            g_tree_build_candidate = std::make_shared<tree_snapshot_t>();
            g_tree_build_started_tick = GetTickCount64();
            g_tree_build_candidate->fetched_tick = g_tree_build_started_tick;

            lua_getglobal(L, "loadstring");
            if (!lua_isfunction(L, -1))
            {
                tree_publish_failure(L, top, "loadstring is unavailable");
                return;
            }
            const std::string& explorerSource = EmbeddedScripts::Get(EmbeddedScripts::Id::UiExplorer);
            lua_pushlstring(L, explorerSource.data(), explorerSource.size());
            lua_pushstring(L, "explorer_snapshot");
            if (lua_pcall(L, 2, 1, 0) != LUA_OK)
            {
                std::string message = tree_lua_error(L, "Explorer script failed to compile");
                tree_publish_failure(L, top, message);
                return;
            }
            if (!lua_isfunction(L, -1))
            {
                tree_publish_failure(L, top, "Explorer script did not compile");
                return;
            }
            explorer_push_instance_state(L);
            if (lua_pcall(L, 1, 1, 0) != LUA_OK)
            {
                std::string message = tree_lua_error(L, "Explorer scan failed");
                tree_publish_failure(L, top, message);
                return;
            }
            if (!lua_isfunction(L, -1))
            {
                tree_publish_failure(L, top, "Explorer script returned no step function");
                return;
            }
            g_tree_step_ref = lua_ref(L, -1);
            g_tree_step_owner = L;
            lua_settop(L, top);
        }

        const auto lua_started = std::chrono::steady_clock::now();
        ++g_tree_lua_calls;
        lua_getref(L, g_tree_step_ref);
        if (lua_pcall(L, 0, 2, 0) != LUA_OK)
        {
            std::string message = tree_lua_error(L, "Explorer scan failed");
            tree_publish_failure(L, top, message);
            return;
        }

        if (lua_isnil(L, -2))
        {
            lua_settop(L, top);
            queue_next();
            return;
        }

        if (!lua_istable(L, -2))
        {
            tree_publish_failure(L, top, "Explorer script returned no table");
            return;
        }

        g_tree_lua_ms += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - lua_started)
                .count());
        lua_pushvalue(L, -2);
        g_tree_result_ref = lua_ref(L, -1);
        lua_pop(L, 1);
        g_tree_result_truncated = lua_toboolean(L, -1) != 0;
        lua_newtable(L);
        g_tree_refs_ref = lua_ref(L, -1);
        lua_pop(L, 1);
        lua_settop(L, top);
        if (g_tree_step_ref != LUA_NOREF)
        {
            lua_unref(L, g_tree_step_ref);
            g_tree_step_ref = LUA_NOREF;
        }
        if (!g_tree_build_candidate)
            g_tree_build_candidate = std::make_shared<tree_snapshot_t>();
        g_tree_parse_index = 1;
        g_tree_step_owner = L;
        lua_getref(L, g_tree_result_ref);
        g_tree_parse_count = static_cast<int>(lua_objlen(L, -1));
        lua_pop(L, 1);
        if (g_tree_build_candidate->fetched_tick == 0)
            g_tree_build_candidate->fetched_tick = GetTickCount64();
        g_tree_build_candidate->nodes.reserve(static_cast<size_t>(g_tree_parse_count));
    }

    lua_getref(L, g_tree_result_ref);
    const int table_idx = lua_gettop(L);
    lua_getref(L, g_tree_refs_ref);
    const int refs_idx = lua_gettop(L);
    auto snap = g_tree_build_candidate ? g_tree_build_candidate : std::make_shared<tree_snapshot_t>();
    const auto read_field = [&](int item_idx, int field_idx) -> std::string
    {
        lua_rawgeti(L, item_idx, field_idx);
        std::string value;
        if (lua_isstring(L, -1))
        {
            size_t len = 0;
            const char* str = lua_tolstring(L, -1, &len);
            if (str)
                value.assign(str, len);
        }
        lua_pop(L, 1);
        return value;
    };

    const auto parse_started = std::chrono::steady_clock::now();
    ++g_tree_parse_calls;
    while (g_tree_parse_index <= g_tree_parse_count)
    {
        const int i = g_tree_parse_index;
        lua_rawgeti(L, table_idx, i);
        if (!lua_istable(L, -1))
        {
            lua_pop(L, 1);
            g_tree_parse_index = i + 1;
            continue;
        }
        const int item_idx = lua_gettop(L);
        tree_node_t node;
        node.name = read_field(item_idx, 1);
        node.class_name = read_field(item_idx, 2);
        lua_rawgeti(L, item_idx, 3);
        const int parent_out = lua_isnumber(L, -1) ? static_cast<int>(lua_tointeger(L, -1)) : 0;
        lua_pop(L, 1);
        lua_rawgeti(L, item_idx, 5);
        node.instance_id = lua_isnumber(L, -1) ? static_cast<uint64_t>(lua_tointeger(L, -1)) : 0;
        lua_pop(L, 1);
        if (node.instance_id == 0)
            node.instance_id = 0x40000000ull + static_cast<uint64_t>(i);
        if (node.name.empty())
            node.name = node.class_name.empty() ? "Instance" : node.class_name;
        if (parent_out > 0 && parent_out - 1 < static_cast<int>(snap->nodes.size()))
        {
            node.parent = parent_out - 1;
            node.depth = snap->nodes[node.parent].depth + 1;
            node.lua_path = tree_child_path(snap->nodes[node.parent].lua_path, node.name, node.depth);
        }
        else
        {
            node.parent = -1;
            node.depth = 0;
            node.lua_path = (i == 1) ? "game" : node.name;
        }
        node.path = node.lua_path + "#" + std::to_string(node.instance_id);
        const int node_id = static_cast<int>(snap->nodes.size());
        snap->nodes.push_back(std::move(node));
        if (snap->nodes[node_id].parent >= 0)
            snap->nodes[snap->nodes[node_id].parent].children.push_back(node_id);
        lua_rawgeti(L, item_idx, 4);
        if (!lua_isnil(L, -1))
            lua_rawseti(L, refs_idx, node_id + 1);
        else
            lua_pop(L, 1);
        lua_pop(L, 1);
        g_tree_parse_index = i + 1;
        if ((i % 16) == 0)
        {
            const auto elapsed =
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - parse_started)
                    .count();
            // Share the game thread with the Lua scan (3ms) so the Explorer
            // snapshot lands quickly without a multi-frame freeze.
            if (elapsed >= 2500)
                break;
        }
    }
    g_tree_parse_ms += static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - parse_started)
            .count() /
        1000);
    lua_settop(L, top);
    if (g_tree_parse_index <= g_tree_parse_count)
    {
        queue_next();
        return;
    }

    lua_getref(L, g_tree_refs_ref);
    lua_pushlightuserdata(L, &g_explorer_ref_key);
    lua_pushvalue(L, -2);
    lua_settable(L, LUA_REGISTRYINDEX);
    lua_pop(L, 1);
    snap->truncated = g_tree_result_truncated;
    const uint64_t generation = g_explorer_generation.load(std::memory_order_relaxed) + 1;
    g_explorer_generation.store(generation, std::memory_order_release);
    g_explorer_refs_built_generation.store(generation, std::memory_order_release);
    snap->generation = generation;
    snap->valid = true;
    snap->build_ms = GetTickCount64() - g_tree_build_started_tick;
    LOG_INFO("Explorer",
             "snapshot ready: nodes=%zu build_ms=%llu lua_calls=%llu lua_ms=%llu parse_calls=%llu parse_ms=%llu "
             "truncated=%d",
             snap->nodes.size(), static_cast<unsigned long long>(snap->build_ms),
             static_cast<unsigned long long>(g_tree_lua_calls), static_cast<unsigned long long>(g_tree_lua_ms),
             static_cast<unsigned long long>(g_tree_parse_calls), static_cast<unsigned long long>(g_tree_parse_ms),
             snap->truncated ? 1 : 0);
    {
        std::lock_guard<std::mutex> lock(g_tree_snapshot_mutex);
        g_tree_snapshot = snap;
    }
    tree_reset_build(L);
    g_tree_refresh_pending.store(false);
    lua_settop(L, top);
}

void tree_publish_memory_scan(const explorer_scan_result_t& scan, uint64_t started_tick)
{
    auto snap = std::make_shared<tree_snapshot_t>();
    snap->nodes.reserve(scan.nodes.size());
    for (size_t i = 0; i < scan.nodes.size(); ++i)
    {
        const explorer_scan_node_t& src = scan.nodes[i];
        tree_node_t node;
        node.name = src.name;
        node.class_name = src.class_name;
        node.address = static_cast<uintptr_t>(src.address);
        node.instance_id = src.address;
        node.parent = src.parent;
        if (src.parent >= 0 && static_cast<size_t>(src.parent) < snap->nodes.size())
        {
            node.depth = snap->nodes[src.parent].depth + 1;
            node.lua_path = tree_child_path(snap->nodes[src.parent].lua_path, node.name, node.depth);
        }
        else
        {
            node.parent = -1;
            node.depth = 0;
            node.lua_path = (i == 0) ? "game" : node.name;
        }
        node.path = node.lua_path + "#" + std::to_string(node.instance_id);
        const int node_id = static_cast<int>(snap->nodes.size());
        snap->nodes.push_back(std::move(node));
        if (snap->nodes[node_id].parent >= 0)
            snap->nodes[snap->nodes[node_id].parent].children.push_back(node_id);
    }
    snap->truncated = scan.truncated;
    snap->fetched_tick = started_tick;
    snap->build_ms = GetTickCount64() - started_tick;
    const uint64_t generation = g_explorer_generation.load(std::memory_order_relaxed) + 1;
    g_explorer_generation.store(generation, std::memory_order_release);
    snap->generation = generation;
    snap->valid = true;
    LOG_INFO("Explorer", "memory snapshot ready: nodes=%zu build_ms=%llu name_kind=%d name_off=0x%llX truncated=%d",
             snap->nodes.size(), static_cast<unsigned long long>(snap->build_ms), scan.name_kind,
             static_cast<unsigned long long>(scan.name_offset), snap->truncated ? 1 : 0);
    {
        std::string sample;
        const size_t sampleCount = snap->nodes.size() < 8 ? snap->nodes.size() : 8;
        for (size_t i = 0; i < sampleCount; ++i)
        {
            if (i > 0)
                sample += ", ";
            sample += snap->nodes[i].class_name;
            sample += ":";
            sample += snap->nodes[i].name;
        }
        LOG_INFO("Explorer", "memory snapshot sample: %s", sample.c_str());
    }
    {
        std::lock_guard<std::mutex> lock(g_tree_snapshot_mutex);
        g_tree_snapshot = snap;
    }
    g_tree_refresh_pending.store(false, std::memory_order_release);
}

void tree_request_refresh()
{
    if (g_tree_refresh_pending.exchange(true))
        return;
    if (g_tree_memory_scan_running.exchange(true))
        return;
    // Reap the previous worker before starting a new one instead of detaching
    // threads that can outlive the module or race a new scan.
    if (g_tree_scan_thread.joinable())
        g_tree_scan_thread.join();
    g_tree_scan_cancel.store(false, std::memory_order_release);
    g_tree_scan_thread = std::thread(
        []()
        {
            const uint64_t started = GetTickCount64();
            explorer_scan_result_t scan = explorer_scan_datamodel(25000, &g_tree_scan_cancel);
            if (g_tree_scan_cancel.load(std::memory_order_acquire))
            {
                g_tree_memory_scan_running.store(false, std::memory_order_release);
                return;
            }
            if (!scan.ok)
            {
                g_tree_memory_scan_running.store(false, std::memory_order_release);
                // Offset probe failed for this client build: keep the pending
                // flag set so the Lua scanner can run its multi-frame path.
                module::core::graphics::ui::c_ui::queue_callback([](lua_State* L) { tree_step_lua(L); });
                return;
            }
            tree_publish_memory_scan(scan, started);
            g_tree_memory_scan_running.store(false, std::memory_order_release);
        });
}

std::shared_ptr<const tree_snapshot_t> tree_get_snapshot()
{
    std::lock_guard<std::mutex> lock(g_tree_snapshot_mutex);
    return g_tree_snapshot;
}

int explorer_input_text_resize(ImGuiInputTextCallbackData* data)
{
    if (data->EventFlag == ImGuiInputTextFlags_CallbackResize)
    {
        auto* str = static_cast<std::string*>(data->UserData);
        str->resize(static_cast<size_t>(data->BufTextLen));
        data->Buf = str->data();
    }
    return 0;
}

bool explorer_input_text(const char* label, std::string* str, ImGuiInputTextFlags flags = 0)
{
    return ImGui::InputText(label, str->data(), str->capacity() + 1, flags | ImGuiInputTextFlags_CallbackResize,
                            explorer_input_text_resize, str);
}

// The property display for a Color3 is "#RRGGBB"; anything else is plain text.
bool explorer_hex_color(const std::string& text, ImU32* out, unsigned* rgb = nullptr)
{
    if (text.size() != 7 || text[0] != '#')
        return false;
    unsigned r = 0, g = 0, b = 0;
    if (sscanf_s(text.c_str() + 1, "%2x%2x%2x", &r, &g, &b) != 3)
        return false;
    *out = IM_COL32(r, g, b, 255);
    if (rgb)
    {
        rgb[0] = r;
        rgb[1] = g;
        rgb[2] = b;
    }
    return true;
}

int explorer_setfield_lua(lua_State* L)
{
    const char* property = lua_tostring(L, 2);
    if (!property)
    {
        lua_pushstring(L, "invalid property name");
        lua_error(L);
        return 0;
    }
    lua_setfield(L, 1, property);
    return 0;
}

int explorer_collect_props_lua(lua_State* L)
{
    auto* out = static_cast<props_snapshot_t*>(lua_touserdata(L, lua_upvalueindex(1)));
    if (!out)
        return 0;

    // Embedded Lua source: EmbeddedScripts::Id::UiProperties

    const int top = lua_gettop(L);
    if (!explorer_push_ref(L, out->generation, out->node_id))
    {
        out->valid = false;
        out->error = "Instance is no longer available";
        lua_settop(L, top);
        return 0;
    }
    const int inst_idx = lua_gettop(L);

    lua_getglobal(L, "loadstring");
    if (!lua_isfunction(L, -1))
    {
        out->valid = false;
        out->error = "loadstring is unavailable";
        lua_settop(L, top);
        return 0;
    }
    const std::string& propertiesSource = EmbeddedScripts::Get(EmbeddedScripts::Id::UiProperties);
    lua_pushlstring(L, propertiesSource.data(), propertiesSource.size());
    lua_pushstring(L, "explorer_properties");
    if (lua_pcall(L, 2, 1, 0) != LUA_OK)
    {
        const char* err = lua_tostring(L, -1);
        out->valid = false;
        out->error = err ? err : "Property script failed to compile";
        lua_settop(L, top);
        return 0;
    }
    if (!lua_isfunction(L, -1))
    {
        out->valid = false;
        out->error = "Property script did not compile";
        lua_settop(L, top);
        return 0;
    }
    lua_pushvalue(L, inst_idx);
    if (lua_pcall(L, 1, 1, 0) != LUA_OK)
    {
        const char* err = lua_tostring(L, -1);
        out->valid = false;
        out->error = err ? err : "Property scan failed";
        lua_settop(L, top);
        return 0;
    }
    if (!lua_istable(L, -1))
    {
        out->valid = false;
        out->error = "Property scan returned no table";
        lua_settop(L, top);
        return 0;
    }

    const int table_idx = lua_gettop(L);
    const int count = static_cast<int>(lua_objlen(L, table_idx));
    out->props.reserve(static_cast<size_t>(count));
    for (int i = 1; i <= count; ++i)
    {
        lua_rawgeti(L, table_idx, i);
        if (!lua_istable(L, -1))
        {
            lua_pop(L, 1);
            continue;
        }
        prop_entry_t entry;

        lua_rawgeti(L, -1, 1);
        if (lua_isstring(L, -1))
        {
            size_t len = 0;
            const char* text = lua_tolstring(L, -1, &len);
            if (text)
                entry.name.assign(text, len);
        }
        lua_pop(L, 1);

        lua_rawgeti(L, -1, 2);
        if (lua_isstring(L, -1))
        {
            size_t len = 0;
            const char* text = lua_tolstring(L, -1, &len);
            if (text)
                entry.text.assign(text, len);
        }
        lua_pop(L, 1);

        lua_rawgeti(L, -1, 3);
        entry.kind = lua_isnumber(L, -1) ? static_cast<int>(lua_tointeger(L, -1)) : 0;
        lua_pop(L, 1);

        lua_rawgeti(L, -1, 4);
        entry.bool_value = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);

        lua_rawgeti(L, -1, 5);
        if (lua_isstring(L, -1))
        {
            size_t len = 0;
            const char* text = lua_tolstring(L, -1, &len);
            if (text)
                entry.display.assign(text, len);
        }
        lua_pop(L, 1);
        if (entry.display.empty())
            entry.display = entry.text;

        if (!entry.name.empty())
            out->props.push_back(std::move(entry));
        lua_pop(L, 1);
    }

    out->valid = true;
    out->fetched_tick = GetTickCount64();
    out->serial = g_props_serial.fetch_add(1, std::memory_order_relaxed) + 1;
    lua_settop(L, top);
    return 0;
}

void props_request_refresh(uint64_t generation, int node_id, std::string path)
{
    if (g_props_request_pending.exchange(true))
        return;
    module::core::graphics::ui::c_ui::queue_callback(
        [generation, node_id, path = std::move(path)](lua_State* L)
        {
            auto out = std::make_shared<props_snapshot_t>();
            out->generation = generation;
            out->node_id = node_id;
            out->path = path;
            const int top = lua_gettop(L);
            lua_pushlightuserdata(L, out.get());
            lua_pushcclosure(L, explorer_collect_props_lua, ("explorer_props"), 1);
            if (lua_pcall(L, 0, 0, 0) != LUA_OK)
            {
                const char* err = lua_tostring(L, -1);
                out->valid = false;
                out->error = err ? err : "Property scan failed";
                lua_pop(L, 1);
            }
            lua_settop(L, top);
            {
                std::lock_guard<std::mutex> lock(g_props_snapshot_mutex);
                g_props_snapshots[out->path] = out;
            }
            g_props_request_pending.store(false, std::memory_order_release);
        });
}

std::shared_ptr<const props_snapshot_t> props_get_snapshot(const std::string& path)
{
    std::lock_guard<std::mutex> lock(g_props_snapshot_mutex);
    auto it = g_props_snapshots.find(path);
    return it == g_props_snapshots.end() ? nullptr : it->second;
}

void explorer_queue_set_property(uint64_t generation, int node_id, std::string path, std::string name, std::string text,
                                 int kind, bool bool_value)
{
    module::core::graphics::ui::c_ui::queue_callback(
        [generation, node_id, path = std::move(path), name = std::move(name), text = std::move(text), kind,
         bool_value](lua_State* L)
        {
            const int top = lua_gettop(L);
            uint64_t gen = generation;
            int node = node_id;
            if (!explorer_resolve_ref(gen, node, path) || !explorer_push_ref(L, gen, node))
            {
                module::core::graphics::ui::c_ui::queue_toast("Explorer", "Instance is no longer available");
                lua_settop(L, top);
                return;
            }
            const int inst_idx = lua_gettop(L);
            int val_idx = 0;
            if (kind == 3)
            {
                lua_pushboolean(L, bool_value ? 1 : 0);
                val_idx = lua_gettop(L);
            }
            else
            {
                bool got = false;
                lua_getglobal(L, "loadstring");
                if (lua_isfunction(L, -1))
                {
                    const std::string expr = "return " + text;
                    lua_pushlstring(L, expr.c_str(), expr.size());
                    lua_pushstring(L, "explorer_prop_value");
                    if (lua_pcall(L, 2, 1, 0) == LUA_OK && lua_isfunction(L, -1))
                    {
                        if (lua_pcall(L, 0, 1, 0) == LUA_OK)
                        {
                            val_idx = lua_gettop(L);
                            got = true;
                        }
                        else
                        {
                            lua_pop(L, 1);
                        }
                    }
                    else
                    {
                        lua_pop(L, 1);
                    }
                }
                else
                {
                    lua_pop(L, 1);
                }
                if (!got)
                {
                    lua_settop(L, inst_idx);
                    if (kind == 2)
                    {
                        lua_pushlstring(L, text.c_str(), text.size());
                        val_idx = lua_gettop(L);
                    }
                    else
                    {
                        module::core::graphics::ui::c_ui::queue_toast("Explorer", "Invalid value for " + name);
                        lua_settop(L, top);
                        return;
                    }
                }
            }

            bool setter_ok = false;
            std::string set_error;
            lua_getglobal(L, "loadstring");
            if (!lua_isfunction(L, -1))
            {
                lua_pop(L, 1);
                set_error = "loadstring is unavailable";
            }
            else
            {
                static const char* kSetPropertyScript = "local inst, prop, value = ...\ninst[prop] = value";
                lua_pushlstring(L, kSetPropertyScript, strlen(kSetPropertyScript));
                lua_pushstring(L, "explorer_set_property");
                if (lua_pcall(L, 2, 1, 0) != LUA_OK || !lua_isfunction(L, -1))
                {
                    const char* err = lua_tostring(L, -1);
                    if (err && *err)
                        set_error = err;
                    lua_pop(L, 1);
                }
                else
                {
                    lua_pushvalue(L, inst_idx);
                    lua_pushlstring(L, name.c_str(), name.size());
                    lua_pushvalue(L, val_idx);
                    if (lua_pcall(L, 3, 0, 0) == LUA_OK)
                    {
                        setter_ok = true;
                    }
                    else
                    {
                        const char* err = lua_tostring(L, -1);
                        if (err && *err)
                            set_error = err;
                        lua_pop(L, 1);
                    }
                }
            }
            if (setter_ok)
            {
                module::core::graphics::ui::c_ui::queue_toast("Explorer", "Updated " + name);
                if (name == "Name" || name == "Parent")
                    g_tree_force_refresh.store(true);
            }
            else
            {
                std::string message = "Failed to set " + name;
                if (!set_error.empty())
                    message += ": " + set_error;
                module::core::graphics::ui::c_ui::queue_toast("Explorer", message);
            }
            g_props_force_epoch.fetch_add(1, std::memory_order_relaxed);
            lua_settop(L, top);
        });
}

void explorer_queue_delete(uint64_t generation, int node_id, std::string name)
{
    module::core::graphics::ui::c_ui::queue_callback(
        [generation, node_id, name = std::move(name)](lua_State* L)
        {
            const int top = lua_gettop(L);
            if (!explorer_push_ref(L, generation, node_id))
            {
                module::core::graphics::ui::c_ui::queue_toast("Explorer", "Instance is no longer available");
                lua_settop(L, top);
                return;
            }
            const int inst_idx = lua_gettop(L);
            lua_getglobal(L, "loadstring");
            if (!lua_isfunction(L, -1))
            {
                lua_pop(L, 1);
                module::core::graphics::ui::c_ui::queue_toast("Explorer", "loadstring is unavailable");
                lua_settop(L, top);
                return;
            }
            static const char* kDestroyScript = "local inst = ...\nif inst then inst:Destroy() end";
            lua_pushlstring(L, kDestroyScript, strlen(kDestroyScript));
            lua_pushstring(L, "explorer_destroy");
            if (lua_pcall(L, 2, 1, 0) != LUA_OK || !lua_isfunction(L, -1))
            {
                const char* err = lua_tostring(L, -1);
                std::string message = "Failed to delete " + name;
                if (err && *err)
                    message += ": " + std::string(err);
                lua_pop(L, 1);
                lua_settop(L, top);
                module::core::graphics::ui::c_ui::queue_toast("Explorer", message);
                return;
            }
            lua_pushvalue(L, inst_idx);
            if (lua_pcall(L, 1, 0, 0) == LUA_OK)
            {
                module::core::graphics::ui::c_ui::queue_toast("Explorer", "Deleted " + name);
                g_tree_force_refresh.store(true);
            }
            else
            {
                const char* err = lua_tostring(L, -1);
                std::string message = "Failed to delete " + name;
                if (err && *err)
                    message += ": " + std::string(err);
                module::core::graphics::ui::c_ui::queue_toast("Explorer", message);
            }
            lua_settop(L, top);
        });
}

// Embedded Lua source: EmbeddedScripts::Id::UiToolHelpers

const char* kToolPollBody = "local inst = ...\nreturn make_state(inst)";

const char* kToolMoveAxisBody = "local inst, axis, delta = ...\n"
                                "local cf = get_cf(inst)\n"
                                "if not cf then return { has_target = false } end\n"
                                "local off\n"
                                "if axis == 1 then off = Vector3.new(delta, 0, 0)\n"
                                "elseif axis == 2 then off = Vector3.new(0, delta, 0)\n"
                                "else off = Vector3.new(0, 0, delta) end\n"
                                "set_cf(inst, CFrame.new(cf.Position + off) * (cf - cf.Position))\n"
                                "return make_state(inst)";

const char* kToolMovePlaneBody = "local inst, dx, dy = ...\n"
                                 "local cf = get_cf(inst)\n"
                                 "local cam = get_cam()\n"
                                 "if not cf or not cam then return { has_target = false } end\n"
                                 "local dist = (cf.Position - cam.CFrame.Position).Magnitude\n"
                                 "local vh = 1080\n"
                                 "local okv, vs = pcall(function() return cam.ViewportSize end)\n"
                                 "if okv and vs and vs.Y > 0 then vh = vs.Y end\n"
                                 "local fov = math.rad(cam.FieldOfView or 70)\n"
                                 "local wpp = 2 * math.tan(fov * 0.5) * dist / vh\n"
                                 "local off = cam.CFrame.RightVector * (dx * wpp) + cam.CFrame.UpVector * (-dy * wpp)\n"
                                 "set_cf(inst, CFrame.new(cf.Position + off) * (cf - cf.Position))\n"
                                 "return make_state(inst)";

const char* kToolRotateBody = "local inst, axis, angle = ...\n"
                              "local cf = get_cf(inst)\n"
                              "if not cf then return { has_target = false } end\n"
                              "local pos = cf.Position\n"
                              "local rot\n"
                              "if axis == 1 then rot = CFrame.Angles(-angle, 0, 0)\n"
                              "elseif axis == 2 then rot = CFrame.Angles(0, -angle, 0)\n"
                              "else rot = CFrame.Angles(0, 0, angle) end\n"
                              "set_cf(inst, CFrame.new(pos) * rot * (cf - pos))\n"
                              "return make_state(inst)";

const char* kToolScaleBody =
    "local inst, axis, factor = ...\n"
    "local ok, size = pcall(function() return inst.Size end)\n"
    "if ok and typeof(size) == 'Vector3' then\n"
    "    local sx, sy, sz = size.X, size.Y, size.Z\n"
    "    if axis == 1 then sx = sx * factor elseif axis == 2 then sy = sy * factor else sz = sz * factor end\n"
    "    pcall(function() inst.Size = Vector3.new(math.max(0.05, sx), math.max(0.05, sy), math.max(0.05, sz)) end)\n"
    "end\n"
    "return make_state(inst)";

// Embedded Lua source: EmbeddedScripts::Id::UiToolPick

bool tool_push_selected(lua_State* L)
{
    lua_pushlightuserdata(L, &g_tool_selected_key);
    lua_gettable(L, LUA_REGISTRYINDEX);
    if (lua_type(L, -1) != LUA_TUSERDATA)
    {
        lua_pop(L, 1);
        return false;
    }
    return true;
}

void tool_store_selected(lua_State* L, int idx)
{
    idx = lua_absindex(L, idx);
    lua_pushlightuserdata(L, &g_tool_selected_key);
    lua_pushvalue(L, idx);
    lua_settable(L, LUA_REGISTRYINDEX);
}

void tool_clear_highlight(lua_State* L)
{
    const int top = lua_gettop(L);
    lua_pushlightuserdata(L, &g_tool_highlight_key);
    lua_gettable(L, LUA_REGISTRYINDEX);
    if (lua_type(L, -1) == LUA_TUSERDATA)
    {
        lua_getfield(L, -1, "Destroy");
        if (lua_isfunction(L, -1))
        {
            lua_pushvalue(L, -2);
            lua_pcall(L, 1, 0, 0);
        }
        else
        {
            lua_pop(L, 1);
        }
    }
    lua_pushlightuserdata(L, &g_tool_highlight_key);
    lua_pushnil(L);
    lua_settable(L, LUA_REGISTRYINDEX);
    lua_settop(L, top);
}

void tool_apply_highlight(lua_State* L, int inst_idx)
{
    tool_clear_highlight(L);
    const int top = lua_gettop(L);
    inst_idx = lua_absindex(L, inst_idx);
    static const char* kHighlightScript =
        "local inst = ...\n"
        "local ok, hl = pcall(function()\n"
        "    local h = Instance.new('Highlight')\n"
        "    h.Name = 'SherSploittSelection'\n"
        "    h.Adornee = inst\n"
        "    h.FillColor = Color3.fromRGB(85, 150, 255)\n"
        "    h.FillTransparency = 0.72\n"
        "    h.OutlineColor = Color3.fromRGB(130, 200, 255)\n"
        "    h.OutlineTransparency = 0\n"
        "    pcall(function() h.DepthMode = Enum.HighlightDepthMode.AlwaysOnTop end)\n"
        "    h.Parent = workspace\n"
        "    return h\n"
        "end)\n"
        "if ok then return hl end\n"
        "return nil\n";
    lua_getglobal(L, "loadstring");
    if (!lua_isfunction(L, -1))
    {
        lua_settop(L, top);
        return;
    }
    lua_pushlstring(L, kHighlightScript, strlen(kHighlightScript));
    lua_pushstring(L, "orion_highlight");
    if (lua_pcall(L, 2, 1, 0) != LUA_OK || !lua_isfunction(L, -1))
    {
        lua_settop(L, top);
        return;
    }
    lua_pushvalue(L, inst_idx);
    if (lua_pcall(L, 1, 1, 0) != LUA_OK || lua_type(L, -1) != LUA_TUSERDATA)
    {
        lua_settop(L, top);
        return;
    }
    lua_pushlightuserdata(L, &g_tool_highlight_key);
    lua_pushvalue(L, -2);
    lua_settable(L, LUA_REGISTRYINDEX);
    lua_settop(L, top);
}

bool tool_load_script(lua_State* L, int script_id, const char* body)
{
    const int top = lua_gettop(L);
    lua_pushlightuserdata(L, &g_tool_script_keys[script_id]);
    lua_gettable(L, LUA_REGISTRYINDEX);
    if (lua_isfunction(L, -1))
        return true;
    lua_settop(L, top);

    const std::string source = EmbeddedScripts::Get(EmbeddedScripts::Id::UiToolHelpers) + body;
    lua_getglobal(L, "loadstring");
    if (!lua_isfunction(L, -1))
    {
        lua_settop(L, top);
        return false;
    }
    lua_pushlstring(L, source.data(), source.size());
    lua_pushstring(L, "orion_tool");
    if (lua_pcall(L, 2, 1, 0) != LUA_OK)
    {
        lua_settop(L, top);
        return false;
    }
    if (!lua_isfunction(L, -1))
    {
        lua_settop(L, top);
        return false;
    }
    // Cache the compiled chunk in the registry keyed by script slot.
    lua_pushlightuserdata(L, &g_tool_script_keys[script_id]);
    lua_pushvalue(L, -2);
    lua_settable(L, LUA_REGISTRYINDEX);
    return true;
}

void tool_read_state(lua_State* L, int idx, tool_overlay_state_t& out)
{
    idx = lua_absindex(L, idx);
    auto get_bool = [&](const char* field) -> bool
    {
        lua_getfield(L, idx, field);
        const bool value = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        return value;
    };
    auto get_num = [&](const char* field, float def = 0.0f) -> float
    {
        lua_getfield(L, idx, field);
        const float value = lua_isnumber(L, -1) ? static_cast<float>(lua_tonumber(L, -1)) : def;
        lua_pop(L, 1);
        return value;
    };
    auto get_str = [&](const char* field) -> std::string
    {
        lua_getfield(L, idx, field);
        std::string value;
        if (lua_isstring(L, -1))
        {
            size_t len = 0;
            const char* str = lua_tolstring(L, -1, &len);
            if (str)
                value.assign(str, len);
        }
        lua_pop(L, 1);
        return value;
    };
    out.has_target = get_bool("has_target");
    out.picked = get_bool("picked");
    out.on_screen = get_bool("on");
    out.sx = get_num("sx");
    out.sy = get_num("sy");
    out.ax[0] = get_num("x1");
    out.ay[0] = get_num("y1");
    out.ax[1] = get_num("x2");
    out.ay[1] = get_num("y2");
    out.ax[2] = get_num("x3");
    out.ay[2] = get_num("y3");
    out.world_len = get_num("world_len", 1.0f);
    out.full_name = get_str("full_name");
    out.class_name = get_str("class_name");
    lua_getfield(L, idx, "instance_id");
    out.instance_id = lua_isnumber(L, -1) ? static_cast<uint64_t>(lua_tointeger(L, -1)) : 0;
    lua_pop(L, 1);
    for (int a = 0; a < 3; ++a)
        for (int i = 0; i < 16; ++i)
        {
            out.ring_x[a][i] = 0.0f;
            out.ring_y[a][i] = 0.0f;
        }
    auto read_rings = [&](const char* field, float (&dest)[3][16])
    {
        lua_getfield(L, idx, field);
        if (lua_istable(L, -1))
        {
            const int table_idx = lua_gettop(L);
            for (int a = 0; a < 3; ++a)
            {
                lua_rawgeti(L, table_idx, a + 1);
                if (lua_istable(L, -1))
                {
                    const int axis_idx = lua_gettop(L);
                    for (int i = 0; i < 16; ++i)
                    {
                        lua_rawgeti(L, axis_idx, i + 1);
                        if (lua_isnumber(L, -1))
                            dest[a][i] = static_cast<float>(lua_tonumber(L, -1));
                        lua_pop(L, 1);
                    }
                }
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);
    };
    read_rings("ring_x", out.ring_x);
    read_rings("ring_y", out.ring_y);
}

void tool_store_state(const tool_overlay_state_t& st)
{
    std::lock_guard<std::mutex> lock(g_tool_state_mutex);
    g_tool_state = st;
}

void tool_queue_clear_selection()
{
    const uint64_t token = g_tool_selection_epoch.fetch_add(1, std::memory_order_relaxed) + 1;
    {
        tool_overlay_state_t empty;
        tool_store_state(empty);
    }
    module::core::graphics::ui::c_ui::queue_callback(
        [token](lua_State* L)
        {
            if (g_tool_selection_epoch.load(std::memory_order_relaxed) != token)
                return;
            const int top = lua_gettop(L);
            tool_clear_highlight(L);
            lua_pushlightuserdata(L, &g_tool_selected_key);
            lua_pushnil(L);
            lua_settable(L, LUA_REGISTRYINDEX);
            lua_settop(L, top);
        });
}

void tool_queue_select_tree(uint64_t generation, int node_id)
{
    g_tool_select_pending.store(true, std::memory_order_relaxed);
    const uint64_t token = g_tool_selection_epoch.fetch_add(1, std::memory_order_relaxed) + 1;
    module::core::graphics::ui::c_ui::queue_callback(
        [generation, node_id, token](lua_State* L)
        {
            if (g_tool_selection_epoch.load(std::memory_order_relaxed) != token)
            {
                g_tool_select_failed.store(false, std::memory_order_relaxed);
                g_tool_select_pending.store(false, std::memory_order_release);
                return;
            }
            const int top = lua_gettop(L);
            bool ok = false;
            if (explorer_push_ref(L, generation, node_id))
            {
                tool_store_selected(L, -1);
                tool_apply_highlight(L, -1);
                lua_pop(L, 1);
                ok = true;
            }
            lua_settop(L, top);
            g_tool_select_failed.store(!ok, std::memory_order_relaxed);
            g_tool_select_pending.store(false, std::memory_order_release);
        });
}

void tool_request_poll()
{
    if (g_tool_poll_pending.exchange(true))
        return;
    module::core::graphics::ui::c_ui::queue_callback(
        [](lua_State* L)
        {
            const int top = lua_gettop(L);
            tool_overlay_state_t st;
            if (tool_push_selected(L))
            {
                if (tool_load_script(L, 0, kToolPollBody))
                {
                    lua_insert(L, -2);
                    if (lua_pcall(L, 1, 1, 0) == LUA_OK && lua_istable(L, -1))
                        tool_read_state(L, -1, st);
                }
            }
            lua_settop(L, top);
            tool_store_state(st);
            g_tool_poll_pending.store(false, std::memory_order_release);
        });
}

void tool_queue_move_axis(int axis, float delta)
{
    module::core::graphics::ui::c_ui::queue_callback(
        [axis, delta](lua_State* L)
        {
            const int top = lua_gettop(L);
            if (tool_push_selected(L) && tool_load_script(L, 1, kToolMoveAxisBody))
            {
                lua_insert(L, -2);
                lua_pushinteger(L, axis);
                lua_pushnumber(L, delta);
                if (lua_pcall(L, 3, 1, 0) == LUA_OK && lua_istable(L, -1))
                {
                    tool_overlay_state_t st;
                    tool_read_state(L, -1, st);
                    tool_store_state(st);
                }
            }
            lua_settop(L, top);
        });
}

void tool_queue_move_plane(float dx, float dy)
{
    module::core::graphics::ui::c_ui::queue_callback(
        [dx, dy](lua_State* L)
        {
            const int top = lua_gettop(L);
            if (tool_push_selected(L) && tool_load_script(L, 2, kToolMovePlaneBody))
            {
                lua_insert(L, -2);
                lua_pushnumber(L, dx);
                lua_pushnumber(L, dy);
                if (lua_pcall(L, 3, 1, 0) == LUA_OK && lua_istable(L, -1))
                {
                    tool_overlay_state_t st;
                    tool_read_state(L, -1, st);
                    tool_store_state(st);
                }
            }
            lua_settop(L, top);
        });
}

void tool_queue_rotate(int axis, float angle)
{
    module::core::graphics::ui::c_ui::queue_callback(
        [axis, angle](lua_State* L)
        {
            const int top = lua_gettop(L);
            if (tool_push_selected(L) && tool_load_script(L, 3, kToolRotateBody))
            {
                lua_insert(L, -2);
                lua_pushinteger(L, axis);
                lua_pushnumber(L, angle);
                if (lua_pcall(L, 3, 1, 0) == LUA_OK && lua_istable(L, -1))
                {
                    tool_overlay_state_t st;
                    tool_read_state(L, -1, st);
                    tool_store_state(st);
                }
            }
            lua_settop(L, top);
        });
}

void tool_queue_scale(int axis, float factor)
{
    module::core::graphics::ui::c_ui::queue_callback(
        [axis, factor](lua_State* L)
        {
            const int top = lua_gettop(L);
            if (tool_push_selected(L) && tool_load_script(L, 4, kToolScaleBody))
            {
                lua_insert(L, -2);
                lua_pushinteger(L, axis);
                lua_pushnumber(L, factor);
                if (lua_pcall(L, 3, 1, 0) == LUA_OK && lua_istable(L, -1))
                {
                    tool_overlay_state_t st;
                    tool_read_state(L, -1, st);
                    tool_store_state(st);
                }
            }
            lua_settop(L, top);
        });
}

void tool_queue_pick(float mx, float my)
{
    const uint64_t token = g_tool_selection_epoch.fetch_add(1, std::memory_order_relaxed) + 1;
    module::core::graphics::ui::c_ui::queue_callback(
        [mx, my, token](lua_State* L)
        {
            if (g_tool_selection_epoch.load(std::memory_order_relaxed) != token)
                return;
            const int top = lua_gettop(L);
            if (tool_load_script(L, 5, EmbeddedScripts::Get(EmbeddedScripts::Id::UiToolPick).c_str()))
            {
                lua_pushnumber(L, mx);
                lua_pushnumber(L, my);
                explorer_push_instance_state(L);
                if (lua_pcall(L, 3, 2, 0) == LUA_OK && lua_istable(L, -1))
                {
                    tool_overlay_state_t st;
                    tool_read_state(L, -1, st);
                    const bool picked = st.picked && lua_type(L, -2) == LUA_TUSERDATA;
                    if (picked)
                    {
                        tool_store_selected(L, -2);
                        tool_apply_highlight(L, -2);
                        std::lock_guard<std::mutex> lock(g_tool_pick_mutex);
                        g_tool_pick_full_name = st.full_name;
                        g_tool_pick_instance_id = st.instance_id;
                        ++g_tool_pick_serial;
                    }
                    else
                    {
                        st.has_target = false;
                    }
                    tool_store_state(st);
                }
            }
            lua_settop(L, top);
        });
}

void explorer_launch_decompile_thread(std::string bytecode, std::string script_name, std::string tab_name,
                                      std::string key)
{
    std::thread(
        [bytecode = std::move(bytecode), script_name = std::move(script_name), tab_name = std::move(tab_name),
         key = std::move(key)]() mutable
        {
            const auto start = std::chrono::steady_clock::now();
            int status = 0;
            std::string source = Miscellaneous::Tovek::Request(bytecode, script_name, status);
            const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            explorer_script_result_t result;
            result.key = key;
            result.tab_name = tab_name;
            result.tick = GetTickCount64();
            if (status == 200)
            {
                char header[512];
                snprintf(header, sizeof(header), "-- Decompiled by Orion in %.1fs\n-- Source: %s\n\n", elapsed,
                         script_name.c_str());
                result.source = std::string(header) + source;
            }
            else
            {
                std::string message = "Decompile failed";
                if (status > 0)
                    message += " (status " + std::to_string(status) + ")";
                message += ": " + source;
                result.error = message;
            }
            std::lock_guard<std::mutex> lock(g_explorer_script_mutex);
            g_explorer_script_results.push_back(std::move(result));
        })
        .detach();
}

void explorer_request_decompile(uint64_t generation, int node_id, std::string class_name, std::string tab_name,
                                std::string key, std::string script_path)
{
    module::core::graphics::ui::c_ui::queue_callback(
        [generation, node_id, class_name = std::move(class_name), tab_name = std::move(tab_name), key = std::move(key),
         script_path = std::move(script_path)](lua_State* L)
        {
            const int top = lua_gettop(L);
            auto finish_error = [&](const std::string& message)
            {
                explorer_script_result_t result;
                result.key = key;
                result.error = message;
                result.tick = GetTickCount64();
                std::lock_guard<std::mutex> lock(g_explorer_script_mutex);
                g_explorer_script_results.push_back(std::move(result));
            };
            if (!explorer_push_ref(L, generation, node_id))
            {
                finish_error("Instance is no longer available");
                lua_settop(L, top);
                return;
            }

            if (explorer_is_script_container(class_name))
            {
                struct child_job_t
                {
                    std::string bytecode;
                    std::string full_name;
                    std::string name;
                };
                std::vector<child_job_t> jobs;
                lua_getfield(L, -1, "GetDescendants");
                if (lua_isfunction(L, -1))
                {
                    lua_pushvalue(L, -2);
                    const int status = lua_pcall(L, 1, 1, 0);
                    if (status == LUA_OK && lua_istable(L, -1))
                    {
                        const int table_idx = lua_gettop(L);
                        const int count = static_cast<int>(lua_objlen(L, table_idx));
                        for (int i = 1; i <= count && jobs.size() < 16; ++i)
                        {
                            lua_rawgeti(L, table_idx, i);
                            std::string cls;
                            lua_getfield(L, -1, "ClassName");
                            if (lua_isstring(L, -1))
                            {
                                size_t len = 0;
                                const char* str = lua_tolstring(L, -1, &len);
                                if (str)
                                    cls.assign(str, len);
                            }
                            lua_pop(L, 1);
                            if (!explorer_is_script_class(cls))
                            {
                                lua_pop(L, 1);
                                continue;
                            }
                            void** ud = static_cast<void**>(lua_touserdata(L, -1));
                            const uintptr_t ptr = (ud && *ud) ? reinterpret_cast<uintptr_t>(*ud) : 0;
                            std::string bytecode;
                            bool read = false;
                            if (ptr)
                            {
                                try
                                {
                                    read = Script::FetchBytecode(ptr, cls == "ModuleScript", bytecode);
                                }
                                catch (...)
                                {
                                    read = false;
                                }
                            }
                            std::string full_name;
                            std::string name;
                            lua_getfield(L, -1, "Name");
                            if (lua_isstring(L, -1))
                            {
                                size_t len = 0;
                                const char* str = lua_tolstring(L, -1, &len);
                                if (str)
                                    name.assign(str, len);
                            }
                            lua_pop(L, 1);
                            lua_getfield(L, -1, "GetFullName");
                            if (lua_isfunction(L, -1))
                            {
                                lua_pushvalue(L, -2);
                                if (lua_pcall(L, 1, 1, 0) == LUA_OK && lua_isstring(L, -1))
                                {
                                    size_t len = 0;
                                    const char* str = lua_tolstring(L, -1, &len);
                                    if (str)
                                        full_name.assign(str, len);
                                }
                                lua_pop(L, 1);
                            }
                            else
                            {
                                lua_pop(L, 1);
                            }
                            lua_pop(L, 1);
                            if (read && !bytecode.empty())
                            {
                                if (name.empty())
                                    name = cls;
                                if (full_name.empty())
                                    full_name = script_path + "." + name;
                                child_job_t job;
                                job.bytecode = std::move(bytecode);
                                job.full_name = std::move(full_name);
                                job.name = std::move(name);
                                jobs.push_back(std::move(job));
                            }
                        }
                        lua_pop(L, 1);
                    }
                    else
                    {
                        lua_pop(L, 1);
                    }
                }
                else
                {
                    lua_pop(L, 1);
                }
                lua_settop(L, top);
                if (jobs.empty())
                {
                    finish_error("No scripts found inside " + script_path);
                    return;
                }
                for (auto& job : jobs)
                {
                    std::string child_key = job.full_name;
                    std::string child_script = job.full_name;
                    std::string child_tab = job.name + ".lua";
                    explorer_launch_decompile_thread(std::move(job.bytecode), std::move(child_script),
                                                     std::move(child_tab), std::move(child_key));
                }
                explorer_script_result_t cleanup;
                cleanup.key = key;
                cleanup.cleanup_only = true;
                cleanup.tick = GetTickCount64();
                {
                    std::lock_guard<std::mutex> lock(g_explorer_script_mutex);
                    g_explorer_script_results.push_back(std::move(cleanup));
                }
                return;
            }

            void** userdata = static_cast<void**>(lua_touserdata(L, -1));
            if (!userdata || !*userdata)
            {
                finish_error("Invalid script instance");
                lua_settop(L, top);
                return;
            }
            const uintptr_t script = reinterpret_cast<uintptr_t>(*userdata);
            std::string bytecode;
            bool read = false;
            try
            {
                read = Script::FetchBytecode(script, class_name == "ModuleScript", bytecode);
            }
            catch (...)
            {
                read = false;
            }
            lua_settop(L, top);
            if (!read || bytecode.empty())
            {
                finish_error("Could not read script bytecode");
                return;
            }
            explorer_launch_decompile_thread(std::move(bytecode), std::move(script_path), std::move(tab_name),
                                             std::move(key));
        });
}

ImU32 tree_class_color(const std::string& cls)
{
    auto has = [&](const char* needle) { return cls.find(needle) != std::string::npos; };
    if (cls == "DataModel")
        return IM_COL32(224, 226, 232, 255);
    if (cls == "Workspace")
        return IM_COL32(96, 181, 255, 255);
    if (cls == "Players" || cls == "Humanoid")
        return IM_COL32(255, 205, 60, 255);
    if (cls == "Lighting" || cls == "Sky" || cls == "SunRaysEffect")
        return IM_COL32(255, 196, 64, 255);
    if (cls == "SoundService" || cls == "Sound")
        return IM_COL32(123, 160, 255, 255);
    if (cls == "TextChatService" || has("Chat"))
        return IM_COL32(110, 220, 150, 255);
    if (cls == "Teams")
        return IM_COL32(255, 150, 180, 255);
    if (cls == "ServerScriptService")
        return IM_COL32(88, 214, 140, 255);
    if (has("Script"))
        return IM_COL32(248, 109, 124, 255);
    if (has("Gui") || has("Frame") || has("Button") || has("Label") || has("TextBox") || has("Image") || has("Screen"))
        return IM_COL32(173, 241, 149, 255);
    if (has("Value") || has("Number") || has("String"))
        return IM_COL32(201, 184, 255, 255);
    if (has("Part") || has("Mesh") || has("Wedge") || has("Union") || has("Spawn"))
        return IM_COL32(255, 198, 0, 255);
    if (has("Service") || has("Storage") || has("Provider") || cls == "Workspace" || cls == "Players" ||
        cls == "Teams" || cls == "Lighting" || cls == "Camera" || cls == "Folder" || cls == "Model" ||
        cls == "Terrain" || cls == "ReplicatedFirst" || cls == "StarterGui" || cls == "StarterPack")
        return IM_COL32(132, 214, 247, 255);
    return IM_COL32(180, 186, 200, 255);
}

// Explorer row icons come from the Roblox class-icon atlas (one cell per
// ClassName); classes the pack does not cover fall back by category, then Unknown.
void draw_tree_icon(ImDrawList* dl, ImVec2 center, float size, const std::string& cls, float scale)
{
    using namespace module::core::graphics::ui;
    (void)scale;
    void* atlas = c_ui::explorer_icon_atlas;
    const char* key = cls.c_str();
    int idx = roblox_icon_index(key);
    if (idx < 0 && cls.find("Script") != std::string::npos)
        idx = roblox_icon_index("Script");
    if (idx < 0 && cls.find("Part") != std::string::npos)
        idx = roblox_icon_index("Part");
    if (idx < 0 && cls.find("Gui") != std::string::npos)
        idx = roblox_icon_index("Frame");
    if (idx < 0)
        idx = roblox_icon_index("Instance");
    if (atlas && idx >= 0)
    {
        const float hw = size * 0.5f;
        const float u0 = static_cast<float>((idx % roblox_icon_cols) * roblox_icon_cell) /
                         static_cast<float>(roblox_icon_atlas_width);
        const float v0 = static_cast<float>((idx / roblox_icon_cols) * roblox_icon_cell) /
                         static_cast<float>(roblox_icon_atlas_height);
        const float u1 = u0 + static_cast<float>(roblox_icon_cell) / static_cast<float>(roblox_icon_atlas_width);
        const float v1 = v0 + static_cast<float>(roblox_icon_cell) / static_cast<float>(roblox_icon_atlas_height);
        dl->AddImage(reinterpret_cast<ImTextureID>(atlas), ImVec2(center.x - hw, center.y - hw),
                     ImVec2(center.x + hw, center.y + hw), ImVec2(u0, v0), ImVec2(u1, v1));
        return;
    }
    dl->AddCircleFilled(center, size * 0.3f, tree_class_color(cls));
}

std::string tree_format_count(size_t count)
{
    if (count >= 1000000)
        return std::to_string(count / 1000000) + "." + std::to_string((count / 100000) % 10) + "m";
    if (count >= 1000)
        return std::to_string(count / 1000) + "." + std::to_string((count / 100) % 10) + "k";
    return std::to_string(count);
}

bool tree_matches_filter(const tree_node_t& node, const char* filter)
{
    return contains_icase(node.name, filter) || contains_icase(node.class_name, filter);
}
ImFont* explorer_title_font()
{
    auto& fonts = ImGui::GetIO().Fonts->Fonts;
    if (fonts.Size > 4 && fonts[4])
        return fonts[4];
    if (fonts.Size > 2 && fonts[2])
        return fonts[2];
    return ImGui::GetFont();
}

ImFont* explorer_body_font()
{
    auto& fonts = ImGui::GetIO().Fonts->Fonts;
    if (fonts.Size > 5 && fonts[5])
        return fonts[5];
    return ImGui::GetFont();
}

ImFont* explorer_window_mono_font()
{
    auto& fonts = ImGui::GetIO().Fonts->Fonts;
    if (fonts.Size > 6 && fonts[6])
        return fonts[6];
    if (fonts.Size > 1 && fonts[1])
        return fonts[1];
    return ImGui::GetFont();
}

float tool_dist_point_segment(ImVec2 p, ImVec2 a, ImVec2 b)
{
    const float abx = b.x - a.x;
    const float aby = b.y - a.y;
    const float len2 = abx * abx + aby * aby;
    if (len2 <= 0.0001f)
    {
        const float dx = p.x - a.x;
        const float dy = p.y - a.y;
        return std::sqrt(dx * dx + dy * dy);
    }
    float t = ((p.x - a.x) * abx + (p.y - a.y) * aby) / len2;
    t = ImClamp(t, 0.0f, 1.0f);
    const float cx = a.x + abx * t;
    const float cy = a.y + aby * t;
    const float dx = p.x - cx;
    const float dy = p.y - cy;
    return std::sqrt(dx * dx + dy * dy);
}

int tree_find_by_instance_id(const tree_snapshot_t& snapshot, uint64_t instance_id)
{
    if (!snapshot.valid || instance_id == 0)
        return -1;
    for (int i = 0; i < static_cast<int>(snapshot.nodes.size()); ++i)
        if (snapshot.nodes[i].instance_id == instance_id)
            return i;
    return -1;
}

int tree_find_by_full_name(const tree_snapshot_t& snapshot, const std::string& full_name)
{
    if (!snapshot.valid || full_name.empty())
        return -1;
    std::vector<int> chain;
    std::string path;
    for (int i = 1; i < static_cast<int>(snapshot.nodes.size()); ++i)
    {
        chain.clear();
        int cur = i;
        while (cur > 0 && cur < static_cast<int>(snapshot.nodes.size()))
        {
            chain.push_back(cur);
            cur = snapshot.nodes[cur].parent;
        }
        std::reverse(chain.begin(), chain.end());
        path.clear();
        for (size_t n = 0; n < chain.size(); ++n)
        {
            if (n > 0)
                path.push_back('.');
            path += snapshot.nodes[chain[n]].name;
        }
        if (path == full_name)
            return i;
    }
    return -1;
}

void draw_tool_icon(ImDrawList* dl, int tool, ImVec2 c, float s, ImU32 col)
{
    using namespace module::core::graphics::ui;
    const int id = tool == 0 ? ICON_CURSOR : (tool == 1 ? ICON_MOVE : (tool == 2 ? ICON_ROTATE : ICON_SCALE));
    draw_solar_icon(dl, id, c, s, col);
}

bool explorer_tool_button(const char* id, const char* label, int icon_tool, bool active, float scale)
{
    using namespace ImGui;
    ImDrawList* dl = GetWindowDrawList();
    const ImVec2 p = GetCursorScreenPos();
    const float icon_sz = 17.0f * scale;
    const float pad = 11.0f * scale;
    const float gap = 7.0f * scale;
    const float h = 30.0f * scale;
    const ImVec2 ts = CalcTextSize(label);
    const float w = pad * 2.0f + icon_sz + gap + ts.x;
    const bool clicked = InvisibleButton(id, ImVec2(w, h));
    const bool hovered = IsItemHovered();
    const float t = smooth_value(id, hovered ? 1.0f : 0.0f, 20.0f);
    const float round = 8.0f * scale;
    if (active)
    {
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), kBgActive, round);
        dl->AddRect(p, ImVec2(p.x + w, p.y + h), kBorderStrong, round);
    }
    else if (t > 0.01f)
    {
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), IM_COL32(255, 255, 255, static_cast<int>(10 * t)), round);
    }
    const ImU32 fg = active ? kTextPrimary : mix_color(kTextSecondary, kTextPrimary, t);
    draw_tool_icon(dl, icon_tool, ImVec2(p.x + pad + icon_sz * 0.5f, p.y + h * 0.5f), icon_sz, fg);
    dl->AddText(ImVec2(p.x + pad + icon_sz + gap, p.y + (h - ts.y) * 0.5f), fg, label);
    return clicked;
}

float draw_window_header(const char* drag_id, const std::string& title, const std::string& subtitle,
                         const std::string& icon_class, bool lua_icon, float scale, bool* out_close)
{
    using namespace ImGui;
    ImDrawList* dl = GetWindowDrawList();
    const ImVec2 wp = GetWindowPos();
    const ImVec2 ws = GetWindowSize();
    const float h = 52.0f * scale;
    const float round = 12.0f * scale;
    dl->AddRectFilled(wp, ImVec2(wp.x + ws.x, wp.y + h), IM_COL32(24, 24, 29, 255), round, ImDrawFlags_RoundCornersTop);
    dl->AddRectFilledMultiColor(ImVec2(wp.x + round, wp.y + 1.0f), ImVec2(wp.x + ws.x - round, wp.y + 2.0f),
                                IM_COL32(255, 255, 255, 0), IM_COL32(255, 255, 255, 26), IM_COL32(255, 255, 255, 26),
                                IM_COL32(255, 255, 255, 0));
    dl->AddLine(ImVec2(wp.x, wp.y + h - 0.5f), ImVec2(wp.x + ws.x, wp.y + h - 0.5f), kBorder, 1.0f);

    const float close_sz = 28.0f * scale;
    const float close_pad = 10.0f * scale;
    SetCursorScreenPos(wp);
    InvisibleButton(drag_id, ImVec2(ImMax(20.0f * scale, ws.x - (close_sz + close_pad * 2.0f)), h));
    if (IsItemActive() && IsMouseDragging(ImGuiMouseButton_Left))
    {
        const ImVec2 delta = GetIO().MouseDelta;
        ImVec2 pos = GetWindowPos();
        pos.x += delta.x;
        pos.y += delta.y;
        const ImGuiViewport* vp = GetMainViewport();
        pos.x = ImClamp(pos.x, vp->WorkPos.x - ws.x + 90.0f * scale, vp->WorkPos.x + vp->WorkSize.x - 90.0f * scale);
        pos.y = ImClamp(pos.y, vp->WorkPos.y, vp->WorkPos.y + vp->WorkSize.y - 44.0f * scale);
        SetWindowPos(pos);
    }

    const ImVec2 icon_c(ImVec2(wp.x + 25.0f * scale, wp.y + h * 0.5f));
    if (lua_icon)
        draw_lua_logo(dl, icon_c, 8.5f * scale, kTextPrimary);
    else
        draw_tree_icon(dl, icon_c, 24.0f * scale, icon_class, scale);

    ImFont* title_font = explorer_title_font();
    const float title_sz = title_font->FontSize;
    const float tx = wp.x + 46.0f * scale;
    const float tr = wp.x + ws.x - (close_sz + close_pad * 2.0f);
    dl->PushClipRect(ImVec2(tx, wp.y + 1.0f * scale), ImVec2(tr, wp.y + h), true);
    dl->AddText(title_font, title_sz, ImVec2(tx, wp.y + 5.0f * scale), kTextPrimary, title.c_str());
    if (!subtitle.empty())
        dl->AddText(GetFont(), 14.0f * scale, ImVec2(tx, wp.y + 29.0f * scale), kTextMuted, subtitle.c_str());
    dl->PopClipRect();

    const ImVec2 cp(wp.x + ws.x - close_pad - close_sz, wp.y + (h - close_sz) * 0.5f);
    SetCursorScreenPos(cp);
    PushID("##floating_window_close");
    const bool close_clicked = InvisibleButton("##close_btn", ImVec2(close_sz, close_sz));
    const bool close_hovered = IsItemHovered();
    PopID();
    if (close_hovered)
    {
        dl->AddRectFilled(cp, ImVec2(cp.x + close_sz, cp.y + close_sz), IM_COL32(146, 52, 52, 210), 7.0f * scale);
        dl->AddRect(cp, ImVec2(cp.x + close_sz, cp.y + close_sz), IM_COL32(230, 100, 100, 160), 7.0f * scale);
    }
    draw_vec_icon(dl, vec_icon::close, ImVec2(cp.x + close_sz * 0.5f, cp.y + close_sz * 0.5f), 18.0f * scale,
                  close_hovered ? IM_COL32(255, 210, 210, 255) : kTextSecondary);
    if (out_close)
        *out_close = close_clicked;
    return h;
}

bool explorer_context_menu(const tree_node_t& node, float scale, std::string& selected_path, uint64_t generation,
                           int node_id)
{
    using namespace ImGui;
    const float pad = 8.0f * scale;
    const float item_w = 208.0f * scale;
    PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
    PushStyleVar(ImGuiStyleVar_PopupRounding, 10.0f * scale);
    PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
    PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 2.0f * scale));
    PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.078f, 0.086f, 0.106f, 1.0f));
    PushStyleColor(ImGuiCol_Border, ImVec4(0.22f, 0.24f, 0.29f, 1.0f));
    PushStyleColor(ImGuiCol_Text, ImVec4(0.93f, 0.94f, 0.96f, 1.0f));
    bool open = BeginPopupContextItem("##explorer_row_ctx");
    if (open)
    {
        ImDrawList* dl = GetWindowDrawList();
        ImFont* bold = GetIO().Fonts->Fonts.Size > 2 ? GetIO().Fonts->Fonts[2] : GetFont();
        const float head_h = 42.0f * scale;
        ImVec2 p = GetCursorScreenPos();
        dl->PushClipRect(ImVec2(p.x, p.y), ImVec2(p.x + item_w, p.y + head_h), true);
        dl->AddText(bold, 14.5f * scale, ImVec2(p.x + 4.0f * scale, p.y + 2.0f * scale), kTextPrimary,
                    node.name.c_str());
        dl->AddText(GetFont(), 13.5f * scale, ImVec2(p.x + 4.0f * scale, p.y + 21.0f * scale), kTextMuted,
                    node.class_name.c_str());
        dl->PopClipRect();
        Dummy(ImVec2(item_w, head_h));
        p = GetCursorScreenPos();
        dl->AddLine(ImVec2(p.x + 2.0f * scale, p.y + 2.0f * scale),
                    ImVec2(p.x + item_w - 2.0f * scale, p.y + 2.0f * scale), IM_COL32(255, 255, 255, 22), 1.0f);
        Dummy(ImVec2(item_w, 7.0f * scale));

        auto item = [&](const char* id, const char* label, vec_icon icon, bool danger = false) -> bool
        {
            const float h = 30.0f * scale;
            ImVec2 ip = GetCursorScreenPos();
            const bool clicked = InvisibleButton(id, ImVec2(item_w, h));
            const bool hovered = IsItemHovered();
            if (hovered)
            {
                if (danger)
                {
                    dl->AddRectFilled(ip, ImVec2(ip.x + item_w, ip.y + h), IM_COL32(132, 42, 42, 165), 6.0f * scale);
                    dl->AddRect(ip, ImVec2(ip.x + item_w, ip.y + h), IM_COL32(215, 82, 82, 160), 6.0f * scale);
                }
                else
                {
                    dl->AddRectFilled(ip, ImVec2(ip.x + item_w, ip.y + h), IM_COL32(255, 255, 255, 16), 6.0f * scale);
                    dl->AddRect(ip, ImVec2(ip.x + item_w, ip.y + h), IM_COL32(255, 255, 255, 26), 6.0f * scale);
                }
            }
            const ImU32 tint = danger ? (hovered ? IM_COL32(255, 180, 180, 255) : IM_COL32(238, 112, 112, 255))
                                      : (hovered ? kTextPrimary : kTextSecondary);
            draw_vec_icon(dl, icon, ImVec2(ip.x + 16.0f * scale, ip.y + h * 0.5f), 12.0f * scale, tint);
            dl->AddText(ImVec2(ip.x + 32.0f * scale, ip.y + (h - GetFontSize()) * 0.5f), tint, label);
            return clicked;
        };

        if (item("##ctx_props", "Properties", vec_icon::settings))
        {
            selected_path = node.path;
            bool found = false;
            for (auto& win : g_property_windows)
                if (win.path == node.path)
                {
                    win.open = true;
                    win.focus = true;
                    win.lua_path = node.lua_path;
                    found = true;
                    break;
                }
            if (!found)
            {
                static int next_property_window_id = 1;
                g_property_windows.emplace_back(node.path, next_property_window_id++);
                g_property_windows.back().focus = true;
                g_property_windows.back().lua_path = node.lua_path;
            }
            g_property_window_count.store(static_cast<int>(g_property_windows.size()), std::memory_order_relaxed);
            CloseCurrentPopup();
        }
        if ((explorer_is_script_class(node.class_name) || explorer_is_script_container(node.class_name)) &&
            item("##ctx_decompile", "Decompile", vec_icon::browse))
        {
            selected_path = node.path;
            if (g_explorer_decompiling.insert(node.path).second)
            {
                const std::string tab_name = (node.name.empty() ? node.class_name : node.name) + ".lua";
                explorer_request_decompile(generation, node_id, node.class_name, tab_name, node.path, node.lua_path);
            }
            CloseCurrentPopup();
        }
        if (item("##ctx_copy_path", "Copy path", vec_icon::copy))
        {
            SetClipboardText(node.lua_path.c_str());
            CloseCurrentPopup();
        }
        if (item("##ctx_copy_name", "Copy name", vec_icon::copy))
        {
            SetClipboardText(node.name.c_str());
            CloseCurrentPopup();
        }
        if (item("##ctx_copy_class", "Copy class", vec_icon::copy))
        {
            SetClipboardText(node.class_name.c_str());
            CloseCurrentPopup();
        }
        if (node.parent >= 0)
        {
            ImVec2 sp = GetCursorScreenPos();
            dl->AddLine(ImVec2(sp.x + 2.0f * scale, sp.y + 3.0f * scale),
                        ImVec2(sp.x + item_w - 2.0f * scale, sp.y + 3.0f * scale), IM_COL32(255, 255, 255, 22), 1.0f);
            Dummy(ImVec2(item_w, 7.0f * scale));
            if (item("##ctx_delete", "Delete", vec_icon::close, true))
            {
                auto is_same_or_descendant = [&](const std::string& lua_path) -> bool
                {
                    if (lua_path == node.lua_path)
                        return true;
                    if (lua_path.size() <= node.lua_path.size() ||
                        lua_path.compare(0, node.lua_path.size(), node.lua_path) != 0)
                        return false;
                    const char sep = lua_path[node.lua_path.size()];
                    return sep == '.' || sep == '[';
                };
                for (size_t i = 0; i < g_property_windows.size();)
                {
                    if (is_same_or_descendant(g_property_windows[i].lua_path))
                    {
                        g_property_windows.erase(g_property_windows.begin() + static_cast<std::ptrdiff_t>(i));
                        continue;
                    }
                    ++i;
                }
                g_property_window_count.store(static_cast<int>(g_property_windows.size()), std::memory_order_relaxed);
                if (selected_path == node.path)
                    selected_path.clear();
                explorer_queue_delete(generation, node_id, node.name);
                CloseCurrentPopup();
            }
        }
        EndPopup();
    }
    PopStyleColor(3);
    PopStyleVar(4);
    return open;
}
} // namespace

bool module::core::graphics::ui::c_ui::has_persistent_overlay()
{
    const bool any_tool =
        g_editor_tool != editor_tool_t::none || g_external_tool_request.load(std::memory_order_acquire) != 4;
    return any_tool || g_property_window_count.load(std::memory_order_relaxed) > 0 ||
           g_script_window_count.load(std::memory_order_relaxed) > 0;
}

// ----- External UI (OrionUI) mode ------------------------------------------
bool module::core::graphics::ui::IsExternalUIMode()
{
    return g_external_ui_mode.load(std::memory_order_acquire);
}

void module::core::graphics::ui::SetExternalUIMode(bool enabled)
{
    g_external_ui_mode.store(enabled, std::memory_order_release);
    if (enabled)
    {
        // Close an already-open internal panel and keep it closed: every open
        // path (hotkey, webview toggle, bridge set_ui_visible, external
        // settings sync) also checks IsExternalUIMode().
        set_ui_panel_shown(false);
    }
}

namespace
{
std::string external_lua_escape(const std::string& value)
{
    std::string out;
    out.reserve(value.size() + 8);
    for (const char c : value)
    {
        if (c == '\\' || c == '"')
        {
            out.push_back('\\');
            out.push_back(c);
        }
        else if (c == '\n')
            out += "\\n";
        else if (c == '\r')
            out += "\\r";
        else
            out.push_back(c);
    }
    return out;
}

void external_tool_select_path(const std::vector<std::string>& parts, const std::vector<int>& indices, uint64_t token)
{
    module::core::graphics::ui::c_ui::queue_callback(
        [parts, indices, token](lua_State* L)
        {
            if (g_tool_selection_epoch.load(std::memory_order_relaxed) != token)
                return;
            const int top = lua_gettop(L);
            std::string src = "local parts = {";
            for (const auto& p : parts)
            {
                src += "\"";
                src += external_lua_escape(p);
                src += "\",";
            }
            src += "}\nlocal indices = {";
            for (const int idx : indices)
                src += std::to_string(idx) + ",";
            src += "}\nlocal cur = game\n"
                   "for i, name in ipairs(parts) do\n"
                   "if not (cur == game and name == \"game\") then\n"
                   "local nxt = nil\n"
                   "local want = indices[i]\n"
                   "if want then local okk, kids = pcall(function() return cur:GetChildren() end); if okk and "
                   "type(kids) == \"table\" then local cand = kids[want + 1]; if cand and cand.Name == name then nxt = "
                   "cand end end end\n"
                   "if not nxt then nxt = cur:FindFirstChild(name) end\n"
                   "if not nxt and cur == game then local ok, svc = pcall(game.GetService, game, name); if ok then nxt "
                   "= svc end end\n"
                   "if not nxt then cur = nil; break end\n"
                   "cur = nxt\n"
                   "end\n"
                   "end\n"
                   "return cur";
            lua_getglobal(L, "loadstring");
            if (lua_isfunction(L, -1))
            {
                lua_pushlstring(L, src.data(), src.size());
                lua_pushstring(L, "orion_external_select");
                if (lua_pcall(L, 2, 1, 0) == LUA_OK && lua_isfunction(L, -1))
                {
                    if (lua_pcall(L, 0, 1, 0) == LUA_OK && lua_type(L, -1) == LUA_TUSERDATA)
                    {
                        tool_store_selected(L, -1);
                        tool_apply_highlight(L, -1);
                    }
                    else
                    {
                        tool_clear_highlight(L);
                        lua_pushlightuserdata(L, &g_tool_selected_key);
                        lua_pushnil(L);
                        lua_settable(L, LUA_REGISTRYINDEX);
                    }
                }
            }
            lua_settop(L, top);
        });
}
} // namespace

void module::core::graphics::ui::ExternalToolSet(int tool, const std::vector<std::string>& path_parts,
                                                 const std::vector<int>& child_indices)
{
    if (tool < 0 || tool > 4)
        tool = 4;
    g_external_tool_request.store(tool, std::memory_order_release);
    g_editor_tool = static_cast<editor_tool_t>(tool);
    const bool has_path = tool != 4 && !path_parts.empty();
    {
        std::lock_guard<std::mutex> lock(g_external_selected_mutex);
        g_external_selected_full.clear();
        if (has_path)
        {
            for (size_t i = 0; i < path_parts.size(); ++i)
            {
                if (i > 0)
                    g_external_selected_full.push_back('.');
                g_external_selected_full += path_parts[i];
            }
        }
    }
    if (tool == 4)
    {
        tool_queue_clear_selection();
        return;
    }
    if (has_path)
    {
        const uint64_t token = g_tool_selection_epoch.fetch_add(1, std::memory_order_relaxed) + 1;
        {
            std::lock_guard<std::mutex> lock(g_tool_state_mutex);
            g_tool_state.has_target = false;
        }
        g_tool_select_pending.store(false, std::memory_order_relaxed);
        external_tool_select_path(path_parts, child_indices, token);
    }
}

module::core::graphics::ui::external_tool_state_t module::core::graphics::ui::ExternalToolGet()
{
    external_tool_state_t out;
    int tool = g_external_tool_request.load(std::memory_order_acquire);
    if (tool == 4)
        tool = static_cast<int>(g_editor_tool);
    out.tool = tool;
    {
        std::lock_guard<std::mutex> lock(g_tool_state_mutex);
        out.has_target = g_tool_state.has_target;
        out.on_screen = g_tool_state.on_screen;
    }
    {
        std::lock_guard<std::mutex> lock(g_tool_pick_mutex);
        out.pick_serial = g_tool_pick_serial;
        out.picked = g_tool_pick_serial != 0;
        out.picked_full_name = g_tool_pick_full_name;
    }
    {
        std::lock_guard<std::mutex> lock(g_external_selected_mutex);
        out.selected = g_external_selected_full;
    }
    return out;
}

bool module::core::graphics::ui::c_ui::floating_window_focused()
{
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (!ctx || !ctx->NavWindow || !ctx->NavWindow->Name)
        return false;
    const char* name = ctx->NavWindow->Name;
    return std::strstr(name, "###orion_property_") != nullptr || std::strstr(name, "###orion_script_") != nullptr;
}

void module::core::graphics::ui::c_ui::draw()
{
    using namespace ImGui;

    // Wire Solar icons for toast notifications (draw_solar_icon is defined below).
    if (!notify_host::g_draw_icon)
    {
        notify_host::g_draw_icon = [](ImDrawList* dl, int icon, ImVec2 center, float size, ImU32 col)
        { draw_solar_icon(dl, icon, center, size, col); };
        notify_host::g_icon_info = ICON_INFO;
        notify_host::g_icon_success = ICON_CHECK;
        notify_host::g_icon_warn = ICON_WARN;
        notify_host::g_icon_error = ICON_X;
    }

    // External UI mode and the internal-ui feature gate can never show the
    // internal main panel; Lua/tool overlays remain independent.
    const bool panel_allowed = FeatureGates::InternalUI() && !IsExternalUIMode();
    if (!panel_allowed)
        set_ui_panel_shown(false);

    // Eased fade in/out; the renderer scales every vertex's alpha by ui_alpha.
    const bool panel_shown = ui_panel_shown();
    const float fade_target = (panel_shown && panel_allowed) ? 1.0f : 0.0f;
    const float fade_dt = ImMin(GetIO().DeltaTime, 0.1f);
    ui_alpha += (fade_target - ui_alpha) * ImMin(1.0f, fade_dt * 16.0f);
    if (ImFabs(fade_target - ui_alpha) < 0.003f)
        ui_alpha = fade_target;
    const bool main_panel_visible = (panel_shown && panel_allowed) || ui_alpha > 0.001f;
    if (!main_panel_visible && !has_persistent_overlay())
        return;

    // Drain any files opened from the background Win32 file dialog.
    {
        std::deque<pending_file_open_t> opened;
        {
            std::lock_guard<std::mutex> lk(file_open_mutex());
            opened.swap(file_open_queue());
        }
        for (auto& f : opened)
            add_tab(f.name, f.content);
    }
    load_profile_cache_once();
    {
        std::string bytes;
        uint64_t uid = 0;
        {
            std::lock_guard<std::mutex> lk(g_avatar_pending_mutex);
            if (!g_avatar_pending_bytes.empty())
            {
                bytes.swap(g_avatar_pending_bytes);
                uid = g_avatar_pending_uid;
                g_avatar_pending_uid = 0;
            }
        }
        if (!bytes.empty())
        {
            int w = 0, h = 0;
            void* srv = module::core::graphics::upload_image_memory(bytes.data(), bytes.size(), &w, &h);
            if (srv)
            {
                if (c_ui::localplayer_avatar_texture && Drawing::g_ReleaseImageFn)
                    Drawing::g_ReleaseImageFn(c_ui::localplayer_avatar_texture);
                g_localplayer_avatar_userid.store(uid, std::memory_order_release);
                c_ui::localplayer_avatar_texture = srv;
            }
        }
    }

    static int active_view = 0;               // 0 Editor, 1 Console, 2 Settings, 3 Script Browser, 5 Explorer
    static size_t instances_batch_offset = 0; // 0 = latest dispatch batch
    static bool auto_scroll = true;
    static char log_filter[64] = "";
    static int log_min_level = 0;
    static std::string log_source_filter;
    static char explorer_filter[128] = "";
    static char browser_query[128] = "";
    static bool browser_loaded = false;
    static bool browser_scroll_reset = false;
    static int browser_filter = 0; // 0 = All, 1 = Keyless, 2 = Verified, 3 = Key System
    static bool browser_sort_desc = false;
    static char editor_search[64] = "";
    static char settings_search[64] = "";
    static int settings_section = 0;
    static bool settings_reset_scroll = false;
    static int spy_selected_remote = 0;
    static uint64_t spy_selected_call = 0;
    static char spy_filter[128] = "";
    static int spy_direction = 0;
    static bool spy_paused = false;
    static double spy_last_snapshot = 0.0;
    static std::vector<RemoteSpy::RemoteInfo> spy_remotes;
    static std::vector<RemoteSpy::CallInfo> spy_calls;
    static const char* const kBlazeLogLevels[6] = {"All levels", "Debug+", "Info+", "Warn+", "Error+", "Fatal"};
    static const LogLevel kBlazeLogThresholds[6] = {LogLevel::Trace, LogLevel::Debug, LogLevel::Info,
                                                    LogLevel::Warn,  LogLevel::Error, LogLevel::Fatal};
    static const char* const kBrowserFilterLabels[4] = {"All scripts", "Keyless", "Verified", "Key system"};
    static const char* const kSpyDirLabels[3] = {"All calls", "Outgoing", "Incoming"};
    static const char* const kSettingsTabs[9] = {"Interface", "Performance", "SaveInstance", "Auto-Exec", "Libraries",
                                                 "Emulator",  "Updates",     "Blocklist",    "About"};
    // Open scripts decompiled from the Explorer tree in separate windows.
    {
        std::deque<explorer_script_result_t> results;
        {
            std::lock_guard<std::mutex> lock(g_explorer_script_mutex);
            results.swap(g_explorer_script_results);
        }
        for (auto& result : results)
        {
            g_explorer_decompiling.erase(result.key);
            if (result.cleanup_only)
                continue;
            if (!result.error.empty())
            {
                queue_toast("Explorer", result.error);
                continue;
            }
            script_viewer_window_t* existing = nullptr;
            for (auto& win : g_script_windows)
                if (win.key == result.key)
                {
                    existing = &win;
                    break;
                }
            if (existing)
            {
                existing->title = result.tab_name;
                existing->editor.SetText(result.source);
                existing->open = true;
                existing->focus = true;
            }
            else
            {
                static int next_script_window_id = 1;
                g_script_windows.emplace_back(result.tab_name, result.key, next_script_window_id++);
                auto& win = g_script_windows.back();
                apply_oled_lua_palette(win.editor);
                win.editor.SetText(result.source);
                win.focus = true;
            }
            queue_toast("Explorer", "Opened " + result.tab_name);
        }
    }

    // The DataModel scan walks every instance on the game thread, so it is never
    // run on a timer. It runs when the Explorer tab is opened (if the cached
    // snapshot is stale), when there is no snapshot yet, after an edit that
    // changes the tree, or when the Refresh button is pressed.
    {
        static bool explorer_was_visible = false;
        const bool explorer_visible = c_graphics::show_ui && active_view == 5;
        if (explorer_visible && !g_tree_refresh_pending.load(std::memory_order_acquire))
        {
            const uint64_t explorer_now = GetTickCount64();
            auto snap_now = tree_get_snapshot();
            const bool force_refresh = g_tree_force_refresh.exchange(false);
            const bool just_opened = !explorer_was_visible;
            const bool stale_on_open = just_opened && snap_now && explorer_now - snap_now->fetched_tick > 10000;
            if (force_refresh || !snap_now || stale_on_open)
                tree_request_refresh();
        }
        explorer_was_visible = explorer_visible;
    }

    const float scale = ui_dpi_scale_value();
    // BlazeUI geometry (tokens.json -> geometry), logical px * dpi scale.
    const float frame_pad = 10.0f * scale;
    const float sidebar_w = 192.0f * scale;
    const float panel_gap = 10.0f * scale;
    const float header_h = 60.0f * scale;
    const float shell_round = 16.0f * scale;
    const float panel_round = 12.0f * scale;

    SetNextWindowSizeConstraints(ImVec2(960.0f * scale, 600.0f * scale), ImVec2(FLT_MAX, FLT_MAX));

    ImGuiViewport* viewport = GetMainViewport();
    static bool placed_once = false;
    static ImVec2 drag_target(0.0f, 0.0f);
    static ImVec2 drag_current(0.0f, 0.0f);
    static bool resizing = false;
    static int resize_edges = 0;
    static ImVec2 resize_start_mouse(0.0f, 0.0f);
    static ImVec2 resize_start_pos(0.0f, 0.0f);
    static ImVec2 resize_start_size(0.0f, 0.0f);
    if (!placed_once)
    {
        placed_once = true;
        ImVec2 desired = ImVec2(1120.0f * scale, 700.0f * scale);
        if (desired.x > viewport->WorkSize.x - 40.0f * scale)
            desired.x = ImMax(960.0f * scale, viewport->WorkSize.x - 40.0f * scale);
        if (desired.y > viewport->WorkSize.y - 40.0f * scale)
            desired.y = ImMax(600.0f * scale, viewport->WorkSize.y - 40.0f * scale);
        SetNextWindowSize(desired, ImGuiCond_Always);
        drag_target = ImVec2(viewport->WorkPos.x + (viewport->WorkSize.x - desired.x) * 0.5f,
                             viewport->WorkPos.y + (viewport->WorkSize.y - desired.y) * 0.5f);
        drag_current = drag_target;
    }
    // Ease the window toward the drag target instead of snapping it to the
    // raw mouse delta every frame; this keeps dragging fluid.
    {
        const float k = ImMin(1.0f, ImMin(GetIO().DeltaTime, 0.1f) * 22.0f);
        drag_current.x += (drag_target.x - drag_current.x) * k;
        drag_current.y += (drag_target.y - drag_current.y) * k;
        if (ImFabs(drag_target.x - drag_current.x) < 0.05f)
            drag_current.x = drag_target.x;
        if (ImFabs(drag_target.y - drag_current.y) < 0.05f)
            drag_current.y = drag_target.y;
    }
    SetNextWindowPos(drag_current, ImGuiCond_Always);

    if (main_panel_visible)
    {
        PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        PushStyleColor(ImGuiCol_Border, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));

        if (Begin("##orion_root", nullptr,
                  ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar |
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoDocking |
                      ImGuiWindowFlags_NoBringToFrontOnFocus |
                      // While the panel fades out it must not react to clicks meant for the game.
                      (panel_shown && panel_allowed ? 0 : ImGuiWindowFlags_NoInputs)))
        {
            ImDrawList* dl = GetWindowDrawList();
            const ImVec2 origin = GetWindowPos();
            const ImVec2 size = GetWindowSize();
            const ImVec2 win_min = origin;
            const ImVec2 win_max = ImVec2(origin.x + size.x, origin.y + size.y);
            c_ui::window_pos = origin;
            c_ui::window_size = size;
            c_ui::ui_dpi_scale = scale;
            ImGui::notify_host::g_scale = scale;
            ImGui::notify_host::g_win_x = origin.x;
            ImGui::notify_host::g_win_y = origin.y;
            ImGui::notify_host::g_win_w = size.x;
            ImGui::notify_host::g_win_h = size.y;
            // Border resize: raw IO hit-test because the main/sidebar child
            // windows sit above the root window and swallow the old grip button.
            const ImVec2 mouse_pos = GetIO().MousePos;
            const float resize_band = 6.0f * scale;
            int resize_hover = 0;
            if (mouse_pos.y >= origin.y && mouse_pos.y <= origin.y + size.y)
            {
                if (mouse_pos.x >= origin.x && mouse_pos.x <= origin.x + resize_band)
                    resize_hover |= 1;
                if (mouse_pos.x >= origin.x + size.x - resize_band && mouse_pos.x <= origin.x + size.x)
                    resize_hover |= 2;
            }
            if (mouse_pos.x >= origin.x && mouse_pos.x <= origin.x + size.x)
            {
                if (mouse_pos.y >= origin.y + size.y - resize_band && mouse_pos.y <= origin.y + size.y)
                    resize_hover |= 4;
            }
            if (!resizing && resize_hover != 0 && IsMouseClicked(ImGuiMouseButton_Left))
            {
                resizing = true;
                resize_edges = resize_hover;
                resize_start_mouse = mouse_pos;
                resize_start_pos = origin;
                resize_start_size = size;
            }
            if (resizing)
            {
                if (!IsMouseDown(ImGuiMouseButton_Left))
                {
                    resizing = false;
                    resize_edges = 0;
                }
                else
                {
                    const ImVec2 md = ImVec2(mouse_pos.x - resize_start_mouse.x, mouse_pos.y - resize_start_mouse.y);
                    const float min_w = 720.0f * scale;
                    const float min_h = 430.0f * scale;
                    float new_w = resize_start_size.x;
                    float new_h = resize_start_size.y;
                    float new_x = resize_start_pos.x;
                    float new_y = resize_start_pos.y;
                    if (resize_edges & 2)
                        new_w = ImMax(min_w, resize_start_size.x + md.x);
                    if (resize_edges & 1)
                    {
                        new_w = ImMax(min_w, resize_start_size.x - md.x);
                        new_x = resize_start_pos.x + (resize_start_size.x - new_w);
                    }
                    if (resize_edges & 4)
                        new_h = ImMax(min_h, resize_start_size.y + md.y);
                    const float avail_w = viewport->WorkPos.x + viewport->WorkSize.x - new_x;
                    const float avail_h = viewport->WorkPos.y + viewport->WorkSize.y - new_y;
                    if (avail_w >= min_w)
                        new_w = ImMin(new_w, avail_w);
                    if (avail_h >= min_h)
                        new_h = ImMin(new_h, avail_h);
                    drag_target.x = new_x;
                    drag_target.y = new_y;
                    drag_current.x = new_x;
                    drag_current.y = new_y;
                    SetWindowSize(ImVec2(new_w, new_h));
                }
            }
            const int active_resize = resizing ? resize_edges : resize_hover;
            if (active_resize == 1 || active_resize == 2)
                SetMouseCursor(ImGuiMouseCursor_ResizeEW);
            else if (active_resize == 4)
                SetMouseCursor(ImGuiMouseCursor_ResizeNS);
            else if (active_resize == (1 | 4))
                SetMouseCursor(ImGuiMouseCursor_ResizeNWSE);
            else if (active_resize == (2 | 4))
                SetMouseCursor(ImGuiMouseCursor_ResizeNESW);

            // ── BlazeUI shell: frosted glass backdrop + two inset inner panels ──
            if (c_ui::backdrop_blur_texture)
            {
                const ImVec2 ds = GetIO().DisplaySize;
                const ImVec2 uv0(win_min.x / ImMax(1.0f, ds.x), win_min.y / ImMax(1.0f, ds.y));
                const ImVec2 uv1(win_max.x / ImMax(1.0f, ds.x), win_max.y / ImMax(1.0f, ds.y));
                dl->AddImageRounded(reinterpret_cast<ImTextureID>(c_ui::backdrop_blur_texture), win_min, win_max, uv0,
                                    uv1, IM_COL32_WHITE, shell_round);
            }
            dl->AddRectFilled(win_min, win_max, kGlassShell, shell_round);
            dl->AddRect(win_min, win_max, IM_COL32(255, 255, 255, 13), shell_round, 0, 1.0f);

            auto drag_window = [&]()
            {
                const ImVec2 delta = GetIO().MouseDelta;
                drag_target.x += delta.x;
                drag_target.y += delta.y;
                const float min_x = viewport->WorkPos.x;
                const float max_x = viewport->WorkPos.x + ImMax(0.0f, viewport->WorkSize.x - size.x);
                const float min_y = viewport->WorkPos.y;
                const float max_y = viewport->WorkPos.y + ImMax(0.0f, viewport->WorkSize.y - size.y);
                drag_target.x = ImClamp(drag_target.x, min_x, max_x);
                drag_target.y = ImClamp(drag_target.y, min_y, max_y);
            };

            const ImVec2 sb_min(origin.x + frame_pad, origin.y + frame_pad);
            const ImVec2 sb_max(sb_min.x + sidebar_w, win_max.y - frame_pad);
            const ImVec2 ct_min(sb_max.x + panel_gap, origin.y + frame_pad);
            const ImVec2 ct_max(win_max.x - frame_pad, win_max.y - frame_pad);
            const float sidebar_h = sb_max.y - sb_min.y;
            const float content_w = ct_max.x - ct_min.x;
            const float content_h = ct_max.y - ct_min.y;
            const float body_h = content_h - header_h;
            const float main_w = content_w;

            // Inner panels
            dl->AddRectFilled(sb_min, sb_max, kGlassSidebar, panel_round);
            dl->AddRect(sb_min, sb_max, kBorder, panel_round, 0, 1.0f);
            dl->AddRectFilled(ct_min, ct_max, kGlassMain, panel_round);
            dl->AddRect(ct_min, ct_max, kBorder, panel_round, 0, 1.0f);

            // LocalPlayer profile poll (every 2s while the UI is visible)
            {
                static uint64_t last_profile_poll = 0;
                const uint64_t now_tick = GetTickCount64();
                // Poll quickly until the profile and avatar are known, then only to notice account changes.
                const bool profile_settled = g_localplayer_avatar_userid.load(std::memory_order_acquire) != 0 &&
                                             g_localplayer_avatar_userid.load(std::memory_order_acquire) == [&]
                {
                    std::lock_guard<std::mutex> lock(g_localplayer_mutex);
                    return g_localplayer_userid;
                }();
                if (ui_panel_shown() && now_tick - last_profile_poll > (profile_settled ? 10000u : 2000u))
                {
                    last_profile_poll = now_tick;
                    request_localplayer_profile();
                }
            }

            // ── Sidebar inner panel: brand, nav, LocalPlayer card ──
            SetCursorScreenPos(sb_min);
            PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
            PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
            BeginChild("##sidebar", ImVec2(sidebar_w, sidebar_h), false, ImGuiWindowFlags_NoScrollbar);
            {
                ImDrawList* sdl = GetWindowDrawList();
                const ImVec2 s_org = GetWindowPos();
                const float brand_h = 68.0f * scale;
                SetCursorScreenPos(s_org);
                InvisibleButton("##brand_drag", ImVec2(sidebar_w, brand_h));
                if (IsItemActive() && IsMouseDragging(ImGuiMouseButton_Left) && !resizing && resize_hover == 0)
                    drag_window();
                const float mark_sz = 30.0f * scale;
                const float brand_cy = s_org.y + 34.0f * scale;
                if (c_ui::orion_mark_atlas)
                {
                    const float mh = mark_sz * 0.9f;
                    const float mw = mh * static_cast<float>(orion_mark_width) / static_cast<float>(orion_mark_height);
                    const float mx = s_org.x + 18.0f * scale + (mark_sz - mw) * 0.5f;
                    sdl->AddImage(reinterpret_cast<ImTextureID>(c_ui::orion_mark_atlas),
                                  ImVec2(mx, brand_cy - mh * 0.5f), ImVec2(mx + mw, brand_cy + mh * 0.5f),
                                  ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), kAccent);
                }
                else
                {
                    draw_solar_icon(sdl, ICON_ORION_MARK, ImVec2(s_org.x + 18.0f * scale + mark_sz * 0.5f, brand_cy),
                                    mark_sz, kAccent);
                }
                {
                    ImFont* bf = blaze_brand_font();
                    const char* brand_text = ModuleInfo::BrandTitle;
                    const float brand_track = 1.5f * scale;
                    const float brand_avail = sidebar_w - (18.0f + 30.0f + 10.0f + 8.0f) * scale;
                    float bw_sz = 18.5f * scale;
                    const float natural_w = bf->CalcTextSizeA(bw_sz, FLT_MAX, 0.0f, brand_text).x +
                                            brand_track * static_cast<float>(strlen(brand_text) - 1);
                    if (natural_w > brand_avail)
                        bw_sz *= brand_avail / natural_w;
                    const float bw_h = bf->CalcTextSizeA(bw_sz, FLT_MAX, 0.0f, brand_text).y;
                    blaze_text_tracked(
                        sdl, bf, bw_sz,
                        ImVec2(s_org.x + 18.0f * scale + mark_sz + 10.0f * scale, brand_cy - bw_h * 0.5f), kTextPrimary,
                        brand_text, brand_track);
                }

                static const char* const kNavLabels[6] = {"Editor",   "Console",    "Scripts",
                                                          "Explorer", "Remote Spy", "Settings"};
                static const int kNavViews[6] = {0, 1, 3, 5, 6, 2};
                static const int kNavIcons[6] = {ICON_CODE, ICON_TERMINAL, ICON_SCRIPT,
                                                 ICON_TREE, ICON_RADAR,    ICON_SETTINGS};
                const float item_h = 38.0f * scale;
                const float item_gap = 4.0f * scale;
                const float item_x = s_org.x + 10.0f * scale;
                const float item_w = sidebar_w - 20.0f * scale;
                float ny = s_org.y + 74.0f * scale;
                for (int i = 0; i < 6; ++i)
                {
                    const ImVec2 imin(item_x, ny);
                    const ImVec2 imax(item_x + item_w, ny + item_h);
                    SetCursorScreenPos(imin);
                    char nid[24];
                    snprintf(nid, sizeof(nid), "##sbnav_%d", i);
                    const bool clicked = InvisibleButton(nid, ImVec2(item_w, item_h));
                    const bool hovered = IsItemHovered();
                    const bool active = active_view == kNavViews[i];
                    const float ht = smooth_value_key(GetID(nid), hovered ? 1.0f : 0.0f, 20.0f);
                    if (active)
                    {
                        sdl->AddRectFilled(imin, imax, kBgActive, 10.0f * scale);
                        sdl->AddRectFilled(ImVec2(imin.x, imin.y + (item_h - 16.0f * scale) * 0.5f),
                                           ImVec2(imin.x + 3.0f * scale, imin.y + (item_h + 16.0f * scale) * 0.5f),
                                           kAccent, 2.0f * scale);
                    }
                    else if (ht > 0.01f)
                    {
                        sdl->AddRectFilled(imin, imax, with_alpha(kBgHover, ht), 10.0f * scale);
                    }
                    const ImU32 fg = active ? kTextPrimary : mix_color(kTextMuted, kTextSecondary, ht);
                    draw_solar_icon(sdl, kNavIcons[i], ImVec2(imin.x + 20.0f * scale, imin.y + item_h * 0.5f),
                                    18.0f * scale, fg);
                    ImFont* nf = active ? GetFont() : blaze_reg_font();
                    const float nsz = 15.0f * scale;
                    const float nth = nf->CalcTextSizeA(nsz, FLT_MAX, 0.0f, kNavLabels[i]).y;
                    sdl->AddText(nf, nsz, ImVec2(imin.x + 41.0f * scale, imin.y + (item_h - nth) * 0.5f), fg,
                                 kNavLabels[i]);
                    if (clicked)
                        active_view = kNavViews[i];
                    ny += item_h + item_gap;
                }

                // LocalPlayer profile card (real DisplayName + @username + Roblox avatar)
                {
                    std::string disp, uname;
                    uint64_t uid = 0;
                    {
                        std::lock_guard<std::mutex> lock(g_localplayer_mutex);
                        disp = g_localplayer_display;
                        uname = g_localplayer_name;
                        uid = g_localplayer_userid;
                    }
                    if (disp.empty())
                        disp = "Player";
                    if (uname.empty())
                        uname = "Player";
                    const float av = 38.0f * scale;
                    const ImVec2 av_min(s_org.x + 14.0f * scale, s_org.y + sidebar_h - 18.0f * scale - av);
                    const ImVec2 av_max(av_min.x + av, av_min.y + av);
                    SetCursorScreenPos(ImVec2(s_org.x, av_min.y - 8.0f * scale));
                    InvisibleButton("##profile_card", ImVec2(sidebar_w, av + 16.0f * scale));
                    const bool prof_hover = IsItemHovered();
                    sdl->AddCircleFilled(ImVec2(av_min.x + av * 0.5f, av_min.y + av * 0.5f), av * 0.5f,
                                         IM_COL32(0x34, 0x36, 0x41, 255), 28);
                    if (c_ui::localplayer_avatar_texture &&
                        g_localplayer_avatar_userid.load(std::memory_order_acquire) == uid)
                    {
                        sdl->AddImageRounded(reinterpret_cast<ImTextureID>(c_ui::localplayer_avatar_texture), av_min,
                                             av_max, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), IM_COL32_WHITE, av * 0.5f);
                    }
                    else
                    {
                        char initial[2] = {static_cast<char>(std::toupper(static_cast<unsigned char>(disp[0]))), 0};
                        ImFont* bf2 = blaze_bold_font();
                        const float isz = 15.0f * scale;
                        const ImVec2 its = bf2->CalcTextSizeA(isz, FLT_MAX, 0.0f, initial);
                        sdl->AddText(bf2, isz, ImVec2(av_min.x + (av - its.x) * 0.5f, av_min.y + (av - its.y) * 0.5f),
                                     kTextSecondary, initial);
                    }
                    sdl->AddCircle(ImVec2(av_min.x + av * 0.5f, av_min.y + av * 0.5f), av * 0.5f - 0.5f * scale,
                                   prof_hover ? with_alpha(kAccent, 0.75f) : IM_COL32(255, 255, 255, 22), 28,
                                   1.0f * scale);
                    const float ptx = av_max.x + 11.0f * scale;
                    const float max_tw = s_org.x + sidebar_w - 14.0f * scale - ptx;
                    sdl->PushClipRect(ImVec2(ptx, av_min.y - 2.0f * scale),
                                      ImVec2(ptx + max_tw, av_max.y + 2.0f * scale), true);
                    const float nsz = 14.5f * scale;
                    const float nheight = GetFont()->CalcTextSizeA(nsz, FLT_MAX, 0.0f, disp.c_str()).y;
                    sdl->AddText(GetFont(), nsz, ImVec2(ptx, av_min.y + 3.0f * scale), kTextPrimary, disp.c_str());
                    const std::string sub = "@" + uname;
                    ImFont* rf = blaze_reg_font();
                    const float ssz = 14.0f * scale;
                    sdl->AddText(rf, ssz, ImVec2(ptx, av_min.y + 3.0f * scale + nheight + 1.0f * scale), kTextMuted,
                                 sub.c_str());
                    sdl->PopClipRect();
                    if (prof_hover && uid != 0)
                        SetTooltip("%s\n@%s · UserId %llu", disp.c_str(), uname.c_str(),
                                   static_cast<unsigned long long>(uid));
                }
            }
            EndChild();
            PopStyleColor();
            PopStyleVar();

            // ── Content inner panel: per-view header + view body ──
            SetCursorScreenPos(ct_min);
            PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
            PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
            BeginChild("##content_panel", ImVec2(content_w, content_h), false, ImGuiWindowFlags_NoScrollbar);
            {
                ImDrawList* cdl = GetWindowDrawList();
                const ImVec2 c_org = GetWindowPos();
                // Header controls own the full header area; window dragging is
                // handled by the sidebar brand strip so no invisible button here
                // can steal clicks from the per-view toolbar.
                const float search_w = 310.0f * scale;
                const float search_h = 36.0f * scale;
                const float hdr_y = c_org.y + (header_h - search_h) * 0.5f;
                const float sx = c_org.x + 20.0f * scale;
                const float right_x = c_org.x + content_w - 20.0f * scale;
                const float ctrl_h = 34.0f * scale;
                const float ctrl_y = c_org.y + (header_h - ctrl_h) * 0.5f;
                const float pill_h = 26.0f * scale;
                const float pill_y = c_org.y + (header_h - pill_h) * 0.5f;
                const float ib = 36.0f * scale;
                const float ib_y = c_org.y + (header_h - ib) * 0.5f;

                if (active_view == 0)
                {
                    SetCursorScreenPos(ImVec2(sx, hdr_y));
                    blaze_search_box("##hdr_editor_search", editor_search, sizeof(editor_search), "Search open tabs...",
                                     search_w, search_h, scale);
                    const bool all_mode = g_execute_mode == Instances::DispatchMode::All;
                    const char* mode_label = all_mode ? "All" : "Current";
                    const bool can_run = active_tab >= 0 && active_tab < static_cast<int>(editor_tabs.size());
                    float rx = right_x;
                    auto slot = [&](float w)
                    {
                        rx -= w;
                        const float x = rx;
                        rx -= 8.0f * scale;
                        return x;
                    };
                    const float x_trash = slot(ib);
                    const float x_clip = slot(ib);
                    const float x_copy = slot(ib);
                    const float x_save = slot(ib);
                    const float x_open = slot(ib);
                    const float exec_w = blaze_btn_width("Execute", scale, ICON_PLAY);
                    const float x_exec = slot(exec_w);
                    const float pill_w = blaze_pill_width(mode_label, scale);
                    const float x_pill = slot(pill_w);

                    SetCursorScreenPos(ImVec2(x_pill, pill_y));
                    if (blaze_dd_pill("##hdr_exec_mode", mode_label, scale))
                        g_execute_mode = all_mode ? Instances::DispatchMode::Current : Instances::DispatchMode::All;
                    if (IsItemHovered())
                        SetTooltip("Execution target: %s (click to cycle All / Current)",
                                   all_mode ? "all connected instances" : "current instance");
                    SetCursorScreenPos(ImVec2(x_exec, ctrl_y));
                    if (blaze_btn("##hdr_execute", "Execute", ctrl_h, scale, blaze_btn_kind::primary, ICON_PLAY,
                                  can_run) &&
                        can_run)
                    {
                        execute_script(editor_tabs[active_tab].editor.GetText());
                    }
                    SetCursorScreenPos(ImVec2(x_open, ib_y));
                    if (blaze_icon_btn("##hdr_open", ICON_FOLDER_OPEN, scale, false, "Open file (.lua)"))
                        launch_open_file_dialog();
                    SetCursorScreenPos(ImVec2(x_save, ib_y));
                    if (blaze_icon_btn("##hdr_save", ICON_SAVE, scale, false, "Save script") && can_run)
                        launch_save_file_dialog(editor_tabs[active_tab].name, editor_tabs[active_tab].editor.GetText());
                    SetCursorScreenPos(ImVec2(x_copy, ib_y));
                    if (blaze_icon_btn("##hdr_copy", ICON_COPY, scale, false, "Copy code") && can_run)
                        SetClipboardText(editor_tabs[active_tab].editor.GetText().c_str());
                    SetCursorScreenPos(ImVec2(x_clip, ib_y));
                    if (blaze_icon_btn("##hdr_clip", ICON_CLIPBOARD, scale, false, "Execute clipboard"))
                    {
                        const char* clip = GetClipboardText();
                        if (clip)
                            execute_script(clip);
                    }
                    SetCursorScreenPos(ImVec2(x_trash, ib_y));
                    if (blaze_icon_btn("##hdr_clear", ICON_DELETE, scale, false, "Clear editor") && can_run)
                    {
                        editor_tabs[active_tab].editor.SetText("");
                        mark_tabs_dirty();
                    }
                }
                else if (active_view == 1)
                {
                    game_console_poll_async();
                    SetCursorScreenPos(ImVec2(sx, hdr_y));
                    blaze_search_box("##hdr_log_filter", log_filter, sizeof(log_filter), "Filter logs...", search_w,
                                     search_h, scale);
                    const auto hdr_log_snapshot = log_mgr.snapshot();
                    std::vector<std::string> log_sources;
                    for (const auto& l : *hdr_log_snapshot)
                        if (!l.source.empty())
                            log_sources.push_back(l.source);
                    std::sort(log_sources.begin(), log_sources.end());
                    log_sources.erase(std::unique(log_sources.begin(), log_sources.end()), log_sources.end());
                    const auto matches_log_filter = [&](const LogEntry& l) -> bool
                    {
                        if (!l.visible)
                            return false;
                        if (log_filter[0] && !contains_icase(l.content, log_filter))
                            return false;
                        if (log_min_level > 0 &&
                            static_cast<uint8_t>(l.level) < static_cast<uint8_t>(kBlazeLogThresholds[log_min_level]))
                            return false;
                        if (!log_source_filter.empty() && l.source != log_source_filter)
                            return false;
                        return true;
                    };
                    int hdr_log_count = 0;
                    for (const auto& l : *hdr_log_snapshot)
                        if (matches_log_filter(l))
                            ++hdr_log_count;
                    char count_buf[32];
                    snprintf(count_buf, sizeof(count_buf), "%d entries", hdr_log_count);
                    const float csz = 14.0f * scale;
                    const ImVec2 cts = GetFont()->CalcTextSizeA(csz, FLT_MAX, 0.0f, count_buf);
                    const float chip_w = cts.x + 14.0f * scale;
                    const float chip_h = 20.0f * scale;
                    const char* auto_label = "Auto-scroll";
                    ImFont* rf = blaze_reg_font();
                    const float asz = 13.5f * scale;
                    const float al_w = rf->CalcTextSizeA(asz, FLT_MAX, 0.0f, auto_label).x;
                    const float auto_w = al_w + 8.0f * scale + 32.0f * scale;
                    const float clear_w = blaze_btn_width("Clear", scale, ICON_DELETE);
                    const float pill_w = blaze_pill_width(kBlazeLogLevels[log_min_level], scale);
                    const float src_w = ImMin(150.0f * scale, search_w * 0.72f);
                    const float export_btn_w = 28.0f * scale;
                    float rx = right_x;
                    rx -= clear_w;
                    const float x_clear = rx;
                    rx -= 8.0f * scale;
                    rx -= export_btn_w;
                    const float x_export = rx;
                    rx -= 8.0f * scale;
                    rx -= src_w;
                    const float x_source = rx;
                    rx -= 8.0f * scale;
                    rx -= chip_w;
                    const float x_chip = rx;
                    rx -= 8.0f * scale;
                    rx -= auto_w;
                    const float x_auto = rx;
                    rx -= 8.0f * scale;
                    rx -= pill_w;
                    const float x_pill = rx;

                    SetCursorScreenPos(ImVec2(x_pill, pill_y));
                    int lvl = log_min_level;
                    if (blaze_dropdown("##log_level", kBlazeLogLevels[log_min_level], kBlazeLogLevels, 6, &lvl, scale))
                        log_min_level = lvl;
                    SetCursorScreenPos(ImVec2(x_source, pill_y));
                    std::vector<const char*> source_labels;
                    source_labels.push_back("All sources");
                    for (const auto& src : log_sources)
                        source_labels.push_back(src.c_str());
                    int source_idx = 0;
                    for (size_t si = 0; si < log_sources.size(); ++si)
                        if (log_sources[si] == log_source_filter)
                            source_idx = static_cast<int>(si + 1);
                    if (blaze_dropdown("##log_source", source_labels[source_idx], source_labels.data(),
                                       static_cast<int>(source_labels.size()), &source_idx, scale))
                        log_source_filter =
                            source_idx > 0 ? log_sources[static_cast<size_t>(source_idx - 1)] : std::string();
                    SetCursorScreenPos(ImVec2(x_export, ib_y));
                    if (blaze_icon_btn("##log_export", ICON_EXPORT, scale, false, "Export filtered output (.log)"))
                    {
                        std::string out;
                        for (const auto& l : *hdr_log_snapshot)
                        {
                            if (!matches_log_filter(l))
                                continue;
                            out += l.content;
                            if (out.empty() || out.back() != static_cast<char>(10))
                                out += static_cast<char>(10);
                        }
                        SYSTEMTIME st{};
                        GetLocalTime(&st);
                        char name[64]{};
                        snprintf(name, sizeof(name), "orion_log_%04u%02u%02u_%02u%02u%02u.log", st.wYear, st.wMonth,
                                 st.wDay, st.wHour, st.wMinute, st.wSecond);
                        launch_save_file_dialog(name, std::move(out), SaveFileKind::Log);
                    }
                    cdl->AddText(
                        rf, asz,
                        ImVec2(x_auto,
                               c_org.y + (header_h - rf->CalcTextSizeA(asz, FLT_MAX, 0.0f, auto_label).y) * 0.5f),
                        kTextSecondary, auto_label);
                    SetCursorScreenPos(
                        ImVec2(x_auto + al_w + 8.0f * scale, c_org.y + (header_h - 18.0f * scale) * 0.5f));
                    blaze_toggle("##hdr_auto_scroll", &auto_scroll, scale);
                    cdl->AddRectFilled(ImVec2(x_chip, c_org.y + (header_h - chip_h) * 0.5f),
                                       ImVec2(x_chip + chip_w, c_org.y + (header_h + chip_h) * 0.5f), kAccentSoft,
                                       6.0f * scale);
                    cdl->AddText(GetFont(), csz, ImVec2(x_chip + 7.0f * scale, c_org.y + (header_h - cts.y) * 0.5f),
                                 kAccentLight, count_buf);
                    SetCursorScreenPos(ImVec2(x_clear, ctrl_y));
                    if (blaze_btn("##hdr_log_clear", "Clear", ctrl_h, scale, blaze_btn_kind::normal, ICON_DELETE))
                        log_mgr.clear_log_info();
                }
                else if (active_view == 3)
                {
                    bool submit = false;
                    SetCursorScreenPos(ImVec2(sx, hdr_y));
                    blaze_search_box("##hdr_browser_search", browser_query, sizeof(browser_query),
                                     "Search ScriptBlox...", search_w, search_h, scale, &submit);
                    ImFont* rf = blaze_reg_font();
                    const float osz = 13.5f * scale;
                    const char* order_text = browser_sort_desc ? "Reverse relevance order" : "In relevance order";
                    const float ots_w = rf->CalcTextSizeA(osz, FLT_MAX, 0.0f, order_text).x;
                    const float pill_w = blaze_pill_width(kBrowserFilterLabels[browser_filter], scale);
                    const float small_sz = 30.0f * scale;
                    float rx = right_x;
                    rx -= small_sz;
                    const float x_refresh = rx;
                    rx -= 4.0f * scale;
                    rx -= 20.0f * scale;
                    const float x_sort = rx;
                    rx -= 4.0f * scale;
                    rx -= ots_w + 8.0f * scale;
                    const float x_order = rx;
                    rx -= 4.0f * scale;
                    rx -= pill_w;
                    const float x_pill = rx;
                    SetCursorScreenPos(ImVec2(x_pill, pill_y));
                    int bf = browser_filter;
                    if (blaze_dropdown("##hdr_script_filter", kBrowserFilterLabels[browser_filter],
                                       kBrowserFilterLabels, 4, &bf, scale))
                    {
                        browser_filter = bf;
                        browser_scroll_reset = true;
                        browser_start_search(browser_query);
                    }
                    cdl->AddText(
                        rf, osz,
                        ImVec2(x_order,
                               c_org.y + (header_h - rf->CalcTextSizeA(osz, FLT_MAX, 0.0f, order_text).y) * 0.5f),
                        kTextSecondary, order_text);
                    SetCursorScreenPos(ImVec2(x_sort, c_org.y + (header_h - 20.0f * scale) * 0.5f));
                    {
                        const bool clicked = InvisibleButton("##hdr_sort", ImVec2(20.0f * scale, 20.0f * scale));
                        const bool hov = IsItemHovered();
                        draw_solar_icon(cdl, ICON_SORT, ImVec2(x_sort + 10.0f * scale, c_org.y + header_h * 0.5f),
                                        15.0f * scale, hov ? kTextPrimary : kTextMuted);
                        if (hov)
                            SetTooltip("Toggle result order");
                        if (clicked)
                            browser_sort_desc = !browser_sort_desc;
                    }
                    SetCursorScreenPos(ImVec2(x_refresh, c_org.y + (header_h - small_sz) * 0.5f));
                    if (blaze_icon_btn("##hdr_scripts_refresh", ICON_REFRESH, scale, false, "Refresh results", true))
                    {
                        browser_scroll_reset = true;
                        browser_start_search(browser_query);
                    }
                    if (!browser_loaded)
                    {
                        browser_loaded = true;
                        browser_scroll_reset = true;
                        browser_start_search(browser_query);
                    }
                    if (submit)
                    {
                        browser_scroll_reset = true;
                        browser_start_search(browser_query);
                    }
                }
                else if (active_view == 5)
                {
                    SetCursorScreenPos(ImVec2(sx, hdr_y));
                    blaze_search_box("##hdr_explorer_search", explorer_filter, sizeof(explorer_filter),
                                     "Filter instances...", search_w, search_h, scale);
                    const float small_sz = 30.0f * scale;
                    float rx = right_x;
                    rx -= small_sz;
                    const float x_refresh = rx;
                    rx -= 8.0f * scale;
                    rx -= ib;
                    const float x_scale = rx;
                    rx -= 8.0f * scale;
                    rx -= ib;
                    const float x_rotate = rx;
                    rx -= 8.0f * scale;
                    rx -= ib;
                    const float x_move = rx;
                    rx -= 8.0f * scale;
                    rx -= ib;
                    const float x_select = rx;
                    rx -= 8.0f * scale;
                    rx -= small_sz;
                    const float x_saveinst = rx;
                    SetCursorScreenPos(ImVec2(x_saveinst, c_org.y + (header_h - small_sz) * 0.5f));
                    if (blaze_icon_btn("##hdr_saveinstance", ICON_SAVE, scale, false,
                                       "SaveInstance (uses SaveInstance settings)", true))
                    {
                        Instances::DispatchScript("saveinstance()", Instances::DispatchMode::Current);
                        queue_toast("SaveInstance", "Started saving the instance...");
                    }
                    const int tool_icons[4] = {ICON_CURSOR, ICON_MOVE, ICON_ROTATE, ICON_SCALE};
                    const char* tool_tips[4] = {"Select", "Move", "Rotate", "Scale"};
                    const float tool_xs[4] = {x_select, x_move, x_rotate, x_scale};
                    for (int t = 0; t < 4; ++t)
                    {
                        char tid[32];
                        snprintf(tid, sizeof(tid), "##hdr_tool_%d", t);
                        SetCursorScreenPos(ImVec2(tool_xs[t], ib_y));
                        if (blaze_icon_btn(tid, tool_icons[t], scale, static_cast<int>(g_editor_tool) == t,
                                           tool_tips[t]))
                        {
                            if (static_cast<int>(g_editor_tool) == t)
                                g_editor_tool = editor_tool_t::none;
                            else
                                g_editor_tool = static_cast<editor_tool_t>(t);
                        }
                    }
                    SetCursorScreenPos(ImVec2(x_refresh, c_org.y + (header_h - small_sz) * 0.5f));
                    if (blaze_icon_btn("##hdr_explorer_refresh", ICON_REFRESH, scale, false, "Refresh DataModel", true))
                        g_tree_force_refresh.store(true);
                }
                else if (active_view == 6)
                {
                    SetCursorScreenPos(ImVec2(sx, hdr_y));
                    blaze_search_box("##hdr_spy_filter", spy_filter, sizeof(spy_filter),
                                     "Filter remotes, methods or arguments...", search_w, search_h, scale);
                    const char* pause_label = spy_paused ? "Resume" : "Pause";
                    const int pause_icon = spy_paused ? ICON_PLAY : ICON_PAUSE;
                    const float clear_w = blaze_btn_width("Clear", scale, ICON_DELETE);
                    const float pause_w = blaze_btn_width(pause_label, scale, pause_icon);
                    const float dir_w = blaze_pill_width(kSpyDirLabels[spy_direction], scale);
                    const bool spy_enabled = RemoteSpy::IsEnabled();
                    const char* badge_text = !spy_enabled ? "Enable spy" : (spy_paused ? "Paused" : "Live hook");
                    const float badge_w = blaze_badge_width(badge_text, scale);
                    float rx = right_x;
                    rx -= clear_w;
                    const float x_clear = rx;
                    rx -= 8.0f * scale;
                    rx -= ib;
                    const float x_export = rx;
                    rx -= 8.0f * scale;
                    rx -= pause_w;
                    const float x_pause = rx;
                    rx -= 8.0f * scale;
                    rx -= dir_w;
                    const float x_dir = rx;
                    rx -= 8.0f * scale;
                    rx -= badge_w;
                    const float x_badge = rx;
                    {
                        const float bh = 17.0f * scale;
                        const float btn_h = bh + 8.0f * scale;
                        const ImVec2 badge_pos(x_badge, c_org.y + (header_h - 17.0f * scale) * 0.5f);
                        SetCursorScreenPos(ImVec2(x_badge - 4.0f * scale, c_org.y + (header_h - btn_h) * 0.5f));
                        const bool badge_clicked =
                            InvisibleButton("##hdr_spy_toggle", ImVec2(badge_w + 8.0f * scale, btn_h));
                        const bool badge_hov = IsItemHovered();
                        const ImU32 bfg = badge_hov                     ? kTextPrimary
                                          : (spy_enabled && spy_paused) ? kTextMuted
                                                                        : kAccentLight;
                        const ImU32 bbg = (spy_enabled && spy_paused) ? IM_COL32(0x28, 0x2A, 0x34, 255) : kAccentSoft;
                        blaze_badge(cdl, badge_pos, badge_text, bfg, bbg, scale);
                        if (badge_hov)
                            SetTooltip(spy_enabled ? "Remote Spy is active - click to disable hooks"
                                                   : "Remote Spy is off - click to enable hooks");
                        if (badge_clicked)
                        {
                            RemoteSpy::SetEnabled(!spy_enabled);
                            if (!spy_enabled)
                            {
                                spy_paused = false;
                                RemoteSpy::SetPaused(false);
                                spy_selected_remote = 0;
                                spy_selected_call = 0;
                                spy_remotes.clear();
                                spy_calls.clear();
                            }
                        }
                    }
                    SetCursorScreenPos(ImVec2(x_dir, pill_y));
                    int dir = spy_direction;
                    if (blaze_dropdown("##hdr_spy_dir", kSpyDirLabels[spy_direction], kSpyDirLabels, 3, &dir, scale))
                        spy_direction = dir;
                    SetCursorScreenPos(ImVec2(x_pause, ctrl_y));
                    if (blaze_btn("##hdr_spy_pause", pause_label, ctrl_h, scale, blaze_btn_kind::normal, pause_icon,
                                  spy_enabled))
                    {
                        spy_paused = !spy_paused;
                        RemoteSpy::SetPaused(spy_paused);
                    }
                    SetCursorScreenPos(ImVec2(x_export, ib_y));
                    if (blaze_icon_btn("##hdr_spy_export", ICON_EXPORT, scale, false, "Export captured calls (HTML)"))
                        launch_save_file_dialog("remote_spy.html", RemoteSpy::BuildHtml(), SaveFileKind::Html);
                    SetCursorScreenPos(ImVec2(x_clear, ctrl_y));
                    if (blaze_btn("##hdr_spy_clear", "Clear", ctrl_h, scale, blaze_btn_kind::normal, ICON_DELETE))
                    {
                        RemoteSpy::Clear();
                        spy_selected_remote = 0;
                        spy_selected_call = 0;
                        spy_remotes.clear();
                        spy_calls.clear();
                    }
                }
                else if (active_view == 2)
                {
                    bool submit = false;
                    SetCursorScreenPos(ImVec2(sx, hdr_y));
                    blaze_search_box("##hdr_settings_search", settings_search, sizeof(settings_search),
                                     "Search element", search_w, search_h, scale, &submit);
                    if (submit && settings_search[0])
                    {
                        for (int i = 0; i < 9; ++i)
                        {
                            if (contains_icase(kSettingsTabs[i], settings_search))
                            {
                                settings_section = i;
                                settings_reset_scroll = true;
                                break;
                            }
                        }
                    }
                    std::string uname;
                    {
                        std::lock_guard<std::mutex> lock(g_localplayer_mutex);
                        uname = g_localplayer_display;
                    }
                    if (uname.empty())
                        uname = "Player";
                    ImFont* rf = blaze_reg_font();
                    const float usz = 14.0f * scale;
                    const float u_w = rf->CalcTextSizeA(usz, FLT_MAX, 0.0f, uname.c_str()).x;
                    float rx = right_x;
                    rx -= ib;
                    const float x_folder = rx;
                    rx -= 8.0f * scale;
                    rx -= ib;
                    const float x_reset = rx;
                    rx -= 12.0f * scale;
                    rx -= u_w;
                    const float x_user = rx;
                    cdl->AddText(
                        rf, usz,
                        ImVec2(x_user,
                               c_org.y + (header_h - rf->CalcTextSizeA(usz, FLT_MAX, 0.0f, uname.c_str()).y) * 0.5f),
                        kTextSecondary, uname.c_str());
                    SetCursorScreenPos(ImVec2(x_reset, ib_y));
                    if (blaze_icon_btn("##hdr_settings_reset", ICON_REFRESH, scale, false,
                                       "Reset current section to defaults"))
                    {
                        if (settings_section == 0)
                        {
                            blaze::recompute(blaze::kDefaultTheme, 28.0f, 76);
                            apply_blaze_style();
                            queue_toast("Settings", "Reset Interface to defaults");
                        }
                        else
                        {
                            queue_toast("Settings",
                                        std::string("Reset ") + kSettingsTabs[settings_section] + " to defaults");
                        }
                    }
                    SetCursorScreenPos(ImVec2(x_folder, ib_y));
                    if (blaze_icon_btn("##hdr_settings_folder", ICON_FOLDER_OPEN, scale, false,
                                       "Open Orion data folder"))
                    {
                        if (!Shared::workspace_folder.empty())
                        {
                            const std::wstring folder = Shared::workspace_folder.wstring();
                            ShellExecuteW(nullptr, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                        }
                    }
                }

                // ── View body ──
                SetCursorScreenPos(ImVec2(c_org.x, c_org.y + header_h));
                PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
                PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                BeginChild("##view_body", ImVec2(content_w, body_h), false, ImGuiWindowFlags_NoScrollbar);
                {
                    ImDrawList* mdl = GetWindowDrawList();
                    const ImVec2 m_org = GetWindowPos();

                    if (active_view == 0)
                    {
                        game_console_poll_async();
                        const float pad_x = 20.0f * scale;
                        const float pad_top = 8.0f * scale;
                        const float pad_bottom = 18.0f * scale;
                        const float gap = 10.0f * scale;
                        const float tabstrip_h = 40.0f * scale;
                        const float gc_height = (g_game_console_collapsed ? 35.0f : 152.0f) * scale;
                        const bool can_run = active_tab >= 0 && active_tab < static_cast<int>(editor_tabs.size());
                        const float inner_w = main_w - pad_x * 2.0f;
                        const float tab_y = m_org.y + pad_top;
                        const float tab_h = 32.0f * scale;
                        float tx = m_org.x + pad_x;
                        int tab_to_close = -1;

                        // ── Tab strip ──
                        for (int i = 0; i < static_cast<int>(editor_tabs.size()); ++i)
                        {
                            const std::string& label = editor_tabs[i].name;
                            if (editor_search[0] && !contains_icase(label, editor_search))
                                continue;
                            const bool is_active = (i == active_tab);
                            const ImVec2 tsz = CalcTextSize(label.c_str());
                            const float pad = 12.0f * scale;
                            const float dot = 6.0f * scale;
                            const float close_w = editor_tabs.size() > 1 ? 8.0f * scale + 14.0f * scale : 0.0f;
                            const float tab_w = pad + dot + 8.0f * scale + tsz.x + close_w + pad;
                            SetCursorScreenPos(ImVec2(tx, tab_y));
                            char tab_id[32];
                            snprintf(tab_id, sizeof(tab_id), "##etab_%d", i);
                            if (InvisibleButton(tab_id, ImVec2(tab_w, tab_h)))
                                active_tab = i;
                            const bool tab_hov = IsItemHovered();
                            // The close 'x' button overlaps the tab's right edge;
                            // without this, ImGui keeps HoveredId on the tab button
                            // and the close button can never be hovered or clicked.
                            SetItemAllowOverlap();
                            const float hov_t = smooth_value(tab_id, (tab_hov && !is_active) ? 1.0f : 0.0f, 20.0f);
                            const float round = 9.0f * scale;
                            if (is_active)
                                mdl->AddRectFilled(ImVec2(tx, tab_y), ImVec2(tx + tab_w, tab_y + tab_h), kBgActive,
                                                   round);
                            else if (hov_t > 0.01f)
                                mdl->AddRectFilled(ImVec2(tx, tab_y), ImVec2(tx + tab_w, tab_y + tab_h),
                                                   with_alpha(kBgHover, hov_t), round);
                            const float cy = tab_y + tab_h * 0.5f;
                            const float lua_r = 3.0f * scale;
                            mdl->AddCircleFilled(ImVec2(tx + pad + lua_r, cy), lua_r,
                                                 is_active ? kAccent : mix_color(kTextDim, kTextMuted, hov_t), 12);
                            const float text_x = tx + pad + dot + 8.0f * scale;
                            const ImU32 text_col =
                                is_active ? kTextPrimary : mix_color(kTextMuted, kTextSecondary, hov_t);
                            mdl->PushClipRect(ImVec2(text_x, tab_y),
                                              ImVec2(tx + tab_w - close_w - 4.0f * scale, tab_y + tab_h), true);
                            mdl->AddText(ImVec2(text_x, tab_y + (tab_h - tsz.y) * 0.5f), text_col, label.c_str());
                            mdl->PopClipRect();
                            if (editor_tabs.size() > 1)
                            {
                                const float cx = tx + tab_w - pad - 14.0f * scale;
                                const float ch = 20.0f * scale;
                                SetCursorScreenPos(ImVec2(cx - 3.0f * scale, cy - ch * 0.5f));
                                char close_id[32];
                                snprintf(close_id, sizeof(close_id), "##etabx_%d", i);
                                if (InvisibleButton(close_id, ImVec2(20.0f * scale, ch)))
                                    tab_to_close = i;
                                const bool x_hov = IsItemHovered();
                                draw_solar_icon(mdl, ICON_X, ImVec2(cx + 7.0f * scale, cy), 12.0f * scale,
                                                x_hov ? kBlazeDanger : kTextDim);
                            }
                            tx += tab_w + 6.0f * scale;
                        }
                        {
                            const float add_sz = 30.0f * scale;
                            SetCursorScreenPos(ImVec2(tx, tab_y + (tab_h - add_sz) * 0.5f));
                            if (blaze_icon_btn("##etab_add", ICON_PLUS, scale, false, "New tab", true))
                                add_tab();
                        }
                        if (tab_to_close != -1)
                            close_tab(tab_to_close);

                        // ── Editor card ──
                        const float ed_top = m_org.y + pad_top + tabstrip_h + gap;
                        const ImVec2 ed_min(m_org.x + pad_x, ed_top);
                        const ImVec2 ed_max(m_org.x + pad_x + inner_w, m_org.y + body_h - pad_bottom - gc_height - gap);
                        const float ed_round = 12.0f * scale;
                        mdl->AddRectFilled(ed_min, ed_max, kGlassEditor, ed_round);
                        mdl->AddRect(ed_min, ed_max, IM_COL32(255, 255, 255, 15), ed_round, 0, 1.0f);

                        const float ed_pad = 8.0f * scale;
                        const ImVec2 ed_pos(ed_min.x + ed_pad, ed_min.y + ed_pad);
                        const ImVec2 ed_size(ImMax(80.0f * scale, ed_max.x - ed_min.x - ed_pad * 2.0f),
                                             ImMax(60.0f * scale, ed_max.y - ed_min.y - ed_pad * 2.0f));

                        if (ui_panel_shown() && can_run)
                        {
                            SetCursorScreenPos(ed_pos);
                            ImFont* mono = blaze_mono_font();
                            if (mono)
                                PushFont(mono);
                            editor_tabs[active_tab].editor.Render("##main_editor", ed_size, false);
                            if (mono)
                                PopFont();
                            if (editor_tabs[active_tab].editor.IsTextChanged())
                                mark_tabs_dirty();
                            maybe_autosave_editor_tabs();
                        }

                        // ── OUTPUT panel (game console) ──
                        {
                            const ImVec2 gc_min(m_org.x + pad_x, m_org.y + body_h - pad_bottom - gc_height);
                            const ImVec2 gc_max(gc_min.x + inner_w, gc_min.y + gc_height);
                            const float head_h = 34.0f * scale;
                            blaze_panel_card(mdl, gc_min, gc_max, scale);
                            blaze_panel_head(mdl, gc_min, gc_max, "OUTPUT", scale, 34.0f);

                            const float ch_sz = 22.0f * scale;
                            const float ch_x = gc_max.x - 10.0f * scale - ch_sz;
                            const ImVec2 ch_pos(ch_x, gc_min.y + (head_h - ch_sz) * 0.5f);
                            SetCursorScreenPos(ch_pos);
                            if (InvisibleButton("##gc_toggle", ImVec2(ch_sz, ch_sz)))
                                g_game_console_collapsed = !g_game_console_collapsed;
                            const bool ch_hov = IsItemHovered();
                            if (ch_hov)
                                mdl->AddRectFilled(ch_pos, ImVec2(ch_pos.x + ch_sz, ch_pos.y + ch_sz),
                                                   IM_COL32(255, 255, 255, 16), 6.0f * scale);
                            draw_solar_icon(mdl, g_game_console_collapsed ? ICON_CHEV_RIGHT : ICON_CHEV_DOWN,
                                            ImVec2(ch_pos.x + ch_sz * 0.5f, ch_pos.y + ch_sz * 0.5f), 14.0f * scale,
                                            ch_hov ? kTextPrimary : kTextMuted);

                            const float clear_h = 24.0f * scale;
                            const float clear_w = blaze_btn_width("Clear", scale);
                            SetCursorScreenPos(
                                ImVec2(ch_x - 6.0f * scale - clear_w, gc_min.y + (head_h - clear_h) * 0.5f));
                            if (blaze_btn("##gc_clear", "Clear", clear_h, scale, blaze_btn_kind::ghost))
                                game_console_clear_async();

                            if (!g_game_console_collapsed)
                            {
                                std::vector<game_console_entry_t> entries;
                                {
                                    std::lock_guard<std::mutex> lock(g_game_console_mutex);
                                    entries = g_game_console_entries;
                                }
                                SetCursorScreenPos(ImVec2(gc_min.x, gc_min.y + head_h));
                                PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * scale, 6.0f * scale));
                                PushStyleVar(ImGuiStyleVar_ScrollbarSize, 6.0f * scale);
                                PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                                if (BeginChild("##gc_scroll", ImVec2(gc_max.x - gc_min.x, gc_height - head_h), false,
                                               ImGuiWindowFlags_AlwaysUseWindowPadding))
                                {
                                    ImDrawList* gdl = GetWindowDrawList();
                                    const ImVec2 g_org = GetWindowPos();
                                    ImFont* mono = blaze_mono_font();
                                    const float row_sz = 13.5f * scale;
                                    const float line_h = 19.0f * scale;
                                    const float col_time_w = 66.0f * scale;
                                    const float col_tag_w = 54.0f * scale;
                                    const float row_w = GetContentRegionAvail().x;
                                    const float wrap_w = ImMax(80.0f * scale, row_w - col_time_w - col_tag_w);
                                    if (entries.empty())
                                    {
                                        gdl->AddText(blaze_reg_font(), 13.5f * scale,
                                                     ImVec2(g_org.x + 12.0f * scale, g_org.y + 6.0f * scale),
                                                     kTextMuted, "Game prints, warnings and errors appear here.");
                                    }
                                    else
                                    {
                                        const bool at_bottom = GetScrollY() >= GetScrollMaxY() - 12.0f;
                                        const float x0 = g_org.x + 12.0f * scale;
                                        float y = g_org.y + 6.0f * scale - GetScrollY();
                                        for (const auto& entry : entries)
                                        {
                                            const char* tag = "PRINT";
                                            ImU32 tag_col = kTextSecondary;
                                            if (entry.kind == "warn")
                                            {
                                                tag = "WARN";
                                                tag_col = kBlazeWarn;
                                            }
                                            else if (entry.kind == "error")
                                            {
                                                tag = "ERROR";
                                                tag_col = kBlazeDanger;
                                            }
                                            else if (entry.kind == "info")
                                            {
                                                tag = "INFO";
                                                tag_col = kAccentLight;
                                            }
                                            else if (entry.kind == "attach")
                                            {
                                                tag = "ATTACH";
                                                tag_col = kAccentLight;
                                            }
                                            else if (entry.kind == "exec")
                                            {
                                                tag = "EXEC";
                                                tag_col = kAccentLight;
                                            }
                                            else if (entry.kind == "system")
                                            {
                                                tag = "SHERS";
                                                tag_col = kTextMuted;
                                            }
                                            const ImVec2 msz =
                                                mono->CalcTextSizeA(row_sz, FLT_MAX, wrap_w, entry.text.c_str());
                                            const float row_h = ImMax(line_h, msz.y);
                                            gdl->AddText(mono, row_sz, ImVec2(x0, y), kTextDim, entry.time.c_str());
                                            gdl->AddText(mono, row_sz, ImVec2(x0 + col_time_w, y), tag_col, tag);
                                            gdl->AddText(mono, row_sz, ImVec2(x0 + col_time_w + col_tag_w, y),
                                                         kTextSecondary, entry.text.c_str(), nullptr, wrap_w);
                                            y += row_h;
                                        }
                                        SetCursorScreenPos(ImVec2(x0, y + 4.0f * scale));
                                        Dummy(ImVec2(1.0f, 1.0f));
                                        if (at_bottom)
                                            SetScrollHereY(1.0f);
                                    }
                                }
                                EndChild();
                                PopStyleColor();
                                PopStyleVar(2);
                            }
                        }
                    }
                    else if (active_view == 1)
                    {
                        // ── Console (module log_mgr only) ──
                        const auto log_snapshot = log_mgr.snapshot();
                        const float pad_x = 20.0f * scale;
                        const float pad_top = 8.0f * scale;
                        const float pad_bottom = 18.0f * scale;
                        const ImVec2 card_min(m_org.x + pad_x, m_org.y + pad_top);
                        const ImVec2 card_max(m_org.x + main_w - pad_x, m_org.y + body_h - pad_bottom);
                        blaze_panel_card(mdl, card_min, card_max, scale);

                        SetCursorScreenPos(card_min);
                        PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
                        PushStyleVar(ImGuiStyleVar_ScrollbarSize, 6.0f * scale);
                        PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                        if (BeginChild("##log_scroll", ImVec2(card_max.x - card_min.x, card_max.y - card_min.y), false))
                        {
                            ImDrawList* ldl = GetWindowDrawList();
                            const ImVec2 l_org = GetWindowPos();
                            ImFont* mono = blaze_mono_font();
                            ImFont* reg = blaze_reg_font();
                            const float ts_sz = 13.5f * scale;
                            const float msg_sz = 14.0f * scale;
                            const float row_pad_l = 12.0f * scale;
                            const float ts_w = 150.0f * scale;
                            const float tag_w = 64.0f * scale;
                            const float src_w = 112.0f * scale;
                            const float col_gap = 10.0f * scale;
                            const float tag_h = 20.0f * scale;
                            const float msg_off = row_pad_l + ts_w + col_gap + tag_w + col_gap + src_w + col_gap;
                            const float row_w = card_max.x - card_min.x - 8.0f * scale;
                            const float wrap_w = ImMax(80.0f * scale, row_w - msg_off - 12.0f * scale);
                            float y = l_org.y + 2.0f * scale - GetScrollY();
                            int drawn_rows = 0;
                            for (const auto& l : *log_snapshot)
                            {
                                if (!l.visible)
                                    continue;
                                if (log_filter[0] && !contains_icase(l.content, log_filter))
                                    continue;
                                if (log_min_level > 0 && static_cast<uint8_t>(l.level) <
                                                             static_cast<uint8_t>(kBlazeLogThresholds[log_min_level]))
                                    continue;
                                if (!log_source_filter.empty() && l.source != log_source_filter)
                                    continue;
                                ++drawn_rows;
                                std::string ts;
                                if (!l.content.empty() && l.content[0] == '[')
                                {
                                    const size_t close = l.content.find(']');
                                    if (close != std::string::npos && close > 1)
                                        ts = l.content.substr(1, close - 1);
                                }
                                const char* tag = "INFO";
                                ImU32 tag_fg = kAccentLight;
                                ImU32 tag_bg = kAccentSoft;
                                switch (l.level)
                                {
                                case LogLevel::Trace:
                                    tag = "TRACE";
                                    tag_fg = kTextMuted;
                                    tag_bg = kInputBg;
                                    break;
                                case LogLevel::Debug:
                                    tag = "DEBUG";
                                    tag_fg = kTextSecondary;
                                    tag_bg = kInputBg;
                                    break;
                                case LogLevel::Info:
                                    break;
                                case LogLevel::Warn:
                                    tag = "WARN";
                                    tag_fg = kBlazeWarn;
                                    tag_bg = kBlazeWarnBg;
                                    break;
                                case LogLevel::Error:
                                    tag = "ERROR";
                                    tag_fg = kBlazeDanger;
                                    tag_bg = kBlazeErrorBg;
                                    break;
                                case LogLevel::Fatal:
                                    tag = "FATAL";
                                    tag_fg = kBlazeDanger;
                                    tag_bg = kBlazeErrorBg;
                                    break;
                                default:
                                    break;
                                }
                                std::string text = l.message;
                                while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
                                    text.pop_back();
                                const ImVec2 msz = mono->CalcTextSizeA(msg_sz, FLT_MAX, wrap_w, text.c_str());
                                const float row_h = ImMax(34.0f * scale, msz.y + 14.0f * scale);
                                const float cy = y + row_h * 0.5f;
                                if (y + row_h >= l_org.y && y <= l_org.y + (card_max.y - card_min.y))
                                {
                                    ldl->PushClipRect(ImVec2(l_org.x + row_pad_l, y),
                                                      ImVec2(l_org.x + row_pad_l + ts_w - 4.0f * scale, y + row_h),
                                                      true);
                                    ldl->AddText(mono, ts_sz, ImVec2(l_org.x + row_pad_l, cy - ts_sz * 0.75f), kTextDim,
                                                 ts.c_str());
                                    ldl->PopClipRect();
                                    const float tag_x = l_org.x + row_pad_l + ts_w + col_gap;
                                    const ImVec2 tsz = GetFont()->CalcTextSizeA(14.0f * scale, FLT_MAX, 0.0f, tag);
                                    const float tag_box_w = ImMax(tag_w, tsz.x + 14.0f * scale);
                                    ldl->AddRectFilled(ImVec2(tag_x, cy - tag_h * 0.5f),
                                                       ImVec2(tag_x + tag_box_w, cy + tag_h * 0.5f), tag_bg,
                                                       6.0f * scale);
                                    ldl->AddText(GetFont(), 14.0f * scale,
                                                 ImVec2(tag_x + (tag_box_w - tsz.x) * 0.5f, cy - tsz.y * 0.5f), tag_fg,
                                                 tag);
                                    if (!l.source.empty())
                                    {
                                        const float sx2 = l_org.x + row_pad_l + ts_w + col_gap + tag_w + col_gap;
                                        ldl->PushClipRect(ImVec2(sx2, y), ImVec2(sx2 + src_w - 4.0f * scale, y + row_h),
                                                          true);
                                        ldl->AddText(reg, 14.0f * scale, ImVec2(sx2, cy - 7.0f * scale), kTextSecondary,
                                                     l.source.c_str());
                                        ldl->PopClipRect();
                                    }
                                    ldl->AddText(mono, msg_sz, ImVec2(l_org.x + msg_off, cy - msz.y * 0.5f),
                                                 kTextSecondary, text.c_str(), nullptr, wrap_w);
                                }
                                ldl->AddLine(ImVec2(l_org.x + 12.0f * scale, y + row_h - 0.5f),
                                             ImVec2(l_org.x + row_w - 12.0f * scale, y + row_h - 0.5f), kRowLine, 1.0f);
                                y += row_h;
                            }
                            // Merge LogService output (script print/warn/error) so the
                            // Console tab shows captured game output alongside module logs.
                            {
                                std::vector<game_console_entry_t> game_entries;
                                {
                                    std::lock_guard<std::mutex> lock(g_game_console_mutex);
                                    game_entries = g_game_console_entries;
                                }
                                const bool source_allows_game =
                                    log_source_filter.empty() || log_source_filter == "Game";
                                if (source_allows_game)
                                {
                                    for (const auto& g : game_entries)
                                    {
                                        if (log_filter[0] && !contains_icase(g.text, log_filter))
                                            continue;
                                        if (log_min_level > 2)
                                            continue;
                                        ++drawn_rows;
                                        const char* tag = "PRINT";
                                        ImU32 tag_fg = kAccentLight;
                                        ImU32 tag_bg = kAccentSoft;
                                        if (g.kind == "warn")
                                        {
                                            tag = "WARN";
                                            tag_fg = kBlazeWarn;
                                            tag_bg = kBlazeWarnBg;
                                        }
                                        else if (g.kind == "error")
                                        {
                                            tag = "ERROR";
                                            tag_fg = kBlazeDanger;
                                            tag_bg = kBlazeErrorBg;
                                        }
                                        else if (g.kind == "info")
                                        {
                                            tag = "INFO";
                                        }
                                        const ImVec2 msz = mono->CalcTextSizeA(msg_sz, FLT_MAX, wrap_w, g.text.c_str());
                                        const float row_h = ImMax(34.0f * scale, msz.y + 14.0f * scale);
                                        const float cy = y + row_h * 0.5f;
                                        if (y + row_h >= l_org.y && y <= l_org.y + (card_max.y - card_min.y))
                                        {
                                            ldl->PushClipRect(
                                                ImVec2(l_org.x + row_pad_l, y),
                                                ImVec2(l_org.x + row_pad_l + ts_w - 4.0f * scale, y + row_h), true);
                                            ldl->AddText(mono, ts_sz, ImVec2(l_org.x + row_pad_l, cy - ts_sz * 0.75f),
                                                         kTextDim, g.time.c_str());
                                            ldl->PopClipRect();
                                            const float tag_x = l_org.x + row_pad_l + ts_w + col_gap;
                                            const ImVec2 tsz =
                                                GetFont()->CalcTextSizeA(14.0f * scale, FLT_MAX, 0.0f, tag);
                                            const float tag_box_w = ImMax(tag_w, tsz.x + 14.0f * scale);
                                            ldl->AddRectFilled(ImVec2(tag_x, cy - tag_h * 0.5f),
                                                               ImVec2(tag_x + tag_box_w, cy + tag_h * 0.5f), tag_bg,
                                                               6.0f * scale);
                                            ldl->AddText(GetFont(), 14.0f * scale,
                                                         ImVec2(tag_x + (tag_box_w - tsz.x) * 0.5f, cy - tsz.y * 0.5f),
                                                         tag_fg, tag);
                                            const float sx2 = l_org.x + row_pad_l + ts_w + col_gap + tag_w + col_gap;
                                            ldl->AddText(reg, 14.0f * scale, ImVec2(sx2, cy - 7.0f * scale),
                                                         kTextSecondary, "Game");
                                            ldl->AddText(mono, msg_sz, ImVec2(l_org.x + msg_off, cy - msz.y * 0.5f),
                                                         kTextSecondary, g.text.c_str(), nullptr, wrap_w);
                                        }
                                        ldl->AddLine(ImVec2(l_org.x + 12.0f * scale, y + row_h - 0.5f),
                                                     ImVec2(l_org.x + row_w - 12.0f * scale, y + row_h - 0.5f),
                                                     kRowLine, 1.0f);
                                        y += row_h;
                                    }
                                }
                            }
                            if (drawn_rows == 0)
                            {
                                const char* empty_text = log_filter[0] || log_min_level > 0
                                                             ? "No log entries match the filter."
                                                             : "No log entries yet.";
                                ldl->AddText(reg, 13.5f * scale,
                                             ImVec2(l_org.x + 16.0f * scale, l_org.y + 14.0f * scale), kTextMuted,
                                             empty_text);
                            }
                            SetCursorScreenPos(ImVec2(l_org.x, y + 6.0f * scale));
                            Dummy(ImVec2(1.0f, 1.0f));
                            if (auto_scroll && GetScrollY() >= GetScrollMaxY() - 14.0f)
                                SetScrollHereY(1.0f);
                        }
                        EndChild();
                        PopStyleColor();
                        PopStyleVar(2);
                    }
                    else if (active_view == 2)
                    {
                        // ── Settings ──
                        static const char* kSettingsSubtitles[] = {
                            "Overlay, keybind and diagnostic options",
                            "FPS cap, AFK rendering and server tools",
                            "Save place defaults, filters and performance",
                            "Global and per-place auto-exec scripts",
                            "Runtime library toggles",
                            "Emulator flags, console and HWID profile",
                            "Module updates and unloading",
                            "Choose which APIs and services are blocked for scripts",
                            "Version, target build and credits",
                        };
                        static const int kSettingsIcons[] = {ICON_SETTINGS, ICON_PULSE, ICON_SAVE,
                                                             ICON_PLAY,     ICON_CODE,  ICON_PLUG,
                                                             ICON_REFRESH,  ICON_STOP,  ICON_GLOBE};
                        const float settings_nav_w = 176.0f * scale;
                        const float settings_content_w = main_w - settings_nav_w;
                        constexpr int kSettingsTabCount =
                            static_cast<int>(sizeof(kSettingsTabs) / sizeof(kSettingsTabs[0]));

                        PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
                        BeginChild("##settings_nav", ImVec2(settings_nav_w, body_h), false,
                                   ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
                        {
                            ImDrawList* ndl = GetWindowDrawList();
                            const ImVec2 n_org = GetWindowPos();
                            ndl->AddRectFilled(n_org, ImVec2(n_org.x + settings_nav_w, n_org.y + body_h), kGlassDrawer);
                            ndl->AddLine(ImVec2(n_org.x + settings_nav_w - 0.5f, n_org.y),
                                         ImVec2(n_org.x + settings_nav_w - 0.5f, n_org.y + body_h), kRowLine, 1.0f);
                            // sd-caption
                            blaze_text_tracked(ndl, GetFont(), 12.5f * scale,
                                               ImVec2(n_org.x + 16.0f * scale, n_org.y + 14.0f * scale), kTextDim,
                                               "SETTINGS", 1.2f * scale);
                            const float tab_h = 34.0f * scale;
                            const float tab_gap = 2.0f * scale;
                            const float item_x = n_org.x + 8.0f * scale;
                            const float item_w = settings_nav_w - 16.0f * scale;
                            float ty = n_org.y + 38.0f * scale;
                            for (int i = 0; i < kSettingsTabCount; ++i)
                            {
                                if (settings_search[0] && !contains_icase(kSettingsTabs[i], settings_search))
                                    continue;
                                const ImVec2 p(item_x, ty);
                                const ImVec2 e(p.x + item_w, p.y + tab_h);
                                SetCursorScreenPos(p);
                                char id[32];
                                snprintf(id, sizeof(id), "##settings_tab_%d", i);
                                const bool clicked = InvisibleButton(id, ImVec2(item_w, tab_h));
                                const bool hovered = IsItemHovered();
                                const bool active = settings_section == i;
                                const float ht = smooth_value(id, hovered ? 1.0f : 0.0f, 20.0f);
                                if (active)
                                {
                                    ndl->AddRectFilled(p, e, kBgActive, 8.0f * scale);
                                    ndl->AddRectFilled(ImVec2(p.x, p.y + (tab_h - 16.0f * scale) * 0.5f),
                                                       ImVec2(p.x + 3.0f * scale, p.y + (tab_h + 16.0f * scale) * 0.5f),
                                                       kAccent, 2.0f * scale);
                                }
                                else if (ht > 0.01f)
                                {
                                    ndl->AddRectFilled(p, e, IM_COL32(255, 255, 255, static_cast<int>(6.0f * ht)),
                                                       8.0f * scale);
                                }
                                ImFont* nf = active ? GetFont() : blaze_reg_font();
                                const float nsz = 14.5f * scale;
                                const float nth = nf->CalcTextSizeA(nsz, FLT_MAX, 0.0f, kSettingsTabs[i]).y;
                                ndl->AddText(nf, nsz, ImVec2(p.x + 11.0f * scale, p.y + (tab_h - nth) * 0.5f),
                                             active ? kTextPrimary : mix_color(kTextMuted, kTextSecondary, ht),
                                             kSettingsTabs[i]);
                                if (clicked && settings_section != i)
                                {
                                    settings_section = i;
                                    settings_reset_scroll = true;
                                }
                                ty += tab_h + tab_gap;
                            }
                        }
                        EndChild();
                        SameLine(0.0f, 0.0f);
                        BeginChild("##settings_scroll", ImVec2(settings_content_w, body_h), false);
                        if (settings_reset_scroll)
                        {
                            SetScrollY(0.0f);
                            settings_reset_scroll = false;
                        }
                        {
                            ImDrawList* sdl = GetWindowDrawList();
                            const ImVec2 s_org = GetWindowPos();
                            const float scroll = GetScrollY();
                            const float pad_x = 20.0f * scale;
                            const float max_col = 760.0f * scale;
                            const float w = ImMin(max_col, settings_content_w - pad_x * 2.0f);
                            const float x = s_org.x + (settings_content_w - w) * 0.5f;
                            float y = s_org.y + 10.0f * scale - scroll;

                            ImFont* bold_font = GetIO().Fonts->Fonts.Size > 2 ? GetIO().Fonts->Fonts[2] : GetFont();
                            const int active_section =
                                (settings_section >= 0 && settings_section < kSettingsTabCount) ? settings_section : 0;
                            const char* active_title = kSettingsTabs[active_section];
                            const char* active_subtitle = kSettingsSubtitles[active_section];
                            // sec-head: 13px semibold #A8ABB9 title + 11px dim meta
                            sdl->AddText(GetFont(), 14.5f * scale, ImVec2(x, y + 10.0f * scale), kSecHead,
                                         active_title);
                            {
                                ImFont* rf = blaze_reg_font();
                                const float msz = 14.0f * scale;
                                const float mw2 = rf->CalcTextSizeA(msz, FLT_MAX, 0.0f, active_subtitle).x;
                                sdl->AddText(rf, msz, ImVec2(x + w - mw2, y + 11.0f * scale), kTextDim,
                                             active_subtitle);
                            }
                            y += 36.0f * scale;

                            const float card_pad = 16.0f * scale;
                            const float row_h = 52.0f * scale;
                            const float toggle_w = 32.0f * scale;
                            const float toggle_h = 18.0f * scale;
                            const float card_radius = 12.0f * scale;
                            const float chip_h = 28.0f * scale;

                            auto section_label = [&](const char* text)
                            {
                                y += 14.0f * scale;
                                sdl->AddText(GetFont(), 14.5f * scale, ImVec2(x, y + 10.0f * scale), kSecHead, text);
                                y += 34.0f * scale;
                            };
                            auto card = [&](float height) { (void)height; };
                            auto sep = [&](float top)
                            { sdl->AddLine(ImVec2(x + card_pad, top), ImVec2(x + w - card_pad, top), kRowLine, 1.0f); };
                            auto row_text = [&](const char* title, const char* desc, float top)
                            {
                                const float clip_w = w - card_pad * 2.0f - toggle_w - 18.0f * scale;
                                sdl->PushClipRect(ImVec2(x + card_pad, top + 4.0f * scale),
                                                  ImVec2(x + card_pad + clip_w, top + row_h), true);
                                sdl->AddText(ImVec2(x + card_pad, top + 9.0f * scale), kTextSecondary, title);
                                if (desc && desc[0])
                                {
                                    ImFont* rf = blaze_reg_font();
                                    sdl->AddText(rf, 13.5f * scale, ImVec2(x + card_pad, top + 28.0f * scale),
                                                 kTextMuted, desc);
                                }
                                sdl->PopClipRect();
                            };
                            auto toggle_row = [&](const char* id, const char* title, const char* desc, bool* value,
                                                  float top, bool last)
                            {
                                SetCursorScreenPos(
                                    ImVec2(x + w - card_pad - toggle_w, top + (row_h - toggle_h) * 0.5f));
                                const bool changed = draw_toggle(id, value, scale);
                                row_text(title, desc, top);
                                if (!last)
                                    sep(top + row_h);
                                return changed;
                            };

                            if (settings_section == 0)
                            {
                                // ── Color theme showcase (mockup .theme-showcase / .theme-grid) ──
                                {
                                    sdl->AddText(GetFont(), 14.5f * scale, ImVec2(x, y + 10.0f * scale), kSecHead,
                                                 "Color theme");
                                    {
                                        ImFont* rf = blaze_reg_font();
                                        const float msz = 14.0f * scale;
                                        const char* curname = blaze::g.name;
                                        const float mw2 = rf->CalcTextSizeA(msz, FLT_MAX, 0.0f, curname).x;
                                        sdl->AddText(rf, msz, ImVec2(x + w - mw2, y + 11.0f * scale), kTextDim,
                                                     curname);
                                    }
                                    y += 36.0f * scale;
                                    const float gap_tc = 10.0f * scale;
                                    const float card_w = (w - gap_tc * 5.0f) / 6.0f;
                                    const float card_h = 50.0f * scale;
                                    for (int ti = 0; ti < blaze::kThemeCount; ++ti)
                                    {
                                        const int col = ti % 6;
                                        const int row = ti / 6;
                                        const ImVec2 p(x + col * (card_w + gap_tc), y + row * (card_h + gap_tc));
                                        const ImVec2 e(p.x + card_w, p.y + card_h);
                                        char tid[32];
                                        snprintf(tid, sizeof(tid), "##theme_card_%d", ti);
                                        SetCursorScreenPos(p);
                                        const bool clicked = InvisibleButton(tid, ImVec2(card_w, card_h));
                                        const bool hov = IsItemHovered();
                                        const blaze::ThemeBase& th = blaze::kThemes[ti];
                                        const bool active = blaze::g.theme_index == ti;
                                        const ImU32 bg = blaze::mix(th.side, IM_COL32_WHITE, hov ? 0.08f : 0.0f);
                                        sdl->AddRectFilled(p, e, with_alpha(bg, 0.9f), 10.0f * scale);
                                        sdl->AddRect(p, e, active ? th.accent : IM_COL32(255, 255, 255, 18),
                                                     10.0f * scale, 0, active ? 1.5f * scale : 1.0f * scale);
                                        const float dy = p.y + 12.0f * scale;
                                        const float dsz = 13.0f * scale;
                                        const ImU32 dots[3] = {th.accent, th.accent_light,
                                                               blaze::mix(th.side, th.accent, 0.13f)};
                                        for (int d = 0; d < 3; ++d)
                                            sdl->AddCircleFilled(
                                                ImVec2(p.x + 9.0f * scale + d * (dsz + 5.0f * scale) + dsz * 0.5f, dy),
                                                dsz * 0.5f, dots[d], 14);
                                        sdl->AddRectFilled(
                                            ImVec2(e.x - 9.0f * scale - 26.0f * scale, dy - 2.0f * scale),
                                            ImVec2(e.x - 9.0f * scale, dy + 2.0f * scale), th.accent, 2.0f * scale);
                                        sdl->PushClipRect(ImVec2(p.x + 9.0f * scale, p.y + 26.0f * scale),
                                                          ImVec2(e.x - 6.0f * scale, e.y - 2.0f * scale), true);
                                        sdl->AddText(GetFont(), 14.0f * scale,
                                                     ImVec2(p.x + 9.0f * scale, p.y + 29.0f * scale), th.text, th.name);
                                        sdl->PopClipRect();
                                        if (clicked && blaze::g.theme_index != ti)
                                        {
                                            blaze::set_theme(ti);
                                            apply_blaze_style();
                                            queue_toast("Theme", std::string("Theme set to ") + th.name);
                                        }
                                    }
                                    y += card_h * 2.0f + gap_tc + 12.0f * scale;
                                }

                                // ── Appearance: live glass sliders ──
                                section_label("APPEARANCE");
                                {
                                    const float top = y;
                                    float ry = top + 4.0f * scale;
                                    row_text("Background blur radius", "Blur strength of the frosted glass backdrop",
                                             ry);
                                    {
                                        float blur_v = blaze::g.blur_radius;
                                        SetCursorScreenPos(ImVec2(x + w - card_pad - 150.0f * scale,
                                                                  ry + (row_h - 16.0f * scale) * 0.5f));
                                        if (blaze_slider("##set_blur", &blur_v, 10.0f, 50.0f, scale, "px", 0, 1.0f))
                                            blaze::set_blur(blur_v);
                                    }
                                    sep(ry + row_h);
                                    ry += row_h;
                                    row_text("Panel tint opacity", "Opacity of the frosted content panel", ry);
                                    {
                                        float alpha_v = static_cast<float>(blaze::g.panel_alpha_pct);
                                        SetCursorScreenPos(ImVec2(x + w - card_pad - 150.0f * scale,
                                                                  ry + (row_h - 16.0f * scale) * 0.5f));
                                        if (blaze_slider("##set_alpha", &alpha_v, 40.0f, 100.0f, scale, "%", 0, 1.0f))
                                        {
                                            blaze::set_panel_alpha(static_cast<int>(alpha_v + 0.5f));
                                            apply_theme_palette();
                                        }
                                    }
                                    y = top + row_h * 2.0f + 8.0f * scale;
                                }

                                // INTERFACE
                                section_label("INTERFACE");
                                {
                                    const int rows = 7;
                                    const float top = y;
                                    card(rows * row_h + 8.0f * scale);
                                    float ry = top + 4.0f * scale;

                                    bool afk = antiafk::enabled.load();
                                    if (toggle_row("##set_antiafk", "Anti-AFK", "Prevent idle disconnect while in game",
                                                   &afk, ry, false))
                                        antiafk::set_enabled(afk);
                                    ry += row_h;

                                    bool autoexec = FeatureGates::AutoExecEnabled();
                                    if (toggle_row("##set_autoexec", "Auto-exec scripts",
                                                   "Run global & per-game autoexec scripts when joining", &autoexec, ry,
                                                   false))
                                        FeatureGates::SetAutoExecEnabled(autoexec);
                                    ry += row_h;

                                    bool fps_overlay = FeatureGates::FpsOverlayEnabled();
                                    if (toggle_row("##set_fps_overlay", "FPS counter",
                                                   "Show a small FPS readout in the top-right corner", &fps_overlay, ry,
                                                   false))
                                        FeatureGates::SetFpsOverlayEnabled(fps_overlay);
                                    ry += row_h;

                                    // Custom Toggle Keybind row
                                    {
                                        const bool listening =
                                            c_graphics::capturing_toggle_key.load(std::memory_order_acquire);
                                        row_text("Toggle keybind",
                                                 listening ? "Press any key to bind (Esc to cancel)"
                                                           : "Primary key to show/hide SherSploitt overlay",
                                                 ry);
                                        const std::string toggle_key_name =
                                            c_graphics::get_toggle_key_name(c_graphics::get_toggle_key());
                                        const std::string btn_label = listening ? "Press key..." : toggle_key_name;
                                        const float kb_w = 96.0f * scale;
                                        const float kb_h = 26.0f * scale;
                                        SetCursorScreenPos(ImVec2(x + w - card_pad - kb_w, ry + (row_h - kb_h) * 0.5f));
                                        if (browser_button("##set_toggle_key", btn_label.c_str(), kb_w, kb_h,
                                                           listening))
                                            c_graphics::capturing_toggle_key.store(!listening,
                                                                                   std::memory_order_release);
                                        sep(ry + row_h);
                                    }
                                    ry += row_h;

                                    bool mcp_enabled = FeatureGates::McpEnabled();
                                    const bool mcp_up = Mcp::IsRunning();
                                    const std::string mcp_desc =
                                        mcp_up ? "Listening on " + Mcp::Url()
                                               : "Local MCP endpoint so AI tools can use this client";
                                    if (toggle_row("##set_mcp", "MCP server", mcp_desc.c_str(), &mcp_enabled, ry,
                                                   false))
                                        FeatureGates::SetMcpEnabled(mcp_enabled);
                                    ry += row_h;

                                    {
                                        row_text("MCP connection",
                                                 mcp_up
                                                     ? "Copy the 'claude mcp add' command (contains your access token)"
                                                     : "Turn on the MCP server first",
                                                 ry);
                                        const float mb_w = 120.0f * scale;
                                        const float mb_h = 26.0f * scale;
                                        SetCursorScreenPos(ImVec2(x + w - card_pad - mb_w, ry + (row_h - mb_h) * 0.5f));
                                        if (browser_button("##set_mcp_copy", "Copy command", mb_w, mb_h, false, mcp_up))
                                        {
                                            const std::string command = Mcp::ClientCommand();
                                            if (!command.empty())
                                            {
                                                SetClipboardText(command.c_str());
                                                queue_toast("MCP", "Copied the MCP setup command to the clipboard");
                                            }
                                        }
                                        sep(ry + row_h);
                                    }
                                    ry += row_h;

                                    bool logs_enabled = FeatureGates::Logs();
                                    if (toggle_row("##set_logs", "Diagnostic logs", "Write diagnostic logs to disk",
                                                   &logs_enabled, ry, true))
                                        FeatureGates::SetLogsEnabled(logs_enabled);

                                    y = top + rows * row_h + 8.0f * scale;
                                }
                            }

                            if (settings_section == 1)
                            {
                                // PERFORMANCE & SERVER TOOLS
                                section_label("PERFORMANCE & SERVER TOOLS");
                                {
                                    static bool disable_3d_render = false;
                                    static int fps_cap_val = 0; // 0 = uncapped
                                    static char fps_custom_buf[16] = {};
                                    const int rows = 4;
                                    const float top = y;
                                    card(rows * row_h + 8.0f * scale);
                                    float ry = top + 4.0f * scale;

                                    if (toggle_row("##set_3d_render", "Disable 3D rendering (AFK mode)",
                                                   "Drops GPU/CPU usage when farming or running multi-instance",
                                                   &disable_3d_render, ry, false))
                                    {
                                        const std::string lua =
                                            disable_3d_render
                                                ? "pcall(function() "
                                                  "game:GetService('RunService'):Set3dRenderingEnabled(false) "
                                                  "end)"
                                                : "pcall(function() "
                                                  "game:GetService('RunService'):Set3dRenderingEnabled(true) "
                                                  "end)";
                                        execute_script(lua);
                                    }
                                    ry += row_h;

                                    // FPS Cap row
                                    {
                                        char fps_desc[64];
                                        if (fps_cap_val == 0)
                                            snprintf(fps_desc, sizeof(fps_desc), "Current target: Uncapped");
                                        else
                                            snprintf(fps_desc, sizeof(fps_desc), "Current target: %d FPS", fps_cap_val);
                                        sdl->AddText(ImVec2(x + card_pad, ry + 13.0f * scale), kTextPrimary, "FPS cap");
                                        sdl->AddText(ImVec2(x + card_pad, ry + 33.0f * scale), kTextSecondary,
                                                     fps_desc);

                                        static const int presets[] = {0, 30, 60, 120, 240};
                                        static const char* preset_labels[] = {"Max", "30", "60", "120", "240"};
                                        const float pb_w = 42.0f * scale;
                                        const float pb_h = 24.0f * scale;
                                        const float pb_gap = 4.0f * scale;
                                        float px = x + w - card_pad - (pb_w * 5.0f + pb_gap * 4.0f);
                                        for (int pi = 0; pi < 5; ++pi)
                                        {
                                            char pid[32];
                                            snprintf(pid, sizeof(pid), "##fps_preset_%d", presets[pi]);
                                            SetCursorScreenPos(ImVec2(px, ry + (row_h - pb_h) * 0.5f));
                                            if (browser_button(pid, preset_labels[pi], pb_w, pb_h,
                                                               fps_cap_val == presets[pi]))
                                            {
                                                fps_cap_val = presets[pi];
                                                execute_script("if setfpscap then setfpscap(" +
                                                               std::to_string(fps_cap_val) + ") end");
                                            }
                                            px += pb_w + pb_gap;
                                        }
                                        sep(ry + row_h);
                                    }
                                    ry += row_h;

                                    // Custom FPS cap row
                                    {
                                        sdl->AddText(ImVec2(x + card_pad, ry + 13.0f * scale), kTextPrimary,
                                                     "Custom FPS cap");
                                        sdl->AddText(ImVec2(x + card_pad, ry + 33.0f * scale), kTextSecondary,
                                                     "Enter a target from 0 to 9999 FPS");
                                        const float apply_w = chip_btn_width("Apply", scale);
                                        const float field_w = 96.0f * scale;
                                        const float field_h = chip_h;
                                        const float field_x = x + w - card_pad - apply_w - 8.0f * scale - field_w;
                                        SetCursorScreenPos(ImVec2(field_x, ry + (row_h - field_h) * 0.5f));
                                        PushStyleVar(ImGuiStyleVar_FrameRounding, 8.0f * scale);
                                        PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f * scale, 5.0f * scale));
                                        PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.039f, 0.039f, 0.039f, 1.0f));
                                        PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.102f, 0.102f, 0.102f, 1.0f));
                                        PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.141f, 0.141f, 0.141f, 1.0f));
                                        SetNextItemWidth(field_w);
                                        InputTextWithHint("##fps_custom", "Custom", fps_custom_buf,
                                                          sizeof(fps_custom_buf), ImGuiInputTextFlags_CharsDecimal);
                                        PopStyleColor(3);
                                        PopStyleVar(2);
                                        SetCursorScreenPos(
                                            ImVec2(field_x + field_w + 8.0f * scale, ry + (row_h - chip_h) * 0.5f));
                                        if (chip_btn("##fps_apply", "Apply", scale, true) && fps_custom_buf[0] != '\0')
                                        {
                                            char* end = nullptr;
                                            const long value = std::strtol(fps_custom_buf, &end, 10);
                                            if (end != fps_custom_buf)
                                            {
                                                fps_cap_val = static_cast<int>(std::clamp(value, 0L, 9999L));
                                                std::snprintf(fps_custom_buf, sizeof(fps_custom_buf), "%d",
                                                              fps_cap_val);
                                                execute_script("if setfpscap then setfpscap(" +
                                                               std::to_string(fps_cap_val) + ") end");
                                            }
                                        }
                                        sep(ry + row_h);
                                    }
                                    ry += row_h;

                                    // Quick Server Tools row
                                    {
                                        const auto self_info = Instances::GetSelf();
                                        sdl->AddText(ImVec2(x + card_pad, ry + 13.0f * scale), kTextPrimary,
                                                     "Server tools");
                                        char srv_desc[96];
                                        if (self_info.placeId != 0 && !self_info.jobId.empty())
                                            snprintf(srv_desc, sizeof(srv_desc), "Place %llu  \xC2\xB7  Job %.12s...",
                                                     static_cast<unsigned long long>(self_info.placeId),
                                                     self_info.jobId.c_str());
                                        else
                                            snprintf(srv_desc, sizeof(srv_desc),
                                                     "Rejoin, hop to another server, or copy JobId");
                                        sdl->AddText(ImVec2(x + card_pad, ry + 33.0f * scale), kTextSecondary,
                                                     srv_desc);

                                        const float sb_h = 26.0f * scale;
                                        const float sb_y = ry + (row_h - sb_h) * 0.5f;
                                        const float copy_w = 80.0f * scale;
                                        const float hop_w = 84.0f * scale;
                                        const float rej_w = 64.0f * scale;
                                        float sx = x + w - card_pad;

                                        sx -= copy_w;
                                        SetCursorScreenPos(ImVec2(sx, sb_y));
                                        if (browser_button("##srv_copy_job", "Copy JobId", copy_w, sb_h, false,
                                                           !self_info.jobId.empty()))
                                        {
                                            SetClipboardText(self_info.jobId.c_str());
                                            queue_toast("Server", "Copied JobId to clipboard");
                                        }
                                        sx -= 5.0f * scale + hop_w;
                                        SetCursorScreenPos(ImVec2(sx, sb_y));
                                        if (browser_button("##srv_hop", "Server Hop", hop_w, sb_h, false))
                                        {
                                            static const char* kServerHopLua =
                                                "task.spawn(function() "
                                                "local HS=game:GetService('HttpService') local "
                                                "TS=game:GetService('TeleportService') "
                                                "local ok,body=pcall(function() return "
                                                "game:HttpGet('https://games.roblox.com/v1/games/'..game.PlaceId..'/"
                                                "servers/"
                                                "Public?sortOrder=Asc&limit=100') end) "
                                                "if not ok or not body then return end "
                                                "local data=HS:JSONDecode(body) "
                                                "if data and data.data then for _,s in ipairs(data.data) do "
                                                "if s.id~=game.JobId and s.playing<s.maxPlayers then "
                                                "TS:TeleportToPlaceInstance(game.PlaceId,s.id) return end "
                                                "end end end)";
                                            Instances::DispatchScript(kServerHopLua, Instances::DispatchMode::Current);
                                            queue_toast("Server", "Searching for another server...");
                                        }
                                        sx -= 5.0f * scale + rej_w;
                                        SetCursorScreenPos(ImVec2(sx, sb_y));
                                        if (browser_button("##srv_rejoin", "Rejoin", rej_w, sb_h, true))
                                        {
                                            Instances::DispatchScript(
                                                "game:GetService('TeleportService'):TeleportToPlaceInstance("
                                                "game.PlaceId, game.JobId)",
                                                Instances::DispatchMode::Current);
                                            queue_toast("Server", "Rejoining current server...");
                                        }
                                    }

                                    y = top + rows * row_h + 8.0f * scale;
                                }
                            }

                            if (settings_section == 2)
                            {
                                // SAVEINSTANCE
                                section_label("SAVEINSTANCE");
                                {
                                    static bool si_init = false;
                                    static SaveInstanceSettings::Config si_cfg;
                                    static char si_custom_name[128] = {};
                                    static char si_subfolder[128] = {};
                                    static char si_ignore_names[1024] = {};
                                    static char si_ignore_classes[1024] = {};
                                    static char si_skip_props[1024] = {};
                                    static char si_decompiler_flags[256] = {};
                                    static bool si_dirty = false;
                                    static std::chrono::steady_clock::time_point si_dirty_since{};

                                    auto si_copy_buf = [](char* dst, size_t cap, const std::string& src)
                                    { snprintf(dst, cap, "%s", src.c_str()); };
                                    auto si_sync_buffers = [&]()
                                    {
                                        si_copy_buf(si_custom_name, sizeof(si_custom_name), si_cfg.customFileName);
                                        si_copy_buf(si_subfolder, sizeof(si_subfolder), si_cfg.outputSubfolder);
                                        si_copy_buf(si_ignore_names, sizeof(si_ignore_names), si_cfg.ignoreNames);
                                        si_copy_buf(si_ignore_classes, sizeof(si_ignore_classes), si_cfg.ignoreClasses);
                                        si_copy_buf(si_skip_props, sizeof(si_skip_props), si_cfg.skipProperties);
                                        si_copy_buf(si_decompiler_flags, sizeof(si_decompiler_flags),
                                                    si_cfg.decompilerFlags);
                                    };
                                    auto si_mark_dirty = [&]()
                                    {
                                        si_dirty = true;
                                        si_dirty_since = std::chrono::steady_clock::now();
                                    };
                                    auto si_flush_save = [&]()
                                    {
                                        si_cfg.customFileName = si_custom_name;
                                        si_cfg.outputSubfolder = si_subfolder;
                                        si_cfg.ignoreNames = si_ignore_names;
                                        si_cfg.ignoreClasses = si_ignore_classes;
                                        si_cfg.skipProperties = si_skip_props;
                                        si_cfg.decompilerFlags = si_decompiler_flags;
                                        SaveInstanceSettings::Store(si_cfg);
                                        si_cfg = SaveInstanceSettings::Get();
                                        si_sync_buffers();
                                        si_dirty = false;
                                    };

                                    if (!si_init)
                                    {
                                        si_cfg = SaveInstanceSettings::Get();
                                        si_sync_buffers();
                                        si_init = true;
                                    }

                                    auto si_apply_input_style = [&]()
                                    {
                                        PushStyleVar(ImGuiStyleVar_FrameRounding, 8.0f * scale);
                                        PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f * scale, 6.0f * scale));
                                        PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.039f, 0.039f, 0.039f, 1.0f));
                                        PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.102f, 0.102f, 0.102f, 1.0f));
                                        PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.141f, 0.141f, 0.141f, 1.0f));
                                        PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
                                        PushStyleColor(ImGuiCol_TextDisabled, ImVec4(0.42f, 0.42f, 0.42f, 1.0f));
                                    };
                                    auto si_pop_input_style = [&]()
                                    {
                                        PopStyleColor(5);
                                        PopStyleVar(2);
                                    };

                                    auto si_input_row = [&](const char* id, const char* title, const char* desc,
                                                            const char* hint, char* buf, size_t buf_sz,
                                                            std::string& target, float top, bool last) -> bool
                                    {
                                        const float input_w = ImMin(220.0f * scale, (w - card_pad * 2.0f) * 0.48f);
                                        const float input_h = 30.0f * scale;
                                        const float clip_w = w - card_pad * 2.0f - input_w - 12.0f * scale;
                                        sdl->PushClipRect(
                                            ImVec2(x + card_pad, top + 6.0f * scale),
                                            ImVec2(x + card_pad + (clip_w > 80.0f * scale ? clip_w : 80.0f * scale),
                                                   top + row_h),
                                            true);
                                        sdl->AddText(ImVec2(x + card_pad, top + 13.0f * scale), kTextPrimary, title);
                                        sdl->AddText(ImVec2(x + card_pad, top + 33.0f * scale), kTextSecondary, desc);
                                        sdl->PopClipRect();

                                        SetCursorScreenPos(
                                            ImVec2(x + w - card_pad - input_w, top + (row_h - input_h) * 0.5f));
                                        si_apply_input_style();
                                        SetNextItemWidth(input_w);
                                        const bool changed = InputTextWithHint(id, hint, buf, buf_sz);
                                        const bool committed = IsItemDeactivatedAfterEdit();
                                        si_pop_input_style();
                                        if (changed)
                                        {
                                            target = buf;
                                            si_mark_dirty();
                                        }
                                        if (committed)
                                            si_flush_save();
                                        if (!last)
                                            sep(top + row_h);
                                        return changed;
                                    };

                                    auto si_multiline_row = [&](const char* id, const char* title, const char* desc,
                                                                char* buf, size_t buf_sz, std::string& target,
                                                                float top, bool last) -> bool
                                    {
                                        const float ml_row_h = 92.0f * scale;
                                        const float box_w = w - card_pad * 2.0f;
                                        const float box_h = 38.0f * scale;
                                        sdl->AddText(ImVec2(x + card_pad, top + 10.0f * scale), kTextPrimary, title);
                                        sdl->AddText(ImVec2(x + card_pad, top + 27.0f * scale), kTextSecondary, desc);
                                        SetCursorScreenPos(ImVec2(x + card_pad, top + 46.0f * scale));
                                        si_apply_input_style();
                                        const bool changed = InputTextMultiline(id, buf, buf_sz, ImVec2(box_w, box_h));
                                        const bool committed = IsItemDeactivatedAfterEdit();
                                        si_pop_input_style();
                                        if (changed)
                                        {
                                            target = buf;
                                            si_mark_dirty();
                                        }
                                        if (committed)
                                            si_flush_save();
                                        if (!last)
                                            sep(top + ml_row_h);
                                        return changed;
                                    };

                                    auto si_slider_row = [&](const char* id, const char* title, const char* desc,
                                                             int* value, int vmin, int vmax, const char* fmt, float top,
                                                             bool last) -> bool
                                    {
                                        const float slider_w = ImMin(190.0f * scale, (w - card_pad * 2.0f) * 0.42f);
                                        const float clip_w = w - card_pad * 2.0f - slider_w - 12.0f * scale;
                                        sdl->PushClipRect(
                                            ImVec2(x + card_pad, top + 6.0f * scale),
                                            ImVec2(x + card_pad + (clip_w > 80.0f * scale ? clip_w : 80.0f * scale),
                                                   top + row_h),
                                            true);
                                        sdl->AddText(ImVec2(x + card_pad, top + 13.0f * scale), kTextPrimary, title);
                                        sdl->AddText(ImVec2(x + card_pad, top + 33.0f * scale), kTextSecondary, desc);
                                        sdl->PopClipRect();

                                        const float slider_h = 28.0f * scale;
                                        SetCursorScreenPos(
                                            ImVec2(x + w - card_pad - slider_w, top + (row_h - slider_h) * 0.5f));
                                        PushStyleVar(ImGuiStyleVar_FrameRounding, 7.0f * scale);
                                        PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * scale, 4.0f * scale));
                                        PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.039f, 0.039f, 0.039f, 1.0f));
                                        PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.102f, 0.102f, 0.102f, 1.0f));
                                        PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.141f, 0.141f, 0.141f, 1.0f));
                                        PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.92f, 0.92f, 0.92f, 1.0f));
                                        PushStyleColor(ImGuiCol_SliderGrabActive, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
                                        SetNextItemWidth(slider_w);
                                        const bool changed = SliderInt(id, value, vmin, vmax, fmt);
                                        const bool committed = IsItemDeactivatedAfterEdit();
                                        PopStyleColor(5);
                                        PopStyleVar(2);
                                        if (changed)
                                        {
                                            SaveInstanceSettings::Normalize(si_cfg);
                                            si_mark_dirty();
                                        }
                                        if (committed)
                                            si_flush_save();
                                        if (!last)
                                            sep(top + row_h);
                                        return changed;
                                    };

                                    // Quick performance profiles + reset.
                                    {
                                        static const struct
                                        {
                                            const char* label;
                                            int start;
                                            int step;
                                            int max;
                                        } kPresets[] = {
                                            {"Balanced", 5, 1, 22},
                                            {"Fast", 10, 2, 56},
                                            {"Turbo", 16, 4, 96},
                                            {"Max", 24, 6, 160},
                                        };
                                        const float top = y;
                                        const char* prof_desc =
                                            "Frame-budget presets; changes apply on the next saveinstance() call.";
                                        const float desc_w = w - card_pad * 2.0f;
                                        const ImVec2 prof_ts =
                                            GetFont()->CalcTextSizeA(GetFontSize(), FLT_MAX, desc_w, prof_desc);
                                        const float preset_h = 26.0f * scale;
                                        const float reset_w = 112.0f * scale;
                                        // Shrink the preset chips so Reset keeps its gap on
                                        // narrow panels; stack Reset below only as a last resort.
                                        float preset_w = ImMin(
                                            68.0f * scale, (desc_w - reset_w - 12.0f * scale - 15.0f * scale) / 4.0f);
                                        bool reset_below = false;
                                        if (preset_w < 54.0f * scale)
                                        {
                                            preset_w = 54.0f * scale;
                                            reset_below = true;
                                        }
                                        const float chip_y = top + 33.0f * scale + prof_ts.y + 10.0f * scale;
                                        const float card_h = (chip_y - top) + preset_h +
                                                             (reset_below ? preset_h + 8.0f * scale : 0.0f) +
                                                             14.0f * scale;
                                        card(card_h);
                                        sdl->AddText(ImVec2(x + card_pad, top + 13.0f * scale), kTextPrimary,
                                                     "Quick profiles");
                                        sdl->AddText(GetFont(), GetFontSize(),
                                                     ImVec2(x + card_pad, top + 33.0f * scale), kTextSecondary,
                                                     prof_desc, nullptr, desc_w);
                                        float cx = x + card_pad;
                                        for (int pi = 0; pi < 4; ++pi)
                                        {
                                            char pid[32];
                                            snprintf(pid, sizeof(pid), "##si_preset_%d", pi);
                                            const bool active = si_cfg.chunkStartMs == kPresets[pi].start &&
                                                                si_cfg.chunkStepMs == kPresets[pi].step &&
                                                                si_cfg.chunkMaxMs == kPresets[pi].max;
                                            SetCursorScreenPos(ImVec2(cx, chip_y));
                                            if (browser_button(pid, kPresets[pi].label, preset_w, preset_h, active))
                                            {
                                                si_cfg.chunkStartMs = kPresets[pi].start;
                                                si_cfg.chunkStepMs = kPresets[pi].step;
                                                si_cfg.chunkMaxMs = kPresets[pi].max;
                                                si_flush_save();
                                            }
                                            cx += preset_w + 5.0f * scale;
                                        }
                                        SetCursorScreenPos(
                                            ImVec2(x + w - card_pad - reset_w,
                                                   reset_below ? chip_y + preset_h + 8.0f * scale : chip_y));
                                        if (browser_button("##si_reset", "Reset defaults", reset_w, preset_h, false))
                                        {
                                            si_cfg = SaveInstanceSettings::Defaults();
                                            si_sync_buffers();
                                            si_flush_save();
                                            queue_toast("SaveInstance", "Settings reset to defaults");
                                        }
                                        y = top + card_h + 8.0f * scale;
                                    }

                                    // Output & naming
                                    {
                                        const float top = y;
                                        const float card_h = 9.0f * row_h + 8.0f * scale;
                                        card(card_h);
                                        float ry = top + 4.0f * scale;
                                        if (toggle_row(
                                                "##si_use_game_name", "Use game name",
                                                "Resolve experience name from Roblox APIs for default file names",
                                                &si_cfg.useGameName, ry, false))
                                            si_flush_save();
                                        ry += row_h;
                                        if (toggle_row("##si_add_timestamp", "Add timestamp",
                                                       "Append _YYYY-MM-DD_HH-MM-SS to generated file names",
                                                       &si_cfg.addTimestamp, ry, false))
                                            si_flush_save();
                                        ry += row_h;
                                        if (toggle_row("##si_unique_names", "Unique file names",
                                                       "Append _2, _3 instead of overwriting existing saves",
                                                       &si_cfg.uniqueFileNames, ry, false))
                                            si_flush_save();
                                        ry += row_h;
                                        if (toggle_row(
                                                "##si_clipboard", "Copy to clipboard",
                                                "Copy serialized place XML to clipboard instead of writing a file",
                                                &si_cfg.copyToClipboard, ry, false))
                                            si_flush_save();
                                        ry += row_h;
                                        if (toggle_row("##si_open_folder", "Open folder after save",
                                                       "Open the output folder in Explorer when saving finishes",
                                                       &si_cfg.openFolderAfterSave, ry, false))
                                            si_flush_save();
                                        ry += row_h;
                                        {
                                            bool modelFormat = si_cfg.outputFormat == "rbxmx";
                                            if (toggle_row("##si_output_format", "Model format (.rbxmx)",
                                                           "Off: place (.rbxl). On: model (.rbxmx). Output extension "
                                                           "follows this.",
                                                           &modelFormat, ry, false))
                                            {
                                                si_cfg.outputFormat = modelFormat ? "rbxmx" : "rbxl";
                                                si_flush_save();
                                            }
                                            ry += row_h;
                                        }
                                        if (toggle_row(
                                                "##si_resume", "Resume checkpoint",
                                                "Persist progress next to the target and resume after cancel or crash",
                                                &si_cfg.resume, ry, false))
                                            si_flush_save();
                                        ry += row_h;
                                        si_input_row("##si_custom_name", "Custom file name",
                                                     "Optional name override (without .rbxl/.rbxmx)", "game name",
                                                     si_custom_name, sizeof(si_custom_name), si_cfg.customFileName, ry,
                                                     false);
                                        ry += row_h;
                                        si_input_row("##si_subfolder", "Output subfolder",
                                                     "Relative folder inside workspace (empty = workspace root)",
                                                     "workspace root", si_subfolder, sizeof(si_subfolder),
                                                     si_cfg.outputSubfolder, ry, true);
                                        y = top + card_h + 8.0f * scale;
                                    }

                                    // What to save
                                    {
                                        const float top = y;
                                        const float card_h = 9.0f * row_h + 8.0f * scale;
                                        card(card_h);
                                        float ry = top + 4.0f * scale;
                                        if (toggle_row("##si_skip_save", "Skip save (fake file)",
                                                       "Don't serialize the game; only write a tiny placeholder file "
                                                       "(for tests)",
                                                       &si_cfg.skipSaveInstance, ry, false))
                                            si_flush_save();
                                        ry += row_h;
                                        if (toggle_row("##si_decompile", "Decompile scripts",
                                                       "Decompile script bytecode during save (slower)",
                                                       &si_cfg.decompileScripts, ry, false))
                                            si_flush_save();
                                        ry += row_h;
                                        si_slider_row("##si_decompile_limit", "Decompile limit",
                                                      "Maximum scripts decompiled per save", &si_cfg.decompileLimit, 0,
                                                      256, "%d scripts", ry, false);
                                        ry += row_h;
                                        si_input_row("##si_decompiler_flags", "Decompiler flags",
                                                     "Optional Tovek flag list used when decompiling", "optional flags",
                                                     si_decompiler_flags, sizeof(si_decompiler_flags),
                                                     si_cfg.decompilerFlags, ry, false);
                                        ry += row_h;
                                        if (toggle_row("##si_save_players", "Save Players service",
                                                       "Include the Players service and its children",
                                                       &si_cfg.savePlayers, ry, false))
                                            si_flush_save();
                                        ry += row_h;
                                        if (toggle_row("##si_save_characters", "Save player characters",
                                                       "Include character models currently parented to Workspace",
                                                       &si_cfg.savePlayerCharacters, ry, false))
                                            si_flush_save();
                                        ry += row_h;
                                        if (toggle_row("##si_save_nil", "Save nil instances",
                                                       "Include instances from getnilinstances()",
                                                       &si_cfg.saveNilInstances, ry, false))
                                            si_flush_save();
                                        ry += row_h;
                                        if (toggle_row("##si_ignore_archivable", "Skip non-Archivable",
                                                       "Omit instances with Archivable = false",
                                                       &si_cfg.ignoreArchivable, ry, false))
                                            si_flush_save();
                                        ry += row_h;
                                        if (toggle_row("##si_noscripts", "Omit scripts",
                                                       "Skip all script instances entirely", &si_cfg.noscripts, ry,
                                                       true))
                                            si_flush_save();
                                        y = top + card_h + 8.0f * scale;
                                    }

                                    // Filters
                                    {
                                        const float ml_row_h = 92.0f * scale;
                                        const float top = y;
                                        const float card_h = 5.0f * row_h + 3.0f * ml_row_h + 8.0f * scale;
                                        card(card_h);
                                        float ry = top + 4.0f * scale;
                                        if (toggle_row("##si_skip_derived", "Skip derived & internal",
                                                       "Absolute*, __* and _xml* computed property descriptors",
                                                       &si_cfg.skipDerivedProps, ry, false))
                                            si_flush_save();
                                        ry += row_h;
                                        if (toggle_row(
                                                "##si_skip_part", "Skip part noise",
                                                "Mass/inertia, friction, surface inputs and duplicate BasePart fields",
                                                &si_cfg.skipPartNoise, ry, false))
                                            si_flush_save();
                                        ry += row_h;
                                        if (toggle_row("##si_skip_legacy", "Skip legacy surface & joint",
                                                       "Legacy surfaces, joints, collision-group and old flags",
                                                       &si_cfg.skipLegacyNoise, ry, false))
                                            si_flush_save();
                                        ry += row_h;
                                        if (toggle_row("##si_skip_ui", "Skip UI state noise",
                                                       "Derived layout/text state Studio recomputes",
                                                       &si_cfg.skipUiNoise, ry, false))
                                            si_flush_save();
                                        ry += row_h;
                                        if (toggle_row("##si_skip_visual", "Skip cosmetic extras",
                                                       "Transparency, ZIndex, LayoutOrder, border size and similar",
                                                       &si_cfg.skipVisualExtras, ry, false))
                                            si_flush_save();
                                        ry += row_h;
                                        si_multiline_row("##si_ignore_names", "Ignore instance names",
                                                         "Exact instance.Name matches, comma or newline separated",
                                                         si_ignore_names, sizeof(si_ignore_names), si_cfg.ignoreNames,
                                                         ry, false);
                                        ry += ml_row_h;
                                        si_multiline_row("##si_ignore_classes", "Ignore classes",
                                                         "Exact ClassName matches (whole subtrees skipped)",
                                                         si_ignore_classes, sizeof(si_ignore_classes),
                                                         si_cfg.ignoreClasses, ry, false);
                                        ry += ml_row_h;
                                        si_multiline_row("##si_skip_props", "Extra skipped properties",
                                                         "Exact property names to omit, comma or newline separated",
                                                         si_skip_props, sizeof(si_skip_props), si_cfg.skipProperties,
                                                         ry, true);
                                        y = top + card_h + 8.0f * scale;
                                    }

                                    // Performance & progress
                                    {
                                        const float top = y;
                                        const float card_h = 5.0f * row_h + 8.0f * scale;
                                        card(card_h);
                                        float ry = top + 4.0f * scale;
                                        si_slider_row("##si_chunk_max", "Frame budget max",
                                                      "Maximum Lua time per frame while saving (ms)",
                                                      &si_cfg.chunkMaxMs, 8, 200, "%d ms", ry, false);
                                        ry += row_h;
                                        si_slider_row("##si_chunk_step", "Budget ramp",
                                                      "Milliseconds added each chunk until the cap",
                                                      &si_cfg.chunkStepMs, 0, 20, "%d ms", ry, false);
                                        ry += row_h;
                                        si_slider_row("##si_chunk_start", "Initial budget",
                                                      "First chunk time budget (ms)", &si_cfg.chunkStartMs, 4, 80,
                                                      "%d ms", ry, false);
                                        ry += row_h;
                                        si_slider_row("##si_timeout", "Slow-instance timeout",
                                                      "Skip an instance taking longer than this (ms)",
                                                      &si_cfg.instanceTimeoutMs, 100, 10000, "%d ms", ry, false);
                                        ry += row_h;
                                        if (toggle_row(
                                                "##si_progress_window", "Progress window",
                                                "Show the floating SHERSPLOITT SAVE INSTANCE window with cancel button",
                                                &si_cfg.showProgressWindow, ry, true))
                                            si_flush_save();
                                        y = top + card_h + 8.0f * scale;
                                    }

                                    y += 10.0f * scale;
                                    sdl->AddText(
                                        ImVec2(x + 2.0f * scale, y), kTextSecondary,
                                        "Settings persist in saveinstance.json next to tabs.json and apply to the "
                                        "next save.");
                                    y += GetFontSize() + 6.0f * scale;

                                    if (si_dirty && std::chrono::steady_clock::now() - si_dirty_since >=
                                                        std::chrono::milliseconds(400))
                                        si_flush_save();
                                }
                            }

                            if (settings_section == 3)
                            {
                                // AUTO-EXEC MANAGER
                                section_label("AUTO-EXEC MANAGER");
                                {
                                    const auto self_info = Instances::GetSelf();
                                    // Directory scan: refresh at most once a second instead of every frame.
                                    static std::vector<AutoExec::ScriptEntry> ae_scripts_cache;
                                    static ULONGLONG ae_scripts_tick = 0;
                                    static uint64_t ae_scripts_place = ~0ull;
                                    if (GetTickCount64() - ae_scripts_tick > 1000 ||
                                        ae_scripts_place != self_info.placeId)
                                    {
                                        ae_scripts_cache = AutoExec::ListScripts(self_info.placeId);
                                        ae_scripts_tick = GetTickCount64();
                                        ae_scripts_place = self_info.placeId;
                                    }
                                    const auto& ae_scripts = ae_scripts_cache;
                                    const float ae_row_h = 34.0f * scale;
                                    const float hdr_h = 40.0f * scale;
                                    const int item_count = static_cast<int>(ae_scripts.size());
                                    const float total_h =
                                        hdr_h + (item_count > 0 ? item_count * ae_row_h : ae_row_h) + 8.0f * scale;
                                    const float top = y;
                                    card(total_h);

                                    float ry = top + 4.0f * scale;
                                    const float ab_h = 24.0f * scale;
                                    const float ab_y = ry + (hdr_h - ab_h) * 0.5f;
                                    sdl->AddText(ImVec2(x + card_pad, ry + (hdr_h - GetFontSize()) * 0.5f),
                                                 kTextSecondary, "Global & per-PlaceId scripts");

                                    const bool has_tab =
                                        active_tab >= 0 && active_tab < static_cast<int>(editor_tabs.size());
                                    const float save_game_w = 128.0f * scale;
                                    const float save_glob_w = 114.0f * scale;
                                    float ax = x + w - card_pad;
                                    ax -= save_game_w;
                                    SetCursorScreenPos(ImVec2(ax, ab_y));
                                    if (browser_button("##ae_save_game", "+ Save (This Game)", save_game_w, ab_h, false,
                                                       has_tab && self_info.placeId != 0))
                                    {
                                        if (AutoExec::SaveScript(editor_tabs[active_tab].name,
                                                                 editor_tabs[active_tab].editor.GetText(),
                                                                 self_info.placeId))
                                            queue_toast("AutoExec",
                                                        "Saved to autoexec/" + std::to_string(self_info.placeId));
                                    }
                                    ax -= 5.0f * scale + save_glob_w;
                                    SetCursorScreenPos(ImVec2(ax, ab_y));
                                    if (browser_button("##ae_save_global", "+ Save (Global)", save_glob_w, ab_h, true,
                                                       has_tab))
                                    {
                                        if (AutoExec::SaveScript(editor_tabs[active_tab].name,
                                                                 editor_tabs[active_tab].editor.GetText(), 0))
                                            queue_toast("AutoExec", "Saved to global autoexec");
                                    }
                                    sep(ry + hdr_h);
                                    ry += hdr_h;

                                    if (ae_scripts.empty())
                                    {
                                        sdl->AddText(ImVec2(x + card_pad, ry + (ae_row_h - GetFontSize()) * 0.5f),
                                                     kTextSecondary, "No scripts in autoexec folder yet.");
                                    }
                                    else
                                    {
                                        for (int i = 0; i < item_count; ++i)
                                        {
                                            const auto& sc = ae_scripts[i];
                                            char tag[32];
                                            if (sc.placeId == 0)
                                                snprintf(tag, sizeof(tag), "GLOBAL");
                                            else
                                                snprintf(tag, sizeof(tag), "%llu",
                                                         static_cast<unsigned long long>(sc.placeId));

                                            const ImVec2 tag_sz = CalcTextSize(tag);
                                            const float tag_w = tag_sz.x + 10.0f * scale;
                                            const float tag_h = 16.0f * scale;
                                            const ImVec2 tp(x + card_pad, ry + (ae_row_h - tag_h) * 0.5f);
                                            sdl->AddRectFilled(tp, ImVec2(tp.x + tag_w, tp.y + tag_h),
                                                               sc.placeId == 0 ? kRaisedBg : kAccentSubtle,
                                                               3.0f * scale);
                                            sdl->AddRect(tp, ImVec2(tp.x + tag_w, tp.y + tag_h),
                                                         sc.placeId == 0 ? kBorder : kAccentBorder, 3.0f * scale);
                                            sdl->AddText(ImVec2(tp.x + 5.0f * scale, tp.y + (tag_h - tag_sz.y) * 0.5f),
                                                         sc.placeId == 0 ? kTextSecondary : kTextPrimary, tag);

                                            sdl->AddText(ImVec2(tp.x + tag_w + 8.0f * scale,
                                                                ry + (ae_row_h - GetFontSize()) * 0.5f),
                                                         sc.enabled ? kTextPrimary : kTextSecondary, sc.name.c_str());

                                            const float eb_h = 22.0f * scale;
                                            const float eb_y = ry + (ae_row_h - eb_h) * 0.5f;
                                            const float tog_w = 62.0f * scale;
                                            const float open_w = 48.0f * scale;
                                            float ex = x + w - card_pad - tog_w;

                                            char tog_id[48];
                                            char open_id[48];
                                            snprintf(tog_id, sizeof(tog_id), "##ae_tog_%d", i);
                                            snprintf(open_id, sizeof(open_id), "##ae_open_%d", i);

                                            SetCursorScreenPos(ImVec2(ex, eb_y));
                                            if (browser_button(tog_id, sc.enabled ? "Enabled" : "Off", tog_w, eb_h,
                                                               sc.enabled))
                                                AutoExec::SetScriptEnabled(sc.fullPath, !sc.enabled);

                                            ex -= 5.0f * scale + open_w;
                                            SetCursorScreenPos(ImVec2(ex, eb_y));
                                            if (browser_button(open_id, "Open", open_w, eb_h, false))
                                            {
                                                std::string src;
                                                if (AutoExec::ReadScript(sc.fullPath, src))
                                                {
                                                    add_tab(sc.name, src);
                                                    active_view = 0;
                                                }
                                            }

                                            if (i + 1 < item_count)
                                                sep(ry + ae_row_h);
                                            ry += ae_row_h;
                                        }
                                    }

                                    y = top + total_h;
                                }
                            }

                            if (settings_section == 4)
                            {
                                // LIBRARIES
                                section_label("LIBRARIES");
                                {
                                    const int rows = 3;
                                    const float top = y;
                                    card(rows * row_h + 8.0f * scale);
                                    float ry = top + 4.0f * scale;

                                    bool oth = FeatureGates::OthEnabled();
                                    if (toggle_row("##set_oth", "OTH library",
                                                   "Applies next inject / teleport; hookfunction stays enabled", &oth,
                                                   ry, false))
                                        FeatureGates::SetOthEnabled(oth);
                                    ry += row_h;

                                    bool raknet = FeatureGates::RaknetEnabled();
                                    if (toggle_row(
                                            "##set_raknet", "RakNet library",
                                            "Applies next inject / teleport; packet hooks stay off when disabled",
                                            &raknet, ry, false))
                                        FeatureGates::SetRaknetEnabled(raknet);
                                    ry += row_h;

                                    bool net = FeatureGates::NetEnabled();
                                    if (toggle_row(
                                            "##set_net", "Net library",
                                            "Volt-style packet API; applies next inject / teleport; off by default",
                                            &net, ry, true))
                                        FeatureGates::SetNetEnabled(net);

                                    y = top + rows * row_h + 8.0f * scale;
                                }
                            }

                            if (settings_section == 5)
                            {
                                // EMULATOR
                                section_label("EMULATOR");
                                const orion::emu_api::Api* emu_api = EmuBridge::Api();
                                if (emu_api)
                                {
                                    static char emu_status[4096] = {};
                                    const int emu_status_len =
                                        emu_api->status ? emu_api->status(emu_status, sizeof(emu_status)) : 0;
                                    emu_status[sizeof(emu_status) - 1] = '\0';

                                    int flag_count = 0;
                                    for (uint32_t i = 0; i < emu_api->flag_count; ++i)
                                        if (emu_api->flags[i].name)
                                            ++flag_count;

                                    const float header_h = 64.0f * scale;
                                    const float flag_h = 48.0f * scale;
                                    const float control_row_h = 52.0f * scale;
                                    const float wrap_w = w - card_pad * 2.0f;
                                    const ImVec2 status_sz = emu_status_len > 0
                                                                 ? CalcTextSize(emu_status, nullptr, false, wrap_w)
                                                                 : ImVec2(0.0f, 0.0f);
                                    const float status_block = emu_status_len > 0 ? status_sz.y + 14.0f * scale : 0.0f;
                                    const float card_h = header_h + flag_count * flag_h + control_row_h * 2.0f +
                                                         status_block + 8.0f * scale;

                                    const float top = y;
                                    card(card_h);
                                    float ry = top + 4.0f * scale;

                                    sdl->AddText(ImVec2(x + card_pad, ry + 12.0f * scale), kTextPrimary, "Emulator");
                                    sdl->AddText(ImVec2(x + card_pad, ry + 33.0f * scale), kTextSecondary,
                                                 emu_api->build ? emu_api->build : "attached");
                                    {
                                        const char* badge = "Attached";
                                        const ImVec2 bs = CalcTextSize(badge);
                                        const float bw = bs.x + 32.0f * scale;
                                        const float bh = 24.0f * scale;
                                        const float bx = x + w - card_pad - bw;
                                        const float by = ry + (header_h - bh) * 0.5f;
                                        sdl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + bw, by + bh),
                                                           IM_COL32(26, 44, 34, 255), bh * 0.5f);
                                        sdl->AddRect(ImVec2(bx, by), ImVec2(bx + bw, by + bh),
                                                     IM_COL32(58, 108, 74, 255), bh * 0.5f);
                                        sdl->AddCircleFilled(ImVec2(bx + 13.0f * scale, by + bh * 0.5f), 3.0f * scale,
                                                             kGreen);
                                        sdl->AddText(ImVec2(bx + 22.0f * scale, by + (bh - bs.y) * 0.5f),
                                                     IM_COL32(150, 222, 174, 255), badge);
                                    }
                                    ry += header_h;
                                    sep(ry);

                                    for (uint32_t i = 0; i < emu_api->flag_count; ++i)
                                    {
                                        const orion::emu_api::FlagInfo& flag = emu_api->flags[i];
                                        if (!flag.name)
                                            continue;
                                        PushID(flag.name);
                                        bool on = emu_api->flag_get(flag.name) > 0;
                                        SetCursorScreenPos(
                                            ImVec2(x + w - card_pad - toggle_w, ry + (flag_h - toggle_h) * 0.5f));
                                        const bool changed = draw_toggle("##emu_flag", &on, scale);
                                        const bool hovered = IsItemHovered();
                                        PopID();
                                        if (changed)
                                            emu_api->flag_set(flag.name, on ? 1 : 0);

                                        const float ty = ry + (flag_h - GetFontSize()) * 0.5f;
                                        sdl->AddText(ImVec2(x + card_pad, ty), kTextPrimary, flag.name);
                                        if (flag.effect == orion::emu_api::Effect::NextAttach)
                                        {
                                            const float name_w = CalcTextSize(flag.name).x;
                                            sdl->AddText(
                                                ImVec2(x + card_pad + name_w + 8.0f * scale, ty + 2.0f * scale),
                                                kTextSecondary, "next launch");
                                        }
                                        if (hovered && flag.note && flag.note[0])
                                            SetTooltip("%s", flag.note);
                                        ry += flag_h;
                                        sep(ry);
                                    }

                                    // Console controls
                                    {
                                        const char* close_label = "Close console";
                                        const char* open_label = "Open console";
                                        const float close_w = chip_btn_width(close_label, scale);
                                        const float open_w = chip_btn_width(open_label, scale);
                                        const float by = ry + (control_row_h - chip_h) * 0.5f;
                                        SetCursorScreenPos(ImVec2(x + w - card_pad - close_w, by));
                                        if (chip_btn("##emu_console_close", close_label, scale))
                                            emu_api->console(0);
                                        SetCursorScreenPos(
                                            ImVec2(x + w - card_pad - close_w - 8.0f * scale - open_w, by));
                                        if (chip_btn("##emu_console_open", open_label, scale))
                                            emu_api->console(1);
                                        sdl->AddText(ImVec2(x + card_pad, ry + (control_row_h - GetFontSize()) * 0.5f),
                                                     kTextSecondary, "Console");
                                        ry += control_row_h;
                                        sep(ry);
                                    }

                                    // HWID profile
                                    {
                                        static char hwid_profile[256] = {};
                                        const float apply_w = chip_btn_width("Apply", scale);
                                        const float field_x = x + card_pad;
                                        const float field_w = w - card_pad * 2.0f - apply_w - 10.0f * scale;
                                        const float field_y = ry + (control_row_h - chip_h) * 0.5f;
                                        SetCursorScreenPos(ImVec2(field_x, field_y));
                                        PushStyleVar(ImGuiStyleVar_FrameRounding, 8.0f * scale);
                                        PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f * scale, 6.0f * scale));
                                        PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.039f, 0.039f, 0.039f, 1.0f));
                                        PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.102f, 0.102f, 0.102f, 1.0f));
                                        PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.141f, 0.141f, 0.141f, 1.0f));
                                        SetNextItemWidth(field_w);
                                        InputTextWithHint("##hwid_profile", "HWID profile", hwid_profile,
                                                          sizeof(hwid_profile));
                                        PopStyleColor(3);
                                        PopStyleVar(2);
                                        SetCursorScreenPos(ImVec2(field_x + field_w + 10.0f * scale, field_y));
                                        if (chip_btn("##emu_apply", "Apply", scale, true) && hwid_profile[0])
                                            emu_api->seed_set(hwid_profile);
                                        ry += control_row_h;
                                    }

                                    if (emu_status_len > 0)
                                    {
                                        sep(ry);
                                        sdl->AddText(GetFont(), GetFontSize(), ImVec2(x + card_pad, ry + 12.0f * scale),
                                                     kTextSecondary, emu_status, nullptr, wrap_w);
                                        ry += status_block;
                                    }

                                    y = top + card_h + 8.0f * scale;
                                }
                                else
                                {
                                    const float top = y;
                                    card(66.0f * scale);
                                    sdl->AddText(ImVec2(x + card_pad, top + 19.0f * scale), kTextPrimary, "Emulator");
                                    sdl->AddText(ImVec2(x + card_pad, top + 40.0f * scale), kTextSecondary,
                                                 "Emulator not attached");
                                    y = top + 66.0f * scale;
                                }
                            }

                            if (settings_section == 6)
                            {
                                // UPDATES
                                section_label("UPDATES");
                                {
                                    const int rows = 3;
                                    const float top = y;
                                    card(rows * row_h + 8.0f * scale);
                                    float ry = top + 4.0f * scale;

                                    bool auto_update = FeatureGates::AutoUpdateEnabled();
                                    if (toggle_row("##set_autoupdate", "Auto-update",
                                                   "Automatically download new builds on startup", &auto_update, ry,
                                                   false))
                                    {
                                        FeatureGates::SetAutoUpdateEnabled(auto_update);
                                        if (auto_update && Updater::IsUpdateAvailable() && !Updater::IsUpdating())
                                            Updater::TriggerUpdate();
                                    }
                                    ry += row_h;

                                    const bool update_avail = Updater::IsUpdateAvailable();
                                    const bool updating = Updater::IsUpdating();
                                    const std::string upd_msg = Updater::GetStatusMessage();
                                    const char* action = updating ? "Updating..." : (update_avail ? "Update" : "Check");
                                    const float action_w = chip_btn_width(action, scale);
                                    SetCursorScreenPos(
                                        ImVec2(x + w - card_pad - action_w, ry + (row_h - chip_h) * 0.5f));
                                    if (chip_btn("##set_update", action, scale, update_avail, false, !updating))
                                    {
                                        if (update_avail)
                                            Updater::TriggerUpdate();
                                        else
                                            Updater::TriggerUpdate(false);
                                    }
                                    row_text("Module update", upd_msg.empty() ? "Up to date" : upd_msg.c_str(), ry);
                                    sep(ry + row_h);
                                    ry += row_h;

                                    const float unload_w = chip_btn_width("Unload", scale);
                                    SetCursorScreenPos(
                                        ImVec2(x + w - card_pad - unload_w, ry + (row_h - chip_h) * 0.5f));
                                    if (chip_btn("##set_unload", "Unload", scale, false, true))
                                        exit(0);
                                    row_text("Unload module", "Detach and exit process", ry);

                                    y = top + rows * row_h + 8.0f * scale;
                                }
                            }

                            if (settings_section == 7)
                            {
                                // BLOCKLIST
                                section_label("BLOCKLIST");
                                {
                                    static char blocklist_filter[128] = {};

                                    const char* info_desc =
                                        "Toggle what executor scripts are blocked from using. Changes apply "
                                        "immediately and persist in blocklist.json.";
                                    const float info_w = w - card_pad * 2.0f;
                                    const ImVec2 info_ts =
                                        GetFont()->CalcTextSizeA(GetFontSize(), FLT_MAX, info_w, info_desc);
                                    const float info_h = 35.0f * scale + info_ts.y + 12.0f * scale;
                                    const float top = y;
                                    card(info_h);
                                    sdl->AddText(ImVec2(x + card_pad, top + 14.0f * scale), kTextPrimary,
                                                 "API blocklist");
                                    sdl->AddText(GetFont(), GetFontSize(), ImVec2(x + card_pad, top + 35.0f * scale),
                                                 kTextSecondary, info_desc, nullptr, info_w);
                                    y = top + info_h + 8.0f * scale;

                                    {
                                        const BlockList::Status bl_status = BlockList::GetStatus();
                                        const bool notice =
                                            bl_status.migrated || bl_status.hadInvalid || bl_status.incompatible ||
                                            !bl_status.unknownFunctions.empty() || !bl_status.unknownServices.empty();
                                        if (!bl_status.note.empty())
                                        {
                                            const float status_w = w - card_pad * 2.0f;
                                            const ImVec2 status_ts = GetFont()->CalcTextSizeA(
                                                GetFontSize(), FLT_MAX, status_w, bl_status.note.c_str());
                                            const float status_h = 35.0f * scale + status_ts.y + 12.0f * scale;
                                            const float status_top = y;
                                            card(status_h);
                                            sdl->AddText(ImVec2(x + card_pad, status_top + 14.0f * scale), kTextPrimary,
                                                         "Blocklist config");
                                            sdl->AddText(GetFont(), GetFontSize(),
                                                         ImVec2(x + card_pad, status_top + 35.0f * scale),
                                                         notice ? IM_COL32(255, 200, 80, 255) : kTextSecondary,
                                                         bl_status.note.c_str(), nullptr, status_w);
                                            y = status_top + status_h + 8.0f * scale;
                                        }
                                    }

                                    {
                                        const float search_h = 38.0f * scale;
                                        SetCursorScreenPos(ImVec2(x, y));
                                        PushStyleVar(ImGuiStyleVar_FrameRounding, 8.0f * scale);
                                        PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f * scale, 8.0f * scale));
                                        PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.039f, 0.039f, 0.039f, 1.0f));
                                        PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.102f, 0.102f, 0.102f, 1.0f));
                                        PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.141f, 0.141f, 0.141f, 1.0f));
                                        PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
                                        PushStyleColor(ImGuiCol_TextDisabled, ImVec4(0.42f, 0.42f, 0.42f, 1.0f));
                                        SetNextItemWidth(w);
                                        InputTextWithHint("##blocklist_search", "Search functions and services...",
                                                          blocklist_filter, sizeof(blocklist_filter));
                                        PopStyleColor(5);
                                        PopStyleVar(2);
                                        y += search_h + 8.0f * scale;
                                    }

                                    const auto draw_group =
                                        [&](const char* title, const std::vector<const char*>& names, bool services)
                                    {
                                        if (names.empty())
                                            return;
                                        const float compact_row_h = 32.0f * scale;
                                        const float group_head_h = 42.0f * scale;

                                        std::vector<std::pair<size_t, const char*>> shown;
                                        for (size_t i = 0; i < names.size(); ++i)
                                            if (contains_icase(std::string(names[i]), blocklist_filter))
                                                shown.push_back({i, names[i]});

                                        const float group_top = y;
                                        if (shown.empty())
                                        {
                                            const float empty_h = group_head_h + 34.0f * scale;
                                            card(empty_h);
                                            char heading[96];
                                            snprintf(heading, sizeof(heading), "%s  (0 matches)", title);
                                            sdl->AddText(ImVec2(x + card_pad, group_top + 13.0f * scale), kTextPrimary,
                                                         heading);
                                            sdl->AddText(ImVec2(x + card_pad, group_top + group_head_h + 4.0f * scale),
                                                         kTextSecondary, "No matches");
                                            y = group_top + empty_h + 8.0f * scale;
                                            return;
                                        }

                                        int active = 0;
                                        for (const auto& entry : shown)
                                        {
                                            const bool blocked = services ? BlockList::IsServiceBlocked(entry.second)
                                                                          : BlockList::IsFunctionBlocked(entry.second);
                                            if (blocked)
                                                ++active;
                                        }

                                        char heading[160];
                                        if (blocklist_filter[0])
                                            snprintf(heading, sizeof(heading), "%s  (%d/%zu blocked, %zu shown)", title,
                                                     active, shown.size(), names.size());
                                        else
                                            snprintf(heading, sizeof(heading), "%s  (%d/%zu blocked)", title, active,
                                                     names.size());
                                        const float group_h =
                                            group_head_h + shown.size() * compact_row_h + 6.0f * scale;
                                        card(group_h);
                                        sdl->AddText(ImVec2(x + card_pad, group_top + 13.0f * scale), kTextPrimary,
                                                     heading);

                                        float gy = group_top + group_head_h;
                                        for (size_t row = 0; row < shown.size(); ++row)
                                        {
                                            const size_t original_index = shown[row].first;
                                            const char* name = shown[row].second;
                                            bool blocked = services ? BlockList::IsServiceBlocked(name)
                                                                    : BlockList::IsFunctionBlocked(name);
                                            char id[64];
                                            snprintf(id, sizeof(id), "##blk_%s_%zu", services ? "svc" : "fn",
                                                     original_index);
                                            SetCursorScreenPos(ImVec2(x + w - card_pad - toggle_w,
                                                                      gy + (compact_row_h - toggle_h) * 0.5f));
                                            if (draw_toggle(id, &blocked, scale))
                                            {
                                                if (services)
                                                    BlockList::SetServiceBlocked(name, blocked);
                                                else
                                                    BlockList::SetFunctionBlocked(name, blocked);
                                            }
                                            sdl->AddText(
                                                ImVec2(x + card_pad, gy + (compact_row_h - GetFontSize()) * 0.5f),
                                                blocked ? kTextPrimary : kTextSecondary, name);
                                            if (row + 1 < shown.size())
                                                sep(gy + compact_row_h);
                                            gy += compact_row_h;
                                        }
                                        y = group_top + group_h + 8.0f * scale;
                                    };

                                    draw_group("SERVICES", BlockList::Services(), true);
                                    draw_group("FUNCTIONS", BlockList::Functions(), false);
                                }
                            }

                            if (settings_section == 8)
                            {
                                // ABOUT
                                section_label("ABOUT");
                                const float top = y;
                                const float card_h = 232.0f * scale;
                                card(card_h);
                                const ImVec2 logo_c(x + 40.0f * scale, top + 42.0f * scale);
                                if (c_ui::orion_mark_atlas)
                                {
                                    const float mw = 46.0f * scale;
                                    const float mh = mw * static_cast<float>(orion_mark_height) /
                                                     static_cast<float>(orion_mark_width);
                                    sdl->AddImage(reinterpret_cast<ImTextureID>(c_ui::orion_mark_atlas),
                                                  ImVec2(logo_c.x - mw * 0.5f, logo_c.y - mh * 0.5f),
                                                  ImVec2(logo_c.x + mw * 0.5f, logo_c.y + mh * 0.5f));
                                }
                                else
                                {
                                    draw_solar_icon(sdl, ICON_ORION_MARK, logo_c, 38.0f * scale, kTextPrimary);
                                }
                                sdl->AddText(ImVec2(x + 64.0f * scale, top + 22.0f * scale), kTextPrimary,
                                             ModuleInfo::ExecutorName);
                                sdl->AddText(ImVec2(x + 64.0f * scale, top + 44.0f * scale), kTextSecondary,
                                             ModuleInfo::VersionLabel);

                                const char* rows[][2] = {
                                    {"Version", ModuleInfo::VersionLabel},
                                    {"Target Roblox build", ClientBuild::Version},
                                    {"Editor", "ImGuiColorTextEdit (built-in)"},
                                    {"Icon set", "Solar bold-duotone"},
                                };
                                float ry = top + 84.0f * scale;
                                for (const auto& row : rows)
                                {
                                    sdl->AddText(ImVec2(x + card_pad, ry), kTextSecondary, row[0]);
                                    const ImVec2 val_sz = CalcTextSize(row[1]);
                                    sdl->AddText(ImVec2(x + w - card_pad - val_sz.x, ry), kTextSecondary, row[1]);
                                    sep(ry + 20.0f * scale);
                                    ry += 32.0f * scale;
                                }
                                sdl->AddText(ImVec2(x + card_pad, top + card_h - 30.0f * scale), kTextSecondary,
                                             "Built for the Roblox client by the Orion project.");
                                y = top + card_h + 8.0f * scale;
                            }

                            y += 24.0f * scale;
                            SetCursorScreenPos(ImVec2(s_org.x, y));
                            Dummy(ImVec2(1.0f, 1.0f));
                        }
                        EndChild();
                        PopStyleVar();
                    }
                    else if (active_view == 6)
                    {
                        const double now_sec = ImGui::GetTime();
                        if (now_sec - spy_last_snapshot >= 0.2)
                        {
                            spy_last_snapshot = now_sec;
                            RemoteSpy::Snapshot(spy_remotes, spy_calls);
                        }
                        const auto contains = [](const std::string& value, const std::string& needle) -> bool
                        {
                            if (needle.empty())
                                return true;
                            std::string a = value, b = needle;
                            for (auto& c : a)
                                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                            for (auto& c : b)
                                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                            return a.find(b) != std::string::npos;
                        };
                        const float pad_x = 20.0f * scale;
                        const float pad_top = 10.0f * scale;
                        const float pad_bottom = 18.0f * scale;
                        const float split_gap = 14.0f * scale;
                        const float area_y = m_org.y + pad_top;
                        const float area_h = body_h - pad_top - pad_bottom;
                        const float left_w = 270.0f * scale;
                        const ImVec2 left_min(m_org.x + pad_x, area_y);
                        const ImVec2 left_max(left_min.x + left_w, area_y + area_h);
                        const ImVec2 right_min(left_max.x + split_gap, area_y);
                        const ImVec2 right_max(m_org.x + main_w - pad_x, area_y + area_h);
                        const float head_h = 34.0f * scale;

                        bool has_selected = false;
                        RemoteSpy::RemoteInfo selected;
                        for (const auto& r : spy_remotes)
                            if (static_cast<int>(r.id) == spy_selected_remote)
                            {
                                selected = r;
                                has_selected = true;
                                break;
                            }

                        // ── Left: REMOTES ──
                        blaze_panel_card(mdl, left_min, left_max, scale);
                        blaze_panel_head(mdl, left_min, left_max, "REMOTES", scale, 34.0f);
                        {
                            char cb[24];
                            snprintf(cb, sizeof(cb), "%d", static_cast<int>(spy_remotes.size()));
                            const float csz = 14.0f * scale;
                            const ImVec2 cts = GetFont()->CalcTextSizeA(csz, FLT_MAX, 0.0f, cb);
                            const float cw = cts.x + 14.0f * scale;
                            const float chh = 20.0f * scale;
                            const ImVec2 cp(left_max.x - 10.0f * scale - cw, left_min.y + (head_h - chh) * 0.5f);
                            mdl->AddRectFilled(cp, ImVec2(cp.x + cw, cp.y + chh), kAccentSoft, 6.0f * scale);
                            mdl->AddText(GetFont(), csz, ImVec2(cp.x + 7.0f * scale, cp.y + (chh - cts.y) * 0.5f),
                                         kAccentLight, cb);
                        }
                        SetCursorScreenPos(ImVec2(left_min.x, left_min.y + head_h));
                        PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
                        PushStyleVar(ImGuiStyleVar_ScrollbarSize, 6.0f * scale);
                        PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                        if (BeginChild("##rspy_left", ImVec2(left_w, area_h - head_h), false))
                        {
                            ImDrawList* ldl = GetWindowDrawList();
                            const ImVec2 l_org = GetWindowPos();
                            ImFont* rf = blaze_reg_font();
                            const float item_h = 50.0f * scale;
                            const float item_w = left_w - 14.0f * scale;
                            float y = l_org.y + 4.0f * scale - GetScrollY();
                            // "All remotes" entry
                            {
                                const ImVec2 imin(l_org.x + 7.0f * scale, y + 3.0f * scale);
                                const ImVec2 imax(imin.x + item_w, imin.y + item_h);
                                SetCursorScreenPos(imin);
                                const bool clicked = InvisibleButton("##rspy_remote_all", ImVec2(item_w, item_h));
                                const bool hov = IsItemHovered();
                                const bool sel = spy_selected_remote == 0;
                                if (sel)
                                {
                                    ldl->AddRectFilled(imin, imax, kBgActive, 9.0f * scale);
                                    ldl->AddRectFilled(ImVec2(l_org.x + 0.0f, imin.y + 10.0f * scale),
                                                       ImVec2(l_org.x + 3.0f * scale, imax.y - 10.0f * scale), kAccent,
                                                       2.0f * scale);
                                }
                                else if (hov)
                                    ldl->AddRectFilled(imin, imax, kBgHover, 9.0f * scale);
                                const float tx = imin.x + 11.0f * scale;
                                ldl->AddText(ImVec2(tx, imin.y + 8.0f * scale), kTextPrimary, "All remotes");
                                ldl->AddText(rf, 14.0f * scale, ImVec2(tx, imin.y + 28.0f * scale), kTextMuted,
                                             "Every captured remote call");
                                if (clicked)
                                    spy_selected_remote = 0;
                                y += item_h + 6.0f * scale;
                            }
                            for (const auto& r : spy_remotes)
                            {
                                if (spy_filter[0] && !contains(r.name, spy_filter) &&
                                    !contains(r.class_name, spy_filter))
                                    continue;
                                const ImVec2 imin(l_org.x + 7.0f * scale, y + 3.0f * scale);
                                const ImVec2 imax(imin.x + item_w, imin.y + item_h);
                                char rid[48];
                                snprintf(rid, sizeof(rid), "##rspy_remote_%llu", static_cast<unsigned long long>(r.id));
                                SetCursorScreenPos(imin);
                                const bool clicked = InvisibleButton(rid, ImVec2(item_w, item_h));
                                const bool hov = IsItemHovered();
                                const bool sel = spy_selected_remote == static_cast<int>(r.id);
                                if (sel)
                                {
                                    ldl->AddRectFilled(imin, imax, kBgActive, 9.0f * scale);
                                    ldl->AddRectFilled(ImVec2(l_org.x + 0.0f, imin.y + 10.0f * scale),
                                                       ImVec2(l_org.x + 3.0f * scale, imax.y - 10.0f * scale), kAccent,
                                                       2.0f * scale);
                                }
                                else if (hov)
                                    ldl->AddRectFilled(imin, imax, kBgHover, 9.0f * scale);
                                const float tx = imin.x + 11.0f * scale;
                                const float tw = item_w - 22.0f * scale;
                                ldl->PushClipRect(ImVec2(tx, imin.y + 4.0f * scale),
                                                  ImVec2(tx + tw, imin.y + 26.0f * scale), true);
                                ldl->AddText(ImVec2(tx, imin.y + 8.0f * scale), kTextPrimary,
                                             r.name.empty() ? "(unnamed)" : r.name.c_str());
                                ldl->PopClipRect();
                                char sub[192];
                                snprintf(sub, sizeof(sub), "%s · %llu calls", r.class_name.c_str(),
                                         static_cast<unsigned long long>(r.calls));
                                ldl->PushClipRect(ImVec2(tx, imin.y + 26.0f * scale),
                                                  ImVec2(tx + tw, imin.y + 44.0f * scale), true);
                                ldl->AddText(rf, 14.0f * scale, ImVec2(tx, imin.y + 28.0f * scale), kTextMuted, sub);
                                ldl->PopClipRect();
                                if (clicked)
                                    spy_selected_remote = static_cast<int>(r.id);
                                if (hov)
                                    SetTooltip("%s [%s]\naddress=%p", r.name.c_str(), r.class_name.c_str(),
                                               reinterpret_cast<void*>(r.address));
                                y += item_h + 6.0f * scale;
                            }
                            if (spy_remotes.empty())
                            {
                                const float hint_y = l_org.y + 4.0f * scale + item_h + 6.0f * scale + 14.0f * scale;
                                ldl->AddText(rf, 13.5f * scale, ImVec2(l_org.x + 14.0f * scale, hint_y), kTextMuted,
                                             RemoteSpy::IsEnabled() ? "No remotes captured yet."
                                                                    : "Remote Spy is off. Click 'Enable spy' above.");
                            }
                            SetCursorScreenPos(ImVec2(l_org.x, y + 4.0f * scale));
                            Dummy(ImVec2(1.0f, 1.0f));
                        }
                        EndChild();
                        PopStyleColor();
                        PopStyleVar(2);

                        // ── Right: selected remote, table, fixed detail bar ──
                        blaze_panel_card(mdl, right_min, right_max, scale);
                        const float rhead_h = 40.0f * scale;
                        const float rw = right_max.x - right_min.x;
                        mdl->AddRectFilled(right_min, ImVec2(right_max.x, right_min.y + rhead_h), kPanelHeadBg,
                                           12.0f * scale, ImDrawFlags_RoundCornersTop);
                        mdl->AddLine(ImVec2(right_min.x + 1.0f * scale, right_min.y + rhead_h - 0.5f),
                                     ImVec2(right_max.x - 1.0f * scale, right_min.y + rhead_h - 0.5f), kRowLine, 1.0f);
                        {
                            const char* nm = has_selected
                                                 ? (selected.name.empty() ? "(unnamed)" : selected.name.c_str())
                                                 : "Select a remote";
                            const float nm_sz = 14.0f * scale;
                            const float nth = GetFont()->CalcTextSizeA(nm_sz, FLT_MAX, 0.0f, nm).y;
                            mdl->AddText(GetFont(), nm_sz,
                                         ImVec2(right_min.x + 12.0f * scale, right_min.y + (rhead_h - nth) * 0.5f),
                                         kTextPrimary, nm);
                            const float nm_w = GetFont()->CalcTextSizeA(nm_sz, FLT_MAX, 0.0f, nm).x;
                            const char* cls = has_selected ? selected.class_name.c_str() : "RemoteEvent";
                            blaze_badge(mdl,
                                        ImVec2(right_min.x + 12.0f * scale + nm_w + 8.0f * scale,
                                               right_min.y + (rhead_h - 17.0f * scale) * 0.5f),
                                        cls, kTextMuted, IM_COL32(0x28, 0x2A, 0x34, 255), scale);
                            const char* bl = !has_selected ? "Block" : (selected.blocked ? "Unblock" : "Block");
                            const char* ig = !has_selected ? "Ignore" : (selected.ignored ? "Unignore" : "Ignore");
                            const float ig_w = blaze_pill_width(ig, scale);
                            const float bl_w = blaze_pill_width(bl, scale);
                            const float ig_x = right_max.x - 12.0f * scale - ig_w;
                            const float bl_x = ig_x - 6.0f * scale - bl_w;
                            const float py = right_min.y + (rhead_h - 26.0f * scale) * 0.5f;
                            SetCursorScreenPos(ImVec2(bl_x, py));
                            if (blaze_dd_pill("##rspy_block", bl, scale, has_selected && selected.blocked, 26.0f,
                                              has_selected))
                                RemoteSpy::SetRemoteBlocked(selected.id, !selected.blocked);
                            SetCursorScreenPos(ImVec2(ig_x, py));
                            if (blaze_dd_pill("##rspy_ignore", ig, scale, has_selected && selected.ignored, 26.0f,
                                              has_selected))
                                RemoteSpy::SetRemoteIgnored(selected.id, !selected.ignored);
                        }

                        const float thead_h = 32.0f * scale;
                        const float detail_h = 56.0f * scale;
                        const float table_top = right_min.y + rhead_h;
                        const ImVec2 th_min(right_min.x + 1.0f * scale, table_top);
                        const ImVec2 th_max(right_max.x - 1.0f * scale, table_top + thead_h);
                        mdl->AddRectFilled(th_min, th_max, IM_COL32(32, 33, 41, 204));
                        mdl->AddLine(ImVec2(th_min.x, th_max.y - 0.5f), ImVec2(th_max.x, th_max.y - 0.5f), kBorder,
                                     1.0f);
                        const float cell_pad = 12.0f * scale;
                        const float col_gap = 8.0f * scale;
                        const float col_time = 64.0f * scale;
                        const float col_dir = 38.0f * scale;
                        const float col_method = 90.0f * scale;
                        const float col_origin = 68.0f * scale;
                        const float inner_rw = rw - 2.0f * scale;
                        const float col_args = ImMax(40.0f * scale, inner_rw - cell_pad * 2.0f - col_time - col_dir -
                                                                        col_method - col_origin - col_gap * 4.0f);
                        float col_x[5];
                        col_x[0] = th_min.x + cell_pad;
                        col_x[1] = col_x[0] + col_time + col_gap;
                        col_x[2] = col_x[1] + col_dir + col_gap;
                        col_x[3] = col_x[2] + col_method + col_gap;
                        col_x[4] = col_x[3] + col_args + col_gap;
                        const float col_w[5] = {col_time, col_dir, col_method, col_args, col_origin};
                        static const char* const kSpyCols[5] = {"Time", "Dir", "Method", "Arguments", "Origin"};
                        for (int ci = 0; ci < 5; ++ci)
                        {
                            const float hsz = 13.5f * scale;
                            const float hth = GetFont()->CalcTextSizeA(hsz, FLT_MAX, 0.0f, kSpyCols[ci]).y;
                            mdl->PushClipRect(ImVec2(col_x[ci], th_min.y), ImVec2(col_x[ci] + col_w[ci], th_max.y),
                                              true);
                            mdl->AddText(GetFont(), hsz, ImVec2(col_x[ci], th_min.y + (thead_h - hth) * 0.5f),
                                         kTextMuted, kSpyCols[ci]);
                            mdl->PopClipRect();
                        }

                        const float body_top = table_top + thead_h;
                        const float body_bottom = right_max.y - detail_h;
                        SetCursorScreenPos(ImVec2(th_min.x, body_top));
                        PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
                        PushStyleVar(ImGuiStyleVar_ScrollbarSize, 6.0f * scale);
                        PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                        if (BeginChild("##rspy_table_body",
                                       ImVec2(inner_rw, ImMax(20.0f * scale, body_bottom - body_top)), false))
                        {
                            ImDrawList* tdl = GetWindowDrawList();
                            const ImVec2 t_org = GetWindowPos();
                            ImFont* mono = blaze_mono_font();
                            const float row_sz = 13.5f * scale;
                            const float row_h = 31.0f * scale;
                            const float cell_sz = 14.0f * scale;
                            float y = t_org.y + 1.0f * scale - GetScrollY();
                            int row_count = 0;
                            for (const auto& c : spy_calls)
                            {
                                if (has_selected && c.remote_id != selected.id)
                                    continue;
                                if (spy_direction == 1 && !c.outgoing)
                                    continue;
                                if (spy_direction == 2 && c.outgoing)
                                    continue;
                                if (spy_filter[0] && !contains(c.args, spy_filter) && !contains(c.method, spy_filter) &&
                                    !contains(c.remote_name, spy_filter))
                                    continue;
                                ++row_count;
                                const ImVec2 rmin(t_org.x, y);
                                const ImVec2 rmax(t_org.x + inner_rw, y + row_h);
                                char rid[48];
                                snprintf(rid, sizeof(rid), "##rspy_call_%llu", static_cast<unsigned long long>(c.id));
                                SetCursorScreenPos(rmin);
                                const bool clicked = InvisibleButton(rid, ImVec2(inner_rw, row_h));
                                const bool hov = IsItemHovered();
                                const bool sel = spy_selected_call == c.id;
                                if (sel)
                                    tdl->AddRectFilled(rmin, rmax, kBgActive);
                                else if (hov)
                                    tdl->AddRectFilled(rmin, rmax, kBgHover);
                                char time_buf[32];
                                snprintf(time_buf, sizeof(time_buf), "%llums",
                                         static_cast<unsigned long long>(c.tick % 1000000));
                                auto cell = [&](int idx, const char* text, ImU32 col)
                                {
                                    tdl->PushClipRect(ImVec2(col_x[idx], y),
                                                      ImVec2(col_x[idx] + col_w[idx] - 4.0f * scale, y + row_h), true);
                                    tdl->AddText(mono, cell_sz,
                                                 ImVec2(col_x[idx], y + (row_h - cell_sz * 1.35f) * 0.5f), col, text);
                                    tdl->PopClipRect();
                                };
                                cell(0, time_buf, kTextDim);
                                if (c.blocked)
                                    cell(1, "BLOCK", kBlazeDanger);
                                else if (c.outgoing)
                                    cell(1, "OUT", kAccentLight);
                                else
                                    cell(1, "IN", kBlazeTeal);
                                cell(2, c.method.c_str(), kTextPrimary);
                                cell(3, c.args.c_str(), kTextSecondary);
                                cell(4, c.origin.c_str(), kTextMuted);
                                tdl->AddLine(ImVec2(rmin.x, rmax.y - 0.5f), ImVec2(rmax.x, rmax.y - 0.5f), kRowLine,
                                             1.0f);
                                if (clicked)
                                    spy_selected_call = c.id;
                                y += row_h;
                            }
                            if (row_count == 0)
                            {
                                ImFont* rf = blaze_reg_font();
                                tdl->AddText(
                                    rf, 13.5f * scale, ImVec2(t_org.x + 14.0f * scale, t_org.y + 14.0f * scale),
                                    kTextMuted,
                                    !RemoteSpy::IsEnabled()
                                        ? "Remote Spy is disabled. Click 'Enable spy' in the header to enable it."
                                        : (spy_calls.empty() ? "Waiting for remote calls..."
                                                             : "No calls match the current filter."));
                            }
                            SetCursorScreenPos(ImVec2(t_org.x, y + 4.0f * scale));
                            Dummy(ImVec2(1.0f, 1.0f));
                        }
                        EndChild();
                        PopStyleColor();
                        PopStyleVar(2);

                        // Fixed detail bar (56h) under the table.
                        const RemoteSpy::CallInfo* sel_call = nullptr;
                        for (const auto& c : spy_calls)
                            if (c.id == spy_selected_call)
                            {
                                sel_call = &c;
                                break;
                            }
                        const ImVec2 db_min(th_min.x, body_bottom);
                        const ImVec2 db_max(th_max.x, right_max.y - 1.0f * scale);
                        mdl->AddRectFilled(db_min, db_max, with_alpha(kInputBg, 0.9f), 12.0f * scale,
                                           ImDrawFlags_RoundCornersBottom);
                        mdl->AddLine(ImVec2(db_min.x, db_min.y + 0.5f), ImVec2(db_max.x, db_min.y + 0.5f), kBorder,
                                     1.0f);
                        {
                            std::string generated;
                            if (sel_call)
                                generated = RemoteSpy::GenerateCode(*sel_call);
                            std::string detail =
                                sel_call ? generated : std::string("Select a call to inspect and copy");
                            for (char& ch : detail)
                                if (ch == '\n' || ch == '\r')
                                    ch = ' ';
                            const float btn_h = 30.0f * scale;
                            const float btn_y = db_min.y + (detail_h - btn_h) * 0.5f;
                            const float exec_w = blaze_btn_width("Execute", scale, ICON_PLAY);
                            const float copy_code_w = blaze_btn_width("Copy code", scale, ICON_COPY);
                            const float copy_call_w = blaze_btn_width("Copy call", scale, ICON_COPY);
                            float bx = db_max.x - 12.0f * scale;
                            bx -= copy_call_w;
                            const float x_copy_call = bx;
                            bx -= 8.0f * scale + copy_code_w;
                            const float x_copy_code = bx;
                            bx -= 8.0f * scale + exec_w;
                            const float x_exec = bx;
                            SetCursorScreenPos(ImVec2(x_exec, btn_y));
                            if (blaze_btn("##rspy_exec", "Execute", btn_h, scale, blaze_btn_kind::normal, ICON_PLAY,
                                          sel_call != nullptr) &&
                                sel_call)
                                RemoteSpy::RequestExecute(generated);
                            SetCursorScreenPos(ImVec2(x_copy_code, btn_y));
                            if (blaze_btn("##rspy_copy_code", "Copy code", btn_h, scale, blaze_btn_kind::normal,
                                          ICON_COPY, sel_call != nullptr) &&
                                sel_call)
                                SetClipboardText(generated.c_str());
                            SetCursorScreenPos(ImVec2(x_copy_call, btn_y));
                            if (blaze_btn("##rspy_copy_call", "Copy call", btn_h, scale, blaze_btn_kind::normal,
                                          ICON_COPY, sel_call != nullptr) &&
                                sel_call)
                                SetClipboardText(RemoteSpy::FormatCallForCopy(*sel_call).c_str());
                            ImFont* mono = blaze_mono_font();
                            const float dsz = 13.5f * scale;
                            const float dth = mono->CalcTextSizeA(dsz, FLT_MAX, 0.0f, detail.c_str()).y;
                            mdl->PushClipRect(ImVec2(db_min.x + 12.0f * scale, db_min.y),
                                              ImVec2(x_exec - 10.0f * scale, db_max.y), true);
                            mdl->AddText(mono, dsz,
                                         ImVec2(db_min.x + 12.0f * scale, db_min.y + (detail_h - dth) * 0.5f),
                                         sel_call ? kTextSecondary : kTextMuted, detail.c_str());
                            mdl->PopClipRect();
                        }
                    }
                    else if (active_view == 5)
                    {
                        static std::string selected_path = "game";
                        static std::unordered_set<std::string> expanded_paths = {"game"};
                        static std::string last_click_path;
                        static double last_click_time = -1000.0;
                        static std::string last_tool_sync_path;
                        static uint64_t last_tool_pick_seen = 0;
                        static bool scroll_to_selected_pending = false;
                        // Visible-row cache: rebuilding rows and scanning every node
                        // for the selection on every frame made snapshot refresh hitch.
                        static std::vector<int> cached_rows;
                        static uint64_t cached_rows_gen = ~0ULL;
                        static uint64_t cached_expanded_version = 0;
                        static uint64_t expanded_version = 0;
                        static uint64_t expanded_root_gen = 0;
                        static std::string cached_filter;
                        static uint64_t selected_check_gen = 0;
                        // Docked properties pane, opened by double-clicking a row.
                        static bool props_open = true;
                        static std::string props_path;
                        static int props_node = -1;
                        static uint64_t props_gen_seen = 0;
                        static char props_filter[64] = {};
                        static std::unordered_map<std::string, std::string> props_buffers;
                        static std::unordered_map<std::string, bool> props_bool_overrides;
                        static std::string props_active_key;
                        static std::string props_focus_key;
                        // ImGui color picker popup for Color3 values.
                        static bool props_color_request = false;
                        static std::string props_color_name;
                        static std::string props_color_path;
                        static uint64_t props_color_gen = 0;
                        static int props_color_node = -1;
                        static float props_color_value[3] = {1.0f, 1.0f, 1.0f};
                        static uint64_t props_bool_tick = 0;
                        static uint64_t props_seen_serial = 0;
                        static uint64_t props_force_seen = 0;
                        static std::unordered_set<std::string> props_collapsed;

                        ImDrawList* xdl = mdl;
                        const ImVec2 x_org = m_org;
                        const float pad = 16.0f * scale;
                        const float bar_h = 58.0f * scale;
                        auto snapshot = tree_get_snapshot();
                        const uint64_t now_tick = GetTickCount64();

                        // The root path carries the snapshot's instance id, so the
                        // hardcoded "game" seed in expanded_paths never matches.
                        // Open the root on the first frame of each new snapshot.
                        if (snapshot && snapshot->valid && snapshot->generation != expanded_root_gen)
                        {
                            expanded_root_gen = snapshot->generation;
                            if (!snapshot->nodes.empty() && expanded_paths.insert(snapshot->nodes[0].path).second)
                                expanded_version++;
                        }

                        if (snapshot && snapshot->valid && !selected_path.empty() &&
                            snapshot->generation != selected_check_gen)
                        {
                            selected_check_gen = snapshot->generation;
                            bool selected_exists = false;
                            for (const auto& node : snapshot->nodes)
                                if (node.path == selected_path)
                                {
                                    selected_exists = true;
                                    break;
                                }
                            if (!selected_exists)
                                selected_path = snapshot->nodes.empty() ? "" : snapshot->nodes[0].path;
                        }

                        if (snapshot && snapshot->valid)
                        {
                            std::string picked_full;
                            uint64_t picked_id = 0;
                            uint64_t pick_serial = 0;
                            {
                                std::lock_guard<std::mutex> lock(g_tool_pick_mutex);
                                pick_serial = g_tool_pick_serial;
                                if (pick_serial != last_tool_pick_seen)
                                {
                                    picked_full = g_tool_pick_full_name;
                                    picked_id = g_tool_pick_instance_id;
                                }
                            }
                            if (pick_serial != last_tool_pick_seen)
                            {
                                last_tool_pick_seen = pick_serial;
                                if (picked_id != 0 || !picked_full.empty())
                                {
                                    const int found_idx = picked_id != 0
                                                              ? tree_find_by_instance_id(*snapshot, picked_id)
                                                              : tree_find_by_full_name(*snapshot, picked_full);
                                    if (found_idx >= 0)
                                    {
                                        selected_path = snapshot->nodes[found_idx].path;
                                        int cur = snapshot->nodes[found_idx].parent;
                                        while (cur > 0 && cur < static_cast<int>(snapshot->nodes.size()))
                                        {
                                            expanded_paths.insert(snapshot->nodes[cur].path);
                                            cur = snapshot->nodes[cur].parent;
                                        }
                                        expanded_paths.insert("game");
                                        expanded_version++;
                                        last_tool_sync_path = selected_path;
                                        explorer_filter[0] = '\0';
                                        scroll_to_selected_pending = true;
                                    }
                                }
                            }
                            if (!selected_path.empty() && !g_tool_select_pending.load(std::memory_order_acquire) &&
                                (last_tool_sync_path != selected_path || g_tool_select_failed.exchange(false)))
                            {
                                int sel_idx = -1;
                                for (int i = 0; i < static_cast<int>(snapshot->nodes.size()); ++i)
                                    if (snapshot->nodes[i].path == selected_path)
                                    {
                                        sel_idx = i;
                                        break;
                                    }
                                if (sel_idx >= 0)
                                {
                                    last_tool_sync_path = selected_path;
                                    {
                                        std::lock_guard<std::mutex> lock(g_tool_state_mutex);
                                        g_tool_state.has_target = false;
                                    }
                                    tool_queue_select_tree(snapshot->generation, sel_idx);
                                }
                            }
                        }

                        // BlazeUI split layout: DATAMODEL card + Properties card (actions live in the header).
                        const float pad_x = 20.0f * scale;
                        const float pad_top = 10.0f * scale;
                        const float pad_bottom = 18.0f * scale;
                        const float split_gap = 14.0f * scale;
                        const float area_y = x_org.y + pad_top;
                        const float area_h = body_h - pad_top - pad_bottom;
                        const float props_w = props_open ? 320.0f * scale : 0.0f;
                        const float tree_w = main_w - pad_x * 2.0f - (props_open ? props_w + split_gap : 0.0f);
                        const float tree_x = x_org.x + pad_x;
                        const float props_x = tree_x + tree_w + split_gap;
                        const float xhead_h = 34.0f * scale;
                        const float xtree_body_h = area_h - xhead_h;
                        if (snapshot && snapshot->valid && !snapshot->nodes.empty() &&
                            (cached_rows_gen != snapshot->generation || cached_expanded_version != expanded_version ||
                             cached_filter != explorer_filter))
                        {
                            cached_rows.clear();
                            std::vector<int>& rows = cached_rows;
                            const int total = static_cast<int>(snapshot->nodes.size());
                            if (explorer_filter[0])
                            {
                                std::vector<char> visible(total, 0);
                                for (int i = 0; i < total; ++i)
                                {
                                    if (!tree_matches_filter(snapshot->nodes[i], explorer_filter))
                                        continue;
                                    int cur = i;
                                    while (cur >= 0)
                                    {
                                        visible[cur] = 1;
                                        cur = snapshot->nodes[cur].parent;
                                    }
                                }
                                std::function<void(int)> collect = [&](int idx)
                                {
                                    if (!visible[idx])
                                        return;
                                    rows.push_back(idx);
                                    for (int child : snapshot->nodes[idx].children)
                                        collect(child);
                                };
                                collect(0);
                            }
                            else
                            {
                                std::function<void(int)> collect = [&](int idx)
                                {
                                    rows.push_back(idx);
                                    if (expanded_paths.find(snapshot->nodes[idx].path) == expanded_paths.end())
                                        return;
                                    for (int child : snapshot->nodes[idx].children)
                                        collect(child);
                                };
                                collect(0);
                            }
                            cached_rows_gen = snapshot->generation;
                            cached_expanded_version = expanded_version;
                            cached_filter = explorer_filter;
                        }
                        const std::vector<int>& rows = cached_rows;

                        // Tree pane card: DATAMODEL panel head + live node count chip.
                        blaze_panel_card(xdl, ImVec2(tree_x, area_y), ImVec2(tree_x + tree_w, area_y + area_h), scale);
                        blaze_panel_head(xdl, ImVec2(tree_x, area_y), ImVec2(tree_x + tree_w, area_y + area_h),
                                         "DATAMODEL", scale, 34.0f);
                        if (snapshot && snapshot->valid)
                        {
                            const std::string cnt = tree_format_count(snapshot->nodes.size());
                            const float csz = 14.0f * scale;
                            const ImVec2 cts = GetFont()->CalcTextSizeA(csz, FLT_MAX, 0.0f, cnt.c_str());
                            const float cw = cts.x + 14.0f * scale;
                            const float chh = 20.0f * scale;
                            const ImVec2 cp(tree_x + tree_w - 10.0f * scale - cw, area_y + (xhead_h - chh) * 0.5f);
                            xdl->AddRectFilled(cp, ImVec2(cp.x + cw, cp.y + chh), kAccentSoft, 6.0f * scale);
                            xdl->AddText(GetFont(), csz, ImVec2(cp.x + 7.0f * scale, cp.y + (chh - cts.y) * 0.5f),
                                         kAccentLight, cnt.c_str());
                        }
                        SetCursorScreenPos(ImVec2(tree_x, area_y + xhead_h));
                        PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                        PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
                        PushStyleVar(ImGuiStyleVar_ScrollbarSize, 6.0f * scale);
                        PushFont(explorer_body_font());
                        if (BeginChild("##explorer_tree", ImVec2(tree_w, xtree_body_h), false))
                        {
                            ImDrawList* tdl = GetWindowDrawList();
                            const ImVec2 t_org = GetWindowPos();
                            if (!snapshot)
                            {
                                const char* msg = "Loading DataModel...";
                                const ImVec2 msz = CalcTextSize(msg);
                                tdl->AddText(
                                    ImVec2(t_org.x + (tree_w - msz.x) * 0.5f, t_org.y + (xtree_body_h - msz.y) * 0.5f),
                                    kTextSecondary, msg);
                            }
                            else if (!snapshot->valid)
                            {
                                const std::string msg =
                                    snapshot->error.empty() ? "Explorer snapshot failed" : snapshot->error;
                                tdl->AddText(ImVec2(t_org.x + 16.0f * scale, t_org.y + 20.0f * scale), kTextSecondary,
                                             msg.c_str());
                            }
                            else if (rows.empty())
                            {
                                const char* msg = explorer_filter[0] ? "No matching instances" : "No instances found";
                                const ImVec2 msz = CalcTextSize(msg);
                                tdl->AddText(
                                    ImVec2(t_org.x + (tree_w - msz.x) * 0.5f, t_org.y + (xtree_body_h - msz.y) * 0.5f),
                                    kTextSecondary, msg);
                            }
                            else
                            {
                                // Flat Studio-style rows flush to the pane edges; pane
                                // background stays the panel's own (transparent child).
                                const float row_h = 29.0f * scale;
                                if (scroll_to_selected_pending)
                                {
                                    int target_row = -1;
                                    for (size_t ri = 0; ri < rows.size(); ++ri)
                                        if (snapshot->nodes[rows[ri]].path == selected_path)
                                        {
                                            target_row = static_cast<int>(ri);
                                            break;
                                        }
                                    if (target_row >= 0)
                                    {
                                        const float target_y = 6.0f * scale + target_row * row_h;
                                        const float desired = ImMax(0.0f, target_y - (xtree_body_h - row_h) * 0.5f);
                                        SetScrollY(desired);
                                    }
                                    scroll_to_selected_pending = false;
                                }
                                const float scroll_y = GetScrollY();
                                float y = t_org.y + 6.0f * scale - scroll_y;
                                const float row_x = tree_x + 6.0f * scale;
                                const float row_w = tree_w - 12.0f * scale;
                                const int first_row = ImMax(0, static_cast<int>((scroll_y - 6.0f * scale) / row_h) - 1);
                                const int last_row = ImMin(static_cast<int>(rows.size()),
                                                           first_row + static_cast<int>(xtree_body_h / row_h) + 3);
                                for (int ri = first_row; ri < last_row; ++ri)
                                {
                                    const int idx = rows[ri];
                                    const tree_node_t& node = snapshot->nodes[idx];
                                    const bool has_children = !node.children.empty() || node.truncated;
                                    const bool selected = selected_path == node.path;
                                    y = t_org.y + 6.0f * scale - scroll_y + static_cast<float>(ri) * row_h;
                                    // rmin/rmax must use this row's y: the name text is clipped
                                    // against them, and a stale y clipped every child row's label.
                                    const ImVec2 rmin(row_x, y);
                                    const ImVec2 rmax(row_x + row_w, y + row_h);
                                    const float row_cy = y + row_h * 0.5f;
                                    const float indent = ImMin(node.depth, 10) * 15.0f * scale;
                                    const float arrow_cx = rmin.x + 18.0f * scale + indent;
                                    const ImVec2 arrow_btn_pos(arrow_cx - 14.0f * scale, row_cy - 14.0f * scale);

                                    PushID(idx);
                                    bool arrow_clicked = false;
                                    bool arrow_hovered = false;
                                    if (has_children)
                                    {
                                        SetCursorScreenPos(arrow_btn_pos);
                                        PushID("##expander");
                                        arrow_clicked =
                                            InvisibleButton("##expander_btn", ImVec2(28.0f * scale, 28.0f * scale));
                                        arrow_hovered = IsItemHovered();
                                        PopID();
                                        if (arrow_clicked)
                                        {
                                            if (expanded_paths.find(node.path) == expanded_paths.end())
                                                expanded_paths.insert(node.path);
                                            else
                                                expanded_paths.erase(node.path);
                                            expanded_version++;
                                        }
                                    }
                                    const bool expanded =
                                        explorer_filter[0] || expanded_paths.find(node.path) != expanded_paths.end();

                                    SetCursorScreenPos(ImVec2(row_x, y));
                                    const bool clicked = InvisibleButton("##explorer_row", ImVec2(row_w, row_h));
                                    const bool hovered = IsItemHovered() || arrow_hovered;
                                    if (IsItemClicked(ImGuiMouseButton_Right))
                                    {
                                        selected_path = node.path;
                                        explorer_context_menu(node, scale, selected_path, snapshot->generation, idx);
                                    }

                                    if (selected)
                                    {
                                        tdl->AddRectFilled(rmin, rmax, kBgActive, 7.0f * scale);
                                        tdl->AddRectFilled(ImVec2(rmin.x, rmin.y + 7.0f * scale),
                                                           ImVec2(rmin.x + 3.0f * scale, rmax.y - 7.0f * scale),
                                                           kAccent, 2.0f * scale);
                                    }
                                    else if (hovered)
                                        tdl->AddRectFilled(rmin, rmax, kBgHover, 7.0f * scale);

                                    if (has_children)
                                    {
                                        if (arrow_hovered)
                                            tdl->AddRectFilled(ImVec2(arrow_cx - 13.0f * scale, row_cy - 13.0f * scale),
                                                               ImVec2(arrow_cx + 13.0f * scale, row_cy + 13.0f * scale),
                                                               IM_COL32(255, 255, 255, 16), 6.0f * scale);
                                        const ImU32 arrow_col =
                                            (selected || arrow_hovered) ? kTextPrimary : kTextSecondary;
                                        const float as = 5.5f * scale;
                                        const float stroke = 2.0f * scale;
                                        if (expanded)
                                        {
                                            tdl->AddLine(ImVec2(arrow_cx - as, row_cy - as * 0.50f),
                                                         ImVec2(arrow_cx, row_cy + as * 0.55f), arrow_col, stroke);
                                            tdl->AddLine(ImVec2(arrow_cx, row_cy + as * 0.55f),
                                                         ImVec2(arrow_cx + as, row_cy - as * 0.50f), arrow_col, stroke);
                                        }
                                        else
                                        {
                                            tdl->AddLine(ImVec2(arrow_cx - as * 0.55f, row_cy - as),
                                                         ImVec2(arrow_cx + as * 0.50f, row_cy), arrow_col, stroke);
                                            tdl->AddLine(ImVec2(arrow_cx + as * 0.50f, row_cy),
                                                         ImVec2(arrow_cx - as * 0.55f, row_cy + as), arrow_col, stroke);
                                        }
                                    }
                                    const float icon_cx = arrow_cx + 17.0f * scale;
                                    draw_tree_icon(tdl, ImVec2(icon_cx, row_cy), 20.0f * scale, node.class_name, scale);
                                    const float name_x = icon_cx + 15.0f * scale;
                                    tdl->PushClipRect(ImVec2(name_x, rmin.y), ImVec2(rmax.x - 10.0f * scale, rmax.y),
                                                      true);
                                    tdl->AddText(ImVec2(name_x, y + (row_h - GetFontSize()) * 0.5f),
                                                 selected ? kTextPrimary : kTextSecondary, node.name.c_str());
                                    tdl->PopClipRect();

                                    if (clicked)
                                    {
                                        const double now_click = GetTime();
                                        const bool is_double_click =
                                            last_click_path == node.path && (now_click - last_click_time) < 0.35;
                                        if (is_double_click)
                                        {
                                            last_click_path.clear();
                                            last_click_time = -1000.0;
                                        }
                                        else
                                        {
                                            last_click_path = node.path;
                                            last_click_time = now_click;
                                        }
                                        selected_path = node.path;
                                        if (is_double_click)
                                        {
                                            if (props_path != node.path)
                                            {
                                                props_buffers.clear();
                                                props_bool_overrides.clear();
                                                props_collapsed.clear();
                                                props_active_key.clear();
                                                props_focus_key.clear();
                                                props_seen_serial = 0;
                                                props_force_seen = 0;
                                                props_filter[0] = '\0';
                                            }
                                            props_open = true;
                                            props_path = node.path;
                                            props_node = idx;
                                            props_gen_seen = snapshot->generation;
                                        }
                                        const bool is_script_dbl = is_double_click && snapshot->valid &&
                                                                   (explorer_is_script_class(node.class_name) ||
                                                                    explorer_is_script_container(node.class_name));
                                        if (is_script_dbl && explorer_is_script_container(node.class_name))
                                        {
                                            expanded_paths.insert(node.path);
                                            expanded_version++;
                                        }
                                        if (is_script_dbl && g_explorer_decompiling.insert(node.path).second)
                                        {
                                            const std::string tab_name =
                                                (node.name.empty() ? node.class_name : node.name) + ".lua";
                                            explorer_request_decompile(snapshot->generation, idx, node.class_name,
                                                                       tab_name, node.path, node.lua_path);
                                        }
                                    }
                                    PopID();
                                }
                                SetCursorScreenPos(ImVec2(tree_x + 10.0f * scale,
                                                          t_org.y + 6.0f * scale - scroll_y +
                                                              static_cast<float>(rows.size()) * row_h + 8.0f * scale));
                                Dummy(ImVec2(1.0f, 1.0f));
                            }
                        }
                        EndChild();
                        PopFont();
                        PopStyleVar(2);
                        PopStyleColor();

                        if (props_open)
                        {
                            // The pane follows the tree selection (Studio-style), so it
                            // is simply always showing the selected instance.
                            if (!selected_path.empty() && props_path != selected_path)
                            {
                                props_path = selected_path;
                                props_node = -1;
                                props_gen_seen = 0;
                                props_buffers.clear();
                                props_bool_overrides.clear();
                                props_collapsed.clear();
                                props_active_key.clear();
                                props_focus_key.clear();
                                props_seen_serial = 0;
                                props_force_seen = 0;
                            }
                            if (snapshot && snapshot->valid && snapshot->generation != props_gen_seen)
                            {
                                props_gen_seen = snapshot->generation;
                                props_node = -1;
                                for (int i = 0; i < static_cast<int>(snapshot->nodes.size()); ++i)
                                    if (snapshot->nodes[i].path == props_path)
                                    {
                                        props_node = i;
                                        break;
                                    }
                                if (props_node < 0)
                                    props_open = false;
                            }
                            const tree_node_t* pnode = (props_open && snapshot && snapshot->valid && props_node >= 0 &&
                                                        props_node < static_cast<int>(snapshot->nodes.size()))
                                                           ? &snapshot->nodes[props_node]
                                                           : nullptr;
                            if (props_open && !pnode)
                                props_open = false;
                            if (props_open && pnode)
                            {
                                auto pcached = props_get_snapshot(props_path);
                                const bool phave_current = pcached && pcached->valid && snapshot->valid &&
                                                           pcached->generation == snapshot->generation &&
                                                           pcached->node_id == props_node;
                                const uint64_t pforce = g_props_force_epoch.load(std::memory_order_relaxed);
                                if ((!phave_current || props_force_seen != pforce) &&
                                    !g_props_request_pending.load(std::memory_order_acquire))
                                {
                                    props_force_seen = pforce;
                                    props_request_refresh(snapshot->generation, props_node, props_path);
                                }

                                const float pane_x = props_x;
                                const float phead_h = 40.0f * scale;
                                blaze_panel_card(xdl, ImVec2(pane_x, area_y), ImVec2(pane_x + props_w, area_y + area_h),
                                                 scale);
                                xdl->AddRectFilled(ImVec2(pane_x, area_y), ImVec2(pane_x + props_w, area_y + phead_h),
                                                   kPanelHeadBg, 12.0f * scale, ImDrawFlags_RoundCornersTop);
                                xdl->AddLine(ImVec2(pane_x + 1.0f * scale, area_y + phead_h - 0.5f),
                                             ImVec2(pane_x + props_w - 1.0f * scale, area_y + phead_h - 0.5f), kRowLine,
                                             1.0f);
                                {
                                    const float nsz = 14.0f * scale;
                                    const float nth =
                                        GetFont()->CalcTextSizeA(nsz, FLT_MAX, 0.0f, pnode->name.c_str()).y;
                                    const float name_w = props_w - 24.0f * scale - 40.0f * scale;
                                    xdl->PushClipRect(ImVec2(pane_x + 12.0f * scale, area_y),
                                                      ImVec2(pane_x + 12.0f * scale + name_w, area_y + phead_h), true);
                                    xdl->AddText(GetFont(), nsz,
                                                 ImVec2(pane_x + 12.0f * scale, area_y + (phead_h - nth) * 0.5f),
                                                 kTextPrimary, pnode->name.c_str());
                                    xdl->PopClipRect();
                                    const float nm_w = ImMin(
                                        name_w, GetFont()->CalcTextSizeA(nsz, FLT_MAX, 0.0f, pnode->name.c_str()).x);
                                    ImFont* rf = blaze_reg_font();
                                    const float csz = 14.0f * scale;
                                    const std::string cls_txt = "[" + pnode->class_name + "]";
                                    const float cth = rf->CalcTextSizeA(csz, FLT_MAX, 0.0f, cls_txt.c_str()).y;
                                    xdl->AddText(rf, csz,
                                                 ImVec2(pane_x + 12.0f * scale + nm_w + 8.0f * scale,
                                                        area_y + (phead_h - cth) * 0.5f),
                                                 kTextMuted, cls_txt.c_str());
                                    draw_solar_icon(xdl, ICON_PIN,
                                                    ImVec2(pane_x + props_w - 20.0f * scale, area_y + phead_h * 0.5f),
                                                    14.0f * scale, kTextMuted);
                                }
                                SetCursorScreenPos(ImVec2(pane_x, area_y + phead_h));
                                PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
                                PushFont(explorer_body_font());
                                if (BeginChild("##explorer_props_pane", ImVec2(props_w, area_h - phead_h), false))
                                {
                                    ImDrawList* pdl = GetWindowDrawList();
                                    const ImVec2 porg = GetWindowPos();
                                    const ImVec2 psz = GetWindowSize();
                                    const float ppad = 12.0f * scale;
                                    ImFont* pbold = GetIO().Fonts->Fonts.Size > 2 ? GetIO().Fonts->Fonts[2] : GetFont();
                                    (void)pdl;
                                    (void)pbold;

                                    // Filter field inside the card.
                                    SetCursorScreenPos(ImVec2(porg.x + ppad, porg.y + 8.0f * scale));
                                    PushStyleVar(ImGuiStyleVar_FrameRounding, 7.0f * scale);
                                    PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(9.0f * scale, 5.0f * scale));
                                    PushStyleColor(ImGuiCol_FrameBg, ColorConvertU32ToFloat4(kInputBg));
                                    SetNextItemWidth(psz.x - ppad * 2.0f);
                                    InputTextWithHint("##props_pane_filter", "Filter Properties", props_filter,
                                                      sizeof(props_filter));
                                    PopStyleColor();
                                    PopStyleVar(2);

                                    const float body_top = porg.y + 48.0f * scale;
                                    SetCursorScreenPos(ImVec2(porg.x, body_top));
                                    PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
                                    if (BeginChild("##explorer_props_scroll", ImVec2(psz.x, psz.y - 48.0f * scale),
                                                   false))
                                    {
                                        ImDrawList* sdl2 = GetWindowDrawList();
                                        const ImVec2 sorg = GetWindowPos();
                                        const float sscroll = GetScrollY();
                                        const float spw = psz.x - ppad * 2.0f;
                                        float sy = sorg.y + 4.0f * scale - sscroll;

                                        auto props = props_get_snapshot(props_path);
                                        const bool props_current = props && props->valid && snapshot &&
                                                                   props->generation == snapshot->generation &&
                                                                   props->node_id == props_node &&
                                                                   props->path == props_path;
                                        const bool props_display = props && props->valid && props->path == props_path;
                                        if (props_current && props->serial != props_seen_serial)
                                        {
                                            props_seen_serial = props->serial;
                                            for (const auto& entry : props->props)
                                            {
                                                const std::string key = props_path + "|" + entry.name;
                                                if (key == props_active_key)
                                                    continue;
                                                props_buffers[entry.name] = entry.text;
                                            }
                                            if (props->fetched_tick >= props_bool_tick)
                                                props_bool_overrides.clear();
                                        }

                                        if (!props_display)
                                        {
                                            std::string msg = "Loading properties...";
                                            if (props && props->path == props_path && !props->error.empty() &&
                                                !props->valid)
                                                msg = props->error;
                                            sdl2->AddText(ImVec2(sorg.x + ppad, sy), kTextSecondary, msg.c_str());
                                            sy += 28.0f * scale;
                                        }
                                        else
                                        {
                                            auto category_of = [](const std::string& n) -> const char*
                                            {
                                                auto has = [&](const char* needle)
                                                { return n.find(needle) != std::string::npos; };
                                                if (n == "Name" || n == "ClassName" || n == "Parent" ||
                                                    n == "Archivable" || n == "UniqueId")
                                                    return "Data";
                                                if (has("CFrame") || n == "Position" || n == "Size" ||
                                                    n == "Orientation" || n == "Rotation" || n == "Scale" ||
                                                    has("Pivot") || has("Velocity") || has("Assembly") || has("Vector"))
                                                    return "Transform";
                                                if (has("Transparency") || has("Color") || n == "Material" ||
                                                    has("Texture") || has("Mesh") || n == "Font" || has("Text") ||
                                                    has("Image") || has("Background") || n == "Visible" ||
                                                    n == "ZIndex" || n == "Anchor" || n == "CanCollide" ||
                                                    n == "BrickColor")
                                                    return "Appearance";
                                                return "Behavior";
                                            };
                                            static const char* const kCats[] = {"Appearance", "Data", "Transform",
                                                                                "Behavior"};

                                            int shown_total = 0;
                                            for (const char* cat : kCats)
                                            {
                                                std::vector<const prop_entry_t*> rows;
                                                for (const auto& entry : props->props)
                                                    if (std::strcmp(category_of(entry.name), cat) == 0 &&
                                                        (!props_filter[0] || contains_icase(entry.name, props_filter) ||
                                                         contains_icase(entry.text, props_filter) ||
                                                         contains_icase(entry.display, props_filter)))
                                                        rows.push_back(&entry);
                                                if (rows.empty())
                                                    continue;
                                                shown_total += static_cast<int>(rows.size());

                                                const bool collapsed =
                                                    props_collapsed.find(cat) != props_collapsed.end();
                                                const float head_h = 28.0f * scale;
                                                const ImVec2 head_pos(sorg.x + ppad, sy);
                                                SetCursorScreenPos(head_pos);
                                                PushID(cat);
                                                const bool head_clicked =
                                                    InvisibleButton("##props_cat", ImVec2(spw, head_h));
                                                const bool head_hovered = IsItemHovered();
                                                PopID();
                                                if (head_clicked)
                                                {
                                                    if (collapsed)
                                                        props_collapsed.erase(cat);
                                                    else
                                                        props_collapsed.insert(cat);
                                                }
                                                if (head_hovered)
                                                    sdl2->AddRectFilled(head_pos,
                                                                        ImVec2(head_pos.x + spw, head_pos.y + head_h),
                                                                        IM_COL32(255, 255, 255, 8), 5.0f * scale);
                                                const ImVec2 hac(head_pos.x + 9.0f * scale, head_pos.y + head_h * 0.5f);
                                                const float has2 = 4.5f * scale;
                                                const ImU32 hcol = head_hovered ? kTextPrimary : kTextSecondary;
                                                if (collapsed)
                                                {
                                                    sdl2->AddLine(ImVec2(hac.x - has2 * 0.55f, hac.y - has2),
                                                                  ImVec2(hac.x + has2 * 0.50f, hac.y), hcol,
                                                                  1.8f * scale);
                                                    sdl2->AddLine(ImVec2(hac.x + has2 * 0.50f, hac.y),
                                                                  ImVec2(hac.x - has2 * 0.55f, hac.y + has2), hcol,
                                                                  1.8f * scale);
                                                }
                                                else
                                                {
                                                    sdl2->AddLine(ImVec2(hac.x - has2, hac.y - has2 * 0.50f),
                                                                  ImVec2(hac.x, hac.y + has2 * 0.55f), hcol,
                                                                  1.8f * scale);
                                                    sdl2->AddLine(ImVec2(hac.x, hac.y + has2 * 0.55f),
                                                                  ImVec2(hac.x + has2, hac.y - has2 * 0.50f), hcol,
                                                                  1.8f * scale);
                                                }
                                                sdl2->AddText(pbold, GetFontSize(),
                                                              ImVec2(head_pos.x + 22.0f * scale,
                                                                     head_pos.y + (head_h - GetFontSize()) * 0.5f),
                                                              kTextPrimary, cat);
                                                sy += head_h;
                                                if (collapsed)
                                                    continue;

                                                for (const prop_entry_t* entry_ptr : rows)
                                                {
                                                    const prop_entry_t& entry = *entry_ptr;
                                                    const float row_h2 = 28.0f * scale;
                                                    PushID(entry.name.c_str());
                                                    const float name_x = sorg.x + ppad + 4.0f * scale;
                                                    const float val_x = sorg.x + ppad + spw * 0.46f;
                                                    const float val_w = spw * 0.54f - 8.0f * scale;
                                                    sdl2->PushClipRect(
                                                        ImVec2(name_x, sy),
                                                        ImVec2(ImMax(name_x + 24.0f * scale, val_x - 4.0f * scale),
                                                               sy + row_h2),
                                                        true);
                                                    sdl2->AddText(ImVec2(name_x, sy + (row_h2 - GetFontSize()) * 0.5f),
                                                                  entry.kind != 0 ? kTextPrimary : kTextSecondary,
                                                                  entry.name.c_str());
                                                    sdl2->PopClipRect();

                                                    if (entry.kind == 3)
                                                    {
                                                        auto oit = props_bool_overrides.find(entry.name);
                                                        bool bval = oit != props_bool_overrides.end()
                                                                        ? oit->second
                                                                        : entry.bool_value;
                                                        SetCursorScreenPos(
                                                            ImVec2(sorg.x + ppad + spw - 46.0f * scale,
                                                                   sy + (row_h2 - 22.0f * scale) * 0.5f));
                                                        if (draw_toggle("##props_pane_bool", &bval, scale))
                                                        {
                                                            props_bool_overrides[entry.name] = bval;
                                                            props_bool_tick = GetTickCount64();
                                                            explorer_queue_set_property(
                                                                snapshot->generation, props_node, props_path,
                                                                entry.name, bval ? "true" : "false", 3, bval);
                                                        }
                                                    }
                                                    else if (entry.kind != 0 && entry.name != "ClassName" &&
                                                             entry.name != "UniqueId")
                                                    {
                                                        const std::string edit_key = props_path + "|" + entry.name;
                                                        std::string& buffer = props_buffers[entry.name];
                                                        if (props_active_key != edit_key)
                                                        {
                                                            // Dex-style value label. For colors the swatch opens
                                                            // an ImGui picker; the hex/text opens raw editing.
                                                            const std::string& shown =
                                                                entry.display.empty() ? entry.text : entry.display;
                                                            float text_x = val_x + 2.0f * scale;
                                                            ImU32 swatch = 0;
                                                            unsigned rgb[3] = {};
                                                            const bool is_color =
                                                                explorer_hex_color(shown, &swatch, rgb);
                                                            bool swatch_clicked = false;
                                                            if (is_color)
                                                            {
                                                                const ImVec2 sw_min(val_x + 2.0f * scale,
                                                                                    sy + 7.0f * scale);
                                                                const ImVec2 sw_max(val_x + 18.0f * scale,
                                                                                    sy + row_h2 - 7.0f * scale);
                                                                SetCursorScreenPos(sw_min);
                                                                PushID("##props_swatch");
                                                                swatch_clicked = InvisibleButton(
                                                                    "##swbtn",
                                                                    ImVec2(sw_max.x - sw_min.x, sw_max.y - sw_min.y));
                                                                const bool sw_hover = IsItemHovered();
                                                                PopID();
                                                                const ImU32 border = sw_hover
                                                                                         ? IM_COL32(255, 255, 255, 120)
                                                                                         : IM_COL32(255, 255, 255, 40);
                                                                sdl2->AddRectFilled(sw_min, sw_max, swatch,
                                                                                    4.0f * scale);
                                                                sdl2->AddRect(sw_min, sw_max, border, 4.0f * scale);
                                                                text_x = val_x + 24.0f * scale;
                                                            }
                                                            SetCursorScreenPos(ImVec2(text_x, sy + 2.0f * scale));
                                                            const float text_w =
                                                                ImMax(8.0f * scale, val_x + val_w - text_x);
                                                            const bool value_clicked = InvisibleButton(
                                                                "##props_value", ImVec2(text_w, row_h2 - 4.0f * scale));
                                                            sdl2->PushClipRect(ImVec2(text_x, sy),
                                                                               ImVec2(val_x + val_w, sy + row_h2),
                                                                               true);
                                                            sdl2->AddText(
                                                                ImVec2(text_x, sy + (row_h2 - GetFontSize()) * 0.5f),
                                                                (value_clicked || swatch_clicked) ? kTextPrimary
                                                                                                  : kTextSecondary,
                                                                shown.c_str());
                                                            sdl2->PopClipRect();
                                                            if (swatch_clicked && is_color)
                                                            {
                                                                props_color_request = true;
                                                                props_color_name = entry.name;
                                                                props_color_path = props_path;
                                                                props_color_gen = snapshot->generation;
                                                                props_color_node = props_node;
                                                                props_color_value[0] = rgb[0] / 255.0f;
                                                                props_color_value[1] = rgb[1] / 255.0f;
                                                                props_color_value[2] = rgb[2] / 255.0f;
                                                            }
                                                            else if (value_clicked)
                                                            {
                                                                buffer = entry.text;
                                                                props_active_key = edit_key;
                                                                props_focus_key = edit_key;
                                                            }
                                                        }
                                                        else
                                                        {
                                                            SetCursorScreenPos(ImVec2(val_x, sy + 3.0f * scale));
                                                            PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f * scale);
                                                            PushStyleVar(ImGuiStyleVar_FramePadding,
                                                                         ImVec2(7.0f * scale, 3.0f * scale));
                                                            PushStyleColor(ImGuiCol_FrameBg,
                                                                           ColorConvertU32ToFloat4(kInputBg));
                                                            PushStyleColor(ImGuiCol_Text, kTextPrimary);
                                                            SetNextItemWidth(val_w);
                                                            if (props_focus_key == edit_key)
                                                            {
                                                                SetKeyboardFocusHere();
                                                                props_focus_key.clear();
                                                            }
                                                            const bool submitted = explorer_input_text(
                                                                "##props_pane_value", &buffer,
                                                                ImGuiInputTextFlags_EnterReturnsTrue);
                                                            const bool deactivated = IsItemDeactivated();
                                                            const bool deactivated_edit = IsItemDeactivatedAfterEdit();
                                                            if (submitted || deactivated_edit)
                                                            {
                                                                props_active_key.clear();
                                                                explorer_queue_set_property(
                                                                    snapshot->generation, props_node, props_path,
                                                                    entry.name, buffer, entry.kind, false);
                                                            }
                                                            else if (deactivated && props_active_key == edit_key)
                                                            {
                                                                props_active_key.clear();
                                                            }
                                                            PopStyleColor(2);
                                                            PopStyleVar(2);
                                                        }
                                                    }
                                                    else
                                                    {
                                                        sdl2->PushClipRect(ImVec2(val_x, sy),
                                                                           ImVec2(sorg.x + ppad + spw, sy + row_h2),
                                                                           true);
                                                        sdl2->AddText(
                                                            ImVec2(val_x, sy + (row_h2 - GetFontSize()) * 0.5f),
                                                            kTextSecondary, entry.display.c_str());
                                                        sdl2->PopClipRect();
                                                    }
                                                    sdl2->AddLine(
                                                        ImVec2(sorg.x + ppad + 10.0f * scale, sy + row_h2 - 0.5f),
                                                        ImVec2(sorg.x + ppad + spw - 10.0f * scale, sy + row_h2 - 0.5f),
                                                        IM_COL32(255, 255, 255, 8), 1.0f);
                                                    PopID();
                                                    sy += row_h2;
                                                }
                                            }
                                            if (shown_total == 0)
                                            {
                                                sdl2->AddText(ImVec2(sorg.x + ppad, sy), kTextSecondary,
                                                              props->props.empty() ? "No readable properties"
                                                                                   : "No matching properties");
                                                sy += 28.0f * scale;
                                            }
                                        }
                                        // ImGui color picker for Color3 values, opened from the
                                        // swatch. Inline-styled popup; applies on Apply or picker edit.
                                        if (props_color_request)
                                        {
                                            OpenPopup("##props_color_popup");
                                            props_color_request = false;
                                        }
                                        PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * scale, 10.0f * scale));
                                        PushStyleVar(ImGuiStyleVar_PopupRounding, 10.0f * scale);
                                        PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * scale);
                                        PushStyleVar(ImGuiStyleVar_GrabRounding, 6.0f * scale);
                                        PushStyleColor(ImGuiCol_PopupBg,
                                                       ColorConvertU32ToFloat4(IM_COL32(22, 23, 27, 255)));
                                        PushStyleColor(ImGuiCol_Border, ColorConvertU32ToFloat4(kBorder));
                                        PushStyleColor(ImGuiCol_FrameBg, ColorConvertU32ToFloat4(kInputBg));
                                        PushStyleColor(ImGuiCol_FrameBgHovered, ColorConvertU32ToFloat4(kBgHover));
                                        PushStyleColor(ImGuiCol_FrameBgActive, ColorConvertU32ToFloat4(kBgActive));
                                        PushStyleColor(ImGuiCol_Button,
                                                       ColorConvertU32ToFloat4(IM_COL32(45, 47, 54, 255)));
                                        PushStyleColor(ImGuiCol_ButtonHovered,
                                                       ColorConvertU32ToFloat4(IM_COL32(60, 63, 72, 255)));
                                        PushStyleColor(ImGuiCol_ButtonActive,
                                                       ColorConvertU32ToFloat4(IM_COL32(75, 78, 88, 255)));
                                        if (BeginPopup("##props_color_popup"))
                                        {
                                            PushFont(pbold);
                                            TextUnformatted(props_color_name.c_str());
                                            PopFont();
                                            Spacing();
                                            SetNextItemWidth(220.0f * scale);
                                            ColorPicker3(
                                                "##props_color_picker", props_color_value,
                                                ImGuiColorEditFlags_NoSidePreview | ImGuiColorEditFlags_NoSmallPreview |
                                                    ImGuiColorEditFlags_PickerHueBar | ImGuiColorEditFlags_DisplayRGB |
                                                    ImGuiColorEditFlags_DisplayHex | ImGuiColorEditFlags_InputRGB);
                                            const bool committed = IsItemDeactivatedAfterEdit();
                                            Spacing();
                                            const bool apply_clicked = Button("Apply", ImVec2(80.0f * scale, 0.0f));
                                            SameLine();
                                            const bool cancel_clicked = Button("Cancel", ImVec2(80.0f * scale, 0.0f));
                                            if (cancel_clicked)
                                            {
                                                CloseCurrentPopup();
                                            }
                                            else if (apply_clicked || committed)
                                            {
                                                char expr[96];
                                                snprintf(expr, sizeof(expr), "Color3.fromRGB(%d, %d, %d)",
                                                         static_cast<int>(std::lround(props_color_value[0] * 255.0f)),
                                                         static_cast<int>(std::lround(props_color_value[1] * 255.0f)),
                                                         static_cast<int>(std::lround(props_color_value[2] * 255.0f)));
                                                explorer_queue_set_property(props_color_gen, props_color_node,
                                                                            props_color_path, props_color_name, expr, 1,
                                                                            false);
                                                if (apply_clicked)
                                                    CloseCurrentPopup();
                                            }
                                            EndPopup();
                                        }
                                        PopStyleColor(8);
                                        PopStyleVar(4);

                                        SetCursorScreenPos(ImVec2(sorg.x + ppad, sy + 8.0f * scale));
                                        Dummy(ImVec2(1.0f, 1.0f));
                                    }
                                    EndChild();
                                    PopStyleVar();
                                }
                                EndChild();
                                PopFont();
                                PopStyleVar(1);
                            }
                        }
                    }
                    else if (active_view == 4)
                    {
                        // ── Instances / Centralized Execution view ──
                        const float bar_pad = 14.0f * scale;
                        const float bar_h = 46.0f * scale;
                        const float btn_h = 26.0f * scale;
                        const float ctrl_y = m_org.y + (bar_h - btn_h) * 0.5f;
                        const auto instances = Instances::GetInstances();
                        const size_t connected_count = instances.size();
                        const size_t batch_count = Instances::BatchCount();
                        if (batch_count == 0)
                            instances_batch_offset = 0;
                        else if (instances_batch_offset >= batch_count)
                            instances_batch_offset = batch_count - 1;

                        Instances::DispatchBatch selected_batch;
                        const bool has_batch =
                            batch_count > 0 && Instances::GetBatchFromLatest(instances_batch_offset, selected_batch);

                        // Toolbar: title + connected counter on the left, batch navigation/copy on the right.
                        ImFont* ibold = GetIO().Fonts->Fonts.Size > 2 ? GetIO().Fonts->Fonts[2] : GetFont();
                        const float ititle_sz = ibold->FontSize;
                        mdl->AddText(ibold, ititle_sz, ImVec2(m_org.x + bar_pad, m_org.y + (bar_h - ititle_sz) * 0.5f),
                                     kTextPrimary, "Instances");
                        const float ititle_w = ibold->CalcTextSizeA(ititle_sz, FLT_MAX, 0.0f, "Instances").x;
                        const float idot_x = m_org.x + bar_pad + ititle_w + 14.0f * scale;
                        mdl->AddCircleFilled(ImVec2(idot_x, m_org.y + bar_h * 0.5f), 2.8f * scale,
                                             connected_count > 1 ? kGreen : kTextMuted);
                        char conn_label[64];
                        snprintf(conn_label, sizeof(conn_label), "%zu connected", connected_count);
                        mdl->AddText(ImVec2(idot_x + 8.0f * scale, m_org.y + (bar_h - GetFontSize()) * 0.5f),
                                     connected_count > 1 ? kTextPrimary : kTextSecondary, conn_label);

                        float rx = m_org.x + main_w - bar_pad;
                        const auto self_inst = Instances::GetSelf();
                        if (connected_count > 1 && self_inst.placeId != 0 && !self_inst.jobId.empty())
                        {
                            const float join_w = 114.0f * scale;
                            rx -= join_w;
                            SetCursorScreenPos(ImVec2(rx, ctrl_y));
                            if (browser_button("##inst_join_same", "Join Same Server", join_w, btn_h, true))
                            {
                                std::vector<std::string> others;
                                for (const auto& info : instances)
                                {
                                    if (!info.isSelf)
                                        others.push_back(info.id);
                                }
                                if (!others.empty())
                                {
                                    const std::string tpLua =
                                        "game:GetService('TeleportService'):TeleportToPlaceInstance(" +
                                        std::to_string(self_inst.placeId) + ", '" + self_inst.jobId + "')";
                                    Instances::DispatchScriptToTargets(tpLua, others);
                                    queue_toast("Instances", "Teleporting other instances to this server");
                                }
                            }
                            rx -= 6.0f * scale;
                        }
                        if (has_batch)
                        {
                            const float copy_w = 78.0f * scale;
                            rx -= copy_w;
                            SetCursorScreenPos(ImVec2(rx, ctrl_y));
                            if (browser_button("##inst_copy_logs", "Copy logs", copy_w, btn_h, false))
                            {
                                std::string out;
                                char line[256];
                                const char* mode_text = dispatch_mode_label(selected_batch.mode);
                                snprintf(line, sizeof(line), "Batch #%llu (%s) - %u target(s)\n",
                                         static_cast<unsigned long long>(selected_batch.batchId), mode_text,
                                         selected_batch.targetCount);
                                out += line;
                                for (const auto& run : selected_batch.instances)
                                {
                                    snprintf(line, sizeof(line), "Instance %d%s [PID %lu]: %s - %s\n",
                                             run.ordinal > 0 ? run.ordinal : 0, run.isSelf ? " (this instance)" : "",
                                             static_cast<unsigned long>(run.pid), Instances::RunStatusLabel(run.status),
                                             run.message.c_str());
                                    out += line;
                                    for (const auto& entry : run.logs)
                                    {
                                        out += "    ";
                                        if (!entry.timestamp.empty())
                                        {
                                            out += "[";
                                            out += entry.timestamp;
                                            out += "] ";
                                        }
                                        out += entry.message;
                                        out += "\n";
                                    }
                                }
                                SetClipboardText(out.c_str());
                            }
                            rx -= 4.0f * scale;

                            const float nav_w = 24.0f * scale;
                            rx -= nav_w;
                            SetCursorScreenPos(ImVec2(rx, ctrl_y));
                            if (browser_button("##inst_newer", ">", nav_w, btn_h, false, instances_batch_offset > 0))
                                --instances_batch_offset;
                            rx -= 3.0f * scale;

                            rx -= nav_w;
                            SetCursorScreenPos(ImVec2(rx, ctrl_y));
                            if (browser_button("##inst_older", "<", nav_w, btn_h, false,
                                               instances_batch_offset + 1 < batch_count))
                                ++instances_batch_offset;
                            rx -= 8.0f * scale;

                            char batch_label[64];
                            snprintf(batch_label, sizeof(batch_label), "Batch %zu/%zu",
                                     batch_count - instances_batch_offset, batch_count);
                            const float batch_label_w = CalcTextSize(batch_label).x;
                            if (rx - batch_label_w > m_org.x + bar_pad + ititle_w + 130.0f * scale)
                            {
                                mdl->AddText(ImVec2(rx - batch_label_w, m_org.y + (bar_h - GetFontSize()) * 0.5f),
                                             kTextSecondary, batch_label);
                            }
                        }

                        mdl->AddLine(ImVec2(m_org.x, m_org.y + bar_h), ImVec2(m_org.x + main_w, m_org.y + bar_h),
                                     kBorder, 1.0f);

                        SetCursorScreenPos(ImVec2(m_org.x, m_org.y + bar_h));
                        PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * scale, 10.0f * scale));
                        PushStyleVar(ImGuiStyleVar_ScrollbarSize, 10.0f * scale);
                        PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                        PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(0.24f, 0.24f, 0.24f, 1.0f));
                        PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(0.36f, 0.36f, 0.36f, 1.0f));
                        if (BeginChild("##instances_scroll", ImVec2(main_w, body_h - bar_h), false,
                                       ImGuiWindowFlags_AlwaysUseWindowPadding))
                        {
                            ImDrawList* cdl = GetWindowDrawList();
                            const float avail_w = GetContentRegionAvail().x;
                            auto run_status_color = [](Instances::RunStatus status) -> ImU32
                            {
                                switch (status)
                                {
                                case Instances::RunStatus::Success:
                                    return IM_COL32(110, 220, 145, 255);
                                case Instances::RunStatus::Failed:
                                    return IM_COL32(248, 81, 73, 255);
                                case Instances::RunStatus::Queued:
                                    return IM_COL32(240, 190, 110, 255);
                                case Instances::RunStatus::Running:
                                case Instances::RunStatus::Sending:
                                    return kTextSecondary;
                                case Instances::RunStatus::Pending:
                                default:
                                    return kTextMuted;
                                }
                            };

                            TextDisabled("CONNECTED INSTANCES (click row to toggle selection for Selected mode)");
                            Spacing();
                            if (instances.empty())
                            {
                                TextDisabled("No instances registered.");
                            }
                            else
                            {
                                for (const auto& info : instances)
                                {
                                    const ImVec2 rp = GetCursorScreenPos();
                                    const float row_h = 34.0f * scale;
                                    const ImVec2 re(rp.x + avail_w, rp.y + row_h);
                                    const bool is_selected = g_selected_instance_ids.count(info.id) > 0;

                                    char row_id[96];
                                    snprintf(row_id, sizeof(row_id), "##inst_row_%s", info.id.c_str());
                                    SetCursorScreenPos(rp);
                                    if (InvisibleButton(row_id, ImVec2(avail_w, row_h)))
                                    {
                                        if (is_selected)
                                            g_selected_instance_ids.erase(info.id);
                                        else
                                            g_selected_instance_ids.insert(info.id);
                                    }
                                    const bool row_hov = IsItemHovered();

                                    cdl->AddRectFilled(rp, re, row_hov ? kBgHover : kCardBg, 5.0f * scale);
                                    cdl->AddRect(rp, re, is_selected ? kGreen : (info.isSelf ? kBorderStrong : kBorder),
                                                 5.0f * scale);

                                    // Selection checkbox indicator
                                    const float cb_sz = 14.0f * scale;
                                    const ImVec2 cb_p(rp.x + 10.0f * scale, rp.y + (row_h - cb_sz) * 0.5f);
                                    cdl->AddRectFilled(cb_p, ImVec2(cb_p.x + cb_sz, cb_p.y + cb_sz),
                                                       is_selected ? kGreen : IM_COL32(28, 28, 34, 255), 3.0f * scale);
                                    cdl->AddRect(cb_p, ImVec2(cb_p.x + cb_sz, cb_p.y + cb_sz),
                                                 is_selected ? kGreen : kBorderStrong, 3.0f * scale);
                                    if (is_selected)
                                    {
                                        cdl->AddLine(ImVec2(cb_p.x + 3.0f * scale, cb_p.y + cb_sz * 0.52f),
                                                     ImVec2(cb_p.x + cb_sz * 0.44f, cb_p.y + cb_sz - 3.0f * scale),
                                                     IM_COL32(255, 255, 255, 255), 1.6f * scale);
                                        cdl->AddLine(ImVec2(cb_p.x + cb_sz * 0.44f, cb_p.y + cb_sz - 3.0f * scale),
                                                     ImVec2(cb_p.x + cb_sz - 2.5f * scale, cb_p.y + 3.0f * scale),
                                                     IM_COL32(255, 255, 255, 255), 1.6f * scale);
                                    }

                                    cdl->AddCircleFilled(ImVec2(cb_p.x + cb_sz + 10.0f * scale, rp.y + row_h * 0.5f),
                                                         3.0f * scale, kGreen);

                                    char title[128];
                                    if (!info.username.empty())
                                        snprintf(title, sizeof(title), "Instance %d  \xC2\xB7  %s", info.ordinal,
                                                 info.username.c_str());
                                    else
                                        snprintf(title, sizeof(title), "Instance %d", info.ordinal);

                                    const float title_x = cb_p.x + cb_sz + 19.0f * scale;
                                    cdl->AddText(ImVec2(title_x, rp.y + (row_h - GetFontSize()) * 0.5f), kTextPrimary,
                                                 title);
                                    float meta_x = title_x + CalcTextSize(title).x + 8.0f * scale;
                                    if (info.isSelf)
                                    {
                                        const char* self_tag = "THIS";
                                        const ImVec2 tag_sz = CalcTextSize(self_tag);
                                        const float tag_w = tag_sz.x + 10.0f * scale;
                                        const float tag_h = 16.0f * scale;
                                        const ImVec2 tp(meta_x, rp.y + (row_h - tag_h) * 0.5f);
                                        cdl->AddRectFilled(tp, ImVec2(tp.x + tag_w, tp.y + tag_h),
                                                           IM_COL32(34, 34, 38, 255), 3.0f * scale);
                                        cdl->AddText(ImVec2(tp.x + 5.0f * scale, tp.y + (tag_h - tag_sz.y) * 0.5f),
                                                     kTextSecondary, self_tag);
                                        meta_x += tag_w + 6.0f * scale;
                                    }
                                    char meta_right[160];
                                    if (info.placeId != 0)
                                    {
                                        snprintf(meta_right, sizeof(meta_right),
                                                 "Place %llu  \xC2\xB7  PID %lu  \xC2\xB7  :%u",
                                                 static_cast<unsigned long long>(info.placeId),
                                                 static_cast<unsigned long>(info.pid),
                                                 static_cast<unsigned>(info.port));
                                    }
                                    else
                                    {
                                        snprintf(meta_right, sizeof(meta_right), "PID %lu  \xC2\xB7  %s:%u",
                                                 static_cast<unsigned long>(info.pid), ModuleInfo::CommHost,
                                                 static_cast<unsigned>(info.port));
                                    }
                                    const float right_w = CalcTextSize(meta_right).x;
                                    if (meta_x + right_w + 12.0f * scale < re.x)
                                    {
                                        cdl->AddText(ImVec2(re.x - 10.0f * scale - right_w,
                                                            rp.y + (row_h - GetFontSize()) * 0.5f),
                                                     kTextSecondary, meta_right);
                                    }
                                    SetCursorScreenPos(ImVec2(rp.x, rp.y + row_h + 5.0f * scale));
                                }
                            }

                            Spacing();
                            TextDisabled("EXECUTION RESULTS");
                            Spacing();
                            if (!has_batch)
                            {
                                TextDisabled("No execution requests yet. Use Execute or Execute All in the editor.");
                            }
                            else
                            {
                                const char* mode_text = dispatch_mode_label(selected_batch.mode);
                                char summary[192];
                                if (selected_batch.finished())
                                {
                                    snprintf(summary, sizeof(summary),
                                             "Batch #%llu  \xC2\xB7  %s  \xC2\xB7  %u target(s)  "
                                             "\xC2\xB7  %zu bytes  \xC2\xB7  finished in %llu ms",
                                             static_cast<unsigned long long>(selected_batch.batchId), mode_text,
                                             selected_batch.targetCount, selected_batch.payloadBytes,
                                             static_cast<unsigned long long>(
                                                 selected_batch.finishedMs >= selected_batch.startedMs
                                                     ? selected_batch.finishedMs - selected_batch.startedMs
                                                     : 0));
                                }
                                else
                                {
                                    snprintf(summary, sizeof(summary),
                                             "Batch #%llu  \xC2\xB7  %s  \xC2\xB7  %u target(s)  \xC2\xB7  %zu bytes  "
                                             "\xC2\xB7  in progress",
                                             static_cast<unsigned long long>(selected_batch.batchId), mode_text,
                                             selected_batch.targetCount, selected_batch.payloadBytes);
                                }
                                PushStyleColor(ImGuiCol_Text, ImVec4(0.63f, 0.65f, 0.69f, 1.0f));
                                TextWrapped("%s", summary);
                                PopStyleColor();
                                Spacing();

                                if (!selected_batch.instances.empty())
                                {
                                    std::string result_line;
                                    for (const auto& run : selected_batch.instances)
                                    {
                                        if (!result_line.empty())
                                            result_line += "   ";
                                        char part[96];
                                        snprintf(part, sizeof(part), "Instance %d: %s",
                                                 run.ordinal > 0 ? run.ordinal : 0,
                                                 Instances::RunStatusLabel(run.status));
                                        result_line += part;
                                    }
                                    TextWrapped("%s", result_line.c_str());
                                    Spacing();
                                }

                                for (size_t idx = 0; idx < selected_batch.instances.size(); ++idx)
                                {
                                    const Instances::InstanceRunState& run = selected_batch.instances[idx];
                                    const ImU32 status_col = run_status_color(run.status);
                                    const ImVec2 hp = GetCursorScreenPos();
                                    const float head_h = ImMax(GetFontSize(), ibold->FontSize) + 6.0f * scale;
                                    cdl->AddCircleFilled(ImVec2(hp.x + 4.5f * scale, hp.y + head_h * 0.5f),
                                                         3.5f * scale, status_col);
                                    char header[128];
                                    snprintf(header, sizeof(header), "Instance %d: %s",
                                             run.ordinal > 0 ? run.ordinal : 0, Instances::RunStatusLabel(run.status));
                                    const float head_sz = ibold->FontSize;
                                    cdl->AddText(ibold, head_sz,
                                                 ImVec2(hp.x + 14.0f * scale, hp.y + (head_h - head_sz) * 0.5f),
                                                 status_col, header);
                                    char run_meta[96];
                                    snprintf(run_meta, sizeof(run_meta), "PID %lu%s",
                                             static_cast<unsigned long>(run.pid),
                                             run.isSelf ? "  \xC2\xB7  this instance" : "");
                                    const float run_meta_w = CalcTextSize(run_meta).x;
                                    const float header_w = ibold->CalcTextSizeA(head_sz, FLT_MAX, 0.0f, header).x;
                                    if (hp.x + 14.0f * scale + header_w + 12.0f * scale + run_meta_w < hp.x + avail_w)
                                    {
                                        cdl->AddText(
                                            ImVec2(hp.x + avail_w - run_meta_w, hp.y + (head_h - GetFontSize()) * 0.5f),
                                            kTextSecondary, run_meta);
                                    }
                                    SetCursorScreenPos(hp);
                                    Dummy(ImVec2(avail_w, head_h));

                                    Indent(14.0f * scale);
                                    const float inner_w = GetContentRegionAvail().x;
                                    if (!run.message.empty())
                                    {
                                        PushStyleColor(ImGuiCol_Text, run.status == Instances::RunStatus::Failed
                                                                          ? ImVec4(0.973f, 0.318f, 0.286f, 1.0f)
                                                                          : ImVec4(0.63f, 0.65f, 0.69f, 1.0f));
                                        PushTextWrapPos(GetCursorPosX() + ImMax(120.0f * scale, inner_w));
                                        TextWrapped("%s", run.message.c_str());
                                        PopTextWrapPos();
                                        PopStyleColor();
                                    }
                                    if (!run.logs.empty())
                                    {
                                        const float line_h = GetTextLineHeight() + 3.0f * scale;
                                        const float log_h =
                                            ImClamp(static_cast<float>(run.logs.size()) * line_h + 12.0f * scale,
                                                    30.0f * scale, 112.0f * scale);
                                        char log_id[64];
                                        snprintf(log_id, sizeof(log_id), "##inst_log_%llu_%zu",
                                                 static_cast<unsigned long long>(selected_batch.batchId), idx);
                                        PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.063f, 0.067f, 0.082f, 1.0f));
                                        PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f * scale, 6.0f * scale));
                                        if (BeginChild(log_id, ImVec2(ImMax(120.0f * scale, inner_w), log_h), true))
                                        {
                                            ImFont* mono =
                                                GetIO().Fonts->Fonts.Size > 1 ? GetIO().Fonts->Fonts[1] : nullptr;
                                            if (mono)
                                                PushFont(mono);
                                            for (const auto& entry : run.logs)
                                            {
                                                std::string line = entry.timestamp.empty()
                                                                       ? entry.message
                                                                       : "[" + entry.timestamp + "] " + entry.message;
                                                PushStyleColor(ImGuiCol_Text, entry.error
                                                                                  ? ImVec4(0.973f, 0.318f, 0.286f, 1.0f)
                                                                                  : ImVec4(0.72f, 0.75f, 0.80f, 1.0f));
                                                TextUnformatted(line.c_str());
                                                PopStyleColor();
                                            }
                                            if (mono)
                                                PopFont();
                                        }
                                        EndChild();
                                        PopStyleVar();
                                        PopStyleColor();
                                    }
                                    Unindent(14.0f * scale);
                                    Spacing();
                                }
                            }
                        }
                        EndChild();
                        PopStyleColor(3);
                        PopStyleVar(2);
                    }
                    else
                    {
                        // ── Script Browser (ScriptBlox) ──
                        const float bpad = 20.0f * scale;
                        ImDrawList* bdl = mdl;
                        const ImVec2 b_org = m_org;
                        browser_state_t& bstate = browser_state();
                        std::vector<browser_script_t> items;
                        bool loading = false;
                        std::string error;
                        int next_page = 1;
                        int total_pages = 1;
                        {
                            std::lock_guard<std::mutex> lock(bstate.mutex);
                            items = bstate.items;
                            loading = bstate.loading;
                            error = bstate.error;
                            next_page = bstate.next_page;
                            total_pages = bstate.total_pages;
                        }
                        static int script_modal_idx = -1;
                        static bool script_modal_request = false;

                        SetCursorScreenPos(ImVec2(b_org.x, b_org.y + 8.0f * scale));
                        PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(bpad, 2.0f * scale));
                        PushStyleVar(ImGuiStyleVar_ScrollbarSize, 6.0f * scale);
                        PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                        BeginChild("##browser_scroll", ImVec2(main_w, body_h - 10.0f * scale), false,
                                   ImGuiWindowFlags_AlwaysUseWindowPadding);
                        {
                            ImDrawList* ldl = GetWindowDrawList();
                            if (browser_scroll_reset)
                            {
                                SetScrollY(0.0f);
                                browser_scroll_reset = false;
                            }
                            const float avail_w = GetContentRegionAvail().x;
                            auto passes_filter = [&](const browser_script_t& item)
                            {
                                switch (browser_filter)
                                {
                                case 1:
                                    return item.keyless;
                                case 2:
                                    return item.verified;
                                case 3:
                                    return item.key;
                                default:
                                    return true;
                                }
                            };
                            std::vector<size_t> visible;
                            visible.reserve(items.size());
                            for (size_t i = 0; i < items.size(); ++i)
                                if (passes_filter(items[i]))
                                    visible.push_back(i);
                            if (browser_sort_desc)
                                std::reverse(visible.begin(), visible.end());

                            if (loading && items.empty())
                            {
                                const int dots = static_cast<int>(GetTime() * 2.0) % 4;
                                std::string text = "Searching ScriptBlox";
                                text.append(static_cast<size_t>(dots), '.');
                                ldl->AddText(blaze_reg_font(), 13.5f * scale, GetCursorScreenPos(), kTextMuted,
                                             text.c_str());
                                Dummy(ImVec2(1.0f, 20.0f * scale));
                            }
                            else if (!error.empty() && items.empty())
                            {
                                ldl->AddText(blaze_reg_font(), 13.5f * scale, GetCursorScreenPos(), kBlazeDanger,
                                             error.c_str());
                                Dummy(ImVec2(1.0f, 22.0f * scale));
                                if (blaze_btn("##browser_retry", "Retry", 30.0f * scale, scale, blaze_btn_kind::normal,
                                              ICON_REFRESH))
                                {
                                    browser_scroll_reset = true;
                                    browser_start_search(browser_query);
                                }
                            }
                            else if (items.empty())
                            {
                                ldl->AddText(blaze_reg_font(), 13.5f * scale, GetCursorScreenPos(), kTextMuted,
                                             "No scripts found. Type a query and press Enter.");
                                Dummy(ImVec2(1.0f, 20.0f * scale));
                            }
                            else if (visible.empty())
                            {
                                ldl->AddText(blaze_reg_font(), 13.5f * scale, GetCursorScreenPos(), kTextMuted,
                                             "No scripts match this filter.");
                                Dummy(ImVec2(1.0f, 22.0f * scale));
                                if (blaze_btn("##browser_clear_filter", "Clear filter", 30.0f * scale, scale))
                                {
                                    browser_filter = 0;
                                    browser_scroll_reset = true;
                                    browser_start_search(browser_query);
                                }
                            }
                            else
                            {
                                const float gap = 12.0f * scale;
                                const float card_w = ImFloor((avail_w - gap) * 0.5f);
                                const float card_pad = 8.0f * scale;
                                const float thumb_h = ImFloor((card_w - card_pad * 2.0f) * 9.0f / 16.0f);
                                const float card_h = thumb_h + 124.0f * scale;
                                const ImVec2 grid_origin = GetCursorScreenPos();
                                float row_y = grid_origin.y;
                                const float scale_f = scale;
                                for (size_t v = 0; v < visible.size(); v += 2)
                                {
                                    for (int c = 0; c < 2 && v + static_cast<size_t>(c) < visible.size(); ++c)
                                    {
                                        const size_t i = visible[v + static_cast<size_t>(c)];
                                        const browser_script_t& item = items[i];
                                        const ImVec2 p(grid_origin.x + c * (card_w + gap), row_y);
                                        const ImVec2 e(p.x + card_w, p.y + card_h);
                                        char cid[32];
                                        snprintf(cid, sizeof(cid), "##script_card_%zu", i);
                                        SetCursorScreenPos(p);
                                        const bool clicked = InvisibleButton(cid, ImVec2(card_w, card_h));
                                        const bool hovered = IsItemHovered();
                                        const float ht = smooth_value(cid, hovered ? 1.0f : 0.0f, 20.0f);
                                        ldl->AddRectFilled(
                                            p, e, mix_color(IM_COL32(24, 26, 36, 235), IM_COL32(34, 38, 52, 245), ht),
                                            12.0f * scale);
                                        ldl->AddRect(
                                            p, e,
                                            mix_color(IM_COL32(255, 255, 255, 16), IM_COL32(255, 255, 255, 30), ht),
                                            12.0f * scale, 0, 1.0f);
                                        const float pad = card_pad;
                                        const ImVec2 tmin(p.x + pad, p.y + pad);
                                        const ImVec2 tmax(e.x - pad, p.y + pad + thumb_h);
                                        void* thumb_srv = nullptr;
                                        int thumb_w = 0, thumb_h_px = 0;
                                        const bool has_thumb =
                                            browser_thumb_ready(item.image_url, thumb_srv, thumb_w, thumb_h_px) &&
                                            thumb_w > 0 && thumb_h_px > 0;
                                        if (has_thumb)
                                        {
                                            const float img_ar =
                                                static_cast<float>(thumb_w) / static_cast<float>(thumb_h_px);
                                            const float box_ar = (tmax.x - tmin.x) / ImMax(1.0f, tmax.y - tmin.y);
                                            ImVec2 uv0(0.0f, 0.0f), uv1(1.0f, 1.0f);
                                            if (img_ar > box_ar)
                                            {
                                                const float u = (1.0f - box_ar / img_ar) * 0.5f;
                                                uv0.x = u;
                                                uv1.x = 1.0f - u;
                                            }
                                            else
                                            {
                                                const float vv = (1.0f - img_ar / box_ar) * 0.5f;
                                                uv0.y = vv;
                                                uv1.y = 1.0f - vv;
                                            }
                                            ldl->AddImageRounded(reinterpret_cast<ImTextureID>(thumb_srv), tmin, tmax,
                                                                 uv0, uv1, IM_COL32_WHITE, 8.0f * scale);
                                        }
                                        else
                                        {
                                            ldl->AddRectFilled(tmin, tmax, IM_COL32(0x2B, 0x2D, 0x40, 255),
                                                               8.0f * scale);
                                            draw_solar_icon(ldl, ICON_SCRIPT,
                                                            ImVec2((tmin.x + tmax.x) * 0.5f, (tmin.y + tmax.y) * 0.5f),
                                                            26.0f * scale, kAccentLight);
                                        }
                                        ldl->AddRect(tmin, tmax, IM_COL32(255, 255, 255, 24), 8.0f * scale, 0, 1.0f);
                                        {
                                            const char* badge = item.keyless ? "Keyless" : "Key System";
                                            const float bsz = 14.0f * scale;
                                            ImFont* bf = blaze_bold_font();
                                            const ImVec2 bts = bf->CalcTextSizeA(bsz, FLT_MAX, 0.0f, badge);
                                            const float bw = bts.x + 14.0f * scale;
                                            const float bh = 20.0f * scale;
                                            const ImVec2 bmin(tmin.x + 8.0f * scale, tmax.y - bh - 8.0f * scale);
                                            ldl->AddRectFilled(bmin, ImVec2(bmin.x + bw, bmin.y + bh),
                                                               item.keyless ? kAccentSoft : kBlazeKeyBg, 6.0f * scale);
                                            ldl->AddText(bf, bsz, ImVec2(bmin.x + 7.0f * scale, bmin.y + 3.0f * scale),
                                                         item.keyless ? kAccentLight : kBlazeWarn, badge);
                                        }
                                        const float tx = p.x + pad + 2.0f * scale;
                                        float ty = tmax.y + 8.0f * scale;
                                        const float tsz = 14.0f * scale;
                                        ldl->PushClipRect(ImVec2(tx, ty), ImVec2(e.x - pad, ty + 18.0f * scale), true);
                                        ldl->AddText(GetFont(), tsz, ImVec2(tx, ty), kAccentLight, item.title.c_str());
                                        ldl->PopClipRect();
                                        ty += 20.0f * scale;
                                        const std::string game_line = item.game.empty() ? item.author : item.game;
                                        if (!game_line.empty())
                                        {
                                            float gx = tx;
                                            if (item.verified)
                                            {
                                                draw_solar_icon(ldl, ICON_CHECK,
                                                                ImVec2(gx + 7.0f * scale, ty + 8.0f * scale),
                                                                14.0f * scale, kAccentLight);
                                                gx += 18.0f * scale;
                                            }
                                            ImFont* rf2 = blaze_reg_font();
                                            const float ssz = 13.0f * scale;
                                            ldl->PushClipRect(ImVec2(gx, ty), ImVec2(e.x - pad, ty + 16.0f * scale),
                                                              true);
                                            ldl->AddText(rf2, ssz, ImVec2(gx, ty), kTextSecondary, game_line.c_str());
                                            ldl->PopClipRect();
                                        }
                                        ty += 18.0f * scale;
                                        {
                                            std::string desc = item.description;
                                            if (desc.empty())
                                                desc = item.author.empty() ? std::string() : ("by " + item.author);
                                            ImFont* rf2 = blaze_reg_font();
                                            const float dsz = 13.0f * scale;
                                            const float maxw = e.x - p.x - pad * 2.0f;
                                            if (!desc.empty())
                                            {
                                                ldl->PushClipRect(ImVec2(tx, ty), ImVec2(e.x - pad, ty + 34.0f * scale),
                                                                  true);
                                                ldl->AddText(rf2, dsz, ImVec2(tx, ty), kTextMuted, desc.c_str(),
                                                             nullptr, maxw);
                                                ldl->PopClipRect();
                                            }
                                        }
                                        ty += 38.0f * scale;
                                        {
                                            ImFont* rf2 = blaze_reg_font();
                                            const float msz = 12.5f * scale;
                                            float fx = tx;
                                            draw_solar_icon(ldl, ICON_EYE, ImVec2(fx + 6.0f * scale, ty + 7.0f * scale),
                                                            13.0f * scale, kTextMuted);
                                            fx += 16.0f * scale;
                                            char vbuf[32];
                                            snprintf(vbuf, sizeof(vbuf), "%d", item.views);
                                            ldl->AddText(rf2, msz, ImVec2(fx, ty), kTextMuted, vbuf);
                                            fx += rf2->CalcTextSizeA(msz, FLT_MAX, 0.0f, vbuf).x + 10.0f * scale;
                                            draw_solar_icon(ldl, ICON_PLAY,
                                                            ImVec2(fx + 6.0f * scale, ty + 7.0f * scale), 13.0f * scale,
                                                            kTextMuted);
                                            fx += 16.0f * scale;
                                            snprintf(vbuf, sizeof(vbuf), "%d", item.executes);
                                            ldl->AddText(rf2, msz, ImVec2(fx, ty), kTextMuted, vbuf);
                                            fx += rf2->CalcTextSizeA(msz, FLT_MAX, 0.0f, vbuf).x + 10.0f * scale;
                                            const std::string ago = browser_time_ago(item.created_at);
                                            if (!ago.empty())
                                            {
                                                ldl->PushClipRect(ImVec2(fx, ty), ImVec2(e.x - pad, ty + 16.0f * scale),
                                                                  true);
                                                ldl->AddText(rf2, msz, ImVec2(fx, ty), kTextMuted, ago.c_str());
                                                ldl->PopClipRect();
                                            }
                                        }
                                        if (clicked)
                                        {
                                            script_modal_idx = static_cast<int>(i);
                                            script_modal_request = true;
                                        }
                                        if (hovered)
                                            SetTooltip("%s\n%s \u00b7 %s views", item.title.c_str(),
                                                       item.game.empty() ? item.author.c_str() : item.game.c_str(),
                                                       browser_count_label(item.views).c_str());
                                    }
                                    row_y += card_h + gap;
                                }
                                const bool can_load_more = next_page <= total_pages;
                                SetCursorScreenPos(ImVec2(grid_origin.x, row_y));
                                if (can_load_more)
                                {
                                    const float lm_w = 120.0f * scale;
                                    const float lm_h = 30.0f * scale;
                                    const ImVec2 lm_p(grid_origin.x + (avail_w - lm_w) * 0.5f, row_y + 2.0f * scale);
                                    if (loading)
                                    {
                                        const char* text = "Loading more...";
                                        const ImVec2 ts = CalcTextSize(text);
                                        ldl->AddText(
                                            ImVec2(lm_p.x + (lm_w - ts.x) * 0.5f, lm_p.y + (lm_h - ts.y) * 0.5f),
                                            kTextMuted, text);
                                    }
                                    else
                                    {
                                        SetCursorScreenPos(lm_p);
                                        if (blaze_btn("##load_more", "Load more", lm_h, scale))
                                            browser_start_load_more();
                                    }
                                    row_y += lm_h + 12.0f * scale;
                                }
                                else
                                {
                                    const char* end_text = "You've reached the end";
                                    const ImVec2 ts = CalcTextSize(end_text);
                                    ldl->AddText(ImVec2(grid_origin.x + (avail_w - ts.x) * 0.5f, row_y + 8.0f * scale),
                                                 kTextMuted, end_text);
                                    row_y += ts.y + 22.0f * scale;
                                }
                                SetCursorScreenPos(ImVec2(grid_origin.x, row_y));
                                Dummy(ImVec2(1.0f, 1.0f));
                                const float scroll_max = GetScrollMaxY();
                                if (!loading && can_load_more && scroll_max > 0.0f &&
                                    GetScrollY() >= scroll_max - 80.0f * scale)
                                    browser_start_load_more();
                            }
                        }
                        EndChild();
                        PopStyleColor();
                        PopStyleVar(2);

                        // ── Script detail modal (BlazeUI modal card) ──
                        if (script_modal_request)
                        {
                            script_modal_request = false;
                            OpenPopup("##script_modal");
                        }
                        // Full-viewport popup so manual SetCursorScreenPos buttons stay inside the clip rect.
                        const ImVec2 modal_vp = GetMainViewport()->Size;
                        SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
                        SetNextWindowSize(modal_vp, ImGuiCond_Always);
                        if (BeginPopupModal("##script_modal", nullptr,
                                            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                                ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                                                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground))
                        {
                            g_blaze_popup_frame = GetFrameCount();
                            ImDrawList* m = GetWindowDrawList();
                            const ImVec2 disp = GetIO().DisplaySize;
                            const ImVec2 wpos = GetWindowPos();
                            // Frosted blurred game/UI backdrop behind the modal, then a light dim.
                            if (c_ui::backdrop_blur_texture)
                            {
                                const ImVec2 uv0(wpos.x / ImMax(1.0f, disp.x), wpos.y / ImMax(1.0f, disp.y));
                                const ImVec2 uv1((wpos.x + disp.x) / ImMax(1.0f, disp.x),
                                                 (wpos.y + disp.y) / ImMax(1.0f, disp.y));
                                m->AddImage(reinterpret_cast<ImTextureID>(c_ui::backdrop_blur_texture), wpos,
                                            ImVec2(wpos.x + disp.x, wpos.y + disp.y), uv0, uv1, IM_COL32_WHITE);
                                m->AddRectFilled(wpos, ImVec2(wpos.x + disp.x, wpos.y + disp.y),
                                                 IM_COL32(4, 5, 8, 130));
                            }
                            else
                            {
                                m->AddRectFilled(wpos, ImVec2(wpos.x + disp.x, wpos.y + disp.y),
                                                 IM_COL32(4, 5, 8, 205));
                            }
                            m->AddRectFilledMultiColor(wpos, ImVec2(wpos.x + disp.x, wpos.y + disp.y * 0.55f),
                                                       IM_COL32(0, 0, 0, 40), IM_COL32(0, 0, 0, 40),
                                                       IM_COL32(0, 0, 0, 0), IM_COL32(0, 0, 0, 0));
                            const bool valid_item =
                                script_modal_idx >= 0 && script_modal_idx < static_cast<int>(items.size());
                            if (!valid_item)
                            {
                                CloseCurrentPopup();
                            }
                            else
                            {
                                const browser_script_t& item = items[script_modal_idx];
                                static int modal_src_idx = -1;
                                static std::string modal_src_text;
                                static std::atomic_bool modal_src_loading{false};
                                static std::mutex modal_src_mtx;
                                struct ModalMeta
                                {
                                    std::string description;
                                    int likes = 0;
                                    int views = 0;
                                    int executes = 0;
                                };
                                static ModalMeta modal_meta;
                                static std::mutex modal_meta_mtx;
                                if (modal_src_idx != script_modal_idx)
                                {
                                    modal_src_idx = script_modal_idx;
                                    {
                                        std::lock_guard<std::mutex> lk(modal_src_mtx);
                                        modal_src_text = item.source;
                                    }
                                    {
                                        std::lock_guard<std::mutex> lk(modal_meta_mtx);
                                        modal_meta.description = item.description;
                                        modal_meta.likes = item.likes;
                                        modal_meta.views = item.views;
                                        modal_meta.executes = item.executes;
                                    }
                                    if (!item.source_url.empty() && !modal_src_loading.load())
                                    {
                                        modal_src_loading.store(true);
                                        const std::string url = item.source_url;
                                        std::thread(
                                            [url]()
                                            {
                                                std::string body;
                                                std::string err;
                                                if (browser_http_get(url, body, err))
                                                {
                                                    std::lock_guard<std::mutex> lk(modal_src_mtx);
                                                    modal_src_text = std::move(body);
                                                }
                                                modal_src_loading.store(false);
                                            })
                                            .detach();
                                    }
                                    // ScriptBlox list rows omit description/likes; pull the detail endpoint.
                                    if (item.provider == "ScriptBlox" && !item.slug.empty())
                                    {
                                        const std::string slug = item.slug;
                                        std::thread(
                                            [slug]()
                                            {
                                                std::string body;
                                                std::string err;
                                                if (!browser_http_get("https://scriptblox.com/api/script/" + slug, body,
                                                                      err))
                                                    return;
                                                const auto root = nlohmann::json::parse(body, nullptr, false);
                                                if (root.is_discarded() || !root.is_object())
                                                    return;
                                                const auto it = root.find("script");
                                                if (it == root.end() || !it->is_object())
                                                    return;
                                                std::lock_guard<std::mutex> lk(modal_meta_mtx);
                                                modal_meta.description = browser_json_string(*it, "features");
                                                if (modal_meta.description.empty())
                                                    modal_meta.description = browser_json_string(*it, "description");
                                                modal_meta.likes = browser_json_int(*it, "likeCount");
                                                modal_meta.views = browser_json_int(*it, "views");
                                                modal_meta.executes = browser_json_int(*it, "executes");
                                            })
                                            .detach();
                                    }
                                }
                                std::string modal_source;
                                {
                                    std::lock_guard<std::mutex> lk(modal_src_mtx);
                                    modal_source = modal_src_text;
                                }
                                ModalMeta meta_now;
                                {
                                    std::lock_guard<std::mutex> lk(modal_meta_mtx);
                                    meta_now = modal_meta;
                                }
                                const bool modal_loading = modal_src_loading.load();
                                const float cw = 520.0f * scale;
                                const float ch = ImMin(disp.y - 40.0f * scale, 680.0f * scale);
                                const ImVec2 cmin((disp.x - cw) * 0.5f + wpos.x, (disp.y - ch) * 0.5f + wpos.y);
                                const ImVec2 cmax(cmin.x + cw, cmin.y + ch);
                                const float round = 16.0f * scale;
                                m->AddRectFilled(cmin, cmax, IM_COL32(18, 19, 25, 255), round);
                                m->AddRect(cmin, cmax, IM_COL32(255, 255, 255, 20), round, 0, 1.0f);
                                // Push clip for rounded card content.
                                m->PushClipRect(cmin, cmax, true);
                                const float pad = 18.0f * scale;
                                const float banner_h = 190.0f * scale;
                                const ImVec2 bmin(cmin.x, cmin.y);
                                const ImVec2 bmax(cmax.x, cmin.y + banner_h);
                                void* banner_srv = nullptr;
                                int bw = 0, bh = 0;
                                const bool has_banner =
                                    browser_thumb_ready(item.image_url, banner_srv, bw, bh) && bw > 0 && bh > 0;
                                if (has_banner)
                                {
                                    const float img_ar = static_cast<float>(bw) / static_cast<float>(bh);
                                    const float box_ar = (bmax.x - bmin.x) / ImMax(1.0f, bmax.y - bmin.y);
                                    ImVec2 uv0(0.0f, 0.0f), uv1(1.0f, 1.0f);
                                    if (img_ar > box_ar)
                                    {
                                        const float u = (1.0f - box_ar / img_ar) * 0.5f;
                                        uv0.x = u;
                                        uv1.x = 1.0f - u;
                                    }
                                    else
                                    {
                                        const float vv = (1.0f - img_ar / box_ar) * 0.5f;
                                        uv0.y = vv;
                                        uv1.y = 1.0f - vv;
                                    }
                                    m->AddImageRounded(reinterpret_cast<ImTextureID>(banner_srv), bmin, bmax, uv0, uv1,
                                                       IM_COL32_WHITE, round);
                                }
                                else
                                {
                                    m->AddRectFilledMultiColor(bmin, bmax, IM_COL32(58, 34, 120, 255),
                                                               IM_COL32(96, 48, 156, 255), IM_COL32(42, 24, 80, 255),
                                                               IM_COL32(30, 18, 54, 255));
                                }
                                // Fade banner into card bottom.
                                m->AddRectFilledMultiColor(ImVec2(bmin.x, bmax.y - 70.0f * scale), bmax,
                                                           IM_COL32(18, 19, 25, 0), IM_COL32(18, 19, 25, 0),
                                                           IM_COL32(18, 19, 25, 255), IM_COL32(18, 19, 25, 255));
                                // Views pill top-left
                                {
                                    char vbuf[48];
                                    snprintf(vbuf, sizeof(vbuf), " %s ", browser_count_label(meta_now.views).c_str());
                                    const ImVec2 vs =
                                        blaze_reg_font()->CalcTextSizeA(13.0f * scale, FLT_MAX, 0.0f, vbuf);
                                    const ImVec2 vmin(cmin.x + 14.0f * scale, cmin.y + 14.0f * scale);
                                    m->AddRectFilled(vmin,
                                                     ImVec2(vmin.x + vs.x + 34.0f * scale, vmin.y + 24.0f * scale),
                                                     IM_COL32(0, 0, 0, 170), 8.0f * scale);
                                    draw_solar_icon(m, ICON_EYE, ImVec2(vmin.x + 13.0f * scale, vmin.y + 12.0f * scale),
                                                    14.0f * scale, IM_COL32(235, 235, 245, 255));
                                    m->AddText(blaze_reg_font(), 13.0f * scale,
                                               ImVec2(vmin.x + 24.0f * scale, vmin.y + 4.0f * scale),
                                               IM_COL32(235, 235, 245, 255),
                                               browser_count_label(meta_now.views).c_str());
                                }
                                // Close button top-right
                                {
                                    const float xb = 28.0f * scale;
                                    const ImVec2 xp(cmax.x - 14.0f * scale - xb, cmin.y + 14.0f * scale);
                                    SetCursorScreenPos(xp);
                                    if (InvisibleButton("##modal_close", ImVec2(xb, xb)))
                                        CloseCurrentPopup();
                                    const bool xh = IsItemHovered();
                                    m->AddRectFilled(xp, ImVec2(xp.x + xb, xp.y + xb),
                                                     xh ? IM_COL32(70, 72, 88, 230) : IM_COL32(20, 20, 28, 180),
                                                     8.0f * scale);
                                    draw_solar_icon(m, ICON_X, ImVec2(xp.x + xb * 0.5f, xp.y + xb * 0.5f),
                                                    14.0f * scale, IM_COL32(235, 235, 245, 255));
                                }
                                // Icon tile + title + subtitle
                                const float icon_sz = 56.0f * scale;
                                const ImVec2 ibox(cmin.x + pad, bmax.y - icon_sz * 0.55f);
                                m->AddRectFilled(
                                    ImVec2(ibox.x - 2.0f * scale, ibox.y - 2.0f * scale),
                                    ImVec2(ibox.x + icon_sz + 2.0f * scale, ibox.y + icon_sz + 2.0f * scale),
                                    IM_COL32(18, 19, 25, 255), 12.0f * scale);
                                if (has_banner)
                                {
                                    const float img_ar = static_cast<float>(bw) / static_cast<float>(bh);
                                    ImVec2 uv0(0.0f, 0.0f), uv1(1.0f, 1.0f);
                                    if (img_ar > 1.0f)
                                    {
                                        const float u = (1.0f - 1.0f / img_ar) * 0.5f;
                                        uv0.x = u;
                                        uv1.x = 1.0f - u;
                                    }
                                    else if (img_ar < 1.0f)
                                    {
                                        const float vv = (1.0f - img_ar) * 0.5f;
                                        uv0.y = vv;
                                        uv1.y = 1.0f - vv;
                                    }
                                    m->AddImageRounded(reinterpret_cast<ImTextureID>(banner_srv), ibox,
                                                       ImVec2(ibox.x + icon_sz, ibox.y + icon_sz), uv0, uv1,
                                                       IM_COL32_WHITE, 10.0f * scale);
                                }
                                else
                                {
                                    m->AddRectFilled(ibox, ImVec2(ibox.x + icon_sz, ibox.y + icon_sz),
                                                     IM_COL32(56, 42, 110, 255), 10.0f * scale);
                                    draw_solar_icon(m, ICON_SCRIPT,
                                                    ImVec2(ibox.x + icon_sz * 0.5f, ibox.y + icon_sz * 0.5f),
                                                    24.0f * scale, IM_COL32(235, 235, 245, 255));
                                }
                                float ty = ibox.y + 2.0f * scale;
                                const float tx = ibox.x + icon_sz + 12.0f * scale;
                                ImFont* bold = blaze_bold_font();
                                m->PushClipRect(ImVec2(tx, ty), ImVec2(cmax.x - pad, ty + 22.0f * scale), true);
                                m->AddText(bold, 16.0f * scale, ImVec2(tx, ty), IM_COL32(240, 241, 248, 255),
                                           item.title.c_str());
                                m->PopClipRect();
                                ty += 22.0f * scale;
                                const std::string sub = (item.game.empty() ? "" : item.game) +
                                                        (item.author.empty() ? "" : (" \u00b7 " + item.author));
                                m->PushClipRect(ImVec2(tx, ty), ImVec2(cmax.x - pad, ty + 18.0f * scale), true);
                                m->AddText(blaze_reg_font(), 13.0f * scale, ImVec2(tx, ty),
                                           IM_COL32(150, 154, 170, 255), sub.c_str());
                                m->PopClipRect();
                                ty = ibox.y + icon_sz + 14.0f * scale;
                                // Execute pill + round action buttons
                                const float exec_h = 40.0f * scale;
                                const float round_btn = 38.0f * scale;
                                const float exec_w = cw - pad * 2.0f - (round_btn + 8.0f * scale) * 3.0f;
                                const ImVec2 exec_min(cmin.x + pad, ty);
                                const ImVec2 exec_max(exec_min.x + exec_w, ty + exec_h);
                                SetCursorScreenPos(exec_min);
                                if (InvisibleButton("##modal_exec", ImVec2(exec_w, exec_h)))
                                {
                                    const std::string run_src = !modal_source.empty() ? modal_source : item.source;
                                    if (run_src.empty())
                                        queue_toast("Script browser", "Script source is empty");
                                    else
                                    {
                                        execute_script(run_src);
                                        queue_toast("Scripts", "Script dispatched to current instance");
                                    }
                                    CloseCurrentPopup();
                                }
                                const bool exec_hov = IsItemHovered();
                                const bool exec_held = IsItemActive();
                                m->AddRectFilled(exec_min, exec_max,
                                                 exec_held ? IM_COL32(220, 220, 226, 255)
                                                           : (exec_hov ? IM_COL32(255, 255, 255, 255)
                                                                       : IM_COL32(238, 239, 244, 255)),
                                                 exec_h * 0.5f);
                                draw_solar_icon(
                                    m, ICON_PLAY,
                                    ImVec2(exec_min.x + exec_w * 0.5f - 44.0f * scale, exec_min.y + exec_h * 0.5f),
                                    15.0f * scale, IM_COL32(16, 17, 22, 255));
                                m->AddText(bold, 14.5f * scale,
                                           ImVec2(exec_min.x + exec_w * 0.5f - 26.0f * scale,
                                                  exec_min.y + (exec_h - 18.0f * scale) * 0.5f),
                                           IM_COL32(16, 17, 22, 255), "Execute");
                                float bx = exec_max.x + 8.0f * scale;
                                auto round_button = [&](const char* id, int icon, const char* tip, auto&& on_click)
                                {
                                    const ImVec2 bp(bx, ty);
                                    SetCursorScreenPos(bp);
                                    if (InvisibleButton(id, ImVec2(round_btn, round_btn)))
                                        on_click();
                                    const bool bh2 = IsItemHovered();
                                    m->AddRectFilled(bp, ImVec2(bp.x + round_btn, bp.y + round_btn),
                                                     bh2 ? IM_COL32(58, 60, 76, 255) : IM_COL32(32, 34, 44, 255),
                                                     round_btn * 0.5f);
                                    draw_solar_icon(m, icon, ImVec2(bp.x + round_btn * 0.5f, bp.y + round_btn * 0.5f),
                                                    17.0f * scale, IM_COL32(220, 222, 232, 255));
                                    if (bh2)
                                        SetTooltip("%s", tip);
                                    bx += round_btn + 8.0f * scale;
                                };
                                round_button("##modal_editor", ICON_CODE, "Open in editor",
                                             [&]()
                                             {
                                                 const std::string open_src =
                                                     !modal_source.empty() ? modal_source : item.source;
                                                 if (open_src.empty())
                                                     queue_toast("Script browser", "Script source is empty");
                                                 else
                                                 {
                                                     add_tab(browser_tab_name(item.title), open_src);
                                                     active_view = 0;
                                                 }
                                                 CloseCurrentPopup();
                                             });
                                round_button("##modal_copy", ICON_COPY, "Copy source",
                                             [&]()
                                             {
                                                 const std::string copy_src =
                                                     !modal_source.empty() ? modal_source : item.source;
                                                 if (copy_src.empty())
                                                     queue_toast("Script browser", "Script source is empty");
                                                 else
                                                 {
                                                     SetClipboardText(copy_src.c_str());
                                                     queue_toast("Clipboard", "Script source copied");
                                                 }
                                             });
                                round_button(
                                    "##modal_link", ICON_EXPORT, "Open provider page",
                                    [&]()
                                    {
                                        std::string url = item.source_url;
                                        if (item.provider == "ScriptBlox" && !item.slug.empty())
                                            url = "https://scriptblox.com/script/" + item.slug;
                                        if (!url.empty())
                                        {
                                            wchar_t wurl[1024]{};
                                            if (MultiByteToWideChar(CP_UTF8, 0, url.c_str(), -1, wurl, 1024) > 0)
                                                ShellExecuteW(nullptr, L"open", wurl, nullptr, nullptr, SW_SHOWNORMAL);
                                        }
                                    });
                                ty += exec_h + 14.0f * scale;
                                // Stats row
                                {
                                    ImFont* rf = blaze_reg_font();
                                    const float ssz = 13.0f * scale;
                                    float sx = cmin.x + pad;
                                    char lbuf[32];
                                    snprintf(lbuf, sizeof(lbuf), "%d", meta_now.likes);
                                    m->AddRectFilled(ImVec2(sx, ty), ImVec2(sx + 58.0f * scale, ty + 26.0f * scale),
                                                     IM_COL32(28, 30, 40, 255), 13.0f * scale);
                                    m->AddText(rf, ssz, ImVec2(sx + 10.0f * scale, ty + 5.0f * scale),
                                               IM_COL32(190, 194, 210, 255), lbuf);
                                    m->AddText(rf, ssz, ImVec2(sx + 36.0f * scale, ty + 5.0f * scale),
                                               IM_COL32(140, 144, 160, 255), "likes");
                                    sx += 66.0f * scale;
                                    const std::string prov = item.provider.empty() ? "ScriptBlox" : item.provider;
                                    const ImVec2 ps = bold->CalcTextSizeA(ssz, FLT_MAX, 0.0f, prov.c_str());
                                    const float pw = ps.x + 20.0f * scale;
                                    m->AddRectFilled(ImVec2(sx, ty), ImVec2(sx + pw, ty + 26.0f * scale),
                                                     IM_COL32(58, 30, 38, 255), 13.0f * scale);
                                    m->AddText(bold, ssz, ImVec2(sx + 10.0f * scale, ty + 5.0f * scale),
                                               IM_COL32(245, 110, 120, 255), prov.c_str());
                                }
                                ty += 26.0f * scale + 16.0f * scale;
                                // Description
                                ImFont* rf = blaze_reg_font();
                                m->AddText(bold, 12.5f * scale, ImVec2(cmin.x + pad, ty), IM_COL32(150, 154, 170, 255),
                                           "DESCRIPTION");
                                ty += 20.0f * scale;
                                std::string desc = meta_now.description;
                                if (desc.empty())
                                    desc = item.game.empty()
                                               ? (item.author.empty() ? "No description." : "by " + item.author)
                                               : item.game;
                                const float desc_max = cw - pad * 2.0f;
                                m->PushClipRect(ImVec2(cmin.x + pad, ty), ImVec2(cmax.x - pad, ty + 62.0f * scale),
                                                true);
                                m->AddText(rf, 13.0f * scale, ImVec2(cmin.x + pad, ty), IM_COL32(205, 208, 222, 255),
                                           desc.c_str(), nullptr, desc_max);
                                m->PopClipRect();
                                ty += 66.0f * scale;
                                // Script Preview card
                                const float prev_h = (cmax.y - pad) - ty;
                                const ImVec2 pmin(cmin.x + pad, ty);
                                const ImVec2 pmax(cmax.x - pad, cmax.y - pad);
                                m->AddRectFilled(pmin, pmax, IM_COL32(13, 14, 19, 255), 12.0f * scale);
                                m->AddRect(pmin, pmax, IM_COL32(255, 255, 255, 14), 12.0f * scale, 0, 1.0f);
                                const float head_h = 44.0f * scale;
                                draw_solar_icon(m, ICON_CODE, ImVec2(pmin.x + 18.0f * scale, pmin.y + 17.0f * scale),
                                                16.0f * scale, IM_COL32(200, 204, 220, 255));
                                m->AddText(bold, 14.0f * scale, ImVec2(pmin.x + 32.0f * scale, pmin.y + 8.0f * scale),
                                           IM_COL32(235, 236, 244, 255), "Script Preview");
                                int line_count = 0;
                                for (char ch : modal_source)
                                    if (ch == '\n')
                                        ++line_count;
                                if (!modal_source.empty())
                                    ++line_count;
                                std::string line_label =
                                    modal_loading ? "loading..." : (std::to_string(line_count) + " lines");
                                m->AddText(rf, 12.0f * scale, ImVec2(pmin.x + 32.0f * scale, pmin.y + 25.0f * scale),
                                           IM_COL32(130, 134, 150, 255), line_label.c_str());
                                // Copy button
                                {
                                    const ImVec2 cbtn(pmax.x - 138.0f * scale, pmin.y + 10.0f * scale);
                                    SetCursorScreenPos(cbtn);
                                    if (InvisibleButton("##preview_copy", ImVec2(62.0f * scale, 24.0f * scale)))
                                    {
                                        const std::string cs = !modal_source.empty() ? modal_source : item.source;
                                        if (!cs.empty())
                                        {
                                            SetClipboardText(cs.c_str());
                                            queue_toast("Clipboard", "Script source copied");
                                        }
                                    }
                                    const bool ch2 = IsItemHovered();
                                    draw_solar_icon(m, ICON_COPY, ImVec2(cbtn.x + 8.0f * scale, cbtn.y + 12.0f * scale),
                                                    13.0f * scale,
                                                    ch2 ? IM_COL32(240, 241, 248, 255) : IM_COL32(150, 154, 170, 255));
                                    m->AddText(rf, 12.5f * scale, ImVec2(cbtn.x + 20.0f * scale, cbtn.y + 4.0f * scale),
                                               ch2 ? IM_COL32(240, 241, 248, 255) : IM_COL32(150, 154, 170, 255),
                                               "Copy");
                                    const ImVec2 ebtn(pmax.x - 76.0f * scale, pmin.y + 10.0f * scale);
                                    SetCursorScreenPos(ebtn);
                                    if (InvisibleButton("##preview_expand", ImVec2(68.0f * scale, 24.0f * scale)))
                                    {
                                        const std::string os = !modal_source.empty() ? modal_source : item.source;
                                        if (!os.empty())
                                        {
                                            add_tab(browser_tab_name(item.title), os);
                                            active_view = 0;
                                            CloseCurrentPopup();
                                        }
                                    }
                                    const bool eh2 = IsItemHovered();
                                    draw_solar_icon(m, ICON_EXPORT,
                                                    ImVec2(ebtn.x + 8.0f * scale, ebtn.y + 12.0f * scale),
                                                    13.0f * scale,
                                                    eh2 ? IM_COL32(240, 241, 248, 255) : IM_COL32(150, 154, 170, 255));
                                    m->AddText(
                                        bold, 12.5f * scale, ImVec2(ebtn.x + 20.0f * scale, ebtn.y + 4.0f * scale),
                                        eh2 ? IM_COL32(240, 241, 248, 255) : IM_COL32(150, 154, 170, 255), "Expand");
                                }
                                m->AddLine(ImVec2(pmin.x, pmin.y + head_h), ImVec2(pmax.x, pmin.y + head_h),
                                           IM_COL32(255, 255, 255, 12), 1.0f);
                                // Code preview
                                const float code_top = pmin.y + head_h + 8.0f * scale;
                                const float code_bottom = pmax.y - 8.0f * scale;
                                if (code_bottom > code_top + 10.0f * scale)
                                {
                                    ImFont* mf = blaze_mono_font();
                                    const float csz = 12.5f * scale;
                                    const float lh = 17.0f * scale;
                                    m->PushClipRect(ImVec2(pmin.x + 4.0f * scale, code_top),
                                                    ImVec2(pmax.x - 4.0f * scale, code_bottom), true);
                                    if (modal_source.empty() && item.image_url.empty())
                                    {
                                        bool wrote = false;
                                        if (!modal_source.empty())
                                            wrote = true;
                                        (void)wrote;
                                    }
                                    std::string code = modal_source;
                                    if (code.empty())
                                        code = item.source.empty() ? ("-- " + item.title + "\n-- loading source...")
                                                                   : item.source;
                                    int line = 0;
                                    size_t pos = 0;
                                    while (pos <= code.size() && line < 12)
                                    {
                                        size_t nl = code.find('\n', pos);
                                        std::string text =
                                            code.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
                                        while (!text.empty() && text.back() == '\r')
                                            text.pop_back();
                                        char num[8];
                                        snprintf(num, sizeof(num), "%3d", line + 1);
                                        m->AddText(mf, csz,
                                                   ImVec2(pmin.x + 14.0f * scale, code_top + line * lh + 2.0f * scale),
                                                   IM_COL32(88, 92, 108, 255), num);
                                        m->AddText(mf, csz,
                                                   ImVec2(pmin.x + 44.0f * scale, code_top + line * lh + 2.0f * scale),
                                                   IM_COL32(155, 220, 160, 255), text.c_str());
                                        if (nl == std::string::npos)
                                            break;
                                        pos = nl + 1;
                                        ++line;
                                    }
                                    m->PopClipRect();
                                }
                                m->PopClipRect();
                            }
                            EndPopup();
                        }
                    }
                }
                EndChild();
                PopStyleColor();
                PopStyleVar();
            }
            EndChild();
            PopStyleColor();
            PopStyleVar();

            // ── Resize grip (visual; input handled by raw edge hit-test above) ──
            {
                const bool grip_active = resizing && resize_edges == (2 | 4);
                const bool grip_hovered = !resizing && resize_hover == (2 | 4);
                const float grip_t = (grip_hovered || grip_active) ? 1.0f : 0.0f;
                const ImU32 grip_col = mix_color(kTextMuted, kTextPrimary, grip_t);
                for (int i = 0; i < 3; ++i)
                {
                    const float off = (5.0f + static_cast<float>(i) * 4.0f) * scale;
                    dl->AddLine(ImVec2(win_max.x - off, win_max.y - 5.0f * scale),
                                ImVec2(win_max.x - 5.0f * scale, win_max.y - off), grip_col, 1.4f);
                }
                const int cursor_edges = resizing ? resize_edges : resize_hover;
                if (cursor_edges == 1 || cursor_edges == 2)
                    SetMouseCursor(ImGuiMouseCursor_ResizeEW);
                else if (cursor_edges == 4)
                    SetMouseCursor(ImGuiMouseCursor_ResizeNS);
                else if (cursor_edges == (1 | 4))
                    SetMouseCursor(ImGuiMouseCursor_ResizeNWSE);
                else if (cursor_edges == (2 | 4))
                    SetMouseCursor(ImGuiMouseCursor_ResizeNESW);
            }

            // Shell rim drawn last so it sits above pane and status surfaces.
            dl->AddRect(win_min, win_max, kBorder, shell_round, 0, 1.0f);
        }
        End();

        PopStyleColor(3);
        PopStyleVar();
    }

    // ---------- Floating Properties windows ----------
    {
        auto tree_snap = tree_get_snapshot();
        for (size_t wi = 0; wi < g_property_windows.size();)
        {
            property_window_t& win = g_property_windows[wi];
            int node_index = -1;
            if (tree_snap && tree_snap->valid)
            {
                for (int i = 0; i < static_cast<int>(tree_snap->nodes.size()); ++i)
                    if (tree_snap->nodes[i].path == win.path)
                    {
                        node_index = i;
                        break;
                    }
            }
            const tree_node_t* psel = node_index >= 0 ? &tree_snap->nodes[node_index] : nullptr;

            auto cached = props_get_snapshot(win.path);
            const bool have_current = cached && cached->valid && tree_snap && tree_snap->valid &&
                                      cached->generation == tree_snap->generation && cached->node_id == node_index;
            const uint64_t force_epoch = g_props_force_epoch.load(std::memory_order_relaxed);
            const bool need_props = tree_snap && tree_snap->valid && node_index >= 0 &&
                                    (!have_current || win.force_epoch_seen != force_epoch);
            if (need_props && !g_props_request_pending.load(std::memory_order_acquire))
            {
                win.force_epoch_seen = force_epoch;
                win.req_generation = tree_snap->generation;
                win.req_node = node_index;
                win.req_path = win.path;
                props_request_refresh(tree_snap->generation, node_index, win.path);
            }

            const float max_w = ImMax(300.0f * scale, viewport->WorkSize.x - 80.0f * scale);
            const float max_h = ImMax(260.0f * scale, viewport->WorkSize.y - 80.0f * scale);
            const float default_w = ImMin(410.0f * scale, max_w);
            const float default_h = ImMin(590.0f * scale, max_h);
            if (!win.placed)
            {
                win.placed = true;
                const float off = static_cast<float>(g_property_windows.size() % 5) * 24.0f * scale;
                win.pos = ImVec2(viewport->WorkPos.x + 40.0f * scale + off, viewport->WorkPos.y + 40.0f * scale + off);
            }
            SetNextWindowSize(ImVec2(default_w, default_h), ImGuiCond_FirstUseEver);
            SetNextWindowPos(win.pos, ImGuiCond_FirstUseEver);
            PushStyleVar(ImGuiStyleVar_WindowRounding, 12.0f * scale);
            PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
            PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.031f, 0.031f, 0.031f, 0.99f));
            PushStyleColor(ImGuiCol_Border, ImVec4(0.20f, 0.20f, 0.23f, 1.0f));
            bool open = win.open;
            const std::string window_title = "###orion_property_" + std::to_string(win.id);
            const bool visible =
                Begin(window_title.c_str(), nullptr,
                      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking |
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            if (visible)
            {
                if (win.focus)
                {
                    SetWindowFocus();
                    win.focus = false;
                }
                bool header_close = false;
                const std::string subtitle = psel ? ("Properties  ?  " + psel->class_name) : "Properties";
                const float header_h =
                    draw_window_header("##props_drag", psel ? psel->name : "Properties", subtitle,
                                       psel ? psel->class_name : "Instance", false, scale, &header_close);
                if (header_close)
                    open = false;

                PushFont(explorer_body_font());
                ImDrawList* odl = GetWindowDrawList();
                const ImVec2 wp = GetWindowPos();
                const ImVec2 ws = GetWindowSize();
                const float body_pad = 12.0f * scale;
                const float filter_y = wp.y + header_h + 10.0f * scale;
                const float filter_h = GetFontSize() + 12.0f * scale;

                SetCursorScreenPos(ImVec2(wp.x + body_pad, filter_y));
                PushStyleVar(ImGuiStyleVar_FrameRounding, 8.0f * scale);
                PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f * scale, 5.0f * scale));
                PushStyleColor(ImGuiCol_FrameBg, kInputBg);
                PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.102f, 0.102f, 0.102f, 1.0f));
                PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.141f, 0.141f, 0.141f, 1.0f));
                SetNextItemWidth(ws.x - body_pad * 2.0f);
                InputTextWithHint("##explorer_prop_filter", "Filter properties...", win.filter, sizeof(win.filter));
                PopStyleColor(3);
                PopStyleVar(2);

                const float child_top = filter_y + filter_h + 8.0f * scale;
                const float child_h = ImMax(40.0f * scale, wp.y + ws.y - child_top - 6.0f * scale);
                SetCursorScreenPos(ImVec2(wp.x, child_top));
                PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
                if (BeginChild("##explorer_prop_scroll", ImVec2(ws.x, child_h), false))
                {
                    ImDrawList* pdl = GetWindowDrawList();
                    const ImVec2 p_org = GetWindowPos();
                    const float pscroll = GetScrollY();
                    const float avail_w = GetContentRegionAvail().x;
                    const float px = p_org.x + body_pad;
                    const float pw = ImMax(80.0f * scale, avail_w - body_pad * 2.0f);
                    float py = p_org.y + 6.0f * scale - pscroll;

                    if (!psel)
                    {
                        const char* msg = tree_snap && !tree_snap->valid && !tree_snap->error.empty()
                                              ? tree_snap->error.c_str()
                                              : "Instance is no longer available";
                        pdl->AddText(ImVec2(px + 2.0f * scale, py + 2.0f * scale), kTextMuted, msg);
                        py += 28.0f * scale;
                    }
                    else
                    {
                        if (win.owner != win.path)
                        {
                            win.owner = win.path;
                            win.buffers.clear();
                            win.bool_overrides.clear();
                            win.expanded_props.clear();
                            win.active_key.clear();
                            win.snapshot_seen = 0;
                        }

                        auto props = props_get_snapshot(win.path);
                        const bool props_current = props && props->valid && tree_snap &&
                                                   props->generation == tree_snap->generation &&
                                                   props->node_id == node_index && props->path == win.path;
                        const bool props_display = props && props->valid && props->path == win.path;
                        if (props_current && props->serial != win.snapshot_seen)
                        {
                            win.snapshot_seen = props->serial;
                            for (const auto& entry : props->props)
                            {
                                const std::string key = win.path + "|" + entry.name;
                                if (key == win.active_key)
                                    continue;
                                win.buffers[entry.name] = entry.text;
                            }
                            if (props->fetched_tick >= win.bool_click_tick)
                                win.bool_overrides.clear();
                        }

                        auto prop_card = [&](float height)
                        {
                            pdl->AddRectFilled(ImVec2(px, py), ImVec2(px + pw, py + height), kCardBg, 10.0f * scale);
                            pdl->AddRect(ImVec2(px, py), ImVec2(px + pw, py + height), kBorder, 10.0f * scale);
                        };

                        if (!props_display)
                        {
                            std::string msg = "Loading properties...";
                            if (props && props->path == win.path && !props->error.empty() && !props->valid)
                                msg = props->error;
                            pdl->AddText(ImVec2(px + 2.0f * scale, py), kTextMuted, msg.c_str());
                            py += 40.0f * scale;
                        }
                        else
                        {
                            std::vector<const prop_entry_t*> shown_props;
                            shown_props.reserve(props->props.size());
                            for (const auto& entry : props->props)
                            {
                                if (!win.filter[0] || contains_icase(entry.name, win.filter) ||
                                    contains_icase(entry.text, win.filter) || contains_icase(entry.display, win.filter))
                                    shown_props.push_back(&entry);
                            }
                            if (shown_props.empty())
                            {
                                pdl->AddText(ImVec2(px + 2.0f * scale, py), kTextMuted,
                                             props->props.empty() ? "No readable properties"
                                                                  : "No matching properties");
                                py += 40.0f * scale;
                            }
                            else
                            {
                                auto prop_row_height = [&](const prop_entry_t& entry) -> float
                                {
                                    const bool expanded =
                                        win.expanded_props.find(entry.name) != win.expanded_props.end();
                                    if (!expanded)
                                        return 38.0f * scale;
                                    return (entry.kind == 3 ? 74.0f : 88.0f) * scale;
                                };
                                float list_h = 8.0f * scale;
                                for (const prop_entry_t* entry : shown_props)
                                    list_h += prop_row_height(*entry);
                                const float list_top = py;
                                prop_card(list_h);

                                float row_y = list_top + 4.0f * scale;
                                const float font_h = GetFontSize();
                                for (const prop_entry_t* entry_ptr : shown_props)
                                {
                                    const prop_entry_t& entry = *entry_ptr;
                                    const bool expanded =
                                        win.expanded_props.find(entry.name) != win.expanded_props.end();
                                    const float row_h = prop_row_height(entry);
                                    PushID(entry.name.c_str());
                                    if (expanded)
                                        pdl->AddRectFilled(ImVec2(px + 4.0f * scale, row_y + 2.0f * scale),
                                                           ImVec2(px + pw - 4.0f * scale, row_y + row_h - 2.0f * scale),
                                                           IM_COL32(255, 255, 255, 6), 8.0f * scale);

                                    const float arrow_btn = 30.0f * scale;
                                    const ImVec2 ap(px + 6.0f * scale, row_y + 3.0f * scale);
                                    SetCursorScreenPos(ap);
                                    PushID("##arrow");
                                    const bool arrow_clicked =
                                        InvisibleButton("##expand_btn", ImVec2(arrow_btn, arrow_btn));
                                    const bool arrow_hovered = IsItemHovered();
                                    PopID();
                                    if (arrow_clicked)
                                    {
                                        if (expanded)
                                            win.expanded_props.erase(entry.name);
                                        else
                                            win.expanded_props.insert(entry.name);
                                    }
                                    if (arrow_hovered)
                                        pdl->AddRectFilled(ap, ImVec2(ap.x + arrow_btn, ap.y + arrow_btn),
                                                           IM_COL32(255, 255, 255, 16), 7.0f * scale);
                                    const ImVec2 ac(ap.x + arrow_btn * 0.5f, ap.y + arrow_btn * 0.5f);
                                    const float as = 6.5f * scale;
                                    const ImU32 acol = (expanded || arrow_hovered) ? kTextPrimary : kTextSecondary;
                                    if (expanded)
                                    {
                                        pdl->AddLine(ImVec2(ac.x - as, ac.y - as * 0.50f),
                                                     ImVec2(ac.x, ac.y + as * 0.55f), acol, 2.2f * scale);
                                        pdl->AddLine(ImVec2(ac.x, ac.y + as * 0.55f),
                                                     ImVec2(ac.x + as, ac.y - as * 0.50f), acol, 2.2f * scale);
                                    }
                                    else
                                    {
                                        pdl->AddLine(ImVec2(ac.x - as * 0.55f, ac.y - as),
                                                     ImVec2(ac.x + as * 0.50f, ac.y), acol, 2.2f * scale);
                                        pdl->AddLine(ImVec2(ac.x + as * 0.50f, ac.y),
                                                     ImVec2(ac.x - as * 0.55f, ac.y + as), acol, 2.2f * scale);
                                    }

                                    const float name_x = px + 42.0f * scale;
                                    const float header_text_y = row_y + (38.0f * scale - font_h) * 0.5f;
                                    float name_right = px + pw - 12.0f * scale;
                                    std::string preview;
                                    float preview_x = name_right;
                                    float max_prev_w = 0.0f;
                                    if (!expanded)
                                    {
                                        preview =
                                            entry.kind == 3 ? (entry.bool_value ? "true" : "false") : entry.display;
                                        const ImVec2 pts = CalcTextSize(preview.c_str());
                                        max_prev_w = pw * 0.42f;
                                        const float prev_w = ImMin(pts.x, max_prev_w);
                                        preview_x = px + pw - 12.0f * scale - prev_w;
                                        name_right = preview_x - 8.0f * scale;
                                    }
                                    pdl->PushClipRect(
                                        ImVec2(name_x, row_y),
                                        ImVec2(ImMax(name_x + 24.0f * scale, name_right), row_y + 38.0f * scale), true);
                                    pdl->AddText(ImVec2(name_x, header_text_y),
                                                 entry.kind != 0 ? kTextPrimary : kTextSecondary, entry.name.c_str());
                                    pdl->PopClipRect();
                                    if (!expanded)
                                    {
                                        pdl->PushClipRect(ImVec2(preview_x, row_y),
                                                          ImVec2(px + pw - 8.0f * scale, row_y + 38.0f * scale), true);
                                        pdl->AddText(ImVec2(preview_x, header_text_y), kTextMuted, preview.c_str());
                                        pdl->PopClipRect();
                                    }

                                    if (expanded)
                                    {
                                        if (entry.kind == 3)
                                        {
                                            auto override_it = win.bool_overrides.find(entry.name);
                                            bool bool_val = override_it != win.bool_overrides.end()
                                                                ? override_it->second
                                                                : entry.bool_value;
                                            SetCursorScreenPos(ImVec2(px + 42.0f * scale, row_y + 42.0f * scale));
                                            if (draw_toggle("##explorer_prop_bool", &bool_val, scale))
                                            {
                                                win.bool_overrides[entry.name] = bool_val;
                                                win.bool_click_tick = GetTickCount64();
                                                explorer_queue_set_property(tree_snap->generation, node_index, win.path,
                                                                            entry.name, bool_val ? "true" : "false", 3,
                                                                            bool_val);
                                            }
                                            pdl->AddText(
                                                ImVec2(px + 42.0f * scale + 48.0f * scale, row_y + 43.0f * scale),
                                                kTextSecondary, bool_val ? "Enabled" : "Disabled");
                                        }
                                        else
                                        {
                                            std::string& buffer = win.buffers[entry.name];
                                            const bool editable = entry.kind != 0;
                                            const float input_x = px + 42.0f * scale;
                                            const float input_w = pw - 42.0f * scale - 12.0f * scale;
                                            SetCursorScreenPos(ImVec2(input_x, row_y + 42.0f * scale));
                                            PushStyleVar(ImGuiStyleVar_FrameRounding, 7.0f * scale);
                                            PushStyleVar(ImGuiStyleVar_FramePadding,
                                                         ImVec2(9.0f * scale, 5.0f * scale));
                                            PushStyleColor(ImGuiCol_FrameBg, IM_COL32(14, 14, 17, 255));
                                            PushStyleColor(ImGuiCol_FrameBgHovered, IM_COL32(24, 24, 28, 255));
                                            PushStyleColor(ImGuiCol_FrameBgActive, IM_COL32(31, 31, 36, 255));
                                            PushStyleColor(ImGuiCol_Text, editable ? kTextPrimary : kTextMuted);
                                            if (!editable)
                                                BeginDisabled();
                                            SetNextItemWidth(input_w);
                                            const bool submitted = explorer_input_text(
                                                "##explorer_prop_value", &buffer, ImGuiInputTextFlags_EnterReturnsTrue);
                                            const bool activated = IsItemActivated();
                                            const bool deactivated = IsItemDeactivated();
                                            const bool deactivated_edit = IsItemDeactivatedAfterEdit();
                                            if (!editable)
                                                EndDisabled();
                                            if (editable)
                                            {
                                                const std::string edit_key = win.path + "|" + entry.name;
                                                if (submitted || deactivated_edit)
                                                {
                                                    if (win.active_key == edit_key)
                                                        win.active_key.clear();
                                                    explorer_queue_set_property(tree_snap->generation, node_index,
                                                                                win.path, entry.name, buffer,
                                                                                entry.kind, false);
                                                }
                                                else if (activated)
                                                {
                                                    win.active_key = edit_key;
                                                }
                                                if (deactivated && win.active_key == edit_key)
                                                    win.active_key.clear();
                                            }
                                            PopStyleColor(4);
                                            PopStyleVar(2);
                                        }
                                    }
                                    pdl->AddLine(ImVec2(px + 12.0f * scale, row_y + row_h - 0.5f),
                                                 ImVec2(px + pw - 12.0f * scale, row_y + row_h - 0.5f),
                                                 IM_COL32(255, 255, 255, 10), 1.0f);
                                    PopID();
                                    row_y += row_h;
                                }
                                py += list_h + 14.0f * scale;
                            }
                        }
                    }

                    SetCursorScreenPos(ImVec2(px, py + 8.0f * scale));
                    Dummy(ImVec2(1.0f, 1.0f));
                }
                EndChild();
                PopStyleVar();
                PopStyleColor();
                PopFont();
            }
            End();
            PopStyleColor(2);
            PopStyleVar(2);
            win.open = open;
            if (!win.open)
            {
                g_property_windows.erase(g_property_windows.begin() + static_cast<std::ptrdiff_t>(wi));
                g_property_window_count.store(static_cast<int>(g_property_windows.size()), std::memory_order_relaxed);
                continue;
            }
            ++wi;
        }
        g_property_window_count.store(static_cast<int>(g_property_windows.size()), std::memory_order_relaxed);
    }

    // ---------- Floating script viewer windows ----------
    {
        ImFont* win_ui_font = explorer_body_font();
        ImFont* mono = explorer_window_mono_font();
        for (size_t i = 0; i < g_script_windows.size();)
        {
            script_viewer_window_t& win = g_script_windows[i];
            const float max_w = ImMax(360.0f * scale, viewport->WorkSize.x - 80.0f * scale);
            const float max_h = ImMax(260.0f * scale, viewport->WorkSize.y - 80.0f * scale);
            const float default_w = ImMin(780.0f * scale, max_w);
            const float default_h = ImMin(560.0f * scale, max_h);
            if (!win.placed)
            {
                win.placed = true;
                const float off = static_cast<float>(g_script_windows.size() % 5) * 26.0f * scale;
                win.pos = ImVec2(viewport->WorkPos.x + (viewport->WorkSize.x - default_w) * 0.5f - 90.0f * scale + off,
                                 viewport->WorkPos.y + (viewport->WorkSize.y - default_h) * 0.5f + off);
            }
            SetNextWindowSize(ImVec2(default_w, default_h), ImGuiCond_FirstUseEver);
            SetNextWindowPos(win.pos, ImGuiCond_FirstUseEver);
            PushStyleVar(ImGuiStyleVar_WindowRounding, 12.0f * scale);
            PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
            PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.043f, 0.043f, 0.051f, 0.99f));
            PushStyleColor(ImGuiCol_Border, ImVec4(0.20f, 0.20f, 0.23f, 1.0f));
            bool open = win.open;
            const std::string window_title = "###orion_script_" + std::to_string(win.id);
            const bool visible =
                Begin(window_title.c_str(), nullptr,
                      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking |
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            if (visible)
            {
                if (win.focus)
                {
                    SetWindowFocus();
                    win.focus = false;
                }
                bool header_close = false;
                const float header_h =
                    draw_window_header("##script_drag", win.title, "Decompiled Script", "", true, scale, &header_close);
                if (header_close)
                    open = false;

                const ImVec2 wp = GetWindowPos();
                const ImVec2 ws = GetWindowSize();
                const float body_pad = 10.0f * scale;
                const float btn_h = 28.0f * scale;
                const float toolbar_y = wp.y + header_h + 8.0f * scale;

                PushFont(win_ui_font);
                const float copy_w = CalcTextSize("Copy").x + 28.0f * scale;
                const float save_w = CalcTextSize("Save").x + 28.0f * scale;
                SetCursorScreenPos(ImVec2(wp.x + body_pad, toolbar_y));
                if (browser_button("##script_win_copy", "Copy", copy_w, btn_h, false))
                    SetClipboardText(win.editor.GetText().c_str());
                SetCursorScreenPos(ImVec2(wp.x + body_pad + copy_w + 8.0f * scale, toolbar_y));
                if (browser_button("##script_win_save", "Save", save_w, btn_h, false))
                    launch_save_file_dialog(win.title, win.editor.GetText());

                char lines_buf[64];
                snprintf(lines_buf, sizeof(lines_buf), "%d lines", win.editor.GetTotalLines());
                const ImVec2 lts = CalcTextSize(lines_buf);
                ImDrawList* odl = GetWindowDrawList();
                odl->AddText(ImVec2(wp.x + ws.x - body_pad - lts.x, toolbar_y + (btn_h - lts.y) * 0.5f), kTextMuted,
                             lines_buf);
                PopFont();

                const float editor_y = toolbar_y + btn_h + 8.0f * scale;
                SetCursorScreenPos(ImVec2(wp.x + 8.0f * scale, editor_y));
                if (mono)
                    PushFont(mono);
                win.editor.Render("##script_win_editor",
                                  ImVec2(ImMax(120.0f * scale, ws.x - 16.0f * scale),
                                         ImMax(80.0f * scale, wp.y + ws.y - editor_y - 8.0f * scale)),
                                  false);
                if (mono)
                    PopFont();
            }
            End();
            PopStyleColor(2);
            PopStyleVar(2);
            win.open = open;
            if (!win.open)
            {
                g_script_windows.erase(g_script_windows.begin() + static_cast<std::ptrdiff_t>(i));
                g_script_window_count.store(static_cast<int>(g_script_windows.size()), std::memory_order_relaxed);
                continue;
            }
            ++i;
        }
        g_script_window_count.store(static_cast<int>(g_script_windows.size()), std::memory_order_relaxed);
    }

    // ---------- Studio-style world editing tools ----------
    {
        const ImVec2 mouse = GetMousePos();
        const bool ui_hovered = GetIO().WantCaptureMouse;
        const bool gizmo_active = g_editor_tool == editor_tool_t::move || g_editor_tool == editor_tool_t::rotate ||
                                  g_editor_tool == editor_tool_t::scale;
        const bool any_tool = g_editor_tool != editor_tool_t::none;
        if (gizmo_active && !g_tool_poll_pending.load(std::memory_order_acquire))
            tool_request_poll();

        tool_overlay_state_t st;
        {
            std::lock_guard<std::mutex> lock(g_tool_state_mutex);
            st = g_tool_state;
        }

        static bool dragging = false;
        static int drag_axis = -1;
        static ImVec2 last_mouse(0.0f, 0.0f);
        static float last_angle = 0.0f;
        static bool drag_moved = false;
        static bool pick_armed = false;
        static ImVec2 pick_start(0.0f, 0.0f);
        static int hover_axis = -1;
        static int hover_ring_axis = 0;

        const float handle_hit = 14.0f * scale;
        hover_axis = -1;
        hover_ring_axis = 0;
        if (gizmo_active && st.has_target && st.on_screen)
        {
            const ImVec2 center(st.sx, st.sy);
            if (g_editor_tool == editor_tool_t::rotate)
            {
                float best = 12.0f * scale;
                for (int a = 0; a < 3; ++a)
                {
                    for (int i = 0; i < 16; ++i)
                    {
                        const int j = (i + 1) % 16;
                        const ImVec2 p0(st.ring_x[a][i], st.ring_y[a][i]);
                        const ImVec2 p1(st.ring_x[a][j], st.ring_y[a][j]);
                        if ((p0.x == 0.0f && p0.y == 0.0f) || (p1.x == 0.0f && p1.y == 0.0f))
                            continue;
                        const float d = tool_dist_point_segment(mouse, p0, p1);
                        if (d < best)
                        {
                            best = d;
                            hover_ring_axis = a + 1;
                        }
                    }
                }
            }
            else
            {
                float best = handle_hit;
                for (int i = 0; i < 3; ++i)
                {
                    const ImVec2 tip(st.ax[i], st.ay[i]);
                    if (tip.x == 0.0f && tip.y == 0.0f)
                        continue;
                    const float d = tool_dist_point_segment(mouse, center, tip);
                    if (d < best)
                    {
                        best = d;
                        hover_axis = i + 1;
                    }
                }
                const float cdx = mouse.x - center.x;
                const float cdy = mouse.y - center.y;
                if (std::sqrt(cdx * cdx + cdy * cdy) <= 13.0f * scale)
                    hover_axis = 0;
            }
        }

        if (!any_tool)
        {
            dragging = false;
            drag_axis = -1;
            pick_armed = false;
        }
        else if (!gizmo_active)
        {
            dragging = false;
            drag_axis = -1;
            pick_armed = false;
            if (!ui_hovered && IsMouseClicked(ImGuiMouseButton_Left))
                tool_queue_pick(mouse.x, mouse.y);
        }
        else
        {
            const bool left_clicked = !ui_hovered && IsMouseClicked(ImGuiMouseButton_Left);
            const bool left_down = IsMouseDown(ImGuiMouseButton_Left);
            const bool left_released = IsMouseReleased(ImGuiMouseButton_Left);
            if (!dragging && !pick_armed && left_clicked)
            {
                const bool on_handle =
                    (g_editor_tool == editor_tool_t::rotate) ? (hover_ring_axis > 0) : (hover_axis >= 0);
                if (on_handle)
                {
                    dragging = true;
                    drag_moved = false;
                    last_mouse = mouse;
                    if (g_editor_tool == editor_tool_t::rotate)
                    {
                        drag_axis = hover_ring_axis;
                        last_angle = std::atan2(mouse.y - st.sy, mouse.x - st.sx);
                    }
                    else
                    {
                        drag_axis = hover_axis;
                    }
                }
                else
                {
                    pick_armed = true;
                    pick_start = mouse;
                }
            }
            if (dragging)
            {
                if (left_down)
                {
                    const float dx = mouse.x - last_mouse.x;
                    const float dy = mouse.y - last_mouse.y;
                    last_mouse = mouse;
                    if (std::fabs(dx) + std::fabs(dy) > 0.001f)
                    {
                        drag_moved = true;
                        if (g_editor_tool == editor_tool_t::rotate)
                        {
                            const float ang = std::atan2(mouse.y - st.sy, mouse.x - st.sx);
                            float delta = ang - last_angle;
                            while (delta > 3.14159265f)
                                delta -= 6.2831853f;
                            while (delta < -3.14159265f)
                                delta += 6.2831853f;
                            last_angle = ang;
                            if (std::fabs(delta) > 0.0001f && drag_axis >= 1 && drag_axis <= 3)
                                tool_queue_rotate(drag_axis, delta);
                        }
                        else if (drag_axis >= 1 && drag_axis <= 3)
                        {
                            const int ai = drag_axis - 1;
                            const float vx = st.ax[ai] - st.sx;
                            const float vy = st.ay[ai] - st.sy;
                            const float len = std::sqrt(vx * vx + vy * vy);
                            if (len > 4.0f * scale)
                            {
                                const float along_px = (dx * vx + dy * vy) / len;
                                const float world_delta = along_px * (st.world_len / len);
                                if (g_editor_tool == editor_tool_t::scale)
                                {
                                    const float factor = 1.0f + world_delta / ImMax(st.world_len, 0.25f);
                                    if (factor > 0.05f && factor < 20.0f)
                                        tool_queue_scale(drag_axis, factor);
                                }
                                else
                                {
                                    tool_queue_move_axis(drag_axis, world_delta);
                                }
                            }
                        }
                        else if (drag_axis == 0 && g_editor_tool == editor_tool_t::move)
                        {
                            tool_queue_move_plane(dx, dy);
                        }
                    }
                }
                if (left_released || !left_down)
                {
                    dragging = false;
                    drag_axis = -1;
                }
            }
            else if (pick_armed)
            {
                if (left_down)
                {
                    const float mdx = mouse.x - pick_start.x;
                    const float mdy = mouse.y - pick_start.y;
                    if (mdx * mdx + mdy * mdy > 16.0f)
                        pick_armed = false;
                }
                if (left_released)
                {
                    pick_armed = false;
                    tool_queue_pick(pick_start.x, pick_start.y);
                }
            }
        }

        if (gizmo_active && st.has_target && st.on_screen)
        {
            ImDrawList* fdl = GetForegroundDrawList(viewport);
            const ImVec2 center(st.sx, st.sy);
            if (g_editor_tool == editor_tool_t::rotate)
            {
                const ImU32 ring_colors[3] = {IM_COL32(255, 92, 92, 225), IM_COL32(102, 232, 128, 225),
                                              IM_COL32(108, 164, 255, 225)};
                for (int a = 0; a < 3; ++a)
                {
                    const bool hl = (dragging && drag_axis == a + 1) || (!dragging && hover_ring_axis == a + 1);
                    const ImU32 col = hl ? IM_COL32(255, 255, 255, 255) : ring_colors[a];
                    const float thickness = (hl ? 3.8f : 2.4f) * scale;
                    for (int i = 0; i < 16; ++i)
                    {
                        const int j = (i + 1) % 16;
                        const ImVec2 p0(st.ring_x[a][i], st.ring_y[a][i]);
                        const ImVec2 p1(st.ring_x[a][j], st.ring_y[a][j]);
                        if ((p0.x == 0.0f && p0.y == 0.0f) || (p1.x == 0.0f && p1.y == 0.0f))
                            continue;
                        fdl->AddLine(p0, p1, col, thickness);
                    }
                }
                fdl->AddCircleFilled(center, 4.5f * scale, IM_COL32(235, 238, 250, 230));
                fdl->AddCircle(center, 7.5f * scale, IM_COL32(18, 18, 22, 220), 0, 1.6f * scale);
            }
            else
            {
                const ImU32 axis_colors[3] = {IM_COL32(255, 92, 92, 235), IM_COL32(102, 232, 128, 235),
                                              IM_COL32(108, 164, 255, 235)};
                for (int i = 0; i < 3; ++i)
                {
                    const ImVec2 tip(st.ax[i], st.ay[i]);
                    const float dx = tip.x - center.x;
                    const float dy = tip.y - center.y;
                    const float len = std::sqrt(dx * dx + dy * dy);
                    if (len < 3.0f * scale)
                        continue;
                    const bool hl = (dragging && drag_axis == i + 1) || (!dragging && hover_axis == i + 1);
                    ImU32 col = hl ? IM_COL32(255, 255, 255, 255) : axis_colors[i];
                    fdl->AddLine(center, tip, col, (hl ? 4.2f : 3.0f) * scale);
                    const ImVec2 dir(dx / len, dy / len);
                    const ImVec2 perp(-dir.y, dir.x);
                    if (g_editor_tool == editor_tool_t::scale)
                    {
                        const float hs = (hl ? 6.5f : 5.0f) * scale;
                        fdl->AddRectFilled(ImVec2(tip.x - hs, tip.y - hs), ImVec2(tip.x + hs, tip.y + hs), col,
                                           2.0f * scale);
                        fdl->AddRect(ImVec2(tip.x - hs, tip.y - hs), ImVec2(tip.x + hs, tip.y + hs),
                                     IM_COL32(18, 18, 22, 230), 2.0f * scale, 0, 1.2f * scale);
                    }
                    else
                    {
                        const float ah = (hl ? 11.0f : 9.0f) * scale;
                        const ImVec2 tip_end(tip.x + dir.x * ah, tip.y + dir.y * ah);
                        const ImVec2 base(tip.x - dir.x * 1.5f * scale, tip.y - dir.y * 1.5f * scale);
                        const ImVec2 b1(base.x + perp.x * 5.0f * scale, base.y + perp.y * 5.0f * scale);
                        const ImVec2 b2(base.x - perp.x * 5.0f * scale, base.y - perp.y * 5.0f * scale);
                        fdl->AddTriangleFilled(tip_end, b1, b2, col);
                    }
                    const char* axis_label = i == 0 ? "X" : (i == 1 ? "Y" : "Z");
                    fdl->AddText(ImVec2(tip.x + 7.0f * scale, tip.y - 7.0f * scale), col, axis_label);
                }
                const bool center_hl = (dragging && drag_axis == 0) || (!dragging && hover_axis == 0);
                fdl->AddCircleFilled(center, (center_hl ? 6.0f : 4.8f) * scale,
                                     center_hl ? IM_COL32(255, 255, 255, 240) : IM_COL32(225, 228, 242, 200));
                fdl->AddCircle(center, (center_hl ? 8.5f : 7.2f) * scale, IM_COL32(18, 18, 22, 225), 0, 1.6f * scale);
            }
        }
    }
}
