#include "renderer/graphics.hpp"

#include "client/env/libs/drawing/drawing.hpp"
#include "client/env/libs/drawing/helpers/immediate.hpp"
#include "client/env/libs/luaui/luaui.hpp"
#include "core/diagnostics/log.hpp"
#include "core/features/feature_gates.hpp"
#include "core/scheduler/scheduler.hpp"
#include "renderer/render_chain.hpp"
#include "renderer/ui/blaze_theme.hpp"
#include "renderer/ui/planet_bg.hpp"
#include "renderer/ui/poppins_fonts.hpp"
#include "renderer/ui/ui.hpp"

#include <d3dcompiler.h>
#include <imgui/addons/imgui_notify.h>
#include <intrin.h>
#include <tlhelp32.h>
#include <wincodec.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "d3dcompiler.lib")

// Entry sound: assets/Entry.mp3 baked into the binary (see entry_audio.hpp).
#include "entry_audio.hpp"

#include <mfapi.h>
#include <mfplay.h>
#include <objbase.h>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfplay.lib")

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
std::atomic<bool> module::core::graphics::c_graphics::capturing_toggle_key{false};

namespace
{
bool ui_shown()
{
    return std::atomic_ref<bool>(module::core::graphics::c_graphics::show_ui).load(std::memory_order_acquire);
}

void set_ui_shown(bool value)
{
    std::atomic_ref<bool>(module::core::graphics::c_graphics::show_ui).store(value, std::memory_order_release);
}

bool toggle_ui_shown()
{
    std::atomic_ref<bool> flag(module::core::graphics::c_graphics::show_ui);
    bool expected = flag.load(std::memory_order_acquire);
    while (!flag.compare_exchange_weak(expected, !expected, std::memory_order_acq_rel))
    {
    }
    return !expected;
}

int vsync_override_value()
{
    return std::atomic_ref<int>(module::core::graphics::c_graphics::vsync_override).load(std::memory_order_acquire);
}

float dpi_scale_value()
{
    return std::atomic_ref<float>(module::core::graphics::c_graphics::dpi_scale).load(std::memory_order_acquire);
}

void set_dpi_scale(float value)
{
    std::atomic_ref<float>(module::core::graphics::c_graphics::dpi_scale).store(value, std::memory_order_release);
}

std::atomic<UINT> g_toggle_key{VK_INSERT};
std::atomic<bool> g_toggle_key_loaded{false};

std::filesystem::path get_toggle_key_path()
{
    if (!Shared::workspace_folder.empty())
        return Shared::workspace_folder.parent_path() / "toggle_key.txt";
    return {};
}

void draw_fps_overlay(float scale)
{
    using namespace ImGui;
    if (scale <= 0.0f)
        scale = 1.0f;

    static auto lastFrame = std::chrono::steady_clock::now();
    static float averageMs = 16.6667f;
    const auto now = std::chrono::steady_clock::now();
    const float deltaMs = std::chrono::duration<float, std::milli>(now - lastFrame).count();
    lastFrame = now;
    if (deltaMs > 0.0f && deltaMs < 1000.0f)
        averageMs += (deltaMs - averageMs) * 0.12f;
    else if (deltaMs >= 1000.0f)
        averageMs = 16.6667f;

    char label[48];
    std::snprintf(label, sizeof(label), "%d FPS  %.1f ms", static_cast<int>(1000.0f / averageMs + 0.5f), averageMs);
    const ImVec2 textSize = CalcTextSize(label);
    const float pad = 9.0f * scale;
    const ImVec2 display = GetIO().DisplaySize;
    const ImVec2 pos(display.x - pad - textSize.x, pad);

    ImDrawList* list = GetForegroundDrawList();
    list->AddRectFilled(ImVec2(pos.x - pad, pos.y - pad * 0.55f),
                        ImVec2(pos.x + textSize.x + pad, pos.y + textSize.y + pad * 0.55f), IM_COL32(10, 12, 18, 185),
                        6.0f * scale);
    list->AddText(pos, IM_COL32(236, 244, 255, 255), label);
}
} // namespace

UINT module::core::graphics::c_graphics::get_toggle_key()
{
    if (!g_toggle_key_loaded.exchange(true, std::memory_order_acq_rel))
    {
        const auto path = get_toggle_key_path();
        if (!path.empty())
        {
            std::ifstream in(path);
            unsigned int saved = 0;
            if (in >> saved && saved >= 0x08 && saved <= 0xFE)
                g_toggle_key.store(static_cast<UINT>(saved), std::memory_order_release);
        }
    }
    return g_toggle_key.load(std::memory_order_acquire);
}

void module::core::graphics::c_graphics::set_toggle_key(UINT vk)
{
    if (vk < 0x08 || vk > 0xFE)
        return;
    g_toggle_key.store(vk, std::memory_order_release);
    g_toggle_key_loaded.store(true, std::memory_order_release);
    const auto path = get_toggle_key_path();
    if (!path.empty())
    {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        std::ofstream out(path, std::ios::trunc);
        if (out)
            out << static_cast<unsigned int>(vk);
    }
}

std::string module::core::graphics::c_graphics::get_toggle_key_name(UINT vk)
{
    switch (vk)
    {
    case VK_INSERT:
        return "Insert";
    case VK_DELETE:
        return "Delete";
    case VK_HOME:
        return "Home";
    case VK_END:
        return "End";
    case VK_PRIOR:
        return "PageUp";
    case VK_NEXT:
        return "PageDown";
    case VK_RSHIFT:
        return "Right Shift";
    case VK_LSHIFT:
        return "Left Shift";
    case VK_SHIFT:
        return "Shift";
    case VK_RCONTROL:
        return "Right Ctrl";
    case VK_CONTROL:
        return "Ctrl";
    case VK_RMENU:
        return "Right Alt";
    case VK_MENU:
        return "Alt";
    case VK_TAB:
        return "Tab";
    case VK_OEM_3:
        return "~";
    default:
        break;
    }
    if (vk >= VK_F1 && vk <= VK_F12)
        return "F" + std::to_string(vk - VK_F1 + 1);
    const UINT scan = MapVirtualKeyA(vk, MAPVK_VK_TO_VSC);
    char name[64] = {};
    if (scan && GetKeyNameTextA(static_cast<LONG>(scan << 16), name, sizeof(name)) > 0)
        return std::string(name);
    char buf[32] = {};
    snprintf(buf, sizeof(buf), "VK 0x%02X", vk);
    return buf;
}

namespace
{
void install_raw_input_hooks();
void set_overlay_cursor(bool enabled);
void flush_synthesized_chars();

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

    // The Monaco surface uploads a frame per capture tick, so COM init and
    // factory creation must not repeat per frame. Both are thread-affine.
    thread_local bool com_initialized = false;
    thread_local IWICImagingFactory* factory = nullptr;
    if (!com_initialized)
    {
        com_initialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
        if (!com_initialized)
            return nullptr;
    }

    IWICStream* stream = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;
    ID3D11Texture2D* texture = nullptr;
    ID3D11ShaderResourceView* view = nullptr;
    thread_local std::vector<BYTE> pixels;

