#include "renderer/graphics.hpp"

#include "client/env/libs/drawing/drawing.hpp"
#include "client/env/libs/drawing/helpers/immediate.hpp"
#include "client/env/libs/luaui/luaui.hpp"
#include "core/diagnostics/log.hpp"
#include "core/features/feature_gates.hpp"
#include "core/scheduler/scheduler.hpp"
#include "renderer/render_chain.hpp"
#include "renderer/ui/ui.hpp"

#include <imgui/addons/imgui_notify.h>
#include <wincodec.h>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

// Splash audio: base64 WAV baked into the binary (see splash_audio.hpp).
#include "splash_audio.hpp"

#include <mmsystem.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>
#pragma comment(lib, "winmm.lib")

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

std::unique_ptr<module::core::graphics::c_graphics> graphics = std::make_unique<module::core::graphics::c_graphics>();

float module::core::graphics::c_graphics::dpi_scale = 1.0f;
bool module::core::graphics::c_graphics::show_ui = false;
int module::core::graphics::c_graphics::vsync_override = -1;

namespace
{
template <typename T> void release_probe_reference(T*& object)
{
    T* owned = object;
    object = nullptr;
    if (!owned)
        return;
    __try
    {
        owned->Release();
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}

bool acquire_render_device(IDXGISwapChain* swapchain, DXGI_SWAP_CHAIN_DESC& desc, ID3D11Device*& device,
                           ID3D11DeviceContext*& context)
{
    device = nullptr;
    context = nullptr;
    desc = {};
    bool acquired = false;
    // Keep SEH in this leaf helper; initialization owns C++ objects.
    __try
    {
        if (SUCCEEDED(swapchain->GetDesc(&desc)) && IsWindow(desc.OutputWindow) &&
            SUCCEEDED(swapchain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&device))) && device)
        {
            device->GetImmediateContext(&context);
            acquired = context != nullptr;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        acquired = false;
    }
    if (!acquired)
    {
        release_probe_reference(context);
        release_probe_reference(device);
    }
    return acquired;
}

// Decodes an image byte string (PNG, JPEG, BMP, GIF, ...) through WIC and
// uploads it as a D3D11 shader resource view for Drawing.Image objects.
void* upload_drawing_image(const void* data, size_t size, int* out_w, int* out_h)
{
    if (out_w)
        *out_w = 0;
    if (out_h)
        *out_h = 0;

    auto* renderer = module::core::graphics::graphics.get();
    if (!data || size == 0 || size > MAXDWORD || !renderer || !renderer->d3d11_device)
        return nullptr;

    const HRESULT com_result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool com_initialized = SUCCEEDED(com_result);

    IWICImagingFactory* factory = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;
    ID3D11Texture2D* texture = nullptr;
    ID3D11ShaderResourceView* view = nullptr;
    std::vector<BYTE> pixels;

    do
    {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
            break;
        if (FAILED(factory->CreateStream(&stream)))
            break;
        if (FAILED(stream->InitializeFromMemory(reinterpret_cast<BYTE*>(const_cast<void*>(data)),
                                                static_cast<DWORD>(size))))
            break;
        if (FAILED(factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder)))
            break;
        if (FAILED(decoder->GetFrame(0, &frame)))
            break;
        if (FAILED(factory->CreateFormatConverter(&converter)))
            break;
        if (FAILED(converter->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                         WICBitmapPaletteTypeCustom)))
            break;

        UINT width = 0;
        UINT height = 0;
        if (FAILED(converter->GetSize(&width, &height)) || width == 0 || height == 0 || width > 16384 || height > 16384)
            break;

        const UINT stride = width * 4;
        const UINT byte_count = stride * height;
        pixels.resize(byte_count);
        if (FAILED(converter->CopyPixels(nullptr, stride, byte_count, pixels.data())))
            break;

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA sub{};
        sub.pSysMem = pixels.data();
        sub.SysMemPitch = stride;

        if (FAILED(renderer->d3d11_device->CreateTexture2D(&desc, &sub, &texture)))
            break;
        if (FAILED(renderer->d3d11_device->CreateShaderResourceView(texture, nullptr, &view)))
            break;

        if (out_w)
            *out_w = static_cast<int>(width);
        if (out_h)
            *out_h = static_cast<int>(height);
    } while (false);

    if (texture)
        texture->Release();
    if (converter)
        converter->Release();
    if (frame)
        frame->Release();
    if (decoder)
        decoder->Release();
    if (stream)
        stream->Release();
    if (factory)
        factory->Release();
    if (com_initialized)
        CoUninitialize();

    return view;
}

