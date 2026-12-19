#include "WgcTrayBridge.h"
#include "GraphicsCapture.h"

#include <d3d10.h>
#include <d3d11_1.h>
#include <sddl.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <iterator>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace tv {
namespace {
constexpr DWORD attached = 2; // Client opened both named objects.
constexpr DWORD protocol = 0x31434757; // WGC1
enum class Status : DWORD { Starting, Ready, Unsupported, Recreate };
struct StartRequest {
    DWORD version = protocol;
    LUID adapter{};
    UINT width{}, height{};
    DWORD cursor{};
    wchar_t display[CCHDEVICENAME]{};
};
struct Reply {
    Status status = Status::Unsupported;
    GUID resources{};
};
static_assert(sizeof(StartRequest) == 88 && sizeof(Reply) == 20);

// Serializes serveCapture: two concurrent GraphicsCapture sessions on the
// same WARP adapter/monitor must not overlap (fast client reconnect while
// the previous session is still tearing down). serveCapture takes this with
// a 500 ms try-lock; on failure it replies Unsupported and the client
// retries through Desktop::openBridge.
std::timed_mutex g_captureMutex;

struct Security {
    PSECURITY_DESCRIPTOR descriptor{};
    SECURITY_ATTRIBUTES attributes{sizeof(attributes)};
    Security() {
        winrt::check_bool(ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;GA;;;SY)(A;;GA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr));
        attributes.lpSecurityDescriptor = descriptor;
    }
    ~Security() { LocalFree(descriptor); }
};

std::wstring pipeName() {
    DWORD session{};
    winrt::check_bool(ProcessIdToSessionId(GetCurrentProcessId(), &session));
    return L"\\\\.\\pipe\\TailRemote.WgcBridge." + std::to_wstring(session);
}

std::wstring resourceName(const GUID& id) {
    wchar_t guid[40]{};
    if (!StringFromGUID2(id, guid, static_cast<int>(std::size(guid)))) throw std::runtime_error("Invalid resource ID");
    return std::wstring(L"Local\\TailRemote.WgcBridge.") + guid;
}

bool isLocalTray(HANDLE pipe) {
    ULONG pid{}, session{};
    DWORD ownSession{};
    if (!GetNamedPipeServerProcessId(pipe, &pid) || !GetNamedPipeServerSessionId(pipe, &session) ||
        !ProcessIdToSessionId(GetCurrentProcessId(), &ownSession) || session != ownSession) return false;
    winrt::handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process) return false;
    wchar_t peer[32768], own[32768];
    DWORD peerSize = static_cast<DWORD>(std::size(peer)), ownSize = static_cast<DWORD>(std::size(own));
    return QueryFullProcessImageNameW(process.get(), 0, peer, &peerSize) &&
        QueryFullProcessImageNameW(GetCurrentProcess(), 0, own, &ownSize) && _wcsicmp(peer, own) == 0;
}

enum class IO { Received, Empty, Closed };
template<typename T> IO receive(HANDLE pipe, T& value, DWORD timeoutMs = 0) {
    // Fast-path polling: nol alokasi event & nol CancelIoEx jika tidak ada pesan masuk
    if (timeoutMs == 0) {
        DWORD available = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) {
            return IO::Closed;
        }
        if (available == 0) {
            return IO::Empty;
        }
    }

    winrt::handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event) return IO::Closed;

    OVERLAPPED ov{};
    ov.hEvent = event.get();
    DWORD bytes = 0;
    if (!ReadFile(pipe, &value, sizeof(value), &bytes, &ov)) {
        DWORD err = GetLastError();
        if (err != ERROR_IO_PENDING) return IO::Closed;

        DWORD waitTimeout = (timeoutMs == 0) ? 50 : timeoutMs;
        DWORD wait = WaitForSingleObject(ov.hEvent, waitTimeout);
        if (wait == WAIT_TIMEOUT) {
            CancelIoEx(pipe, &ov);
            // Wajib tunggu pembatalan selesai sebelum ov & value keluar dari scope
            if (!GetOverlappedResult(pipe, &ov, &bytes, TRUE)) {
                return (GetLastError() == ERROR_OPERATION_ABORTED) ? IO::Empty : IO::Closed;
            }
            return (bytes == sizeof(value)) ? IO::Received : IO::Closed;
        }
        if (wait != WAIT_OBJECT_0 || !GetOverlappedResult(pipe, &ov, &bytes, FALSE)) {
            if (wait != WAIT_OBJECT_0) {
                CancelIoEx(pipe, &ov);
                DWORD dummy = 0;
                GetOverlappedResult(pipe, &ov, &dummy, TRUE);
            }
            return IO::Closed;
        }
    }
    return (bytes == sizeof(value)) ? IO::Received : IO::Closed;
}