    do
    {
        if (!factory &&
            FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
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
    // factory and the COM apartment are thread_local for this thread's life.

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

    install_raw_input_hooks();

    is_initialized = true;
    LOGF("Graphics", "Renderer initialized with the current RenderView offsets");
}

void* module::core::graphics::upload_image_memory(const void* data, size_t size, int* out_w, int* out_h)
{
    return upload_drawing_image(data, size, out_w, out_h);
}

namespace
{
// ── Frosted glass backdrop blur pipeline (quarter-res separable Gaussian) ──
struct BlurPipeline
{
    ID3D11Texture2D* bb_copy = nullptr;
    ID3D11ShaderResourceView* bb_srv = nullptr;
    DXGI_FORMAT bb_format = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D* tex_a = nullptr;
    ID3D11ShaderResourceView* srv_a = nullptr;
    ID3D11RenderTargetView* rtv_a = nullptr;
    ID3D11Texture2D* tex_b = nullptr;
    ID3D11ShaderResourceView* srv_b = nullptr;
    ID3D11RenderTargetView* rtv_b = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11SamplerState* sampler = nullptr;
    ID3D11BlendState* blend = nullptr;
    ID3D11RasterizerState* raster = nullptr;
    ID3D11DepthStencilState* depth = nullptr;
    ID3D11Buffer* cb = nullptr;
    UINT w = 0;
    UINT h = 0;
    bool ready = false;
};
BlurPipeline g_blur;

void release_blur_pipeline()
{
    auto rel = [](auto*& p)
    {
        if (p)
        {
            p->Release();
            p = nullptr;
        }
    };
    rel(g_blur.bb_copy);
    rel(g_blur.bb_srv);
    rel(g_blur.tex_a);
    rel(g_blur.srv_a);
    rel(g_blur.rtv_a);
    rel(g_blur.tex_b);
    rel(g_blur.srv_b);
    rel(g_blur.rtv_b);
    rel(g_blur.vs);
    rel(g_blur.ps);
    rel(g_blur.sampler);
    rel(g_blur.blend);
    rel(g_blur.raster);
    rel(g_blur.depth);
    rel(g_blur.cb);
    g_blur.w = 0;
    g_blur.h = 0;
    g_blur.bb_format = DXGI_FORMAT_UNKNOWN;
    g_blur.ready = false;
}

bool ensure_blur_pipeline(ID3D11Device* device, UINT w, UINT h, DXGI_FORMAT bb_format)
{
    if (!device || w < 8 || h < 8)
        return false;
    if (g_blur.ready && g_blur.w == w && g_blur.h == h && g_blur.bb_format == bb_format)
        return true;
    release_blur_pipeline();
    g_blur.w = w;
    g_blur.h = h;
    g_blur.bb_format = bb_format;
    const UINT qw = (w + 3) / 4;
    const UINT qh = (h + 3) / 4;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = bb_format;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &g_blur.bb_copy)) ||
        FAILED(device->CreateShaderResourceView(g_blur.bb_copy, nullptr, &g_blur.bb_srv)))
    {
        release_blur_pipeline();
        return false;
    }

    D3D11_TEXTURE2D_DESC qt = td;
    qt.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    qt.Width = qw;
    qt.Height = qh;
    qt.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    for (int i = 0; i < 2; ++i)
    {
        ID3D11Texture2D* tex = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
        if (FAILED(device->CreateTexture2D(&qt, nullptr, &tex)) ||
            FAILED(device->CreateShaderResourceView(tex, nullptr, &srv)) ||
            FAILED(device->CreateRenderTargetView(tex, nullptr, &rtv)))
        {
            if (tex)
                tex->Release();
            if (srv)
                srv->Release();
            if (rtv)
                rtv->Release();
            release_blur_pipeline();
            return false;
        }
        if (i == 0)
        {
            g_blur.tex_a = tex;
            g_blur.srv_a = srv;
            g_blur.rtv_a = rtv;
        }
        else
        {
            g_blur.tex_b = tex;
            g_blur.srv_b = srv;
            g_blur.rtv_b = rtv;
        }
    }

    static const char* kHlsl = R"(
cbuffer Params : register(b0) { float2 texel; float2 dir; float sigma; float pad0; float pad1; float pad2; };
Texture2D src : register(t0);
SamplerState smp : register(s0);
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut vs_main(uint vid : SV_VertexID) {
    VSOut o;
    float2 p = float2((vid << 1) & 2, vid & 2);
    o.uv = p;
    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
    return o;
}
float4 ps_main(VSOut i) : SV_Target {
    // mode flag in pad0: 1 = 4x4 box downsample from full-res texel grid.
    if (pad0 > 0.5) {
        float4 acc = float4(0.0, 0.0, 0.0, 0.0);
        for (int y = 0; y < 4; ++y) {
            for (int x = 0; x < 4; ++x) {
                float2 o = (float2(x, y) - 1.5) * texel;
                acc += src.Sample(smp, i.uv + o);
            }
        }
        return float4(acc.rgb / 16.0, 1.0);
    }
    if (dot(dir, dir) < 0.0001) return float4(src.Sample(smp, i.uv).rgb, 1.0);
    float step = max(1.0, sigma * 0.5);
    float4 acc = src.Sample(smp, i.uv);
    float wsum = 1.0;
    for (int k = 1; k <= 4; ++k) {
        float off = k * step;
        float w = exp(-(off * off) / (2.0 * sigma * sigma + 0.0001));
        acc += (src.Sample(smp, i.uv + dir * texel * off) + src.Sample(smp, i.uv - dir * texel * off)) * w;
        wsum += 2.0 * w;
    }
    return float4((acc / wsum).rgb, 1.0);
}
)";
    ID3DBlob* vs_blob = nullptr;
    ID3DBlob* ps_blob = nullptr;
    ID3DBlob* err = nullptr;
    const bool vs_ok = SUCCEEDED(
        D3DCompile(kHlsl, std::strlen(kHlsl), nullptr, nullptr, nullptr, "vs_main", "vs_4_0", 0, 0, &vs_blob, &err));
    if (err)
    {
        err->Release();
        err = nullptr;
    }
    const bool ps_ok = vs_ok && SUCCEEDED(D3DCompile(kHlsl, std::strlen(kHlsl), nullptr, nullptr, nullptr, "ps_main",
                                                     "ps_4_0", 0, 0, &ps_blob, &err));
    if (err)
    {
        err->Release();
        err = nullptr;
    }
    if (!vs_ok || !ps_ok)
    {
        if (vs_blob)
            vs_blob->Release();
        if (ps_blob)
            ps_blob->Release();
        release_blur_pipeline();
        return false;
    }
    const HRESULT hr_vs =
        device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &g_blur.vs);
    const HRESULT hr_ps =
        device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &g_blur.ps);
    vs_blob->Release();
    ps_blob->Release();
    if (FAILED(hr_vs) || FAILED(hr_ps))
    {
        release_blur_pipeline();
        return false;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device->CreateSamplerState(&sd, &g_blur.sampler)))
    {
        release_blur_pipeline();
        return false;
    }

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = FALSE;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device->CreateBlendState(&bd, &g_blur.blend)))
    {
        release_blur_pipeline();
        return false;
    }

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (FAILED(device->CreateRasterizerState(&rd, &g_blur.raster)))
    {
        release_blur_pipeline();
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dsd{};
    dsd.DepthEnable = FALSE;
    dsd.StencilEnable = FALSE;
    if (FAILED(device->CreateDepthStencilState(&dsd, &g_blur.depth)))
    {
        release_blur_pipeline();
        return false;
    }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = 32;
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&cbd, nullptr, &g_blur.cb)))
    {
        release_blur_pipeline();
        return false;
    }
    g_blur.ready = true;
    return true;
}

void run_blur_pass(ID3D11DeviceContext* ctx, ID3D11Texture2D* backbuffer, float blur_radius)
{
    if (!ctx || !backbuffer || !g_blur.ready)
        return;
    ctx->CopyResource(g_blur.bb_copy, backbuffer);
    const UINT qw = (g_blur.w + 3) / 4;
    const UINT qh = (g_blur.h + 3) / 4;
    const float sigma = (blur_radius < 1.0f ? 1.0f : blur_radius) / 4.0f;

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(qw);
    vp.Height = static_cast<float>(qh);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(g_blur.raster);
    ctx->OMSetDepthStencilState(g_blur.depth, 0);
    const float blend_factor[4] = {0, 0, 0, 0};
    ctx->OMSetBlendState(g_blur.blend, blend_factor, 0xFFFFFFFFu);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->VSSetShader(g_blur.vs, nullptr, 0);
    ctx->PSSetShader(g_blur.ps, nullptr, 0);
    ctx->PSSetSamplers(0, 1, &g_blur.sampler);

    auto draw_pass = [&](ID3D11RenderTargetView* rtv, ID3D11ShaderResourceView* src, float tw, float th, float dx,
                         float dy, float sg, float mode)
    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(ctx->Map(g_blur.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
        {
            float data[8] = {tw, th, dx, dy, sg, mode, 0.0f, 0.0f};
            std::memcpy(mapped.pData, data, sizeof(data));
            ctx->Unmap(g_blur.cb, 0);
        }
        ID3D11RenderTargetView* rtvs[1] = {rtv};
        ctx->OMSetRenderTargets(1, rtvs, nullptr);
        ctx->PSSetShaderResources(0, 1, &src);
        ctx->PSSetConstantBuffers(0, 1, &g_blur.cb);
        ctx->Draw(4, 0);
        ID3D11ShaderResourceView* null_srv = nullptr;
        ctx->PSSetShaderResources(0, 1, &null_srv);
    };
    const float qtw = 1.0f / static_cast<float>(qw);
    const float qth = 1.0f / static_cast<float>(qh);
    const float ftw = 1.0f / static_cast<float>(g_blur.w);
    const float fth = 1.0f / static_cast<float>(g_blur.h);
    draw_pass(g_blur.rtv_a, g_blur.bb_srv, ftw, fth, 0.0f, 0.0f, 1.0f, 1.0f);
    // Two separable blur iterations smooth out any remaining sampling pattern.
    for (int iter = 0; iter < 2; ++iter)
    {
        draw_pass(g_blur.rtv_b, g_blur.srv_a, qtw, qth, 1.0f, 0.0f, sigma, 0.0f);
        draw_pass(g_blur.rtv_a, g_blur.srv_b, qtw, qth, 0.0f, 1.0f, sigma, 0.0f);
    }
}
} // namespace