void release_drawing_image(void* resource)
{
    if (resource)
        static_cast<ID3D11ShaderResourceView*>(resource)->Release();
}
} // namespace

ID3D11Device* module::core::graphics::c_graphics::get_device()
{
    return graphics->d3d11_device;
}

void module::core::graphics::c_graphics::initialize()
{
    if (is_initialized)
        return;

    detail::SwapChainCandidate candidate{};
    DXGI_SWAP_CHAIN_DESC desc{};
    ID3D11Device* acquired_device = nullptr;
    ID3D11DeviceContext* acquired_context = nullptr;
    bool ready = false;
    constexpr size_t maximum_attempts = 300;
    for (size_t attempt = 0; attempt < maximum_attempts; ++attempt)
    {
        const uintptr_t render_job = task_scheduler::GetJobByTypeName("RenderJob");
        if (detail::resolve_swapchain(render_job, candidate) &&
            acquire_render_device(candidate.swapchain, desc, acquired_device, acquired_context))
        {
            ready = true;
            break;
        }
        Sleep(100);
    }
    if (!ready)
    {
        LOGF("Graphics", "RenderJob swapchain was not ready after 30 seconds; initialization skipped");
        return;
    }
    swapchain = candidate.swapchain;
    window_handle = desc.OutputWindow;
    d3d11_device = acquired_device;
    d3d11_devicecontext = acquired_context;

    void** orig_vtable = candidate.vtable;
    constexpr size_t vtable_size = 18;

    static void** shadow_vtable = nullptr;
    if (!shadow_vtable)
    {
        shadow_vtable = new void*[vtable_size];
        memcpy(shadow_vtable, orig_vtable, sizeof(void*) * vtable_size);
    }

    org_present = reinterpret_cast<present_t>(orig_vtable[8]);
    shadow_vtable[8] = reinterpret_cast<void*>(&hk_present);

    org_resize_buffer = reinterpret_cast<resize_buffer_t>(orig_vtable[13]);
    shadow_vtable[13] = reinterpret_cast<void*>(&hk_resize_buffers);

    *reinterpret_cast<void***>(swapchain) = shadow_vtable;

    org_window_proc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(window_handle, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&hk_wndproc)));

    is_initialized = true;
    LOGF("Graphics", "Renderer initialized with the current RenderView offsets");
}

