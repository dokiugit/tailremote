#include "Desktop.h"
#include "DesktopSync.h"
#include <d3d10.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <shellscalingapi.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include "GraphicsCapture.h"
#include "WgcTrayBridge.h"

namespace tv {
Desktop::~Desktop() = default;
void check(HRESULT result, const char* operation) {
    if (FAILED(result)) {
        char message[200];
        std::snprintf(message, sizeof(message), "%s (HRESULT 0x%08lx)", operation, result);
        throw std::runtime_error(message);
    }
}

std::vector<Display> displays() {
    ComPtr<IDXGIFactory1> factory;
    check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
    std::vector<Display> result;
    for (UINT a = 0;; ++a) {
        ComPtr<IDXGIAdapter1> adapter;
        auto hr = factory->EnumAdapters1(a, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        check(hr, "EnumAdapters1");
        DXGI_ADAPTER_DESC1 gpu{};
        check(adapter->GetDesc1(&gpu), "Adapter description");
        for (UINT o = 0;; ++o) {
            ComPtr<IDXGIOutput> output;
            hr = adapter->EnumOutputs(o, &output);
            if (hr == DXGI_ERROR_NOT_FOUND) break;
            check(hr, "EnumOutputs");
            DXGI_OUTPUT_DESC desc{};
            check(output->GetDesc(&desc), "Output description");
            if (!desc.AttachedToDesktop) continue;
            MONITORINFO mi{sizeof(mi)};
            GetMonitorInfoW(desc.Monitor, &mi);
            Display item{};
            item.adapter = adapter;
            check(output.As(&item.output), "DXGI output");
            UINT dpiX = 96, dpiY = 96;
            if (SUCCEEDED(GetDpiForMonitor(desc.Monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) && dpiX)
                item.dpi = dpiX;
            item.name = desc.DeviceName;
            DEVMODEW mode{};
            mode.dmSize = sizeof(mode);
            if (EnumDisplaySettingsW(desc.DeviceName, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
                item.refreshRate = static_cast<int>(mode.dmDisplayFrequency);
            item.id.reserve(item.name.size());
            for (wchar_t ch : item.name) item.id.push_back(static_cast<char>(ch));
            item.id = item.id.substr(item.id.find_last_of('\\') + 1);
            item.bounds = desc.DesktopCoordinates;
            item.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
            item.vendor = gpu.VendorId;
            if (gpu.Description[0]) {
                int len = static_cast<int>(wcsnlen(gpu.Description, 128));
                int bytes = WideCharToMultiByte(CP_UTF8, 0, gpu.Description, len, nullptr, 0, nullptr, nullptr);
                if (bytes > 0) {
                    item.gpu.resize(bytes);
                    WideCharToMultiByte(CP_UTF8, 0, gpu.Description, len, item.gpu.data(), bytes, nullptr, nullptr);
                }
            }
            ComPtr<IDXGIOutput6> output6;
            if (SUCCEEDED(output.As(&output6))) {
                DXGI_OUTPUT_DESC1 desc1{};
                if (SUCCEEDED(output6->GetDesc1(&desc1))) {
                    item.hdr = (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
                }
            }
            result.push_back(std::move(item));
        }
    }
    return result;
}

namespace {
bool switchToInputDesktop() {
    return syncThreadInputDesktop();
}

bool isSecureDesktopActive() {
    HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!input) return false;
    wchar_t name[128]{};
    DWORD needed = 0;
    bool got = GetUserObjectInformationW(input, UOI_NAME, name, sizeof(name), &needed) != FALSE;
    CloseDesktop(input);
    return got && _wcsicmp(name, L"Default") != 0;
}

const char* querySystemCursorShape() {
    struct Entry { HCURSOR handle; const char* css; };
    static const Entry kCursors[] = {
        {LoadCursorW(nullptr, IDC_IBEAM),       "text"},
        {LoadCursorW(nullptr, IDC_HAND),        "pointer"},
        {LoadCursorW(nullptr, IDC_SIZEWE),      "ew-resize"},
        {LoadCursorW(nullptr, IDC_SIZENS),      "ns-resize"},
        {LoadCursorW(nullptr, IDC_SIZENWSE),    "nwse-resize"},
        {LoadCursorW(nullptr, IDC_SIZENESW),    "nesw-resize"},
        {LoadCursorW(nullptr, IDC_SIZEALL),     "move"},
        {LoadCursorW(nullptr, IDC_WAIT),        "wait"},
        {LoadCursorW(nullptr, IDC_APPSTARTING), "progress"},
        {LoadCursorW(nullptr, IDC_CROSS),       "crosshair"},
        {LoadCursorW(nullptr, IDC_NO),          "not-allowed"},
        {LoadCursorW(nullptr, IDC_ARROW),       "default"},
    };
    CURSORINFO ci{sizeof(ci)};
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor)
        return "default";
    for (const auto& e : kCursors) {
        if (ci.hCursor == e.handle) return e.css;
    }
    return "default";
}
const char kRgbToNv12Hlsl[] = R"(
Texture2D srcTex : register(t0);
SamplerState srcSampler : register(s0);

struct VSOut {
    float4 pos : SV_Position;
};

VSOut vsMain(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float psY(VSOut i) : SV_Target {
    float3 rgb = srcTex.Load(int3(int2(i.pos.xy), 0)).rgb;
    return saturate((16.0 + 219.0 * dot(rgb, float3(0.2126, 0.7152, 0.0722))) / 255.0);
}

float2 psUV(VSOut i) : SV_Target {
    uint texW, texH;
    srcTex.GetDimensions(texW, texH);
    // BT.709 4:2:0 left-sited [1,2,1]/4 horizontal + [1,1]/2 vertical chroma prefilter.
    // Two bilinear taps at (2x, 2y+1) and (2x+1, 2y+1) average cols (2x-1, 2x, 2x+1) with
    // weights (0.25, 0.5, 0.25) across rows (2y, 2y+1), attenuating 1px ClearType color fringes.
    float2 inv = 1.0 / float2(texW, texH);
    float2 base = float2(2.0, 2.0) * floor(i.pos.xy);
    float3 rgbL = srcTex.SampleLevel(srcSampler, (base + float2(0.0, 1.0)) * inv, 0).rgb;
    float3 rgbR = srcTex.SampleLevel(srcSampler, (base + float2(1.0, 1.0)) * inv, 0).rgb;
    float3 rgb = 0.5 * (rgbL + rgbR);
    float cb = (128.0 + 224.0 * dot(rgb, float3(-0.114572, -0.385428, 0.5))) / 255.0;
    float cr = (128.0 + 224.0 * dot(rgb, float3(0.5, -0.454153, -0.045847))) / 255.0;
    return saturate(float2(cb, cr));
}
)";

DXGI_FORMAT resolveSrvFormat(DXGI_FORMAT format) {
    if (format == DXGI_FORMAT_B8G8R8A8_TYPELESS) return DXGI_FORMAT_B8G8R8A8_UNORM;
    if (format == DXGI_FORMAT_R8G8B8A8_TYPELESS) return DXGI_FORMAT_R8G8B8A8_UNORM;
    return format;
}

bool compileHlsl(const char* entry, const char* target, ComPtr<ID3DBlob>& blob) {
    ComPtr<ID3DBlob> errors;
    HRESULT hr = D3DCompile(kRgbToNv12Hlsl, sizeof(kRgbToNv12Hlsl) - 1, nullptr, nullptr, nullptr,
        entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &errors);
    return SUCCEEDED(hr) && blob;
}
} // namespace

// Thread-local Desktop-construction step, for diagnostics (see Desktop.h).
// The VideoPipeline worker constructs each Desktop on its own thread, so
// the step recorded here is exactly how far the failing constructor got.
// Reset to "entry" at the start of every construction; "done" on success.
thread_local const char* t_desktopCtorStep = "entry";

const char* desktopCtorStep() {
    return t_desktopCtorStep;
}

Desktop::Desktop(const Display& display) : bounds_(display.bounds), displayName_(display.name), outputDevice_(display.output) {
    t_desktopCtorStep = "entry";
    // The Microsoft Basic Render Driver (RDP session) rejects device creation
    // on its adapter (DXGI_ERROR_UNSUPPORTED, 0x887a0004): fall back to the
    // WARP software rasterizer. Output duplication fails on a foreign device
    // and the GraphicsCapture fallback below takes over, so capture still works.
    // A final attempt drops VIDEO_SUPPORT (only needed by the video-processor
    // colour-conversion fallback; the HLSL path does not need it).
    t_desktopCtorStep = "D3D11CreateDevice";
    HRESULT deviceHr = D3D11CreateDevice(display.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
          D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
          nullptr, 0, D3D11_SDK_VERSION, &device_, nullptr, &context_);
    if (FAILED(deviceHr)) {
        deviceHr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
              D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
              nullptr, 0, D3D11_SDK_VERSION, &device_, nullptr, &context_);
    }
    if (FAILED(deviceHr)) {
        deviceHr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
              D3D11_CREATE_DEVICE_BGRA_SUPPORT,
              nullptr, 0, D3D11_SDK_VERSION, &device_, nullptr, &context_);
    }
    check(deviceHr, "Create capture device");
    t_desktopCtorStep = "D3D multithread protection";
    ComPtr<ID3D10Multithread> protection;
    check(context_.As(&protection), "D3D multithread protection");
    protection->SetMultithreadProtected(TRUE);
    t_desktopCtorStep = "Get display geometry";
    DXGI_OUTPUT_DESC desc{};
    check(display.output->GetDesc(&desc), "Get display geometry");
    monitor_ = desc.Monitor;
    t_desktopCtorStep = "Get capture adapter LUID";
    DXGI_ADAPTER_DESC1 adapter{};
    check(display.adapter->GetDesc1(&adapter), "Get capture adapter LUID");
    adapterLuid_ = adapter.AdapterLuid;
    monitorCapture_ = !display.window;
    if (monitorCapture_) switchToInputDesktop();
    t_desktopCtorStep = "openDefaultCapture/DuplicateOutput";
    if (display.window) {
        graphics_ = std::make_unique<GraphicsCapture>(monitor_, device_.Get(), display.window);
    } else if (isSecureDesktopActive()) {
        outputDevice_->DuplicateOutput(device_.Get(), &duplication_);
    } else if (!openDefaultCapture(false)) {
        if (desc.Rotation != DXGI_MODE_ROTATION_IDENTITY ||
            FAILED(outputDevice_->DuplicateOutput(device_.Get(), &duplication_)))
            graphics_ = std::make_unique<GraphicsCapture>(monitor_, device_.Get());
    }
    const UINT w = display.bounds.right - display.bounds.left, h = display.bounds.bottom - display.bounds.top;
    width_ = std::max(2, int(w) & ~1);
    height_ = std::max(2, int(h) & ~1);
    t_desktopCtorStep = "Create NV12 surface";
    D3D11_TEXTURE2D_DESC target{};
    target.Width = width_;
    target.Height = height_;
    target.MipLevels = target.ArraySize = target.SampleDesc.Count = 1;
    target.Format = DXGI_FORMAT_NV12;
    target.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&target, nullptr, &surface_))) {
        target.BindFlags = D3D11_BIND_RENDER_TARGET;
        check(device_->CreateTexture2D(&target, nullptr, &surface_), "Create NV12 surface");
    }
    t_desktopCtorStep = "initNv12Shader";
    if (!initNv12Shader()) {
        t_desktopCtorStep = "initVideoProcessorFallback";
        initVideoProcessorFallback(w, h);
    }
    t_desktopCtorStep = "done";
}

