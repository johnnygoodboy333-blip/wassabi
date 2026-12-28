#pragma once

#include "core/globals.hpp"
#include "renderer/ui/orion_mark.hpp"
#include "renderer/ui/roblox_icons.hpp"
#include "renderer/ui/solar_icons.hpp"

#include <imgui/addons/TextEditor.h>
#include <imgui/imgui.h>
#include <lstate.h>
#include <lualib.h>

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct lua_State;

namespace module::core::graphics::ui
{
struct ui_instruction_t
{
    enum Type
    {
        NONE,
        TEXT,
        BUTTON,
        CHECKBOX,
        INPUT,
        SLIDER,
        LISTBOX,
        COMBO,
        COLOR_PICKER,
        PROGRESS_BAR,
        SEPARATOR,
        SAME_LINE,
        SPACING,
        TREE_NODE,
        TOOLTIP,
        COLUMNS,
        NEXT_COLUMN,
        TABBAR,
        TABITEM,
        SELECTABLE,
        RADIO,
        PLOT_LINES,
        PLOT_HISTOGRAM,
        PUSH_FONT,
        POP_FONT,
        PUSH_STYLE_COLOR,
        POP_STYLE_COLOR,
        BEGIN_CHILD,
        END_CHILD,
        SET_WINDOW_SIZE,
        SET_WINDOW_POS,
        PUSH_ITEM_WIDTH,
        POP_ITEM_WIDTH,
        SET_NEXT_ITEM_WIDTH,
        BEGIN_MENU_BAR,
        END_MENU_BAR,
        BEGIN_MENU,
        END_MENU,
        MENU_ITEM,
        BEGIN_TABLE,
        END_TABLE,
        TABLE_NEXT_ROW,
        TABLE_NEXT_COLUMN,
        TABLE_SETUP_COLUMN,
        TABLE_HEADERS_ROW,
        OPEN_POPUP,
        BEGIN_POPUP,
        END_POPUP,
        CLOSE_CURRENT_POPUP,
        PUSH_STYLE_VAR,
        POP_STYLE_VAR,
        SET_WINDOW_COLLAPSED,
        SET_WINDOW_FOCUS,
        SET_WINDOW_BG_ALPHA,
        PUSH_TEXT_WRAP,
        POP_TEXT_WRAP,
        KEYBOARD_FOCUS,
        DRAG_FLOAT,
        DRAG_INT,
        INPUT_FLOAT,
        INPUT_INT,
        BEGIN_POPUP_MODAL,
        BEGIN_MAIN_MENU_BAR,
        END_MAIN_MENU_BAR,
        STYLE_COLORS,
        INDENT,
        UNINDENT,
        SET_NEXT_ITEM_OPEN,
        SET_SCROLL_HERE_Y,
        SET_ITEM_DEFAULT_FOCUS,
        SET_CURSOR_POS,
        SET_SCROLL_X,
        SET_SCROLL_Y,
        IMAGE,
        IMAGE_BUTTON,
        SMALL_BUTTON,
        ARROW_BUTTON,
        INVISIBLE_BUTTON,
        SEPARATOR_TEXT,
        BEGIN_GROUP,
        END_GROUP,
        BEGIN_LIST_BOX,
        END_LIST_BOX,
        BEGIN_TOOLTIP,
        END_TOOLTIP,
        SET_WINDOW_CONTENT_SIZE,
        SET_ITEM_ALLOW_OVERLAP,
        COLOR_BUTTON,
        GET_ID,
        TEXT_EX,
        BEGIN_POPUP_CONTEXT,
        BEGIN_COMBO,
        END_COMBO,
        PUSH_ITEM_FLAG,
        POP_ITEM_FLAG,
        SET_MOUSE_CURSOR,
        TEXT_COLORED,
        TEXT_WRAPPED,
        TEXT_DISABLED,
        BULLET,
        BULLET_TEXT,
        PUSH_CLIP_RECT,
        POP_CLIP_RECT,
        SET_SCROLL_HERE_X,
        PUSH_ALLOW_KEYBOARD_FOCUS,
        POP_ALLOW_KEYBOARD_FOCUS,
        TABLE_SET_COLUMN_INDEX,
        TABLE_SETUP_SCROLL_FREEZE,
        SET_WINDOW_SIZE_CONSTRAINTS,
        TAB_ITEM_BUTTON,
        SET_ITEM_TOOLTIP,
        TABLE_SET_BG_COLOR,
        TABLE_SET_COLUMN_ENABLED,
        TABLE_HEADER,
        TABLE_NEXT_ROW_FLAGS,
        SET_CURSOR_SCREEN_POS,
        OPEN_POPUP_ON_ITEM_CLICK,
        SET_TAB_ITEM_CLOSED,
        INPUT_MULTILINE,
        INPUT_WITH_HINT,
        GET_STYLE_COLOR,
        BEGIN_DRAG_SOURCE,
        END_DRAG_SOURCE,
        SET_DRAG_PAYLOAD,
        BEGIN_DRAG_TARGET,
        END_DRAG_TARGET,
        ACCEPT_DRAG_PAYLOAD,
        DOCK_SPACE,
        ALIGN_TEXT,
        SLIDER_ANGLE,
        CALC_TEXT_SIZE,
        DRAW_CIRCLE,
        DRAW_CIRCLE_FILLED,
        DRAW_LINE,
        DRAW_RECT,
        DRAW_RECT_FILLED,
        DRAW_TEXT,
        COLOR_EDIT3,
        COLOR_PICKER3,
        TREE_NODE_EX,
        SET_NEXT_WINDOW_SCROLL,
        BEGIN_TOOLTIP_EX,
        BUTTON_EX,
        ARROW_BUTTON_EX,
        TREE_NODE_BEGIN,
        TREE_NODE_END
    };
    Type type = NONE;
    std::string ui_title;
    std::string parent_tabbar;
    std::string text_title;
    std::string text_content;
    std::string button_title;
    int button_callback = -2;
    std::string checkbox_title;
    bool checkbox_value = false;
    int checkbox_callback = -2;
    std::string input_title;
    std::string input_text;
    int input_callback = -2;
    std::string slider_title;
    float slider_value = 0.f;
    float slider_min = 0.f;
    float slider_max = 1.f;
    bool slider_int = false;
    int slider_callback = -2;
    std::string listbox_title;
    std::vector<std::string> items;
    int current_item = 1;
    int listbox_callback = -2;
    std::string combo_title;
    int combo_callback = -2;
    float color[4] = {1.f, 1.f, 1.f, 1.f};
    int color_callback = -2;
    float progress_value = 0.f;
    std::string treename_title;
    int treenode_callback = -2;
    std::string tooltip_text;
    int columns_count = 1;
    std::string tabbar_title;
    std::string tabitem_title;
    std::string selectable_title;
    bool selectable_selected = false;
    int selectable_callback = -2;
    int selectable_flags = 0;
    std::string radio_title;
    bool radio_selected = false;
    int radio_callback = -2;
    std::string plot_title;
    std::vector<float> plot_values;
    float plot_min = 0.f;
    float plot_max = 0.f;
    int font_index = 0;
    void* font_ptr = nullptr;
    int style_index = 0;
    float style_color[4] = {1.f, 1.f, 1.f, 1.f};
    int pop_count = 1;
    std::string child_id;
    float child_size[2] = {0.f, 0.f};
    int child_flags = 0;
    bool child_border = false;
    float window_size[2] = {0.f, 0.f};
    float window_pos[2] = {0.f, 0.f};
    float window_pivot[2] = {0.f, 0.f};
    int window_cond = 0;
    float item_width = 0.f;
    std::string menu_title;
    std::string table_id;
    int table_columns = 1;
    int table_flags = 0;
    std::string column_name;
    int style_var_index = 0;
    float style_var_value = 0.f;
    float style_var_vec[2] = {0.f, 0.f};
    bool style_var_is_vec = false;
    bool window_flag = false;
    float float_value = 0.f;
    std::string font_name;
    int texture_ref = -2;
    float image_size[2] = {0.f, 0.f};
    float uv0[2] = {0.f, 0.f};
    float uv1[2] = {1.f, 1.f};
    float tint[4] = {1.f, 1.f, 1.f, 1.f};
    float border[4] = {0.f, 0.f, 0.f, 0.f};
};

extern std::deque<ui_instruction_t> ui_queue;
// Enqueue from the Lua thread, drain from the render thread.
extern std::mutex ui_queue_mutex;

// Per-frame ImGui state snapshotted by the render thread for the Lua-side
// queries (ImGui.IsKeyDown & friends). Values are one frame old by design:
// the Lua thread can never touch the live ImGui context.
void snapshot_lua_frame_state();
void snapshot_lua_window_state();
bool lua_key_down(int key);
bool lua_key_pressed(int key);
bool lua_key_released(int key);
bool lua_key_repeated(int key);
// kind: 0 down, 1 clicked, 2 released, 3 double-clicked, 4 dragging.
bool lua_mouse_state(int kind, int button);
bool lua_popup_open(const char* name);
uint32_t lua_get_id(const char* name);
bool lua_style_color(int index, float& r, float& g, float& b, float& a);
bool lua_text_size(const char* text, float& x, float& y);
// Last-frame drag/drop state. `key` is the window for source/target open
// flags, or the payload type for accepted data.
bool lua_drag_source_open(const char* window);
bool lua_drag_target_open(const char* window);
bool lua_accept_payload(const char* type, char* out, size_t outSize);
bool lua_item_hovered(const char* window, int ordinal);
int lua_table_column_count(const char* window);
int lua_table_column_index(const char* window);
int lua_table_row_index(const char* window);
// Returns the 1-based column name length, or 0 when absent. The name is
// copied into out (NUL-terminated) so no locked pointer escapes.
int lua_table_column_name(const char* window, int column, char* out, size_t outSize);
// Last-frame layout state for the Lua queries.
bool lua_window_focused(const char* window);
bool lua_window_hovered(const char* window);
bool lua_window_appearing(const char* window);
bool lua_window_collapsed(const char* window);
int lua_mouse_cursor();
int lua_table_column_flags(const char* window, int column);
void lua_item_rect(const char* window, int ordinal, float& minX, float& minY, float& maxX, float& maxY);
// which: 0 hover, 1 active, 2 clicked, 3 edited, 4 focused, 5 visible.
int lua_item_flag(const char* window, int ordinal, int which);
bool lua_any_item(int which); // 0 hovered, 1 active, 2 focused
void lua_frame_metrics(float& frameHeight, float& frameHeightSpacing, float& textLineSpacing);
void lua_window_metrics(float& contentMaxX, float& contentMaxY, float& cursorStartX, float& cursorStartY,
                        float& scrollMaxX, float& scrollMaxY);
float lua_font_size();
float lua_text_line_height();
// Set by the Lua UI library: resolves a texture userdata reference to an
// ImTextureID. The renderer never knows the texture object itself.
using TextureResolverFn = void* (*)(lua_State*, int);
extern TextureResolverFn resolve_texture_ref;
void lua_window_pos(float& x, float& y);
void lua_window_size(float& w, float& h);
void lua_scroll_pos(float& x, float& y);
void lua_content_avail(float& x, float& y);
void lua_cursor_pos(float& x, float& y);
void lua_cursor_screen_pos(float& x, float& y);

struct editor_tab_t
{
    std::string name;
    TextEditor editor;
    editor_tab_t(const std::string& n = ("tab")) : name(n) {}
};

// Creates Scripts/ inside the shared Orion data folder and seeds any missing
// built-in scripts there. Existing files are left untouched so edits persist.
void ensure_builtin_scripts();

class c_ui
{
  public:
    static std::vector<editor_tab_t> editor_tabs;
    static int active_tab;
    static int tab_counter;
    static int current_script;
    // Eased opacity of the main panel (0 hidden .. 1 fully visible), read by
    // the renderer to fade the whole overlay in and out.
    static float ui_alpha;
    // Floating properties/script windows are independent of the main panel:
    // they stay alive while the internal UI is hidden.
    static bool has_persistent_overlay();
    // True while a Lua script has queued ImGui instructions to replay.
    static bool has_lua_ui_windows();
    static bool floating_window_focused();