namespace
{
std::string g_clipboard_fallback;

const char* OrionGetClipboardText(void*)
{
    for (int attempt = 0; attempt < 8; ++attempt)
    {
        if (OpenClipboard(nullptr))
        {
            HANDLE handle = GetClipboardData(CF_UNICODETEXT);
            if (handle)
            {
                if (const WCHAR* wide = static_cast<const WCHAR*>(GlobalLock(handle)))
                {
                    const int len = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
                    if (len > 1)
                    {
                        std::string out(static_cast<size_t>(len - 1), '\0');
                        WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), len, nullptr, nullptr);
                        g_clipboard_fallback = out;
                        GlobalUnlock(handle);
                        CloseClipboard();
                        return g_clipboard_fallback.c_str();
                    }
                    GlobalUnlock(handle);
                }
            }
            CloseClipboard();
            break;
        }
        Sleep(2);
    }
    return g_clipboard_fallback.c_str();
}

void OrionSetClipboardText(void*, const char* text)
{
    if (!text)
        text = "";
    g_clipboard_fallback = text;
    const int len = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    if (len <= 0)
        return;
    const size_t bytes = static_cast<size_t>(len) * sizeof(WCHAR);
    for (int attempt = 0; attempt < 8; ++attempt)
    {
        if (OpenClipboard(nullptr))
        {
            EmptyClipboard();
            HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
            if (mem)
            {
                if (void* dst = GlobalLock(mem))
                {
                    MultiByteToWideChar(CP_UTF8, 0, text, -1, static_cast<WCHAR*>(dst), len);
                    GlobalUnlock(mem);
                    if (SetClipboardData(CF_UNICODETEXT, mem))
                        mem = nullptr;
                }
                if (mem)
                    GlobalFree(mem);
            }
            CloseClipboard();
            break;
        }
        Sleep(2);
    }
}
} // namespace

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
    set_dpi_scale(dpi / 96.0f);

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
    io.GetClipboardTextFn = OrionGetClipboardText;
    io.SetClipboardTextFn = OrionSetClipboardText;
    io.ClipboardUserData = nullptr;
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

    // Embedded Poppins (Google Fonts, OFL 1.1) for the internal UI; Segoe UI
    // fallback if a memory load ever fails. Font order/index stability matters:
    // 0 = UI semibold, 1 = mono, 2 = bold, 3 = regular, 4-6 = floating windows.
    const float ui_scale = dpi_scale_value();
    const float font_size = 15.0f * ui_scale;
    const float mono_size = 13.0f * ui_scale;
    const float bold_size = 17.0f * ui_scale;

    auto load_embedded_font = [&](const unsigned char* data, int size, float px, const ImWchar* ranges,
                                  float multiply = 1.0f) -> ImFont*
    {
        ImFontConfig cfg;
        cfg.OversampleH = 3;
        cfg.OversampleV = 2;
        cfg.PixelSnapH = true;
        cfg.RasterizerMultiply = multiply;
        // AddFontFromMemoryTTF takes ownership: hand it a heap copy.
        void* copy = std::malloc(static_cast<size_t>(size));
        if (!copy)
            return nullptr;
        std::memcpy(copy, data, static_cast<size_t>(size));
        return io.Fonts->AddFontFromMemoryTTF(copy, size, px, &cfg, ranges);
    };

    using namespace module::core::graphics::ui::fonts;
    ImFont* ui_font = load_embedded_font(poppins_semibold, poppins_semibold_size, font_size, ui_ranges, 1.06f);
    if (!ui_font && font_exists("C://Windows//Fonts//segoeuib.ttf"))
        ui_font = io.Fonts->AddFontFromFileTTF("C://Windows//Fonts//segoeuib.ttf", font_size, nullptr, ui_ranges);
    if (!ui_font)
        ui_font = io.Fonts->AddFontDefault();

    if (font_exists("C://Windows//Fonts//segmdl2.ttf"))
    {
        ImFontConfig icon_cfg;
        icon_cfg.MergeMode = true;
        icon_cfg.OversampleH = 2;
        icon_cfg.OversampleV = 2;
        icon_cfg.PixelSnapH = true;
        io.Fonts->AddFontFromFileTTF("C://Windows//Fonts//segmdl2.ttf", font_size, &icon_cfg, icon_ranges);
    }

    ImFont* mono_font = nullptr;
    if (font_exists("C://Windows//Fonts//consola.ttf"))
    {
        ImFontConfig mono_cfg;
        mono_cfg.OversampleH = 3;
        mono_cfg.OversampleV = 2;
        mono_cfg.PixelSnapH = true;
        mono_font = io.Fonts->AddFontFromFileTTF("C://Windows//Fonts//consola.ttf", mono_size, &mono_cfg, ui_ranges);
    }

    ImFont* bold_font = load_embedded_font(poppins_bold, poppins_bold_size, bold_size, ui_ranges, 1.08f);
    if (!bold_font)
        bold_font = ui_font;

    // Regular Poppins backs the "System" font for labels/rows.
    ImFont* system_font = load_embedded_font(poppins_regular, poppins_regular_size, font_size, ui_ranges, 1.02f);
    if (!system_font)
        system_font = ui_font;

    // Larger fonts for the floating Properties and script viewer windows.
    ImFont* window_title_font = load_embedded_font(poppins_bold, poppins_bold_size, 19.0f * ui_scale, ui_ranges, 1.08f);
    ImFont* window_ui_font =
        load_embedded_font(poppins_regular, poppins_regular_size, 15.0f * ui_scale, ui_ranges, 1.02f);
    ImFont* window_mono_font = nullptr;
    if (font_exists("C://Windows//Fonts//consola.ttf"))
    {
        ImFontConfig cfg;
        cfg.OversampleH = 3;
        cfg.OversampleV = 2;
        cfg.PixelSnapH = true;
        window_mono_font =
            io.Fonts->AddFontFromFileTTF("C://Windows//Fonts//consola.ttf", 13.5f * ui_scale, &cfg, ui_ranges);
    }
    (void)window_title_font;
    (void)window_ui_font;
    (void)window_mono_font;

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
    // The internal UI never docks windows; hide the blue docking preview overlay.
    colors[ImGuiCol_DockingPreview] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    colors[ImGuiCol_DockingEmptyBg] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    colors[ImGuiCol_NavHighlight] = ImVec4(1.00f, 1.00f, 1.00f, 0.24f);
    colors[ImGuiCol_NavWindowingHighlight] = ImVec4(1.00f, 1.00f, 1.00f, 0.70f);
    colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.05f, 0.05f, 0.05f, 0.40f);
    colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.05f, 0.05f, 0.05f, 0.55f);

    style.ScaleAllSizes(ui_scale);

    // One texture for the whole Solar bold-duotone icon set. Rendered once by
    // tools/generate_solar_icons.py; the module never needs a font or network.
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

    // Welcome splash planet backdrop (RGBA, transparent background).
    {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = (UINT)ui::planet_bg_width;
        desc.Height = (UINT)ui::planet_bg_height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA data{};
        data.pSysMem = ui::planet_bg_rgba;
        data.SysMemPitch = (UINT)ui::planet_bg_width * 4;

        ID3D11Texture2D* texture = nullptr;
        if (SUCCEEDED(d3d11_device->CreateTexture2D(&desc, &data, &texture)))
        {
            ID3D11ShaderResourceView* view = nullptr;
            if (SUCCEEDED(d3d11_device->CreateShaderResourceView(texture, nullptr, &view)))
                ui::c_ui::planet_bg_texture = view;
            texture->Release();
        }
    }

    // Same again for the Roblox class-icon atlas the Explorer rows draw from.
    {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = (UINT)ui::roblox_icon_atlas_width;
        desc.Height = (UINT)ui::roblox_icon_atlas_height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA data{};
        data.pSysMem = ui::roblox_icon_rgba;
        data.SysMemPitch = (UINT)ui::roblox_icon_atlas_width * 4;

        ID3D11Texture2D* texture = nullptr;
        if (SUCCEEDED(d3d11_device->CreateTexture2D(&desc, &data, &texture)))
        {
            ID3D11ShaderResourceView* view = nullptr;
            if (SUCCEEDED(d3d11_device->CreateShaderResourceView(texture, nullptr, &view)))
                ui::c_ui::explorer_icon_atlas = view;
            texture->Release();
        }
    }

    // And the hi-res Orion mark (drawn larger than any atlas cell allows).
    {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = (UINT)ui::orion_mark_width;
        desc.Height = (UINT)ui::orion_mark_height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA data{};
        data.pSysMem = ui::orion_mark_rgba;
        data.SysMemPitch = (UINT)ui::orion_mark_width * 4;

        ID3D11Texture2D* texture = nullptr;
        if (SUCCEEDED(d3d11_device->CreateTexture2D(&desc, &data, &texture)))
        {
            ID3D11ShaderResourceView* view = nullptr;
            if (SUCCEEDED(d3d11_device->CreateShaderResourceView(texture, nullptr, &view)))
                ui::c_ui::orion_mark_atlas = view;
            texture->Release();
        }
    }

    ui::c_ui::initialize();

    return true;
}