const char* Desktop::captureMode() const {
    if (wgcBridge_) return "wgc_bridge";
    if (graphics_) return "wgc";
    if (duplication_) return "dxgi";
    return "none";
}

bool Desktop::initNv12Shader() {
    D3D11_RENDER_TARGET_VIEW_DESC yDesc{};
    yDesc.Format = DXGI_FORMAT_R8_UNORM;
    yDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    if (FAILED(device_->CreateRenderTargetView(surface_.Get(), &yDesc, &yRtv_))) return false;

    D3D11_RENDER_TARGET_VIEW_DESC uvDesc{};
    uvDesc.Format = DXGI_FORMAT_R8G8_UNORM;
    uvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    if (FAILED(device_->CreateRenderTargetView(surface_.Get(), &uvDesc, &uvRtv_))) {
        yRtv_.Reset();
        return false;
    }

    ComPtr<ID3DBlob> vsBlob, yBlob, uvBlob;
    if (!compileHlsl("vsMain", "vs_4_0", vsBlob) ||
        !compileHlsl("psY", "ps_4_0", yBlob) ||
        !compileHlsl("psUV", "ps_4_0", uvBlob) ||
        FAILED(device_->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &fullscreenVs_)) ||
        FAILED(device_->CreatePixelShader(yBlob->GetBufferPointer(), yBlob->GetBufferSize(), nullptr, &yPs_)) ||
        FAILED(device_->CreatePixelShader(uvBlob->GetBufferPointer(), uvBlob->GetBufferSize(), nullptr, &uvPs_))) {
        yRtv_.Reset();
        uvRtv_.Reset();
        fullscreenVs_.Reset();
        yPs_.Reset();
        uvPs_.Reset();
        return false;
    }

    D3D11_SAMPLER_DESC samp{};
    samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.ComparisonFunc = D3D11_COMPARISON_NEVER;
    samp.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device_->CreateSamplerState(&samp, &linearSampler_))) {
        yRtv_.Reset();
        uvRtv_.Reset();
        return false;
    }

    D3D11_RASTERIZER_DESC rast{};
    rast.FillMode = D3D11_FILL_SOLID;
    rast.CullMode = D3D11_CULL_NONE;
    rast.DepthClipEnable = FALSE;
    if (FAILED(device_->CreateRasterizerState(&rast, &rasterizer_))) {
        yRtv_.Reset();
        uvRtv_.Reset();
        return false;
    }
    colorConvertMode_ = "hlsl_bt709";
    return true;
}