template<typename T> bool send(HANDLE pipe, const T& value, DWORD timeoutMs = 1000) {
    winrt::handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event) return false;

    OVERLAPPED ov{};
    ov.hEvent = event.get();
    DWORD bytes = 0;
    if (!WriteFile(pipe, &value, sizeof(value), &bytes, &ov)) {
        if (GetLastError() != ERROR_IO_PENDING) return false;
        DWORD wait = WaitForSingleObject(ov.hEvent, timeoutMs);
        if (wait != WAIT_OBJECT_0) {
            CancelIoEx(pipe, &ov);
            DWORD dummy = 0;
            GetOverlappedResult(pipe, &ov, &dummy, TRUE);
            return false;
        }
        if (!GetOverlappedResult(pipe, &ov, &bytes, FALSE)) return false;
    }
    return bytes == sizeof(value);
}

struct Target {
    ComPtr<IDXGIAdapter1> adapter;
    HMONITOR monitor{};
};

Target findTarget(const StartRequest& request) {
    for (auto& display : displays()) {
        if (_wcsicmp(display.name.c_str(), request.display) != 0) continue;
        DXGI_ADAPTER_DESC1 adapter{};
        DXGI_OUTPUT_DESC output{};
        winrt::check_hresult(display.adapter->GetDesc1(&adapter));
        if (adapter.AdapterLuid.HighPart != request.adapter.HighPart || adapter.AdapterLuid.LowPart != request.adapter.LowPart)
            continue;
        winrt::check_hresult(display.output->GetDesc(&output));
        return {display.adapter, output.Monitor};
    }
    throw std::runtime_error("Monitor unavailable on requested adapter");
}