bool module::core::graphics::c_graphics::initialize_imgui()
{
    ImGui::CreateContext();

    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.ConfigDockingWithShift = false;
    io.ConfigDockingTransparentPayload = true;
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;

    HDC hdc = GetDC(window_handle);
    int dpi = GetDeviceCaps(hdc, LOGPIXELSX);
    ReleaseDC(window_handle, hdc);
    dpi_scale = dpi / 96.0f;

    if (!d3d11_rendertargetview)
    {
        ID3D11Texture2D* bb = nullptr;
        if (SUCCEEDED(swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb))))
        {
            d3d11_device->CreateRenderTargetView(bb, nullptr, &d3d11_rendertargetview);
            bb->Release();
        }
        else
            return false;
    }

    ImGui_ImplWin32_Init(window_handle);
    ImGui_ImplDX11_Init(d3d11_device, d3d11_devicecontext);

    // Real's menu draws with Segoe UI and merges Segoe UI Emoji over it, which
    // is what gives its labels the coloured icons; the editor uses Consolas.
    // Everything is loaded defensively so a machine without a font still runs
    // with the built-in bitmap font instead of asserting.
    static auto font_exists = [](const char* path) -> bool
    {
        const DWORD attributes = GetFileAttributesA(path);
        return attributes != INVALID_FILE_ATTRIBUTES;
    };

    static const ImWchar ui_ranges[] = {
        0x0020, 0x00FF, // basic latin + latin supplement
        0x0100, 0x024F, // latin extended
        0x0370, 0x03FF, // greek
        0x0400, 0x04FF, // cyrillic
        0x2000, 0x206F, // general punctuation
        0x20A0, 0x20CF, // currency
        0x2190, 0x21FF, // arrows
        0x2200, 0x22FF, // math
        0x2500, 0x257F, // box drawing
        0,
    };
    static const ImWchar icon_ranges[] = {
        0xE700,
        0xEC00, // Segoe MDL2 Assets private-use icon block
        0,
    };

    const float font_size = 15.5f * dpi_scale;

    ImFontConfig main_cfg;
    main_cfg.OversampleH = 3;
    main_cfg.OversampleV = 2;
    main_cfg.PixelSnapH = true;
    main_cfg.RasterizerMultiply = 1.12f;

    ImFont* ui_font = nullptr;
    if (font_exists("C:\\Windows\\Fonts\\seguisb.ttf"))
        ui_font = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\seguisb.ttf", font_size, &main_cfg, ui_ranges);
    else if (font_exists("C:\\Windows\\Fonts\\segoeui.ttf"))
        ui_font = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", font_size, &main_cfg, ui_ranges);

    if (!ui_font)
        ui_font = io.Fonts->AddFontDefault();

    if (font_exists("C:\\Windows\\Fonts\\segmdl2.ttf"))
    {
        ImFontConfig icon_cfg;
        icon_cfg.MergeMode = true;
        icon_cfg.OversampleH = 2;
        icon_cfg.OversampleV = 2;
        icon_cfg.PixelSnapH = true;
        io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segmdl2.ttf", font_size, &icon_cfg, icon_ranges);
    }

    ImFont* mono_font = nullptr;
    if (font_exists("C:\\Windows\\Fonts\\consola.ttf"))
    {
        ImFontConfig mono_cfg;
        mono_cfg.OversampleH = 3;
        mono_cfg.OversampleV = 2;
        mono_cfg.PixelSnapH = true;
        mono_font =
            io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\consola.ttf", 14.5f * dpi_scale, &mono_cfg, ui_ranges);
    }

    ImFont* bold_font = nullptr;
    if (font_exists("C:\\Windows\\Fonts\\segoeuib.ttf"))
    {
        ImFontConfig bold_cfg;
        bold_cfg.OversampleH = 3;
        bold_cfg.OversampleV = 2;
        bold_cfg.PixelSnapH = true;
        bold_cfg.RasterizerMultiply = 1.15f;
        bold_font =
            io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeuib.ttf", 16.0f * dpi_scale, &bold_cfg, ui_ranges);
    }

    // Appended last so the indices used by the rest of the UI remain stable.
    // Regular Segoe UI backs the "System" font and, as a substitute for the
    // unavailable IBM Plex Sans, "Plex" as well.
    ImFont* system_font = nullptr;
    if (font_exists("C:\\Windows\\Fonts\\segoeui.ttf"))
        system_font = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", font_size, &main_cfg, ui_ranges);

    io.Fonts->Build();

    // Hook the standard Drawing library up to the renderer. Drawing objects
    // use screen-space coordinates, matching Camera.ViewportSize, so no DPI
    // scaling is applied to their positions.
    Drawing::g_dpiScale = 1.0f;
    Drawing::g_UploadImageFn = &upload_drawing_image;
    Drawing::g_ReleaseImageFn = &release_drawing_image;
    ImFont* fallback_font = ui_font ? ui_font : (io.Fonts->Fonts.Size > 0 ? io.Fonts->Fonts[0] : nullptr);
    Drawing::g_Fonts[0] = fallback_font;
    Drawing::g_Fonts[1] = system_font ? system_font : fallback_font;
    Drawing::g_Fonts[2] = system_font ? system_font : fallback_font;
    Drawing::g_Fonts[3] = mono_font ? mono_font : fallback_font;
    (void)bold_font;

    ImGuiStyle& style = ImGui::GetStyle();

    // Neutral #121212 surfaces, hairline borders and small radii. Interactive
    // elements are white on dark instead of a coloured accent, which keeps the
    // menu reading like a desktop tool rather than a template.
    style.WindowPadding = ImVec2(16.0f, 12.0f);
    style.FramePadding = ImVec2(10.0f, 5.0f);
    style.CellPadding = ImVec2(8.0f, 4.0f);
    style.ItemSpacing = ImVec2(10.0f, 8.0f);
    style.ItemInnerSpacing = ImVec2(8.0f, 6.0f);
    style.IndentSpacing = 16.0f;
    style.ScrollbarSize = 9.0f;
    style.GrabMinSize = 9.0f;

    style.WindowRounding = 6.0f;
    style.ChildRounding = 5.0f;
    style.FrameRounding = 4.0f;
    style.PopupRounding = 6.0f;
    style.ScrollbarRounding = 6.0f;
    style.GrabRounding = 4.0f;
    style.TabRounding = 4.0f;

    style.WindowBorderSize = 1.0f;
    style.ChildBorderSize = 1.0f;
    style.PopupBorderSize = 1.0f;
    style.FrameBorderSize = 0.0f;

    style.Alpha = 1.0f;
    style.AntiAliasedLines = true;
    style.AntiAliasedFill = true;

    style.WindowTitleAlign = ImVec2(0.0f, 0.5f);

    ImVec4* colors = style.Colors;
    colors[ImGuiCol_Text] = ImVec4(0.949f, 0.957f, 0.973f, 1.00f);         // #f2f4f8
    colors[ImGuiCol_TextDisabled] = ImVec4(0.353f, 0.376f, 0.420f, 1.00f); // #5a606b
    colors[ImGuiCol_WindowBg] = ImVec4(0.000f, 0.000f, 0.000f, 1.00f);     // #000000
    colors[ImGuiCol_ChildBg] = ImVec4(0.000f, 0.000f, 0.000f, 1.00f);      // #000000
    colors[ImGuiCol_PopupBg] = ImVec4(0.039f, 0.039f, 0.047f, 1.00f);      // #0a0a0c
    colors[ImGuiCol_Border] = ImVec4(0.176f, 0.176f, 0.200f, 1.00f);       // #2d2d33
    colors[ImGuiCol_BorderShadow] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    colors[ImGuiCol_FrameBg] = ImVec4(0.031f, 0.031f, 0.039f, 1.00f);        // #08080a
    colors[ImGuiCol_FrameBgHovered] = ImVec4(0.078f, 0.078f, 0.090f, 1.00f); // #141417
    colors[ImGuiCol_FrameBgActive] = ImVec4(0.106f, 0.106f, 0.122f, 1.00f);  // #1b1b1f
    colors[ImGuiCol_TitleBg] = ImVec4(0.000f, 0.000f, 0.000f, 1.00f);
    colors[ImGuiCol_TitleBgActive] = ImVec4(0.000f, 0.000f, 0.000f, 1.00f);
    colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.000f, 0.000f, 0.000f, 1.00f);
    colors[ImGuiCol_MenuBarBg] = ImVec4(0.000f, 0.000f, 0.000f, 1.00f);
    colors[ImGuiCol_ScrollbarBg] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.176f, 0.176f, 0.200f, 1.00f);
    colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.26f, 0.26f, 0.30f, 1.00f);
    colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.35f, 0.35f, 0.40f, 1.00f);
    colors[ImGuiCol_CheckMark] = ImVec4(0.345f, 0.651f, 1.000f, 1.00f); // #58a6ff
    colors[ImGuiCol_SliderGrab] = ImVec4(0.345f, 0.651f, 1.000f, 1.00f);
    colors[ImGuiCol_SliderGrabActive] = ImVec4(0.50f, 0.74f, 1.00f, 1.00f);
    colors[ImGuiCol_Button] = ImVec4(0.031f, 0.031f, 0.039f, 1.00f);
    colors[ImGuiCol_ButtonHovered] = ImVec4(0.078f, 0.078f, 0.090f, 1.00f);
    colors[ImGuiCol_ButtonActive] = ImVec4(0.106f, 0.106f, 0.122f, 1.00f);
    colors[ImGuiCol_Header] = ImVec4(0.078f, 0.078f, 0.090f, 1.00f);
    colors[ImGuiCol_HeaderHovered] = ImVec4(0.106f, 0.106f, 0.122f, 1.00f);
    colors[ImGuiCol_HeaderActive] = ImVec4(0.14f, 0.14f, 0.16f, 1.00f);
    colors[ImGuiCol_Separator] = ImVec4(0.118f, 0.118f, 0.133f, 1.00f); // #1e1e22
    colors[ImGuiCol_SeparatorHovered] = ImVec4(1.00f, 1.00f, 1.00f, 0.16f);
    colors[ImGuiCol_SeparatorActive] = ImVec4(1.00f, 1.00f, 1.00f, 0.24f);
    colors[ImGuiCol_ResizeGrip] = ImVec4(1.00f, 1.00f, 1.00f, 0.00f);
    colors[ImGuiCol_ResizeGripHovered] = ImVec4(1.00f, 1.00f, 1.00f, 0.12f);
    colors[ImGuiCol_ResizeGripActive] = ImVec4(1.00f, 1.00f, 1.00f, 0.20f);
    colors[ImGuiCol_Tab] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    colors[ImGuiCol_TabHovered] = ImVec4(1.00f, 1.00f, 1.00f, 0.08f);
    colors[ImGuiCol_TabActive] = ImVec4(1.00f, 1.00f, 1.00f, 0.10f);
    colors[ImGuiCol_TabUnfocused] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    colors[ImGuiCol_TabUnfocusedActive] = ImVec4(1.00f, 1.00f, 1.00f, 0.06f);
    colors[ImGuiCol_PlotLines] = ImVec4(0.85f, 0.85f, 0.86f, 1.00f);
    colors[ImGuiCol_PlotLinesHovered] = ImVec4(1.00f, 1.00f, 1.00f, 1.00f);
    colors[ImGuiCol_PlotHistogram] = ImVec4(0.75f, 0.75f, 0.77f, 1.00f);
    colors[ImGuiCol_PlotHistogramHovered] = ImVec4(0.92f, 0.92f, 0.93f, 1.00f);
    colors[ImGuiCol_TableHeaderBg] = ImVec4(1.00f, 1.00f, 1.00f, 0.04f);
    colors[ImGuiCol_TableBorderStrong] = ImVec4(1.00f, 1.00f, 1.00f, 0.12f);
    colors[ImGuiCol_TableBorderLight] = ImVec4(1.00f, 1.00f, 1.00f, 0.06f);
    colors[ImGuiCol_TableRowBg] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    colors[ImGuiCol_TableRowBgAlt] = ImVec4(1.00f, 1.00f, 1.00f, 0.03f);
    colors[ImGuiCol_TextSelectedBg] = ImVec4(1.00f, 1.00f, 1.00f, 0.16f);
    colors[ImGuiCol_DragDropTarget] = ImVec4(0.95f, 0.95f, 0.96f, 0.90f);
    colors[ImGuiCol_NavHighlight] = ImVec4(1.00f, 1.00f, 1.00f, 0.24f);
    colors[ImGuiCol_NavWindowingHighlight] = ImVec4(1.00f, 1.00f, 1.00f, 0.70f);
    colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.05f, 0.05f, 0.05f, 0.40f);
    colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.05f, 0.05f, 0.05f, 0.55f);

    style.ScaleAllSizes(dpi_scale);

    // Upload the Hugeicons atlas once. Every icon in the menu comes from this
    // single immutable texture, so the UI no longer depends on which icon font
    // happens to be installed on the machine.
    {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = (UINT)ui::icon_atlas_width;
        desc.Height = (UINT)ui::icon_atlas_height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA data{};
        data.pSysMem = ui::icon_atlas_rgba;
        data.SysMemPitch = (UINT)ui::icon_atlas_width * 4;

        ID3D11Texture2D* texture = nullptr;
        if (SUCCEEDED(d3d11_device->CreateTexture2D(&desc, &data, &texture)))
        {
            ID3D11ShaderResourceView* view = nullptr;
            if (SUCCEEDED(d3d11_device->CreateShaderResourceView(texture, nullptr, &view)))
                ui::c_ui::icon_atlas = view;
            texture->Release();
        }
    }

    ui::c_ui::initialize();

    return true;
}