void Desktop::initVideoProcessorFallback(UINT srcWidth, UINT srcHeight) {
    check(device_.As(&video_), "D3D video device");
    check(context_.As(&processorContext_), "D3D video context");
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
    content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    content.InputWidth = srcWidth;
    content.InputHeight = srcHeight;
    content.OutputWidth = width_;
    content.OutputHeight = height_;
    content.InputFrameRate = content.OutputFrameRate = {60, 1};
    content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    check(video_->CreateVideoProcessorEnumerator(&content, &formats_), "Video conversion formats");
    check(video_->CreateVideoProcessor(formats_.Get(), 0, &processor_), "Video processor");
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view{};
    view.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    check(video_->CreateVideoProcessorOutputView(surface_.Get(), formats_.Get(), &view, &output_), "NV12 output view");
    processorContext_->VideoProcessorSetStreamAutoProcessingMode(processor_.Get(), 0, FALSE);
    ComPtr<ID3D11VideoContext1> vc1;
    ComPtr<ID3D11VideoProcessorEnumerator1> enum1;
    BOOL supported = FALSE;
    if (SUCCEEDED(processorContext_.As(&vc1)) && SUCCEEDED(formats_.As(&enum1)) &&
        SUCCEEDED(enum1->CheckVideoProcessorFormatConversion(
            DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709,
            DXGI_FORMAT_NV12, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, &supported)) &&
        supported) {
        vc1->VideoProcessorSetStreamColorSpace1(processor_.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        vc1->VideoProcessorSetOutputColorSpace1(processor_.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        colorConvertMode_ = "video_processor_cs1";
    } else {
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgb{};
        rgb.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        processorContext_->VideoProcessorSetStreamColorSpace(processor_.Get(), 0, &rgb);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE color{};
        color.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        color.YCbCr_Matrix = 1; // BT.709
        processorContext_->VideoProcessorSetOutputColorSpace(processor_.Get(), &color);
        colorConvertMode_ = "video_processor_legacy";
    }
}

bool Desktop::openDefaultCapture(bool showCursor) {
    // Try the user-session tray bridge first: returns in 0ms when absent (normal user mode or lock screen),
    // and avoids a 2s in-process WGC stall when running as SYSTEM in service mode.
    if (openBridge(showCursor)) return true;
    try {
        graphics_ = std::make_unique<GraphicsCapture>(monitor_, device_.Get(), nullptr, showCursor, true);
        firstWgcFrameBy_ = GetTickCount64() + 2000;
        return true;
    } catch (...) {}
    return false;
}

bool Desktop::openBridge(bool showCursor) {
    wgcBridge_ = WgcBridgeClient::connect(device_.Get(), adapterLuid_, displayName_,
        bounds_.right - bounds_.left, bounds_.bottom - bounds_.top, showCursor);
    return bool(wgcBridge_);
}

ID3D11Texture2D* Desktop::compositeCursor(ID3D11Texture2D* texture) {
    D3D11_TEXTURE2D_DESC srcDesc{};
    texture->GetDesc(&srcDesc);
    if (!composited_) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = srcDesc.Width;
        desc.Height = srcDesc.Height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_GDI_COMPATIBLE;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &composited_)) ||
            FAILED(composited_.As(&compositedSurface_))) {
            composited_.Reset();
            compositedSurface_.Reset();
            return texture;
        }
    }
    context_->CopyResource(composited_.Get(), texture);
    CURSORINFO ci{sizeof(ci)};
    if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor) {
        ICONINFO ii{};
        int hotX = 0, hotY = 0;
        if (GetIconInfo(ci.hCursor, &ii)) {
            hotX = static_cast<int>(ii.xHotspot);
            hotY = static_cast<int>(ii.yHotspot);
            if (ii.hbmMask) DeleteObject(ii.hbmMask);
            if (ii.hbmColor) DeleteObject(ii.hbmColor);
        }
        const int x = ci.ptScreenPos.x - bounds_.left - hotX;
        const int y = ci.ptScreenPos.y - bounds_.top - hotY;
        if (x > -256 && y > -256 && x < static_cast<int>(srcDesc.Width) && y < static_cast<int>(srcDesc.Height)) {
            HDC hdc = nullptr;
            if (SUCCEEDED(compositedSurface_->GetDC(FALSE, &hdc))) {
                DrawIconEx(hdc, x, y, ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
                compositedSurface_->ReleaseDC(nullptr);
            }
        }
    }
    return composited_.Get();
}