void serveCaptureImpl(HANDLE pipe, const StartRequest& request, Security& security, const std::atomic_bool& quitting) {
    wchar_t startLog[160]{};
    swprintf_s(startLog, L"TailRemote WGC bridge: serveCapture start (width=%u, height=%u, cursor=%u)\n",
        request.width, request.height, request.cursor);
    OutputDebugStringW(startLog);
    auto target = findTarget(request);
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    // The Microsoft Basic Render Driver (RDP session) rejects device creation
    // on its adapter (DXGI_ERROR_UNSUPPORTED, 0x887a0004): fall back to the
    // WARP software rasterizer, mirroring Desktop.cpp. BGRA_SUPPORT stays
    // enabled on both attempts (required for WGC / IDirect3DDevice interop).
    HRESULT deviceHr = D3D11CreateDevice(target.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context);
    if (FAILED(deviceHr)) {
        wchar_t warpLog[160]{};
        swprintf_s(warpLog, L"TailRemote WGC bridge: hardware D3D11 device creation failed (hr=0x%08X), falling back to WARP\n",
            static_cast<unsigned int>(deviceHr));
        OutputDebugStringW(warpLog);
        deviceHr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context);
    }
    winrt::check_hresult(deviceHr);
    // Log the active D3D11 adapter (Description/VendorId/DeviceId) so the
    // hardware-vs-WARP path is visible in DebugView. WARP (Microsoft Basic
    // Render Driver) is VendorId 0x1414, DeviceId 0x8c.
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> activeAdapter;
    DXGI_ADAPTER_DESC activeDesc{};
    if (SUCCEEDED(device.As(&dxgiDevice)) &&
        SUCCEEDED(dxgiDevice->GetAdapter(&activeAdapter)) &&
        SUCCEEDED(activeAdapter->GetDesc(&activeDesc))) {
        wchar_t adapterLog[220]{};
        swprintf_s(adapterLog,
            L"TailRemote WGC bridge: active D3D11 adapter='%s' (VendorId=0x%04X, DeviceId=0x%04X)\n",
            activeDesc.Description, activeDesc.VendorId, activeDesc.DeviceId);
        OutputDebugStringW(adapterLog);
    }
    ComPtr<ID3D10Multithread> protection;
    winrt::check_hresult(context.As(&protection));
    protection->SetMultithreadProtected(TRUE);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = request.width;
    desc.Height = request.height;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    ComPtr<ID3D11Texture2D> texture;
    OutputDebugStringW(L"TailRemote WGC bridge: serveCapture before CreateTexture2D");
    winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, &texture));
    ComPtr<IDXGIResource1> resource;
    ComPtr<IDXGIKeyedMutex> mutex;
    winrt::check_hresult(texture.As(&resource));
    winrt::check_hresult(texture.As(&mutex));

    Reply reply{Status::Ready};
    winrt::check_hresult(CoCreateGuid(&reply.resources));
    auto name = resourceName(reply.resources);
    winrt::handle shared;
    OutputDebugStringW(L"TailRemote WGC bridge: serveCapture before CreateSharedHandle");
    winrt::check_hresult(resource->CreateSharedHandle(&security.attributes,
        DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, name.c_str(), shared.put()));
    winrt::handle event(CreateEventW(&security.attributes, FALSE, FALSE, (name + L".Frame").c_str()));
    winrt::check_bool(bool(event));
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        OutputDebugStringW(L"TailRemote WGC bridge: serveCapture Frame event already exists, exiting\n");
        return;
    }
    OutputDebugStringW(L"TailRemote WGC bridge: serveCapture before GraphicsCapture ctor");
    GraphicsCapture capture(target.monitor, device.Get(), nullptr, request.cursor != 0, true);
    OutputDebugStringW(L"TailRemote WGC bridge: serveCapture GraphicsCapture ctor done");
    OutputDebugStringW(L"TailRemote WGC bridge: serveCapture before send(Ready)");
    if (!send(pipe, reply)) {
        OutputDebugStringW(L"TailRemote WGC bridge: serveCapture send(Ready) failed, exiting\n");
        return;
    }

    auto attachDeadline = GetTickCount64() + 1000;
    bool clientReady = false;
    while (!quitting) {
        DWORD cursor{};
        auto control = receive(pipe, cursor);
        if (control == IO::Closed) {
            OutputDebugStringW(L"TailRemote WGC bridge: serveCapture IO::Closed from client, exiting\n");
            return;
        }
        if (!clientReady) {
            if (control == IO::Received && cursor == attached) clientReady = true;
            else if (control == IO::Received || GetTickCount64() >= attachDeadline) {
                wchar_t attachLog[192]{};
                swprintf_s(attachLog,
                    L"TailRemote WGC bridge: serveCapture attach failed (control=%d, cursor=%u, timedOut=%d), exiting\n",
                    static_cast<int>(control), cursor, GetTickCount64() >= attachDeadline ? 1 : 0);
                OutputDebugStringW(attachLog);
                return;
            }
            else Sleep(1);
            continue;
        }
        if (control == IO::Received) {
            if (cursor > 1) {
                wchar_t cursorLog[160]{};
                swprintf_s(cursorLog, L"TailRemote WGC bridge: serveCapture invalid cursor value=%u, exiting\n", cursor);
                OutputDebugStringW(cursorLog);
                return;
            }
            capture.setCursor(cursor != 0);
        }
        bool resized = false;
        capture.read(8, [&](ID3D11Texture2D* frame, auto size) {
            D3D11_TEXTURE2D_DESC actual{};
            frame->GetDesc(&actual);
            resized = UINT(size.Width) != desc.Width || UINT(size.Height) != desc.Height ||
                actual.Width != desc.Width || actual.Height != desc.Height;
            if (resized) return;
            HRESULT acquired = mutex->AcquireSync(0, 50);
            if (acquired == WAIT_TIMEOUT) return;
            if (acquired != S_OK) throw std::runtime_error("Capture texture mutex abandoned");
            context->CopyResource(texture.Get(), frame);
            context->Flush();
            winrt::check_hresult(mutex->ReleaseSync(1));
            winrt::check_bool(SetEvent(event.get()));
        });
        if (resized) {
            bool recreateSent = send(pipe, Reply{Status::Recreate});
            wchar_t resizeLog[160]{};
            swprintf_s(resizeLog, L"TailRemote WGC bridge: serveCapture resized, Recreate sent=%d, exiting\n",
                recreateSent ? 1 : 0);
            OutputDebugStringW(resizeLog);
            if (recreateSent) SetEvent(event.get());
            return;
        }
    }
    OutputDebugStringW(L"TailRemote WGC bridge: serveCapture quitting, exiting normally\n");
}