// ─── Splash audio decode ─────────────────────────────────────────────────────
// Decodes the embedded base64 blob into raw WAV bytes once, on first use.
namespace
{
inline const unsigned char* b64_decode_table()
{
    static unsigned char table[256];
    static bool built = false;
    if (!built)
    {
        for (int i = 0; i < 256; ++i)
            table[i] = 0xFF;
        const char* alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; ++i)
            table[static_cast<unsigned char>(alphabet[i])] = static_cast<unsigned char>(i);
        built = true;
    }
    return table;
}

std::vector<unsigned char> decode_splash_wav()
{
    const unsigned char* table = b64_decode_table();
    std::string joined;
    joined.reserve(kSplashWavChunkCount * 12001);
    for (size_t chunk = 0; chunk < kSplashWavChunkCount; ++chunk)
        joined.append(kSplashWavChunks[chunk]);
    const char* src = joined.c_str();
    const size_t src_len = joined.size();

    std::vector<unsigned char> out;
    out.reserve(kSplashWavRawSize);

    unsigned int buffer = 0;
    int bits_collected = 0;

    for (size_t i = 0; i < src_len; ++i)
    {
        const unsigned char c = static_cast<unsigned char>(src[i]);
        if (c == '=' || c == '\0')
            break;
        const unsigned char val = table[c];
        if (val == 0xFF)
            continue; // skip any stray whitespace/newlines, just in case

        buffer = (buffer << 6) | val;
        bits_collected += 6;
        if (bits_collected >= 8)
        {
            bits_collected -= 8;
            out.push_back(static_cast<unsigned char>((buffer >> bits_collected) & 0xFF));
        }
    }

    return out;
}
} // namespace