CaptureResult Desktop::captureFrame(unsigned timeout, bool showCursor) {
    cursorShape_ = querySystemCursorShape();
    bool sizeMismatch = false;
    auto convertFrame = [this, &sizeMismatch](ID3D11Texture2D* texture, auto size) {
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        if ((monitorCapture_ && (size.Width != bounds_.right - bounds_.left || size.Height != bounds_.bottom - bounds_.top)) ||
            int(desc.Width) != (bounds_.right - bounds_.left) || int(desc.Height) != (bounds_.bottom - bounds_.top)) {
            sizeMismatch = true;
            return;
        }
        convert(texture);
    };
    if (wgcBridge_) {
        cursorEmbedded_ = false;
        if (!isSecureDesktopActive()) {
            auto result = wgcBridge_->read(timeout, showCursor, [this](auto* texture) { convert(texture); });
            if (result == BridgeResult::Frame) return CaptureResult::Frame;
            if (result == BridgeResult::Timeout) return CaptureResult::Timeout;
            if (result == BridgeResult::Recreate) return CaptureResult::Recreate;
        }
        wgcBridge_.reset();
        nextBridgeRetryAt_ = GetTickCount64() + 2000;
        received_ = false;
        lastFrame_.Reset();
    }
    if (graphics_) {
        cursorEmbedded_ = false;
        graphics_->setCursor(showCursor);
        try {
            if (graphics_->read(timeout, convertFrame)) {
                firstWgcFrameBy_ = 0;
                return sizeMismatch ? CaptureResult::Recreate : CaptureResult::Frame;
            }
            if (!monitorCapture_ || (!isSecureDesktopActive() &&
                (!firstWgcFrameBy_ || GetTickCount64() < firstWgcFrameBy_)))
                return CaptureResult::Timeout;
        } catch (const winrt::hresult_error&) {
            if (!monitorCapture_) throw;
        }
        graphics_.reset();
        firstWgcFrameBy_ = 0;
        if (!isSecureDesktopActive() && openBridge(showCursor)) return CaptureResult::Timeout;
    }
    if (monitorCapture_ && !isSecureDesktopActive()) {
        const ULONGLONG now = GetTickCount64();
        if (now >= nextBridgeRetryAt_) {
            nextBridgeRetryAt_ = now + 2000;
            if (openBridge(showCursor)) {
                duplication_.Reset();
                received_ = false;
                lastFrame_.Reset();
                cursorEmbedded_ = false;
                return CaptureResult::Timeout;
            }
        }
    }
    if (!duplication_) {
        switchToInputDesktop();
        if (FAILED(outputDevice_->DuplicateOutput(device_.Get(), &duplication_)))
            return CaptureResult::Timeout;
    }
    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> resource;
    auto hr = duplication_->AcquireNextFrame(timeout, &info, &resource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT && (received_ || isSecureDesktopActive())) {
        if (showCursor != lastShowCursor_ && lastFrame_) {
            lastShowCursor_ = showCursor;
            convert(showCursor ? compositeCursor(lastFrame_.Get()) : lastFrame_.Get());
            return CaptureResult::Frame;
        }
        return CaptureResult::Timeout;
    }
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        cursorEmbedded_ = false;
        // Switch thread desktop (e.g., Default <-> Winlogon for lock screen / UAC).
        switchToInputDesktop();
        duplication_.Reset();
        // When returning from Winlogon to Default desktop, switch back to borderless WGC so drag cursors stay hidden.
        received_ = false;
        lastFrame_.Reset();
        if (monitorCapture_ && !isSecureDesktopActive() && openDefaultCapture(showCursor))
            return CaptureResult::Timeout;
        if (SUCCEEDED(outputDevice_->DuplicateOutput(device_.Get(), &duplication_)))
            return CaptureResult::Timeout;
        if (isSecureDesktopActive())
            return CaptureResult::Timeout;
    }
    if (hr == DXGI_ERROR_WAIT_TIMEOUT || hr == DXGI_ERROR_ACCESS_LOST) {
        try {
            graphics_ = std::make_unique<GraphicsCapture>(monitor_, device_.Get(), nullptr, showCursor);
        } catch (const winrt::hresult_error&) {
            if (hr == DXGI_ERROR_WAIT_TIMEOUT) return CaptureResult::Timeout;
            duplication_.Reset();
            if (FAILED(outputDevice_->DuplicateOutput(device_.Get(), &duplication_)))
                return CaptureResult::Timeout;
            return CaptureResult::Timeout;
        }
        duplication_.Reset();
        if (graphics_->read(timeout, convertFrame))
            return sizeMismatch ? CaptureResult::Recreate : CaptureResult::Frame;
        return CaptureResult::Timeout;
    }
    check(hr, "Acquire desktop frame");
    struct Release { IDXGIOutputDuplication* duplication; ~Release(){ duplication->ReleaseFrame(); } } release{duplication_.Get()};
    if (info.LastMouseUpdateTime.QuadPart != 0) {
        if (info.PointerPosition.Visible) {
            cursorEmbedded_ = false;
        } else {
            CURSORINFO ci{sizeof(ci)};
            cursorEmbedded_ = !showCursor && GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) != 0;
        }
    }
    ComPtr<ID3D11Texture2D> texture;
    check(resource.As(&texture), "Desktop texture");
    D3D11_TEXTURE2D_DESC frameDesc{};
    texture->GetDesc(&frameDesc);
    if (int(frameDesc.Width) != (bounds_.right - bounds_.left) || int(frameDesc.Height) != (bounds_.bottom - bounds_.top)) {
        return CaptureResult::Recreate;
    }
    if (!lastFrame_) {
        D3D11_TEXTURE2D_DESC desc = frameDesc;
        desc.MiscFlags = 0;
        device_->CreateTexture2D(&desc, nullptr, &lastFrame_);
    }
    if (lastFrame_) context_->CopyResource(lastFrame_.Get(), texture.Get());
    lastShowCursor_ = showCursor;
    convert(showCursor ? compositeCursor(texture.Get()) : texture.Get());
    received_ = true;
    return CaptureResult::Frame;
}
void Desktop::convertWithShader(ID3D11Texture2D* texture) {
    D3D11_TEXTURE2D_DESC srcDesc{};
    texture->GetDesc(&srcDesc);

    const DXGI_FORMAT viewFormat = resolveSrvFormat(srcDesc.Format);
    ComPtr<ID3D11ShaderResourceView> directSrv;
    ID3D11ShaderResourceView* srv = nullptr;
    if ((srcDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0) {
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        const D3D11_SHADER_RESOURCE_VIEW_DESC* descPtr = nullptr;
        if (viewFormat != srcDesc.Format) {
            srvDesc.Format = viewFormat;
            srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvDesc.Texture2D.MipLevels = 1;
            descPtr = &srvDesc;
        }
        if (SUCCEEDED(device_->CreateShaderResourceView(texture, descPtr, &directSrv))) {
            srv = directSrv.Get();
        }
    }
    if (!srv) {
        bool recreate = !srvScratch_ || !srvScratchView_;
        if (!recreate) {
            D3D11_TEXTURE2D_DESC cached{};
            srvScratch_->GetDesc(&cached);
            recreate = (cached.Width != srcDesc.Width || cached.Height != srcDesc.Height || cached.Format != viewFormat);
        }
        if (recreate) {
            srvScratch_.Reset();
            srvScratchView_.Reset();
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = srcDesc.Width;
            desc.Height = srcDesc.Height;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = viewFormat;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            check(device_->CreateTexture2D(&desc, nullptr, &srvScratch_), "Create NV12 shader scratch texture");
            check(device_->CreateShaderResourceView(srvScratch_.Get(), nullptr, &srvScratchView_), "Create NV12 shader scratch SRV");
        }
        context_->CopyResource(srvScratch_.Get(), texture);
        srv = srvScratchView_.Get();
    }

    ID3D11SamplerState* sampler = linearSampler_.Get();
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->RSSetState(rasterizer_.Get());
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    context_->OMSetDepthStencilState(nullptr, 0);
    context_->VSSetShader(fullscreenVs_.Get(), nullptr, 0);
    context_->PSSetSamplers(0, 1, &sampler);
    context_->PSSetShaderResources(0, 1, &srv);

    // Y Pass (width_ x height_)
    D3D11_VIEWPORT yVp{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
    ID3D11RenderTargetView* rtv = yRtv_.Get();
    context_->RSSetViewports(1, &yVp);
    context_->OMSetRenderTargets(1, &rtv, nullptr);
    context_->PSSetShader(yPs_.Get(), nullptr, 0);
    context_->Draw(3, 0);

    // UV Pass ((width_ / 2) x (height_ / 2))
    D3D11_VIEWPORT uvVp{0.0f, 0.0f, static_cast<float>(width_ / 2), static_cast<float>(height_ / 2), 0.0f, 1.0f};
    rtv = uvRtv_.Get();
    context_->RSSetViewports(1, &uvVp);
    context_->OMSetRenderTargets(1, &rtv, nullptr);
    context_->PSSetShader(uvPs_.Get(), nullptr, 0);
    context_->Draw(3, 0);

    ID3D11RenderTargetView* nullRtv = nullptr;
    ID3D11ShaderResourceView* nullSrv = nullptr;
    context_->OMSetRenderTargets(1, &nullRtv, nullptr);
    context_->PSSetShaderResources(0, 1, &nullSrv);
}

void Desktop::convert(ID3D11Texture2D* texture) {
    if (yRtv_ && uvRtv_ && fullscreenVs_ && yPs_ && uvPs_) {
        convertWithShader(texture);
        return;
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC view{};
    view.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorInputView> input;
    check(video_->CreateVideoProcessorInputView(texture, formats_.Get(), &view, &input), "Desktop input view");
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = input.Get();
    check(processorContext_->VideoProcessorBlt(processor_.Get(), output_.Get(), 0, 1, &stream), "Convert desktop to NV12");
}
}