// ─── Entry sound ─────────────────────────────────────────────────────────────
// winmm has no in-memory MP3 playback, so the embedded Entry.mp3 is written to a temp
// file and played through MCI. The file is removed again when the splash ends.
namespace
{
std::wstring s_entry_path;
bool s_entry_playing = false;
bool s_mf_started = false;
IMFPMediaPlayer* s_entry_player = nullptr;

void entry_audio_stop();
bool entry_mf_ensure();

bool entry_mf_ensure()
{
    if (s_mf_started)
        return true;
    // The render thread may already own a COM apartment; MTA mismatch is not fatal.
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(co) && co != RPC_E_CHANGED_MODE)
    {
        LOGF("Graphics", "Entry audio: CoInitializeEx failed (0x%08lX)", static_cast<unsigned long>(co));
        return false;
    }
    const HRESULT hr = MFStartup(MF_VERSION);
    if (FAILED(hr))
    {
        LOGF("Graphics", "Entry audio: MFStartup failed (0x%08lX)", static_cast<unsigned long>(hr));
        return false;
    }
    s_mf_started = true;
    return true;
}

void entry_audio_start()
{
    if (s_entry_player)
        entry_audio_stop();

    wchar_t tmp[MAX_PATH]{};
    const DWORD n = GetTempPathW(MAX_PATH, tmp);
    if (n == 0 || n >= MAX_PATH)
    {
        LOGF("Graphics", "Entry audio: GetTempPath failed (gle=%lu)", GetLastError());
        return;
    }
    s_entry_path = std::wstring(tmp) + L"orion_entry_" + std::to_wstring(GetCurrentProcessId()) + L".mp3";
    HANDLE file =
        CreateFileW(s_entry_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        LOGF("Graphics", "Entry audio: cannot create temp file (gle=%lu)", GetLastError());
        s_entry_path.clear();
        return;
    }
    DWORD written = 0;
    const BOOL ok = WriteFile(file, kEntryMp3, static_cast<DWORD>(kEntryMp3Size), &written, nullptr);
    CloseHandle(file);
    if (!ok || written != kEntryMp3Size)
    {
        LOGF("Graphics", "Entry audio: temp file write failed (gle=%lu)", GetLastError());
        DeleteFileW(s_entry_path.c_str());
        s_entry_path.clear();
        return;
    }
    if (!entry_mf_ensure())
    {
        DeleteFileW(s_entry_path.c_str());
        s_entry_path.clear();
        return;
    }
    IMFPMediaPlayer* player = nullptr;
    const HRESULT hr = MFPCreateMediaPlayer(s_entry_path.c_str(), TRUE, MFP_OPTION_NONE, nullptr, nullptr, &player);
    if (FAILED(hr) || !player)
    {
        LOGF("Graphics", "Entry audio: MFPCreateMediaPlayer failed (0x%08lX)", static_cast<unsigned long>(hr));
        DeleteFileW(s_entry_path.c_str());
        s_entry_path.clear();
        return;
    }
    s_entry_player = player;
    s_entry_playing = true;
    LOGF("Graphics", "Entry audio: playing Entry.mp3 (%lu bytes)", static_cast<unsigned long>(kEntryMp3Size));
}