// ─── Shooting star data ──────────────────────────────────────────────────────
// Fixed pool initialized once; zero per-frame heap traffic.
namespace
{
constexpr int kStarCount = 28;

struct ShootingStar
{
    float x, y;       // normalized [0,1] start pos (re-mapped to screen each frame)
    float dx, dy;     // velocity in normalized units per second
    float length;     // trail length in normalized screen-width units
    float speed;      // scalar multiplier
    float phase;      // stagger offset so they don't all start at once (seconds)
    float brightness; // base brightness [0.6, 1.0]
};

static ShootingStar s_stars[kStarCount];
static bool s_stars_init = false;

// Tiny deterministic LCG — no stdlib rand, no seeding needed.
inline float lcg_next(unsigned& s)
{
    s = s * 1664525u + 1013904223u;
    return static_cast<float>(s >> 8) / static_cast<float>(0x00FFFFFFu);
}

void init_stars()
{
    unsigned seed = 0xDEADBEEFu;
    for (int i = 0; i < kStarCount; ++i)
    {
        ShootingStar& st = s_stars[i];
        // Spawn anywhere across the full viewport width, top 60% vertically.
        st.x = lcg_next(seed);
        st.y = lcg_next(seed) * 0.6f;
        // Angle: mostly rightward and slightly downward (classic meteor streak).
        const float angle = 0.18f + lcg_next(seed) * 0.22f; // radians [~10°..~23°]
        const float spd = 0.28f + lcg_next(seed) * 0.38f;   // normalized/s
        st.dx = cosf(angle) * spd;
        st.dy = sinf(angle) * spd;
        st.length = 0.06f + lcg_next(seed) * 0.10f;
        st.speed = 1.0f;
        st.phase = lcg_next(seed) * 4.5f; // spread over the first 4.5 s
        st.brightness = 0.60f + lcg_next(seed) * 0.40f;
    }
    s_stars_init = true;
}
} // namespace