    static void fire_callback_void(int ref);
    static void fire_callback_bool(int ref, bool val);
    static void fire_callback_float(int ref, float val);
    static void fire_callback_str(int ref, const std::string& val);
    static void fire_callback_int(int ref, int val);
    static void fire_callback_color(int ref, float r, float g, float b, float a);

    // A callback is queued by the render thread and run by the game thread:
    // the Lua state is single-threaded and must never be entered from Present.
    static void queue_callback(std::function<void(lua_State*)> callback);
    static void run_pending_callbacks(lua_State* L);

    // Toasts are queued from any thread and inserted by the render thread,
    // which is the only thread allowed to touch ImGui.
    static void queue_toast(const std::string& title, const std::string& content);
    static void flush_toasts();

    static void add_tab(const std::string& name = (""), const std::string& content = (""));
    static void close_tab(int index);
    static void initialize();
    static void draw();
    static void draw_lua_ui();

    // D3D11 shader resource view of the blurred game back buffer (quarter-res),
    // filled each frame by hk_present while the main panel is visible/fading.
    static inline void* backdrop_blur_texture = nullptr;
    // D3D11 shader resource view of the LocalPlayer's Roblox headshot (loaded
    // asynchronously via thumbnails.roblox.com).
    static inline void* localplayer_avatar_texture = nullptr;
    // Re-applies palette, ImGuiStyle and Monaco theme after a theme change.
    static void apply_blaze_style();
    // Screen-space rect + DPI scale of the main panel, published each frame for
    // Lua layout queries. Notifications never anchor to this panel; they always
    // sit at the bottom-left of the game viewport.
    static inline ImVec2 window_pos = ImVec2(0.0f, 0.0f);
    static inline ImVec2 window_size = ImVec2(0.0f, 0.0f);
    static inline float ui_dpi_scale = 1.0f;
    // D3D11 shader resource view of the Solar icon atlas, filled in by the
    // renderer once the device exists.
    static inline void* icon_atlas = nullptr;
    // D3D11 shader resource view of the Roblox class-icon atlas (Explorer rows).
    static inline void* explorer_icon_atlas = nullptr;
    // D3D11 shader resource view of the hi-res Orion mark (About header).
    static inline void* orion_mark_atlas = nullptr;
    static inline void* planet_bg_texture = nullptr;
};

inline std::unique_ptr<c_ui> ui = std::make_unique<c_ui>();

// ----- External UI (OrionUI) integration -----------------------------------
// When the module is injected from the external WebUI, the internal main panel
// stays hidden (notifications and the explorer tool overlay keep rendering).
bool IsExternalUIMode();
void SetExternalUIMode(bool enabled);

// Explorer world-editing tools driven by the external UI:
// tool: 0 = select, 1 = move, 2 = rotate, 3 = scale, 4 = none.
void ExternalToolSet(int tool, const std::vector<std::string>& path_parts, const std::vector<int>& child_indices = {});
struct external_tool_state_t
{
    int tool = 4;
    bool has_target = false;
    bool on_screen = false;
    bool picked = false;
    uint64_t pick_serial = 0;
    std::string picked_full_name;
    std::string selected;
};
external_tool_state_t ExternalToolGet();
} // namespace module::core::graphics::ui
