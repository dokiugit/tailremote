#pragma once

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <memory>
#include <string>
#include <vector>

namespace tv {
class GraphicsCapture;
class WgcBridgeClient;
using Microsoft::WRL::ComPtr;

struct Display {
    std::string id;
    std::wstring name;
    RECT bounds;
    HWND window{};
    bool primary;
    UINT vendor;
    std::string gpu;
    bool hdr = false;
    int refreshRate = 60;
    UINT dpi = 96;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput1> output;
};

std::vector<Display> displays();
void check(HRESULT result, const char* operation);

// Diagnostics: the current thread's Desktop-construction step (which
// sub-step the constructor last reached). Only meaningful while a Desktop
// is being constructed on this thread; "done" after a successful
// construction, "entry" before the first sub-step. The VideoPipeline
// worker constructs each Desktop on its own thread, so this is exactly how
// far the failing constructor got. (2026-12-08)
const char* desktopCtorStep();

enum class CaptureResult { Timeout, Frame, Recreate };

class Desktop {
public:
    explicit Desktop(const Display& display);
    ~Desktop();
    // Acquires and converts on the same D3D11 device.
    CaptureResult captureFrame(unsigned timeout, bool showCursor = false);
    bool capture(unsigned timeout, bool showCursor = false) { return captureFrame(timeout, showCursor) == CaptureResult::Frame; }
    ID3D11Device* device() const { return device_.Get(); }
    ID3D11Texture2D* texture() const { return surface_.Get(); }
    int width() const { return width_; }
    int height() const { return height_; }
    bool cursorEmbedded() const { return cursorEmbedded_; }
    const char* cursorShape() const { return cursorShape_; }
    const char* captureMode() const;
    const char* colorConvertMode() const { return colorConvertMode_; }

private:
    bool openBridge(bool showCursor);
    ULONGLONG firstWgcFrameBy_{};
    ULONGLONG nextBridgeRetryAt_{};
    bool openDefaultCapture(bool showCursor);
    bool initNv12Shader();
    void initVideoProcessorFallback(UINT srcWidth, UINT srcHeight);
    void convert(ID3D11Texture2D* texture);
    void convertWithShader(ID3D11Texture2D* texture);
    ID3D11Texture2D* compositeCursor(ID3D11Texture2D* texture);
    HMONITOR monitor_{};
    RECT bounds_{};
    std::wstring displayName_;
    LUID adapterLuid_{};
    bool monitorCapture_ = false;
    std::unique_ptr<WgcBridgeClient> wgcBridge_;
    bool received_ = false;
    bool lastShowCursor_ = false;
    bool cursorEmbedded_ = false;
    const char* cursorShape_ = "default";
    const char* colorConvertMode_ = "unknown";
    std::unique_ptr<GraphicsCapture> graphics_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGIOutput1> outputDevice_;
    ComPtr<IDXGIOutputDuplication> duplication_;
    ComPtr<ID3D11Texture2D> surface_;
    ComPtr<ID3D11RenderTargetView> yRtv_;
    ComPtr<ID3D11RenderTargetView> uvRtv_;
    ComPtr<ID3D11VertexShader> fullscreenVs_;
    ComPtr<ID3D11PixelShader> yPs_;
    ComPtr<ID3D11PixelShader> uvPs_;
    ComPtr<ID3D11SamplerState> linearSampler_;
    ComPtr<ID3D11RasterizerState> rasterizer_;
    ComPtr<ID3D11Texture2D> srvScratch_;
    ComPtr<ID3D11ShaderResourceView> srvScratchView_;
    ComPtr<ID3D11VideoDevice> video_;
    ComPtr<ID3D11VideoContext> processorContext_;
    ComPtr<ID3D11VideoProcessorEnumerator> formats_;
    ComPtr<ID3D11VideoProcessor> processor_;
    ComPtr<ID3D11VideoProcessorOutputView> output_;
    ComPtr<ID3D11Texture2D> lastFrame_;
    ComPtr<ID3D11Texture2D> composited_;
    ComPtr<IDXGISurface1> compositedSurface_;
    int width_, height_;
};
}