HRESULT WINAPI module::core::graphics::c_graphics::hk_present(IDXGISwapChain* swapchain, UINT sync, UINT flags)
{
    static std::once_flag imgui_init;
    // The whole ImGui frame reads the font atlas (NewFrame, text draw commands,
    // texture upload); DrawFont.Register mutates it under the exclusive side.
    std::shared_lock<std::shared_mutex> fontLock(Drawing::g_fontMutex);
    std::call_once(imgui_init, []() { graphics->is_imgui_initialized = graphics->initialize_imgui(); });
    if (!graphics->is_imgui_initialized)
    {
        fontLock.unlock();
        return graphics->org_present(swapchain, sync, flags);
    }

    if (!graphics->d3d11_rendertargetview)
    {
        ID3D11Texture2D* bb = nullptr;
        if (SUCCEEDED(swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb))))
        {
            graphics->d3d11_device->CreateRenderTargetView(bb, nullptr, &graphics->d3d11_rendertargetview);
            bb->Release();
        }
    }

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    {
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        Luaui::note_frame(mouse.x, mouse.y);
        ui::snapshot_lua_frame_state();
    }

    // Toasts queued by game-thread code are inserted here, the only thread
    // that touches ImGui.
    ui::c_ui::flush_toasts();

    Drawing::RenderAll(ImGui::GetBackgroundDrawList());
    DrawingImmediate::RenderOverlay();

    if (!FeatureGates::InternalUI())
        show_ui = false;

    if (show_ui)
        ui::c_ui::draw();

    // Lua-created windows are independent of the main panel and stay up
    // while the internal UI feature is enabled.
    if (FeatureGates::InternalUI())
        ui::c_ui::draw_lua_ui();

    // Sync focus transitions even when show_ui is toggled from inside ui.cpp (e.g. close/hide button).
    static bool last_show_ui = false;
    if (show_ui != last_show_ui && graphics->org_window_proc && graphics->window_handle)
    {
        last_show_ui = show_ui;
        if (show_ui)
            CallWindowProc(graphics->org_window_proc, graphics->window_handle, WM_KILLFOCUS, 0, 0);
        else
            CallWindowProc(graphics->org_window_proc, graphics->window_handle, WM_SETFOCUS, 0, 0);
    }

    ImGui::RenderNotifications();

    // ─── Welcome splash with shooting stars ──────────────────────────────────
    // Total duration: 5 s.  Fade-in: 0.4 s.  Hold: 3.6 s.  Fade-out: 1.0 s.
    // Stars are pre-baked into s_stars[] so there's no allocation each frame.
    {
        constexpr float kDuration = 5.0f;
        constexpr float kFadeIn = 0.40f;
        constexpr float kFadeOut = 1.00f;

        static bool splashDone = false;
        static double splashStart = -1.0;

        if (!splashDone)
        {
            if (splashStart < 0.0)
            {
                splashStart = ImGui::GetTime();
                if (!s_stars_init)
                    init_stars();
                // Decode the embedded base64 blob into raw WAV bytes once
                // and play it straight from that memory buffer. Nothing
                // touches disk and there's no project/resource-compiler
                // config required — just this one header.
                // The buffer is kept alive for the process lifetime (it's
                // static) because PlaySound(SND_MEMORY) does not copy the
                // data internally; the caller's memory must stay valid for
                // as long as playback can still be using it.
                static std::vector<unsigned char> s_splash_wav_bytes = decode_splash_wav();
                if (s_splash_wav_bytes.empty())
                {
                    LOGF("Graphics", "Splash audio: base64 decode produced 0 bytes");
                }
                else
                {
                    BOOL played = PlaySoundA(reinterpret_cast<LPCSTR>(s_splash_wav_bytes.data()), nullptr,
                                             SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
                    LOGF("Graphics", "Splash audio: PlaySoundA(%zu bytes) -> %s (gle=%lu)", s_splash_wav_bytes.size(),
                         played ? "ok" : "FAILED", GetLastError());
                }
            }

            const float elapsed = static_cast<float>(ImGui::GetTime() - splashStart);

            if (elapsed >= kDuration)
            {
                splashDone = true;
            }
            else
            {
                // Smooth-step alpha — no jitter on entry, clean ease on exit.
                const float fadeIn = std::clamp(elapsed / kFadeIn, 0.0f, 1.0f);
                const float fadeOut = std::clamp((kDuration - elapsed) / kFadeOut, 0.0f, 1.0f);
                const float tIn = fadeIn * fadeIn * (3.0f - 2.0f * fadeIn);
                const float tOut = fadeOut * fadeOut * (3.0f - 2.0f * fadeOut);
                const float alpha = tIn * tOut;

                ImGuiViewport* vp = ImGui::GetMainViewport();
                const ImVec2 vMin = vp->Pos;
                const float vW = vp->Size.x;
                const float vH = vp->Size.y;
                ImDrawList* dl = ImGui::GetForegroundDrawList(vp);

                dl->PushClipRect(vMin, ImVec2(vMin.x + vW, vMin.y + vH), true);

                // Dark overlay — lighter than before so stars pop through.
                dl->AddRectFilled(vMin, ImVec2(vMin.x + vW, vMin.y + vH),
                                  IM_COL32(0, 0, 0, static_cast<int>(140.0f * alpha)));

                // ── Shooting stars ────────────────────────────────────────────
                // Each star has a phase offset; it only appears once its phase
                // has elapsed and disappears when it exits the viewport.
                for (int i = 0; i < kStarCount; ++i)
                {
                    const ShootingStar& st = s_stars[i];
                    const float t = elapsed - st.phase;
                    if (t <= 0.0f)
                        continue;

                    // Position in normalized [0,1] space, then mapped to pixels.
                    const float nx = st.x + st.dx * t;
                    const float ny = st.y + st.dy * t;

                    // Skip once fully off-screen (right or bottom edge).
                    if (nx > 1.3f || ny > 1.1f)
                        continue;

                    const float px = vMin.x + nx * vW;
                    const float py = vMin.y + ny * vH;

                    // Trail end (behind the head).
                    const float tx = px - st.dx * st.length * vW;
                    const float ty = py - st.dy * st.length * vW;

                    // Per-star brightness modulated by global alpha.
                    const int headA = static_cast<int>(255.0f * alpha * st.brightness);
                    const int tailA = 0;

                    // Thin white gradient line — head bright, tail transparent.
                    dl->AddLine(ImVec2(tx, ty), ImVec2(px, py), IM_COL32(220, 230, 255, tailA));
                    // Split into two segments so we get a gradient effect with
                    // only the primitives ImDrawList exposes cheaply.
                    const float mx = (tx + px) * 0.5f;
                    const float my = (ty + py) * 0.5f;
                    dl->AddLine(ImVec2(tx, ty), ImVec2(mx, my),
                                IM_COL32(200, 215, 255, static_cast<int>(headA * 0.3f)));
                    dl->AddLine(ImVec2(mx, my), ImVec2(px, py), IM_COL32(220, 235, 255, headA));

                    // Bright head dot.
                    dl->AddCircleFilled(ImVec2(px, py), 1.5f, IM_COL32(240, 248, 255, headA));
                }

                // ── Title text ────────────────────────────────────────────────
                const char* text = "Welcome To SherSploitt";
                ImFont* font = ImGui::GetFont();
                float fontSize = 28.0f * dpi_scale;
                ImVec2 textSize = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, text);

                if (textSize.x > vW - 40.0f && textSize.x > 0.0f)
                {
                    fontSize *= (std::max)(0.1f, (vW - 40.0f) / textSize.x);
                    textSize = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, text);
                }

                // Slight upward drift on entry (settles at center).
                const float drift = (1.0f - tIn) * 14.0f * dpi_scale;
                const ImVec2 pos(vMin.x + (vW - textSize.x) * 0.5f, vMin.y + (vH - textSize.y) * 0.5f - drift);

                // Soft shadow for readability over the stars.
                dl->AddText(font, fontSize, ImVec2(pos.x + 2.0f, pos.y + 2.0f),
                            IM_COL32(0, 0, 0, static_cast<int>(180.0f * alpha)), text);

                dl->AddText(font, fontSize, pos, IM_COL32(240, 245, 255, static_cast<int>(255.0f * alpha)), text);

                dl->PopClipRect();
            }
        }
    }
    // ─────────────────────────────────────────────────────────────────────────

    ImGui::Render();
    graphics->d3d11_devicecontext->OMSetRenderTargets(1, &graphics->d3d11_rendertargetview, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

    fontLock.unlock();
    if (c_graphics::vsync_override >= 0)
        sync = static_cast<UINT>(c_graphics::vsync_override);
    return graphics->org_present(swapchain, sync, flags);
}