void entry_audio_stop()
{
    if (s_entry_player)
    {
        s_entry_player->Stop();
        s_entry_player->Shutdown();
        s_entry_player->Release();
        s_entry_player = nullptr;
    }
    s_entry_playing = false;
    if (!s_entry_path.empty())
        DeleteFileW(s_entry_path.c_str());
    s_entry_path.clear();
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
    // Toast layout reads this even when the internal main panel never opens.
    const float present_dpi = dpi_scale_value();
    ImGui::notify_host::g_scale = present_dpi > 0.0f ? present_dpi : 1.0f;

    // External UI mode owns the interface: the internal main panel must never
    // render or be reopened while external mode is active (or when the
    // Internal UI gate is off).
    const bool internal_ui_enabled = FeatureGates::InternalUI();
    if (!internal_ui_enabled || module::core::graphics::ui::IsExternalUIMode())
        set_ui_shown(false);

    // Toasts queued by game-thread code are inserted here, the only thread
    // that touches ImGui. flush_toasts() is a cheap atomic check when empty.
    ui::c_ui::flush_toasts();

    // Idle fast path: while no overlay/notification/script can be visible there
    // is no reason to pay for a full ImGui + DX11 frame on every Present.
    const bool main_panel_active = internal_ui_enabled && (ui_shown() || ui::c_ui::ui_alpha > 0.001f);
    const bool persistent_overlay = ui::c_ui::has_persistent_overlay();
    const bool lua_windows = internal_ui_enabled && ui::c_ui::has_lua_ui_windows();
    const bool notifications_active = !ImGui::notifications.empty();
    const bool fps_overlay_active = FeatureGates::FpsOverlayEnabled();
    const bool drawing_active = Drawing::HasActiveWork();
    const bool immediate_active = DrawingImmediate::HasOverlayCommands();
    const bool script_input_active = Shared::AnyUserScriptRequested.load(std::memory_order_acquire);
    if (!main_panel_active && !persistent_overlay && !lua_windows && !notifications_active && !fps_overlay_active &&
        !drawing_active && !immediate_active && !script_input_active)
    {
        ui::c_ui::backdrop_blur_texture = nullptr;
        const int vsync_override = vsync_override_value();
        if (vsync_override >= 0)
            sync = static_cast<UINT>(vsync_override);
        return graphics->org_present(swapchain, sync, flags);
    }

    static std::once_flag imgui_init;
    // The whole ImGui frame reads the font atlas (NewFrame, text draw commands,
    // texture upload); DrawFont.Register mutates it under the exclusive side.
    std::shared_lock<std::shared_mutex> fontLock(Drawing::g_fontMutex);
    std::call_once(imgui_init, []() { graphics->is_imgui_initialized = graphics->initialize_imgui(); });
    if (!graphics->is_imgui_initialized)
    {
        fontLock.unlock();
        const int vsync_override = vsync_override_value();
        if (vsync_override >= 0)
            sync = static_cast<UINT>(vsync_override);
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

    flush_synthesized_chars();

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    // Do not let a long idle stretch produce a giant first-frame delta.
    if (ImGui::GetIO().DeltaTime > 0.1f)
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
    ImGui::NewFrame();
    {
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        Luaui::note_frame(mouse.x, mouse.y);
        ui::snapshot_lua_frame_state();
    }

    Drawing::RenderAll(ImGui::GetBackgroundDrawList());
    DrawingImmediate::RenderOverlay();

    if (fps_overlay_active)
        draw_fps_overlay(dpi_scale_value() > 0.0f ? dpi_scale_value() : 1.0f);

    const bool panel_allowed = internal_ui_enabled && !module::core::graphics::ui::IsExternalUIMode();
    if (!panel_allowed)
        set_ui_shown(false);

    // Compile the blur pipeline (shaders + render targets) while the game is
    // still loading so opening the panel does not pay the one-time cost.
    if (!ui_shown() && ui::c_ui::ui_alpha <= 0.001f)
    {
        static std::atomic_bool blur_prewarmed{false};
        if (!blur_prewarmed.load(std::memory_order_acquire))
        {
            ID3D11Texture2D* prewarm_bb = nullptr;
            if (SUCCEEDED(swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&prewarm_bb))) &&
                prewarm_bb)
            {
                D3D11_TEXTURE2D_DESC prewarm_desc{};
                prewarm_bb->GetDesc(&prewarm_desc);
                if (ensure_blur_pipeline(graphics->d3d11_device, prewarm_desc.Width, prewarm_desc.Height,
                                         prewarm_desc.Format))
                    blur_prewarmed.store(true, std::memory_order_release);
                prewarm_bb->Release();
            }
        }
    }

    // Frosted glass backdrop: blur the game back buffer (quarter-res separable
    // Gaussian) only while the main panel is visible or fading.
    ui::c_ui::backdrop_blur_texture = nullptr;
    if (panel_allowed && (ui_shown() || ui::c_ui::ui_alpha > 0.001f))
    {
        static ULONGLONG last_blur_tick = 0;
        static UINT last_blur_w = 0;
        static UINT last_blur_h = 0;
        ID3D11Texture2D* bb_tex = nullptr;
        if (SUCCEEDED(swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb_tex))) && bb_tex)
        {
            D3D11_TEXTURE2D_DESC bdesc{};
            bb_tex->GetDesc(&bdesc);
            if (ensure_blur_pipeline(graphics->d3d11_device, bdesc.Width, bdesc.Height, bdesc.Format))
            {
                const ULONGLONG now_tick = GetTickCount64();
                const bool resized = last_blur_w != bdesc.Width || last_blur_h != bdesc.Height;
                // Frosted glass only needs ~30fps; skipping full-screen blur
                // passes on the remaining frames keeps the UI drag fluid.
                if (resized || now_tick - last_blur_tick >= 33)
                {
                    run_blur_pass(graphics->d3d11_devicecontext, bb_tex,
                                  module::core::graphics::ui::blaze::g.blur_radius);
                    last_blur_tick = now_tick;
                    last_blur_w = bdesc.Width;
                    last_blur_h = bdesc.Height;
                }
                ui::c_ui::backdrop_blur_texture = g_blur.srv_a;
                ID3D11RenderTargetView* restore_rtv = graphics->d3d11_rendertargetview;
                if (restore_rtv)
                    graphics->d3d11_devicecontext->OMSetRenderTargets(1, &restore_rtv, nullptr);
                D3D11_VIEWPORT full{};
                full.Width = static_cast<float>(bdesc.Width);
                full.Height = static_cast<float>(bdesc.Height);
                full.MinDepth = 0.0f;
                full.MaxDepth = 1.0f;
                graphics->d3d11_devicecontext->RSSetViewports(1, &full);
            }
            bb_tex->Release();
        }
    }

    // draw() runs every frame so the panel can fade out after show_ui flips
    // off; it returns immediately once the fade has settled at zero.
    ui::c_ui::draw();

    // Lua-created windows are independent of the main panel and stay up
    // while the internal UI feature is enabled.
    if (FeatureGates::InternalUI())
        ui::c_ui::draw_lua_ui();

    // Cursor stays visible through the whole overlay lifetime (including persistent tool/script
    // windows when the main UI is hidden). Roblox focus, however, is only taken away while the full
    // internal UI is open: when it is closed, the game gets keyboard focus so WASD works.
    const bool cursor_active = ui_shown() || ui::c_ui::has_persistent_overlay();
    static bool last_cursor_active = false;
    if (cursor_active != last_cursor_active)
    {
        last_cursor_active = cursor_active;
        set_overlay_cursor(cursor_active);
    }
    static bool last_ui_capture = false;
    const bool ui_capture = ui_shown();
    if (ui_capture != last_ui_capture && graphics->org_window_proc && graphics->window_handle)
    {
        last_ui_capture = ui_capture;
        if (ui_capture)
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
                entry_audio_start();
            }

            const float elapsed = static_cast<float>(ImGui::GetTime() - splashStart);

            if (elapsed >= kDuration)
            {
                splashDone = true;
                entry_audio_stop();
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

                // Planet backdrop behind the splash, centred at the bottom.
                if (ui::c_ui::planet_bg_texture)
                {
                    const float aspect =
                        static_cast<float>(ui::planet_bg_height) / static_cast<float>(ui::planet_bg_width);
                    const float pw = vW * 0.62f;
                    const float ph = pw * aspect;
                    const ImVec2 pmin(vMin.x + (vW - pw) * 0.5f, vMin.y + vH - ph * 0.86f);
                    const ImVec2 pmax(pmin.x + pw, pmin.y + ph);
                    dl->AddImage(reinterpret_cast<ImTextureID>(ui::c_ui::planet_bg_texture), pmin, pmax, ImVec2(0, 0),
                                 ImVec2(1, 1), IM_COL32(255, 255, 255, static_cast<int>(235.0f * alpha)));
                }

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
                const char* text = "Welcome to SherSploitt";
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

    // Fetched before Render(): after it the frame counter has moved on and asking
    // ImGui for a per-frame draw list would reset it. The welcome splash lives on
    // this list and has its own fade, so the panel fade below must skip it (the
    // panel alpha is 0 while the menu is closed and would hide the splash).
    const ImDrawList* splash_list = ImGui::GetForegroundDrawList(ImGui::GetMainViewport());

    ImGui::Render();

    // Global fade: scale every vertex's alpha by the panel's eased opacity.
    const float ui_alpha = ui::c_ui::ui_alpha;
    if (ui_alpha < 0.999f && ImGui::GetDrawData())
    {
        ImDrawData* draw_data = ImGui::GetDrawData();
        const float clamped = ui_alpha < 0.0f ? 0.0f : ui_alpha;
        for (int list_index = 0; list_index < draw_data->CmdListsCount; ++list_index)
        {
            ImDrawList* list = draw_data->CmdLists[list_index];
            // Notifications stay visible even while the main UI panel is
            // hidden/faded out; so does the welcome splash (own fade).
            if (list == splash_list || ImGui::IsNotificationDrawList(list))
                continue;
            // Only the main panel (##orion_root) and its popups fade with ui_alpha. Everything
            // else — background/foreground drawing lists, notifications,
            // floating properties/script windows and Lua ImGui windows — stays
            // at full opacity while the main panel is hidden.
            const char* owner = list->_OwnerName ? list->_OwnerName : "";
            if (std::strcmp(owner, "##orion_root") != 0)
            {
                // Popups opened from the panel (combo lists, context menus, tooltips) are separate
                // root windows with their own draw lists; while the panel is fading they must fade
                // with it instead of staying solid and vanishing in one frame. Once the panel is
                // fully closed they are left alone, because Lua/tool windows own popups of their own.
                const bool panel_popup =
                    std::strncmp(owner, "##Popup_", 8) == 0 || std::strncmp(owner, "##Combo_", 8) == 0 ||
                    std::strncmp(owner, "##Menu_", 7) == 0 || std::strncmp(owner, "##Tooltip_", 10) == 0;
                if (!panel_popup || clamped <= 0.0f)
                    continue;
            }
            if (list->VtxBuffer.Size == 0)
                continue;
            if (clamped <= 0.0f)
            {
                // Menu fully closed: no float math, just clear the alpha byte.
                for (int v = 0; v < list->VtxBuffer.Size; ++v)
                    list->VtxBuffer[v].col &= ~IM_COL32_A_MASK;
                continue;
            }
            for (int v = 0; v < list->VtxBuffer.Size; ++v)
            {
                ImDrawVert& vertex = list->VtxBuffer[v];
                const ImU32 alpha = (vertex.col >> IM_COL32_A_SHIFT) & 0xFF;
                const ImU32 scaled = static_cast<ImU32>(alpha * clamped + 0.5f);
                vertex.col = (vertex.col & ~IM_COL32_A_MASK) | (scaled << IM_COL32_A_SHIFT);
            }
        }
    }

    graphics->d3d11_devicecontext->OMSetRenderTargets(1, &graphics->d3d11_rendertargetview, nullptr);
    {
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        Drawing::RenderShaders(graphics->d3d11_device, graphics->d3d11_devicecontext, static_cast<int>(display.x),
                               static_cast<int>(display.y), static_cast<float>(ImGui::GetTime()));
    }
    if (ImDrawData* draw_data = ImGui::GetDrawData(); draw_data && draw_data->TotalVtxCount > 0)
        ImGui_ImplDX11_RenderDrawData(draw_data);

    fontLock.unlock();
    const int vsync_override = vsync_override_value();
    if (vsync_override >= 0)
        sync = static_cast<UINT>(vsync_override);
    return graphics->org_present(swapchain, sync, flags);
}