// Logging wrapper: catch (and rethrow) so every exception leaving serveCapture
// is recorded with its HRESULT/message before servePipe handles it. No logic change.
void serveCapture(HANDLE pipe, const StartRequest& request, Security& security, const std::atomic_bool& quitting) {
    std::unique_lock<std::timed_mutex> captureLock(g_captureMutex, std::chrono::milliseconds(500));
    if (!captureLock.owns_lock()) {
        OutputDebugStringW(L"TailRemote WGC bridge: serveCapture skipped, previous capture still active\n");
        send(pipe, Reply{Status::Unsupported});
        return;
    }
    try {
        serveCaptureImpl(pipe, request, security, quitting);
    } catch (const winrt::hresult_error& e) {
        winrt::hstring msg = e.message();
        wchar_t log[512]{};
        swprintf_s(log, L"TailRemote WGC bridge: serveCapture caught hresult_error hr=0x%08X msg=%s\n",
            static_cast<unsigned int>(e.code()), msg.c_str());
        OutputDebugStringW(log);
        throw;
    } catch (const std::exception& e) {
        wchar_t log[512]{};
        swprintf_s(log, L"TailRemote WGC bridge: serveCapture caught std::exception what=%hs\n", e.what());
        OutputDebugStringW(log);
        throw;
    } catch (...) {
        OutputDebugStringW(L"TailRemote WGC bridge: serveCapture caught unknown exception\n");
        throw;
    }
}

void servePipe(HANDLE pipe, Security& security, const std::atomic_bool& quitting) {
    StartRequest request{};
    auto deadline = GetTickCount64() + 1000;
    while (!quitting && GetTickCount64() < deadline) {
        auto status = receive(pipe, request);
        if (status == IO::Closed) {
            OutputDebugStringW(L"TailRemote WGC bridge: servePipe IO::Closed from client, exiting\n");
            return;
        }
        if (status == IO::Empty) { Sleep(2); continue; }
        if (request.version != protocol || !request.width || !request.height ||
            request.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            request.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            request.display[CCHDEVICENAME - 1] != 0 || request.cursor > 1) {
            OutputDebugStringW(L"TailRemote WGC bridge: servePipe invalid StartRequest, exiting\n");
            return;
        }
        if (!send(pipe, Reply{Status::Starting})) {
            OutputDebugStringW(L"TailRemote WGC bridge: servePipe send(Starting) failed, exiting\n");
            return;
        }
        try { serveCapture(pipe, request, security, quitting); }
        catch (const winrt::hresult_error& e) {
            winrt::hstring msg = e.message();
            wchar_t log[512]{};
            swprintf_s(log, L"TailRemote WGC bridge: servePipe caught hresult_error hr=0x%08X msg=%s\n",
                static_cast<unsigned int>(e.code()), msg.c_str());
            OutputDebugStringW(log);
            send(pipe, Reply{Status::Unsupported});
        }
        catch (const std::exception& e) {
            wchar_t log[512]{};
            swprintf_s(log, L"TailRemote WGC bridge: servePipe caught std::exception what=%hs\n", e.what());
            OutputDebugStringW(log);
            send(pipe, Reply{Status::Unsupported});
        }
        catch (...) {
            OutputDebugStringW(L"TailRemote WGC bridge: servePipe caught unknown exception\n");
            send(pipe, Reply{Status::Unsupported});
        }
        OutputDebugStringW(L"TailRemote WGC bridge: servePipe serveCapture returned, exiting\n");
        return;
    }
    OutputDebugStringW(L"TailRemote WGC bridge: servePipe deadline expired or quitting, exiting\n");
}
}