HRESULT WINAPI module::core::graphics::c_graphics::hk_resize_buffers(IDXGISwapChain* swapchain, UINT buffer_count,
                                                                     UINT width, UINT height, DXGI_FORMAT fmt,
                                                                     UINT flags)
{
    graphics->safe_release(graphics->d3d11_rendertargetview);
    return graphics->org_resize_buffer(swapchain, buffer_count, width, height, fmt, flags);
}

namespace
{
void release_held_game_inputs(HWND hwnd, WNDPROC org_proc)
{
    if (!org_proc)
        return;

    for (UINT vk = 0x08; vk < 0xFF; ++vk)
    {
        if (vk == VK_INSERT || vk == VK_END || vk == VK_F2)
            continue;
        if (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000)
        {
            const UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
            const LPARAM up_lparam = static_cast<LPARAM>(1u | ((sc & 0xFFu) << 16) | (1u << 30) | (1u << 31));
            CallWindowProc(org_proc, hwnd, WM_KEYUP, vk, up_lparam);
        }
    }

    if (GetAsyncKeyState(VK_LBUTTON) & 0x8000)
        CallWindowProc(org_proc, hwnd, WM_LBUTTONUP, 0, 0);
    if (GetAsyncKeyState(VK_RBUTTON) & 0x8000)
        CallWindowProc(org_proc, hwnd, WM_RBUTTONUP, 0, 0);
    if (GetAsyncKeyState(VK_MBUTTON) & 0x8000)
        CallWindowProc(org_proc, hwnd, WM_MBUTTONUP, 0, 0);

    // Flush Roblox's internal UserInputService / RawInput held-key state immediately.
    CallWindowProc(org_proc, hwnd, WM_KILLFOCUS, 0, 0);
}
} // namespace