HRESULT WINAPI module::core::graphics::c_graphics::hk_resize_buffers(IDXGISwapChain* swapchain, UINT buffer_count,
                                                                     UINT width, UINT height, DXGI_FORMAT fmt,
                                                                     UINT flags)
{
    graphics->safe_release(graphics->d3d11_rendertargetview);
    release_blur_pipeline();
    return graphics->org_resize_buffer(swapchain, buffer_count, width, height, fmt, flags);
}

namespace
{
using get_raw_input_data_t = UINT(WINAPI*)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
using get_raw_input_buffer_t = UINT(WINAPI*)(PRAWINPUT, PUINT, UINT);
using get_async_key_state_t = SHORT(WINAPI*)(int);
using get_key_state_t = SHORT(WINAPI*)(int);

get_raw_input_data_t org_get_raw_input_data = nullptr;
get_raw_input_buffer_t org_get_raw_input_buffer = nullptr;
get_async_key_state_t org_get_async_key_state = nullptr;
get_key_state_t org_get_key_state = nullptr;

// Address range of Module.dll itself. ImGui's Win32 backend (statically linked
// into this module) polls GetKeyState for Ctrl/Shift/Alt every frame, so calls
// coming from our own image must always reach the real functions; only calls
// from Roblox's code are filtered while the overlay is open.
uintptr_t g_self_base = 0;
uintptr_t g_self_end = 0;

__forceinline bool caller_is_overlay()
{
    const uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress());
    return ret >= g_self_base && ret < g_self_end;
}

// Roblox reads mouse and keyboard through Raw Input and polls key state
// directly, which bypasses WM_* messages entirely. While the overlay is up
// these user32 hooks report "nothing pressed / no data" so clicks, wheel
// steps and keystrokes land in ImGui and never reach the game.
__forceinline bool tool_only_input_mode()
{
    return !ui_shown() && module::core::graphics::ui::c_ui::has_persistent_overlay();
}

__forceinline bool is_mouse_vk(int vk)
{
    return vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON || vk == VK_XBUTTON1 || vk == VK_XBUTTON2;
}

// Ctrl/Shift/Alt must always report their real state: the ImGui backend reads
// them through these same exports to build io.KeyCtrl/KeyShift/KeyAlt, and a
// filtered answer wipes every Ctrl+A/C/V shortcut in the editor. The game still
// gets nothing else while the panel is open.
__forceinline bool is_modifier_vk(int vk)
{
    return vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_SHIFT || vk == VK_LSHIFT ||
           vk == VK_RSHIFT || vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU;
}

__forceinline bool imgui_mouse_hovered()
{
    return ImGui::GetCurrentContext() != nullptr && ImGui::GetIO().WantCaptureMouse;
}

__forceinline bool right_button_camera_active()
{
    return !imgui_mouse_hovered() && (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
}

UINT WINAPI hk_get_raw_input_data(HRAWINPUT raw_input, UINT command, LPVOID data, PUINT size, UINT header_size)
{
    if (!caller_is_overlay())
    {
        // Full UI open: the overlay captures everything.
        if (ui_shown())
        {
            if (size)
                *size = 0;
            return 0;
        }
        // Tool/script-only mode with the main UI hidden: keyboard raw input reaches
        // Roblox so WASD works, while mouse raw input stays with the overlay gizmo.
        if (tool_only_input_mode() && data)
        {
            const UINT result =
                org_get_raw_input_data ? org_get_raw_input_data(raw_input, command, data, size, header_size) : 0;
            if (result != 0 && result != static_cast<UINT>(-1))
            {
                bool mouse = false;
                bool allow_mouse = false;
                if (command == RID_INPUT)
                {
                    const RAWINPUT* ri = reinterpret_cast<RAWINPUT*>(data);
                    mouse = ri->header.dwType == RIM_TYPEMOUSE;
                    if (mouse)
                    {
                        const USHORT flags = ri->data.mouse.usButtonFlags;
                        const bool right_packet =
                            (flags & (RI_MOUSE_RIGHT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_UP)) != 0;
                        allow_mouse = !imgui_mouse_hovered() && (right_packet || right_button_camera_active());
                    }
                }
                else if (command == RID_HEADER)
                {
                    mouse = reinterpret_cast<RAWINPUTHEADER*>(data)->dwType == RIM_TYPEMOUSE;
                    if (mouse)
                        allow_mouse = right_button_camera_active();
                }
                if (mouse && !allow_mouse)
                {
                    if (size)
                        *size = 0;
                    return 0;
                }
            }
            return result;
        }
    }
    return org_get_raw_input_data ? org_get_raw_input_data(raw_input, command, data, size, header_size) : 0;
}

UINT WINAPI hk_get_raw_input_buffer(PRAWINPUT data, PUINT size, UINT header_size)
{
    if (!caller_is_overlay())
    {
        if (ui_shown())
        {
            if (size)
                *size = 0;
            return 0;
        }
        if (tool_only_input_mode() && data && size)
        {
            const UINT count = org_get_raw_input_buffer ? org_get_raw_input_buffer(data, size, header_size) : 0;
            if (count != 0 && count != static_cast<UINT>(-1))
            {
                BYTE* base = reinterpret_cast<BYTE*>(data);
                const UINT total = *size;
                UINT offset = 0;
                UINT out_offset = 0;
                UINT kept = 0;
                for (UINT i = 0; i < count && offset + sizeof(RAWINPUTHEADER) <= total; ++i)
                {
                    RAWINPUT* item = reinterpret_cast<RAWINPUT*>(base + offset);
                    const UINT item_size = item->header.dwSize;
                    if (item_size < sizeof(RAWINPUTHEADER) || offset + item_size > total)
                        break;
                    bool keep = item->header.dwType != RIM_TYPEMOUSE;
                    if (!keep)
                    {
                        const USHORT flags = item->data.mouse.usButtonFlags;
                        const bool right_packet =
                            (flags & (RI_MOUSE_RIGHT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_UP)) != 0;
                        keep = !imgui_mouse_hovered() && (right_packet || right_button_camera_active());
                    }
                    if (keep)
                    {
                        if (out_offset != offset)
                            memmove(base + out_offset, base + offset, item_size);
                        out_offset += item_size;
                        ++kept;
                    }
                    offset += item_size;
                }
                *size = out_offset;
                return kept;
            }
            return count;
        }
    }
    return org_get_raw_input_buffer ? org_get_raw_input_buffer(data, size, header_size) : 0;
}

SHORT WINAPI hk_get_async_key_state(int vk)
{
    if (!caller_is_overlay() && !is_modifier_vk(vk))
    {
        if (ui_shown())
            return 0;
        if (tool_only_input_mode() && is_mouse_vk(vk) && (vk != VK_RBUTTON || imgui_mouse_hovered()))
            return 0;
    }
    return org_get_async_key_state ? org_get_async_key_state(vk) : 0;
}

SHORT WINAPI hk_get_key_state(int vk)
{
    if (!caller_is_overlay() && !is_modifier_vk(vk))
    {
        if (ui_shown())
            return 0;
        if (tool_only_input_mode() && is_mouse_vk(vk) && (vk != VK_RBUTTON || imgui_mouse_hovered()))
            return 0;
    }
    return org_get_key_state ? org_get_key_state(vk) : 0;
}

// Minimal inline detour: a 14-byte absolute jump at the entry with a
// copied-instruction trampoline that resumes the original function.
bool install_jump_detour(void* target, void* replacement, size_t patch_len, void** out_trampoline)
{
    if (!target || !replacement || !out_trampoline || patch_len < 14)
        return false;
    auto* trampoline =
        static_cast<uint8_t*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!trampoline)
        return false;
    memcpy(trampoline, target, patch_len);
    uint8_t* jmp_back = trampoline + patch_len;
    jmp_back[0] = 0xFF;
    jmp_back[1] = 0x25;
    jmp_back[2] = jmp_back[3] = jmp_back[4] = jmp_back[5] = 0;
    void* resume = static_cast<uint8_t*>(target) + patch_len;
    memcpy(jmp_back + 6, &resume, sizeof(resume));

    uint8_t patch[14] = {0xFF, 0x25, 0, 0, 0, 0};
    memcpy(patch + 6, &replacement, sizeof(replacement));

    DWORD previous = 0;
    if (!VirtualProtect(target, patch_len, PAGE_EXECUTE_READWRITE, &previous))
    {
        VirtualFree(trampoline, 0, MEM_RELEASE);
        return false;
    }
    memcpy(target, patch, sizeof(patch));
    FlushInstructionCache(GetCurrentProcess(), target, patch_len);
    VirtualProtect(target, patch_len, previous, &previous);
    *out_trampoline = trampoline;
    return true;
}