void runWgcTrayBridgeServer(const std::atomic_bool& quitting) {
    // Hold the process MTA for the whole lifetime of the bridge server.
    // Previously each worker jthread owned the only MTA reference: when the
    // Test 1 worker exited, its winrt::uninit_apartment() dropped the MTA
    // refcount 1 -> 0 and tore down COM/WinRT, while the activation
    // factory cache (not cleared by uninit_apartment) kept stale pointers
    // from Test 1. The next session's first WinRT call (GraphicsCapture
    // ctor) then hit the broken MTA/factory state: hang, then a fatal
    // crash when a parallel retry entered. The guard is constructed BEFORE
    // the try block and destroyed AFTER it, so all worker jthreads
    // (declared inside the try) are joined before clear_factory_cache()
    // / uninit_apartment() run. Workers keep their own init/uninit calls;
    // those now only move the refcount 2 -> 1, never 1 -> 0.
    winrt::init_apartment();
    struct ServerApartmentGuard {
        ~ServerApartmentGuard() {
            winrt::clear_factory_cache();
            winrt::uninit_apartment();
        }
    } serverApartment;
    try {
        Security security;
        auto name = pipeName();
        constexpr DWORD kMaxBridgeClients = 8;
        struct Worker {
            std::atomic_bool done{false};
            std::jthread thread;
        };
        std::vector<std::unique_ptr<Worker>> workers;
        auto reapWorkers = [&]() {
            workers.erase(
                std::remove_if(workers.begin(), workers.end(),
                    [](const std::unique_ptr<Worker>& w) { return w->done.load(std::memory_order_acquire); }),
                workers.end());
        };
        auto createInstance = [&](bool first) {
            DWORD openMode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
                (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
            return winrt::file_handle(CreateNamedPipeW(name.c_str(), openMode,
                PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_REJECT_REMOTE_CLIENTS,
                kMaxBridgeClients, 4096, 4096, 0, &security.attributes));
        };

        OutputDebugStringW(L"TailRemote WGC bridge: server starting\n");
        winrt::file_handle pipe = createInstance(true);
        if (!pipe) {
            DWORD err = GetLastError();
            wchar_t log[192]{};
            swprintf_s(log, L"TailRemote WGC bridge: createInstance(true) failed (err=%lu), server exiting\n", err);
            OutputDebugStringW(log);
            return;
        }
        while (!quitting) {
            reapWorkers();
            if (!pipe) {
                if (workers.size() >= kMaxBridgeClients) {
                    Sleep(50);
                    continue;
                }
                pipe = createInstance(false);
                if (!pipe) {
                    DWORD err = GetLastError();
                    wchar_t log[192]{};
                    swprintf_s(log, L"TailRemote WGC bridge: createInstance(false) failed (err=%lu), retrying in 50ms\n", err);
                    OutputDebugStringW(log);
                    Sleep(50);
                    continue;
                }
            }
            // Dedicated manual-reset event for the accept OVERLAPPED. Waiting on
            // the pipe handle itself is unreliable (its signal state collides
            // with other I/O on the handle), so wait on this event instead.
            // RAII: closed automatically at the end of this iteration.
            winrt::handle acceptEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            OVERLAPPED accept{};
            accept.hEvent = acceptEvent.get();
            DWORD bytes{};
            if (!ConnectNamedPipe(pipe.get(), &accept)) {
                auto error = GetLastError();
                if (error == ERROR_IO_PENDING) {
                    while (!quitting && WaitForSingleObject(acceptEvent.get(), 100) == WAIT_TIMEOUT) {
                        reapWorkers();
                    }
                    if (quitting) CancelIoEx(pipe.get(), &accept);
                    if (!GetOverlappedResult(pipe.get(), &accept, &bytes, TRUE)) {
                        DWORD err = GetLastError();
                        wchar_t log[192]{};
                        swprintf_s(log, L"TailRemote WGC bridge: accept GetOverlappedResult failed (err=%lu), disconnecting\n", err);
                        OutputDebugStringW(log);
                        DisconnectNamedPipe(pipe.get());
                        continue;
                    }
                } else if (error != ERROR_PIPE_CONNECTED) {
                    if (error == ERROR_NO_DATA) {
                        DisconnectNamedPipe(pipe.get());
                        continue;
                    }
                    // Any other ConnectNamedPipe error used to kill the whole bridge
                    // server (break) — that is the pipe-GONE branch: the thread died
                    // after session 1 and no pipe was ever recreated. Recreate the
                    // listening instance instead so the bridge survives the error.
                    wchar_t acceptLog[160]{};
                    swprintf_s(acceptLog,
                        L"TailRemote WGC bridge: ConnectNamedPipe failed (error=%lu), recreating pipe instance\n",
                        error);
                    OutputDebugStringW(acceptLog);
                    DisconnectNamedPipe(pipe.get());
                    pipe = winrt::file_handle{};
                    Sleep(50);
                    continue;
                }
            }
            auto clientPipe = std::move(pipe);
            workers.push_back(std::make_unique<Worker>());
            Worker* raw = workers.back().get();
            raw->thread = std::jthread([p = std::move(clientPipe), &security, &quitting, raw]() mutable {
                try {
                    winrt::init_apartment();
                    struct Uninit { ~Uninit() { winrt::uninit_apartment(); } } uninit;
                    // PIPE_NOWAIT is not supported combined with FILE_FLAG_OVERLAPPED
                    // (LAN Manager 2.0 compatibility mode); send()/receive() already
                    // use OVERLAPPED + GetOverlappedResult.
                    DWORD mode = PIPE_READMODE_MESSAGE;
                    if (SetNamedPipeHandleState(p.get(), &mode, nullptr, nullptr)) {
                        servePipe(p.get(), security, quitting);
                        // DisconnectNamedPipe discards unread replies. Give the client time to read and close.
                        auto end = GetTickCount64() + 1000;
                        while (!quitting && GetTickCount64() < end &&
                            PeekNamedPipe(p.get(), nullptr, 0, nullptr, nullptr, nullptr)) Sleep(2);
                    }
                    DisconnectNamedPipe(p.get());
                } catch (const winrt::hresult_error& e) {
                    winrt::hstring msg = e.message();
                    wchar_t log[512]{};
                    swprintf_s(log, L"TailRemote WGC bridge: worker thread caught hresult_error hr=0x%08X msg=%s\n",
                        static_cast<unsigned int>(e.code()), msg.c_str());
                    OutputDebugStringW(log);
                } catch (const std::exception& e) {
                    wchar_t log[512]{};
                    swprintf_s(log, L"TailRemote WGC bridge: worker thread caught std::exception what=%hs\n", e.what());
                    OutputDebugStringW(log);
                } catch (...) {
                    OutputDebugStringW(L"TailRemote WGC bridge: worker thread caught unknown exception\n");
                }
                raw->done.store(true, std::memory_order_release);
            });
        }
        OutputDebugStringW(L"TailRemote WGC bridge: server loop exiting (quitting)\n");
    } catch (const winrt::hresult_error& e) {
        winrt::hstring msg = e.message();
        wchar_t log[512]{};
        swprintf_s(log, L"TailRemote WGC bridge: runWgcTrayBridgeServer caught hresult_error hr=0x%08X msg=%s, server exiting\n",
            static_cast<unsigned int>(e.code()), msg.c_str());
        OutputDebugStringW(log);
    } catch (const std::exception& e) {
        wchar_t log[512]{};
        swprintf_s(log, L"TailRemote WGC bridge: runWgcTrayBridgeServer caught std::exception what=%hs, server exiting\n", e.what());
        OutputDebugStringW(log);
    } catch (...) { OutputDebugStringW(L"TailRemote WGC tray bridge unavailable\n"); }
}

struct WgcBridgeClient::State {
    winrt::file_handle pipe;
    winrt::handle event;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<IDXGIKeyedMutex> mutex;
    bool cursor{};
};
WgcBridgeClient::WgcBridgeClient(std::unique_ptr<State> state) : state_(std::move(state)) {}
WgcBridgeClient::~WgcBridgeClient() = default;

std::unique_ptr<WgcBridgeClient> WgcBridgeClient::connect(ID3D11Device* device, LUID adapter,
    const std::wstring& displayName, UINT width, UINT height, bool showCursor) {
    try {
        auto state = std::make_unique<State>();
        state->pipe.attach(CreateFileW(pipeName().c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
            OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr));
        if (!state->pipe || !isLocalTray(state->pipe.get())) return {};
        // PIPE_NOWAIT is not supported combined with FILE_FLAG_OVERLAPPED; see worker thread.
        DWORD mode = PIPE_READMODE_MESSAGE;
        if (!SetNamedPipeHandleState(state->pipe.get(), &mode, nullptr, nullptr)) return {};
        StartRequest start{};
        start.adapter = adapter;
        start.width = width;
        start.height = height;
        start.cursor = showCursor;
        if (displayName.size() >= std::size(start.display)) return {};
        std::copy(displayName.begin(), displayName.end(), start.display);
        if (!send(state->pipe.get(), start)) return {};
        Reply reply{};
        auto deadline = GetTickCount64() + 150;
        bool starting = false;
        for (;;) {
            auto status = receive(state->pipe.get(), reply);
            if (status == IO::Received) {
                if (reply.status != Status::Starting || starting) break;
                starting = true;
                // The peer is available. A cold D3D device and WGC session may need longer.
                deadline = GetTickCount64() + 2000;
            }
            if (status == IO::Closed || GetTickCount64() >= deadline) return {};
            Sleep(1);
        }
        if (reply.status != Status::Ready) return {};
        auto name = resourceName(reply.resources);
        ComPtr<ID3D11Device1> device1;
        winrt::check_hresult(device->QueryInterface(IID_PPV_ARGS(&device1)));
        winrt::check_hresult(device1->OpenSharedResourceByName(name.c_str(),
            DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, IID_PPV_ARGS(&state->texture)));
        D3D11_TEXTURE2D_DESC desc{};
        state->texture->GetDesc(&desc);
        if (desc.Width != width || desc.Height != height || desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) return {};
        winrt::check_hresult(state->texture.As(&state->mutex));
        state->event.attach(OpenEventW(SYNCHRONIZE, FALSE, (name + L".Frame").c_str()));
        if (!state->event || !send(state->pipe.get(), attached)) return {};
        state->cursor = showCursor;
        return std::unique_ptr<WgcBridgeClient>(new WgcBridgeClient(std::move(state)));
    } catch (...) { return {}; }
}

BridgeResult WgcBridgeClient::read(unsigned timeout, bool showCursor,
    const std::function<void(ID3D11Texture2D*)>& convert) {
    auto& state = *state_;
    bool update = state.cursor != showCursor;
    auto deadline = GetTickCount64() + timeout;
    for (;;) {
        Reply reply{};
        auto status = receive(state.pipe.get(), reply);
        if (status == IO::Closed) return BridgeResult::Disconnected;
        if (status == IO::Received) return reply.status == Status::Recreate ? BridgeResult::Recreate : BridgeResult::Disconnected;
        if (update) {
            if (!send(state.pipe.get(), DWORD(showCursor))) return BridgeResult::Disconnected;
            state.cursor = showCursor;
            update = false;
        }
        auto now = GetTickCount64();
        DWORD wait = DWORD(std::min<ULONGLONG>(now < deadline ? deadline - now : 0, 10));
        auto signaled = WaitForSingleObject(state.event.get(), wait);
        if (signaled == WAIT_OBJECT_0) {
            auto acquired = state.mutex->AcquireSync(1, 0);
            if (acquired == S_OK) {
                try { convert(state.texture.Get()); }
                catch (...) { state.mutex->ReleaseSync(0); throw; }
                return state.mutex->ReleaseSync(0) == S_OK ? BridgeResult::Frame : BridgeResult::Disconnected;
            }
            if (acquired != WAIT_TIMEOUT) return BridgeResult::Disconnected;
        } else if (signaled != WAIT_TIMEOUT) return BridgeResult::Disconnected;
        if (GetTickCount64() >= deadline) return BridgeResult::Timeout;
    }
}
}