LRESULT CALLBACK module::core::graphics::c_graphics::hk_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    if (msg == WM_KEYDOWN)
    {
        if ((wparam == VK_INSERT || wparam == VK_END || wparam == VK_F2) && FeatureGates::InternalUI())
        {
            show_ui = !show_ui;
            if (show_ui)
                release_held_game_inputs(hwnd, graphics->org_window_proc);
            else if (graphics->org_window_proc)
                CallWindowProc(graphics->org_window_proc, hwnd, WM_SETFOCUS, 0, 0);
            return true;
        }
    }

    if (msg == WM_DPICHANGED)
    {
        dpi_scale = LOWORD(wparam) / 96.0f;
    }

    if (show_ui && ImGui::GetCurrentContext())
    {
        ImGui_ImplWin32_WndProcHandler(hwnd, msg, wparam, lparam);

        switch (msg)
        {
        case WM_KEYDOWN:
            // F9 is Roblox's developer console. The panel has no binding on it,
            // so swallow it here and the console never opens while the panel is up.
            if (wparam == VK_F9)
                break;
            return true;
        case WM_SYSKEYDOWN:
        case WM_CHAR:
        case WM_DEADCHAR:
        case WM_SYSCHAR:
        case WM_INPUT:
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONDBLCLK:
        case WM_XBUTTONDOWN:
        case WM_XBUTTONDBLCLK:
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
            return true;
        // Let WM_KEYUP / WM_SYSKEYUP / mouse-up messages pass through so Roblox
        // never gets stuck thinking a key or button is still held down.
        default:
            break;
        }
    }

    return CallWindowProc(graphics->org_window_proc, hwnd, msg, wparam, lparam);
}