// GetRawInputData in user32 is a hotpatch thunk (`jmp [rip+rel]`) forwarding
// to win32u, so redirect the pointer it jumps through instead of its bytes.
bool redirect_jmp_thunk(void* thunk, void* replacement, void** out_original)
{
    auto* bytes = static_cast<uint8_t*>(thunk);
    if (bytes[0] != 0xFF || bytes[1] != 0x25)
        return false;
    int32_t rel = 0;
    memcpy(&rel, bytes + 2, sizeof(rel));
    void** slot = reinterpret_cast<void**>(bytes + 6 + rel);
    DWORD previous = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &previous))
        return false;
    *out_original = *slot;
    *slot = replacement;
    VirtualProtect(slot, sizeof(void*), previous, &previous);
    return true;
}

void install_raw_input_hooks()
{
    static std::once_flag once;
    std::call_once(once,
                   []()
                   {
                       // Module.dll is manually mapped, so GetModuleHandleExW does not see it.
                       // Resolve the allocation base and read SizeOfImage from the mapped PE
                       // headers: a single VirtualQuery RegionSize only covers one section,
                       // which made ImGui backend calls (different section) look like Roblox
                       // and returned GetKeyState=0, breaking Ctrl+A/C/V in the editor.
                       MEMORY_BASIC_INFORMATION mbi{};
                       if (VirtualQuery(reinterpret_cast<LPCVOID>(&caller_is_overlay), &mbi, sizeof(mbi)))
                       {
                           g_self_base = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
                           g_self_end = g_self_base + mbi.RegionSize;
                           __try
                           {
                               const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_self_base);
                               if (dos->e_magic == IMAGE_DOS_SIGNATURE)
                               {
                                   const auto* nt =
                                       reinterpret_cast<const IMAGE_NT_HEADERS*>(g_self_base + dos->e_lfanew);
                                   if (nt->Signature == IMAGE_NT_SIGNATURE && nt->OptionalHeader.SizeOfImage > 0)
                                       g_self_end = g_self_base + nt->OptionalHeader.SizeOfImage;
                               }
                           }
                           __except (EXCEPTION_EXECUTE_HANDLER)
                           {
                           }
                       }

                       HMODULE user32 = GetModuleHandleW(L"user32.dll");
                       if (!user32)
                           return;
                       int installed = 0;

                       if (void* fn = reinterpret_cast<void*>(GetProcAddress(user32, "GetRawInputData")))
                       {
                           if (redirect_jmp_thunk(fn, reinterpret_cast<void*>(&hk_get_raw_input_data),
                                                  reinterpret_cast<void**>(&org_get_raw_input_data)) ||
                               install_jump_detour(fn, reinterpret_cast<void*>(&hk_get_raw_input_data), 14,
                                                   reinterpret_cast<void**>(&org_get_raw_input_data)))
                               ++installed;
                       }
                       if (void* fn = reinterpret_cast<void*>(GetProcAddress(user32, "GetRawInputBuffer")))
                       {
                           if (install_jump_detour(fn, reinterpret_cast<void*>(&hk_get_raw_input_buffer), 20,
                                                   reinterpret_cast<void**>(&org_get_raw_input_buffer)))
                               ++installed;
                       }
                       if (void* fn = reinterpret_cast<void*>(GetProcAddress(user32, "GetAsyncKeyState")))
                       {
                           if (install_jump_detour(fn, reinterpret_cast<void*>(&hk_get_async_key_state), 19,
                                                   reinterpret_cast<void**>(&org_get_async_key_state)))
                               ++installed;
                       }
                       if (void* fn = reinterpret_cast<void*>(GetProcAddress(user32, "GetKeyState")))
                       {
                           if (install_jump_detour(fn, reinterpret_cast<void*>(&hk_get_key_state), 15,
                                                   reinterpret_cast<void**>(&org_get_key_state)))
                               ++installed;
                       }
                       LOGF("Graphics", "raw input hooks installed: %d user32 functions hooked", installed);
                   });
}

// The overlay needs a visible, unclipped cursor. ShowCursor works on a
// process-wide counter, so every increment made while opening is undone when
// the panel closes to leave Roblox's own cursor state untouched.
int g_cursor_hidden_increments = 0;

void set_overlay_cursor(bool enabled)
{
    static bool unlocked = false;
    if (enabled == unlocked)
        return;
    unlocked = enabled;

    if (enabled)
    {
        ClipCursor(nullptr);
        g_cursor_hidden_increments = 0;
        int display_count = ShowCursor(TRUE);
        while (display_count < 0 && g_cursor_hidden_increments < 32)
        {
            ++g_cursor_hidden_increments;
            display_count = ShowCursor(TRUE);
        }
        ++g_cursor_hidden_increments;
    }
    else
    {
        for (int i = 0; i < g_cursor_hidden_increments; ++i)
            ShowCursor(FALSE);
        g_cursor_hidden_increments = 0;
    }
}

void release_held_game_inputs(HWND hwnd, WNDPROC org_proc, bool flush_focus = true)
{
    if (!org_proc)
        return;

    const UINT toggle_vk = module::core::graphics::c_graphics::get_toggle_key();
    for (UINT vk = 0x08; vk < 0xFF; ++vk)
    {
        if (vk == toggle_vk || vk == VK_END || vk == VK_F2)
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
    // When the panel is opening, the per-frame capture handling in the Present hook sends the same
    // WM_KILLFOCUS one frame later; sending it here too made Roblox process the focus loss twice.
    if (flush_focus)
        CallWindowProc(org_proc, hwnd, WM_KILLFOCUS, 0, 0);
}

void toggle_ui_now(HWND hwnd, WNDPROC org_proc)
{
    if (!FeatureGates::InternalUI() || module::core::graphics::ui::IsExternalUIMode())
        return;
    const bool now_open = toggle_ui_shown();
    // Closing with a persistent overlay still up: the capture handling below won't flush the held
    // keys, so do it here. Opening, or closing with nothing left, is covered by that handling, which
    // sends WM_KILLFOCUS/WM_SETFOCUS exactly once when the capture state changes.
    const bool persistent = module::core::graphics::ui::c_ui::has_persistent_overlay();
    if (now_open || persistent)
        release_held_game_inputs(hwnd, org_proc, !now_open && persistent);
}

// ─── Typed-character fallback ────────────────────────────────────────────────
// The script editor takes letters only from WM_CHAR (ImGui's InputQueueCharacters);
// Enter, arrows and Backspace arrive as key events and keep working even when
// WM_CHAR never reaches this window procedure. When the game's message loop does
// not deliver WM_CHAR, the character for each key press is computed here from the
// real keyboard state and queued for ImGui. If the native WM_CHAR does arrive it
// cancels the pending entry, so nothing is ever typed twice.
struct pending_key_chars_t
{
    ULONGLONG tick = 0;
    wchar_t chars[4] = {};
    int count = 0;
};

std::mutex g_pending_chars_mutex;
std::deque<pending_key_chars_t> g_pending_chars;
std::atomic<bool> g_logged_char_fallback{false};

void note_key_for_char_fallback(WPARAM vk, LPARAM lparam)
{
    BYTE state[256] = {};
    if (!GetKeyboardState(state))
        return;
    const bool ctrl = (state[VK_CONTROL] & 0x80) != 0;
    const bool alt = (state[VK_MENU] & 0x80) != 0;
    if (ctrl != alt) // Ctrl+key and Alt+key are shortcuts; Ctrl+Alt is AltGr and does type
        return;

    wchar_t buffer[8] = {};
    const UINT scan = static_cast<UINT>((lparam >> 16) & 0xFF);
    // Flag 0x4 leaves the keyboard's dead-key state untouched.
    const int count = ToUnicodeEx(static_cast<UINT>(vk), scan, state, buffer, 4, 0x4, GetKeyboardLayout(0));
    if (count <= 0)
        return;

    pending_key_chars_t entry;
    entry.tick = GetTickCount64();
    for (int i = 0; i < count && i < 4; ++i)
    {
        if (buffer[i] >= 0x20 && buffer[i] != 0x7F) // control characters (Enter, Tab...) come from key events
            entry.chars[entry.count++] = buffer[i];
    }
    if (entry.count == 0)
        return;

    std::lock_guard<std::mutex> lock(g_pending_chars_mutex);
    if (g_pending_chars.size() < 64)
        g_pending_chars.push_back(entry);
}

void note_native_char(WPARAM character)
{
    std::lock_guard<std::mutex> lock(g_pending_chars_mutex);
    for (auto it = g_pending_chars.begin(); it != g_pending_chars.end(); ++it)
    {
        for (int i = 0; i < it->count; ++i)
        {
            if (static_cast<WPARAM>(it->chars[i]) == character)
            {
                g_pending_chars.erase(it);
                return;
            }
        }
    }
}

// Called once per frame by the render thread before ImGui::NewFrame().
void flush_synthesized_chars()
{
    std::lock_guard<std::mutex> lock(g_pending_chars_mutex);
    if (g_pending_chars.empty())
        return;
    ImGuiIO& io = ImGui::GetIO();
    const ULONGLONG now = GetTickCount64();
    while (!g_pending_chars.empty())
    {
        const pending_key_chars_t& entry = g_pending_chars.front();
        const ULONGLONG age = now - entry.tick;
        if (age < 40) // give the native WM_CHAR a moment to arrive and cancel this entry
            break;
        if (age <= 1000)
        {
            for (int i = 0; i < entry.count; ++i)
                io.AddInputCharacterUTF16(static_cast<ImWchar16>(entry.chars[i]));
            if (!g_logged_char_fallback.exchange(true))
                LOGF("Graphics", "WM_CHAR was not delivered for a key press; typed characters are synthesized");
        }
        g_pending_chars.pop_front();
    }
}
} // namespace

void module::core::graphics::c_graphics::toggle_ui_from_webview()
{
    const bool was_open = ui_shown();
    HWND game = graphics->window_handle;
    toggle_ui_now(game, graphics->org_window_proc);
    if (was_open && !ui_shown() && game)
        SetForegroundWindow(game);
}

void module::core::graphics::c_graphics::set_ui_visible(bool visible)
{
    HWND game = graphics->window_handle;
    WNDPROC org = graphics->org_window_proc;
    if (visible)
    {
        if (!FeatureGates::InternalUI() || module::core::graphics::ui::IsExternalUIMode() || ui_shown())
            return;
        set_ui_shown(true);
        if (game || module::core::graphics::ui::c_ui::has_persistent_overlay())
            release_held_game_inputs(game, org, false); // focus loss is sent once by the Present hook
        if (game)
            SetForegroundWindow(game);
        return;
    }
    if (!ui_shown())
        return;
    // WM_SETFOCUS is sent once by the Present hook when the capture state changes.
    set_ui_shown(false);
}

LRESULT CALLBACK module::core::graphics::c_graphics::hk_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    if (msg == WM_KEYDOWN)
    {
        if (capturing_toggle_key.load(std::memory_order_acquire))
        {
            if (wparam == VK_ESCAPE)
            {
                capturing_toggle_key.store(false, std::memory_order_release);
                return true;
            }
            if (wparam >= 0x08 && wparam <= 0xFE)
            {
                set_toggle_key(static_cast<UINT>(wparam));
                capturing_toggle_key.store(false, std::memory_order_release);
                return true;
            }
        }
        const UINT toggle_vk = get_toggle_key();
        const bool is_toggle = (wparam == toggle_vk) ||
                               (toggle_vk == VK_INSERT && (wparam == VK_END || wparam == VK_F2)) || (wparam == VK_END);
        if (is_toggle && FeatureGates::InternalUI() && !module::core::graphics::ui::IsExternalUIMode())
        {
            toggle_ui_now(hwnd, graphics->org_window_proc);
            return true;
        }
    }

    if (msg == WM_DPICHANGED)
    {
        set_dpi_scale(LOWORD(wparam) / 96.0f);
    }

    const bool persistent_mode = module::core::graphics::ui::c_ui::has_persistent_overlay();
    const bool ui_open = ui_shown();
    if ((ui_open || persistent_mode) && ImGui::GetCurrentContext())
    {
        if (msg == WM_KEYDOWN)
            note_key_for_char_fallback(wparam, lparam);
        else if (msg == WM_CHAR)
            note_native_char(wparam);

        ImGui_ImplWin32_WndProcHandler(hwnd, msg, wparam, lparam);

        if (ui_open)
        {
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
            case WM_SETCURSOR:
                return TRUE;
            // Let WM_KEYUP / WM_SYSKEYUP / mouse-up messages pass through so Roblox
            // never gets stuck thinking a key or button is still held down.
            default:
                break;
            }
        }
        else
        {
            // Main UI hidden, only tools / floating windows remain: the overlay keeps
            // the mouse for gizmo dragging, but keyboard events go to Roblox so the
            // character can still move (WASD), unless an ImGui text field/window is
            // actively being edited.
            const bool imgui_wants_keys =
                ImGui::GetIO().WantTextInput || module::core::graphics::ui::c_ui::floating_window_focused();
            const bool imgui_mouse = ImGui::GetIO().WantCaptureMouse;
            const bool right_down = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
            switch (msg)
            {
            case WM_MOUSEMOVE:
                // Right-mouse camera look goes through to Roblox while the tool
                // overlay still receives the same mouse move for gizmo dragging.
                if (!imgui_mouse && right_down)
                    break;
                return TRUE;
            case WM_RBUTTONDOWN:
            case WM_RBUTTONDBLCLK:
                if (!imgui_mouse)
                    break;
                return TRUE;
            case WM_RBUTTONUP:
                // Always let the right button release reach Roblox so camera look
                // never gets stuck if the cursor moved over a floating window.
                break;
            case WM_LBUTTONDOWN:
            case WM_LBUTTONDBLCLK:
            case WM_MBUTTONDOWN:
            case WM_MBUTTONDBLCLK:
            case WM_XBUTTONDOWN:
            case WM_XBUTTONDBLCLK:
            case WM_MOUSEWHEEL:
            case WM_MOUSEHWHEEL:
            case WM_SETCURSOR:
                return TRUE;
            case WM_KEYDOWN:
            case WM_SYSKEYDOWN:
            case WM_KEYUP:
            case WM_SYSKEYUP:
            case WM_CHAR:
            case WM_DEADCHAR:
            case WM_SYSCHAR:
                if (imgui_wants_keys)
                    return TRUE;
                break;
            default:
                break;
            }
        }
    }

    return CallWindowProc(graphics->org_window_proc, hwnd, msg, wparam, lparam);
}