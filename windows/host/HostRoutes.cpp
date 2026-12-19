#include "HostInternal.h"
#include "DisplayModes.h"
#include "Service.h"
#include "VirtualDisplay.h"
#include "WsStream.h"
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>

namespace tv::host_detail {
namespace {
void replyEmpty(Res& res, int status = 200) {
    res.status = status;
    res.set_content("{}", "application/json");
}
std::string id() {
    GUID value{}; check(CoCreateGuid(&value), "Session ID");
    wchar_t str[40]{}; StringFromGUID2(value, str, 40);
    std::string result;
    for (auto c : std::wstring_view(str).substr(1, 36)) result += char(c);
    return result;
}
int frameRate(JsonVal value) {
    if (value.isInt()) {
        int64_t v = value.i64();
        for (int fps : {30, 60, 90, 120}) if (v == fps) return fps;
    }
    throw std::invalid_argument("Unsupported frame rate");
}
int bitrateLimit(JsonVal body) {
    auto value = body["maxBitrateMbps"];
    if (value.isNull()) return 50000000;
    if (!value.isInt()) throw std::invalid_argument("Expected an integer bitrate limit");
    return int(std::clamp(value.num(), 1., 50.)) * 1000000;
}
// Query-param parsers for GET /api/stream (WebSocket upgrade). Same clamps
// as frameRate()/bitrateLimit() above, but the values arrive as strings.
int queryFps(const std::string& value) {
    if (value.empty()) return 30;
    int v = 0;
    auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), v);
    if (ec != std::errc() || ptr != value.data() + value.size())
        throw std::invalid_argument("Invalid fps");
    for (int fps : {30, 60, 90, 120}) if (v == fps) return fps;
    throw std::invalid_argument("Unsupported frame rate");
}
int queryBitrate(const std::string& value) {
    if (value.empty()) return 4000000;
    int v = 0;
    auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), v);
    if (ec != std::errc() || ptr != value.data() + value.size())
        throw std::invalid_argument("Invalid maxBitrate");
    return std::clamp(v, 300000, 50000000);
}
std::string renderAppleTouchIconPng() {
    HMODULE mod = GetModuleHandleW(nullptr);
    HRSRC grpRes = FindResourceW(mod, MAKEINTRESOURCEW(101), RT_GROUP_ICON);
    if (!grpRes) return {};
    HGLOBAL grpMem = LoadResource(mod, grpRes);
    if (!grpMem) return {};
    auto* grpBytes = static_cast<PBYTE>(LockResource(grpMem));
    DWORD grpSize = SizeofResource(mod, grpRes);
    if (!grpBytes || grpSize < 6) return {};
    const uint16_t idCount = static_cast<uint16_t>(grpBytes[4]) | (static_cast<uint16_t>(grpBytes[5]) << 8);
    if (idCount == 0 || grpSize < 6u + static_cast<size_t>(idCount) * 14u) return {};
    int iconId = LookupIconIdFromDirectoryEx(grpBytes, TRUE, 256, 256, LR_DEFAULTCOLOR);
    if (iconId <= 0) return {};
    HRSRC iconRes = FindResourceW(mod, MAKEINTRESOURCEW(iconId), RT_ICON);
    if (!iconRes) return {};
    HGLOBAL iconMem = LoadResource(mod, iconRes);
    if (!iconMem) return {};
    auto* iconBytes = static_cast<BYTE*>(LockResource(iconMem));
    DWORD iconSize = SizeofResource(mod, iconRes);
    if (!iconBytes || iconSize < 8) return {};

    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    struct ComGuard {
        bool uninit;
        ~ComGuard() { if (uninit) CoUninitialize(); }
    } comGuard{SUCCEEDED(hrInit)};
    if (FAILED(hrInit) && hrInit != RPC_E_CHANGED_MODE) return {};

    using Microsoft::WRL::ComPtr;
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) return {};

    ComPtr<IWICStream> inStream;
    if (FAILED(factory->CreateStream(&inStream)) ||
        FAILED(inStream->InitializeFromMemory(iconBytes, iconSize))) return {};

    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(factory->CreateDecoderFromStream(inStream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame))) return {};

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                                     nullptr, 0.0, WICBitmapPaletteTypeCustom))) return {};

    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(factory->CreateBitmapScaler(&scaler)) ||
        FAILED(scaler->Initialize(converter.Get(), 180, 180, WICBitmapInterpolationModeHighQualityCubic))) return {};

    ComPtr<IStream> outStream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &outStream))) return {};

    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frameEncode;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(outStream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(encoder->CreateNewFrame(&frameEncode, nullptr)) ||
        FAILED(frameEncode->Initialize(nullptr)) ||
        FAILED(frameEncode->SetSize(180, 180)) ||
        FAILED(frameEncode->SetPixelFormat(&fmt)) ||
        FAILED(frameEncode->WriteSource(scaler.Get(), nullptr)) ||
        FAILED(frameEncode->Commit()) ||
        FAILED(encoder->Commit())) return {};

    STATSTG st{};
    if (FAILED(outStream->Stat(&st, STATFLAG_NONAME)) || st.cbSize.QuadPart == 0) return {};
    HGLOBAL hMem = nullptr;
    if (FAILED(GetHGlobalFromStream(outStream.Get(), &hMem)) || !hMem) return {};
    const SIZE_T memSize = GlobalSize(hMem);
    if (st.cbSize.QuadPart > memSize) return {};
    const auto* raw = static_cast<const char*>(GlobalLock(hMem));
    if (!raw) return {};
    std::string png(raw, static_cast<size_t>(st.cbSize.QuadPart));
    GlobalUnlock(hMem);
    return png;
}
std::string cachedAppleTouchIconPng() {
    static std::mutex mu;
    static std::string cached;
    std::lock_guard lock(mu);
    if (cached.empty()) {
        cached = renderAppleTouchIconPng();
    }
    return cached;
}
std::string readSmallFile(const std::filesystem::path& path, size_t maxBytes = 512 * 1024) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER sz{};
    std::string out;
    if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && static_cast<uint64_t>(sz.QuadPart) <= maxBytes) {
        out.resize(static_cast<size_t>(sz.QuadPart));
        DWORD got = 0;
        if (!ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) || got != out.size()) {
            out.clear();
        }
    }
    CloseHandle(f);
    return out;
}
std::string escapeInlineJson(std::string_view json) {
    std::string out;
    out.reserve(json.size() + 16);
    for (size_t i = 0; i < json.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(json[i]);
        if (c == '<') out.append("\\u003c");
        else if (c == '>') out.append("\\u003e");
        else if (c == '&') out.append("\\u0026");
        else if (c == 0xE2 && i + 2 < json.size() &&
                 static_cast<unsigned char>(json[i + 1]) == 0x80 &&
                 (static_cast<unsigned char>(json[i + 2]) == 0xA8 ||
                  static_cast<unsigned char>(json[i + 2]) == 0xA9)) {
            out.append(static_cast<unsigned char>(json[i + 2]) == 0xA8 ? "\\u2028" : "\\u2029");
            i += 2;
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}
}
void writeUpdateStatus(MutJsonVal out, const updater::RemoteSnapshot& s) {
    out.set("current", s.current);
    const char* stateStr = "idle";
    switch (s.phase) {
    case updater::RemotePhase::Idle:        stateStr = "idle"; break;
    case updater::RemotePhase::Available:   stateStr = "available"; break;
    case updater::RemotePhase::Downloading: stateStr = "downloading"; break;
    case updater::RemotePhase::Verifying:   stateStr = "verifying"; break;
    case updater::RemotePhase::Installing:  stateStr = "installing"; break;
    case updater::RemotePhase::Error:       stateStr = "error"; break;
    }
    out.set("state", stateStr);
    if (s.phase == updater::RemotePhase::Downloading) {
        out.set("progress", std::clamp(s.progress, 0.0, 1.0));
    }
    if (s.phase == updater::RemotePhase::Error && !s.error.empty()) {
        out.set("error", s.error);
    }
    if (s.phase != updater::RemotePhase::Idle && !s.available.empty()) {
        out.set("available", s.available);
        if (!s.notes.empty()) out.set("notes", s.notes);
    }
}

void registerCommonRoutes(http::Server& srv, bool isDirect, const bool& test,
                          const bool& physicalModes, const std::filesystem::path& web,
                          const std::function<bool(const Req&)>& local,
                          const std::function<std::vector<Display>()>& available,
                          std::mutex& mutex, Tailnet& net, Rtc& rtc, Transfer& transfer,
                          updater::RemoteManager& updaterMgr,
                          std::map<std::string, Active>& sessions, DirectConfig& directCfg,
                          std::string& directError, std::string& lastSessionError,
                          uint64_t& lastSessionErrorAtMs, bool& restorePending,
                          std::optional<std::chrono::steady_clock::time_point>& idleSince) {
    auto ownerOf = [isDirect](const Req& r) { return isDirect ? directPeerIP(r) : peerIP(r); };
    srv.set_exception_handler([](const Req&, Res& res, std::exception_ptr error){
        try { std::rethrow_exception(error); }
        catch(const std::exception& e) { replyError(res, e.what(), 400); }
        catch(...) { replyError(res, "Windows operation failed", 500); }
    });
    srv.Get("/api/device", [&, ownerOf](const Req& r, Res& res){
        const std::string caller = ownerOf(r);
        bool viewing = false;
        if (!caller.empty()) {
            std::lock_guard lock(mutex);
            for (const auto& [sid, active] : sessions) {
                if (active.owner == caller) { viewing = true; break; }
            }
        }
        auto doc = MutJsonDoc::object();
        doc.root().set("service", "tailremote")
                  .set("name", deviceName())
                  .set("deviceType", deviceType())
                  .set("language", resolvedLanguage())
                  .set("viewing", viewing);
        reply(res, doc);
    });
    auto buildStatusDoc = [&, isDirect](const Req& r) {
        auto doc = MutJsonDoc::object();
        auto payload = doc.root();
        const bool hostLocal = !isDirect && local(r);
        const std::string langPref = languagePreference();
        const std::string langResolved = resolvedLanguage();
        auto outputs = available();
        std::lock_guard lock(mutex);
        payload.set("name", deviceName())
               .set("platform", "windows")
               .set("deviceType", deviceType())
               .set("language", langResolved)
               .set("url", net.authority.empty() ? std::string() : "https://" + net.authority)
               .set("screenRecording", !outputs.empty())
               .set("accessibility", true);
        auto codecs = payload.addArr("codecs");
        if (rtc.hevc) codecs.push("H265");
        codecs.push("H264");
        payload.set("sameDevice", hostLocal && !test)
               .set("localSettings", hostLocal);
        auto screens = payload.addArr("displays");
        for (auto& d : outputs) {
            auto row = screens.pushObj();
            if (physicalModes) { modes::writeRow(row, d); continue; }
            int w = d.bounds.right - d.bounds.left, h = d.bounds.bottom - d.bounds.top;
            row.set("id", d.id).set("name", d.id)
               .set("width", MulDiv(w, 96, d.dpi)).set("height", MulDiv(h, 96, d.dpi))
               .set("pixelWidth", w).set("pixelHeight", h)
               .set("refreshRate", d.refreshRate).set("primary", d.primary).set("isVirtual", false)
               .set("gpu", d.gpu).set("hdr", d.hdr);
        }
        payload.set("connections", static_cast<uint64_t>(sessions.size()))
               .set("networkError", net.error)
               .set("launchAtLogin", launchAtLogin())
               .set("remoteUnlock", serviceInstalled())
               .set("displayModes", physicalModes)
               .set("virtualDisplays", physicalModes)
               .set("virtualDisplayDriverInstalled", vdd::isDriverInstalled());
        auto sessArr = payload.addArr("sessions");
        for (const auto& [sid, active] : sessions) {
            auto d = active.session->diagnostics();
            if (!d.error.empty()) {
                lastSessionError = d.error;
                lastSessionErrorAtMs = GetTickCount64();
            } else if (d.connectedAtMs > lastSessionErrorAtMs) {
                lastSessionError.clear();
            }
            auto item = sessArr.pushObj();
            item.set("id", sid)
                .set("direct", active.direct)
                .set("connectionState", d.connectionState)
                .set("iceState", d.iceState)
                .set("width", d.width)
                .set("height", d.height)
                .set("fps", d.fps)
                .set("framesEncoded", d.framesEncoded);
            if (!d.encoder.empty()) item.set("encoder", d.encoder);
            if (!d.capture.empty()) item.set("capture", d.capture);
            if (!d.colorConvert.empty()) item.set("colorConvert", d.colorConvert);
            if (!active.direct) {
                for (const auto& peer : net.peers) {
                    if (std::find(peer.ips.begin(), peer.ips.end(), active.owner) != peer.ips.end()) {
                        if (!peer.curAddr.empty()) item.set("networkPath", "direct");
                        else if (!peer.relay.empty()) item.set("networkPath", "relay:" + peer.relay);
                        break;
                    }
                }
            }
        }
        if (!lastSessionError.empty()) {
            payload.set("lastSessionError", lastSessionError);
        }
        if (serviceInstalled()) {
            auto childExit = lastServiceChildExit();
            if (childExit.hasExitCode) payload.set("lastServiceChildExitCode", static_cast<uint64_t>(childExit.exitCode));
            if (!childExit.at.empty()) payload.set("lastServiceChildExitAt", childExit.at);
        }
        writeUpdateStatus(payload.addObj("update"), updaterMgr.snapshot());
        writeDirectStatus(payload.addObj("direct"), directCfg, directError, hostLocal);
        if (hostLocal) {
            payload.set("languagePreference", langPref)
                   .set("skippedUpdateVersion", skippedUpdateVersion());
        }
        return doc;
    };
    srv.Get("/api/status", [buildStatusDoc](const Req& r, Res& res){
        auto doc = buildStatusDoc(r);
        reply(res, doc);
    });
    srv.Post("/api/update/check", [&, isDirect](const Req& r, Res& res) {
        if (isDirect || !local(r)) return replyError(res, "Local access required.", 403);
        bool manual = true;
        if (!r.body.empty()) {
            auto bodyDoc = JsonDoc::parse(r.body);
            if (bodyDoc.root().isObject()) manual = bodyDoc.root().boolean("manual", true);
        }
        auto check = updaterMgr.checkNow(resolvedLanguage(), manual, skippedUpdateVersion());
        auto doc = MutJsonDoc::object();
        doc.root().set("ok", check.ok)
                  .set("updateAvailable", check.updateAvailable)
                  .set("currentVersion", check.currentVersion)
                  .set("error", check.error);
        writeUpdateStatus(doc.root().addObj("update"), updaterMgr.snapshot());
        reply(res, doc);
    });
    srv.Post("/api/update/install", [&, isDirect](const Req& r, Res& res) {
        const bool hostLocal = !isDirect && local(r);
        bool relaunchPanel = false;
        unsigned long panelPid = 0;
        std::string manualLang;
        if (hostLocal && !r.body.empty()) {
            auto bodyDoc = JsonDoc::parse(r.body);
            auto body = bodyDoc.root();
            if (body.isObject()) {
                relaunchPanel = body.boolean("relaunchPanel", false);
                int64_t pidVal = body.i64("panelPid", 0);
                if (pidVal > 0) panelPid = static_cast<unsigned long>(pidVal);
                if (body.boolean("manual", false)) manualLang = resolvedLanguage();
            }
        }
        if (!updaterMgr.installAvailable(relaunchPanel, panelPid, manualLang)) {
            return replyError(res, "No update available.", 409);
        }
        auto doc = MutJsonDoc::object();
        writeUpdateStatus(doc.root().addObj("update"), updaterMgr.snapshot());
        reply(res, doc);
    });
    auto displayModeRoute = [&, ownerOf](const Req& r, Res& res) {
        if (!physicalModes) return replyError(res, "Physical display modes unavailable", 404);
        std::unique_lock lock(mutex);
        auto list=available();
        const std::string reqId = r.segment;
        auto findDisplay=[&]{
            if (reqId == "virtual")
                return std::find_if(list.begin(),list.end(),[](const auto& d){return vdd::isVirtualOutput(d.name);});
            return std::find_if(list.begin(),list.end(),[&](const auto& d){return d.id==reqId;});
        };
        auto d=findDisplay();
        if(d==list.end()) return replyError(res, "Display unavailable", 404);
        if(r.method=="GET" || r.method=="HEAD") {
            auto doc = MutJsonDoc::array();
            modes::writeChoices(doc.root(), *d);
            return reply(res, doc);
        }
        auto bodyDoc = parseBody(r.body);
        auto body = bodyDoc.root();
        if(!body.isObject()) throw std::invalid_argument("Expected a mode request");
        const bool isVirt = vdd::isVirtualOutput(d->name);
        bool ok = false;
        if(body.boolean("restore",false)) {
            ok = isVirt ? true : modes::restore(*d);
        } else {
            auto dimension=[&](const char* field){
                auto v=body[field];
                if(!v.isInt() || v.i64()<1 || v.i64()>32768) throw std::invalid_argument("Invalid display dimensions");
                return v.i32();
            };
            int reqW = dimension("width"), reqH = dimension("height");
            bool hiDPI = body.boolean("hiDPI",false);
            if (isVirt) {
                std::string vErr;
                ok = vdd::setVirtualDisplay(reqW, reqH, hiDPI, vErr);
                if (!ok) return replyError(res, vErr.empty() ? "Could not update virtual display mode." : vErr, 422);
            } else {
                int scale = hiDPI ? 2 : 1;
                ok = modes::change(*d, reqW * scale, reqH * scale);
            }
        }
        if(!ok) return replyError(res, "This monitor does not support that resolution at a compatible refresh rate.", 422);
        restorePending=true;
        idleSince.reset();
        auto before=list;
        list=available();
        const auto initiator=body.str("sessionID");
        const auto reqOwner=ownerOf(r);
        std::vector<std::shared_ptr<Session>> toNotify;
        auto responseDoc = MutJsonDoc::object();
        {
            for(const auto& [key,active]:sessions) {
                if(key==initiator && active.owner==reqOwner) continue;
                auto matches=[&](auto& d){return d.id==active.displayID;};
                auto old=std::find_if(before.begin(),before.end(),matches);
                auto next=std::find_if(list.begin(),list.end(),matches);
                if(old!=before.end() && next!=list.end() && !EqualRect(&old->bounds,&next->bounds))
                    toNotify.push_back(active.session);
            }
            d=findDisplay();
            if(d==list.end()) return replyError(res, "Display disconnected", 404);
            modes::writeRow(responseDoc.root(), *d);
        }
        lock.unlock();
        for (const auto& s : toNotify) s->displayChanged();
        reply(res, responseDoc);
    };
    srv.Post("/api/displays", [&](const Req& r, Res& res) {
        if (!physicalModes) return replyError(res, "Virtual displays unavailable", 404);
        auto bodyDoc = parseBody(r.body);
        auto body = bodyDoc.root();
        if (!body.isObject()) throw std::invalid_argument("Expected a virtual display request");
        auto dim = [&](const char* field, int fallback) {
            auto v = body[field];
            if (v.isNull()) return fallback;
            if (!v.isInt() || v.i64() < 640 || v.i64() > 32768) throw std::invalid_argument("Invalid display dimensions");
            return v.i32();
        };
        int reqW = dim("width", 1920), reqH = dim("height", 1080);
        bool hiDPI = body.boolean("hiDPI", false);
        if (!vdd::isDriverInstalled()) {
            if (vdd::isProcessElevated()) {
                int pxW = std::clamp(reqW * (hiDPI ? 2 : 1), 640, 5120) & ~1;
                int pxH = std::clamp(reqH * (hiDPI ? 2 : 1), 480, 2880) & ~1;
                auto inst = vdd::downloadAndInstallDriverSilent(pxW, pxH, true);
                if (!inst.ok) {
                    return replyError(res, inst.error.empty() ? "Could not install Virtual Display Driver." : inst.error, 500);
                }
                auto list = available();
                auto d = std::find_if(list.begin(), list.end(), [](const auto& item){ return vdd::isVirtualOutput(item.name); });
                if (d != list.end() &&
                    (d->bounds.right - d->bounds.left) == pxW &&
                    (d->bounds.bottom - d->bounds.top) == pxH) {
                    auto outDoc = MutJsonDoc::object();
                    modes::writeRow(outDoc.root(), *d);
                    return reply(res, outDoc);
                }
            } else {
                auto outDoc = MutJsonDoc::object();
                outDoc.root().set("error", "Virtual Display Driver is not installed. Click Add Virtual Display in the TailRemote panel on Windows to install it in one click.")
                             .set("code", "vdd-not-installed");
                return reply(res, outDoc, 412);
            }
        }
        std::string err;
        if (!vdd::setVirtualDisplay(reqW, reqH, hiDPI, err)) {
            return replyError(res, err.empty() ? "Could not create virtual display." : err, 500);
        }
        auto list = available();
        auto d = std::find_if(list.begin(), list.end(), [](const auto& item){ return vdd::isVirtualOutput(item.name); });
        if (d == list.end()) return replyError(res, "The virtual display is unavailable.", 500);
        auto outDoc = MutJsonDoc::object();
        modes::writeRow(outDoc.root(), *d);
        reply(res, outDoc);
    });
    srv.Delete("/api/displays/{id}", [&](const Req& r, Res& res) {
        if (!physicalModes) return replyError(res, "Virtual displays unavailable", 404);
        const std::string reqId = r.segment;
        auto list = available();
        auto d = (reqId == "virtual")
            ? std::find_if(list.begin(), list.end(), [](const auto& item){ return vdd::isVirtualOutput(item.name); })
            : std::find_if(list.begin(), list.end(), [&](const auto& item){ return item.id == reqId && vdd::isVirtualOutput(item.name); });
        if (d == list.end()) return replyError(res, "Virtual display not found.", 404);
        const std::string removedId = d->id;
        std::string err;
        if (!vdd::removeVirtualDisplay(err))
            return replyError(res, err.empty() ? "Could not remove virtual display." : err, 500);
        std::vector<std::shared_ptr<Session>> ended;
        {
            std::lock_guard lock(mutex);
            for (auto it = sessions.begin(); it != sessions.end(); ) {
                if (it->second.session->currentDisplayId() == removedId) {
                    ended.push_back(std::move(it->second.session));
                    it = sessions.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (const auto& s : ended) s->displayChanged();
        replyEmpty(res);
        // Dropping `ended` outside `mutex` tears down WebRTC sessions targeting the removed display.
    });
    srv.Get("/api/displays/{id}/modes",displayModeRoute);
    srv.Post("/api/displays/{id}/mode",displayModeRoute);
    auto control = [&, ownerOf](const Req& r, Res& res){
        std::vector<std::shared_ptr<Session>> kicked;
        bool active = false;
        auto owner = ownerOf(r);
        {
            std::lock_guard lock(mutex);
            if (r.method == "POST") {
                for (auto it = sessions.begin(); it != sessions.end(); ) {
                    if (it->second.owner == owner) {
                        kicked.push_back(std::move(it->second.session));
                        it = sessions.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            active = std::any_of(sessions.begin(),sessions.end(),[&](auto& i){return i.second.owner == owner;});
        }
        if (!kicked.empty()) {
            const std::string msg = "direction-switched";
            for (const auto& s : kicked) s->sendMessage(msg);
            Sleep(40);
        }
        auto doc = MutJsonDoc::object();
        doc.root().set("viewing", active);
        reply(res, doc);
    };
    srv.Get("/api/control-state", control);
    srv.Post("/api/control-state", control);
    srv.Post("/api/offer", [&, isDirect, ownerOf](const Req& r, Res& res){
        if (!isDirect && !test && local(r)) return replyError(res, "Open TailRemote from another tailnet device", 403);
        if (!test) wakeDisplay();
        auto offerDoc = parseBody(r.body);
        auto offer = offerDoc.root();
        if (!offer.isObject()) throw std::invalid_argument("Expected an offer object");
        int fps = frameRate(offer["fps"]);
        int cap = bitrateLimit(offer);

        std::string ip, dns, key = id();
        auto owner = ownerOf(r);
        if (!offer["displayID"].isString()) throw std::invalid_argument("Missing displayID");
        const auto displayID = offer.str("displayID");
        const bool showCursor = offer.boolean("showCursor", false);
        Display targetDisplay{};
        {
            std::lock_guard lock(mutex);
            if (sessions.size() >= 8) return replyError(res, "Host session limit reached", 429);
            if (isDirect) {
                if (!directCfg.enabled || !isDirectCookieValid(r, directCfg.token)) {
                    return replyError(res, "Authentication required.", 401);
                }
                ip = resolveDirectHostIP(r.get_header_value("Host"), owner);
                if (ip.empty()) return replyError(res, "No active IPv4 interface available for Direct Network.", 500);
            } else {
                ip = net.ip;
                if (ip.empty()) throw std::runtime_error("No Tailscale IPv4 address");
                if (!test) {
                    for (const auto& peer : net.peers) for (const auto& address : peer.ips)
                        if (address == owner) dns = peer.dns;
                }
            }
            auto outputs=available();
            auto d=std::find_if(outputs.begin(),outputs.end(),[&](const auto& display){return display.id==displayID;});
            if(d==outputs.end()) return replyError(res, "Display unavailable", 404);
            targetDisplay = *d;
        }
        // Construct Session outside `mutex` so capture/encoder init never stalls HTTP handlers.
        std::shared_ptr<Session> session = std::make_shared<Session>(rtc, targetDisplay, fps, cap, showCursor);
        int rejectStatus = 0;
        const char* rejectMsg = nullptr;
        {
            std::lock_guard lock(mutex);
            if (sessions.size() >= 8) {
                rejectStatus = 429;
                rejectMsg = "Host session limit reached";
            } else if (isDirect && (!directCfg.enabled || !isDirectCookieValid(r, directCfg.token))) {
                rejectStatus = 401;
                rejectMsg = "Authentication required.";
            } else {
                sessions.emplace(key, Active{owner, targetDisplay.id, ip, isDirect, session});
                idleSince.reset();
            }
        }
        if (rejectStatus != 0) {
            session.reset();
            return replyError(res, rejectMsg, rejectStatus);
        }
        try {
            if (!isDirect && !test && reverseActive(dns, offer.boolean("switchDirection",false))) {
                std::lock_guard lock(mutex);
                sessions.erase(key);
                auto doc = MutJsonDoc::object();
                doc.root().set("code", "reverse-control").set("error", "The other desktop is controlling this one.");
                return reply(res, doc, 409);
            }
            {
                std::lock_guard lock(mutex);
                if (!sessions.contains(key)) return replyError(res, "Session closed", 404);
            }
            if (!offer["sdp"].isString()) throw std::invalid_argument("Missing sdp");
            std::string codec = offer.str("codec");
            std::string preferred = offer.str("preferredCodec");
            auto sdp = session->answer(offer.str("sdp"), ip, offer.boolean("audio",false), codec, preferred, isDirect);
            if (isDirect) {
                std::lock_guard lock(mutex);
                if (!directCfg.enabled || !isDirectCookieValid(r, directCfg.token) ||
                    sessions.find(key) == sessions.end()) {
                    sessions.erase(key);
                    return replyError(res, "Authentication required.", 401);
                }
            }
            auto doc = MutJsonDoc::object();
            doc.root().set("sessionID", key)
                      .set("sdp", sdp);
            reply(res, doc);
        } catch (const std::exception& e) {
            std::lock_guard lock(mutex);
            sessions.erase(key);
            lastSessionError = e.what();
            lastSessionErrorAtMs = GetTickCount64();
            throw;
        } catch (...) {
            std::lock_guard lock(mutex);
            sessions.erase(key);
            lastSessionError = "Session offer failed";
            lastSessionErrorAtMs = GetTickCount64();
            throw;
        }
    });
    // --- WebSocket/TCP fallback transport (GET /api/stream) ---
    // Single-step: creates a Session and upgrades the connection to a
    // WebSocket on it, atomically — the analogue of POST /api/offer for
    // clients with no UDP route. Runs synchronously on the HttpServer
    // worker thread until the stream ends.
    // Pre-101 validation failures get a real HTTP error response (via
    // WsStream::sendHttpError) instead of a bare TCP close, so the client
    // can tell a 403/401/429/404/400 from a stream failure.
    srv.set_upgrade_handler("/api/stream",
        [&, isDirect, ownerOf](SOCKET socket, const Req& r, std::vector<uint8_t> buffered) {
        auto fail = [&](int status, const char* msg) {
            ws::WsStream::sendHttpError(socket, status, msg);
            lastSessionError = msg;
            lastSessionErrorAtMs = GetTickCount64();
        };
        if (!isDirect && !test && local(r)) { fail(403, "Open TailRemote from another tailnet device"); return; }
        if (!test) wakeDisplay();

        // Query params (same clamps as /api/offer's JSON body fields).
        int fps = 30, cap = 4000000;
        std::string codec = r.get_param_value("codec");
        bool showCursor = r.get_param_value("showCursor") == "true";
        try {
            fps = queryFps(r.get_param_value("fps"));
            cap = queryBitrate(r.get_param_value("maxBitrate"));
        } catch (const std::exception& e) {
            fail(400, e.what());
            return;
        }
        const std::string displayID = r.get_param_value("displayID");
        if (displayID.empty()) { fail(400, "Missing displayID"); return; }

        std::string ip, dns, key = id();
        auto owner = ownerOf(r);
        Display targetDisplay{};
        int failStatus = 0;
        const char* failMsg = nullptr;
        {
            std::lock_guard lock(mutex);
            if (sessions.size() >= 8) {
                failStatus = 429;
                failMsg = "Host session limit reached";
            } else if (isDirect) {
                if (!directCfg.enabled || !isDirectCookieValid(r, directCfg.token)) {
                    failStatus = 401;
                    failMsg = "Authentication required.";
                } else {
                    ip = resolveDirectHostIP(r.get_header_value("Host"), owner);
                    if (ip.empty()) {
                        failStatus = 500;
                        failMsg = "No active IPv4 interface available for Direct Network.";
                    }
                }
            } else {
                ip = net.ip;
                if (ip.empty()) {
                    failStatus = 500;
                    failMsg = "No Tailscale IPv4 address";
                } else if (!test) {
                    for (const auto& peer : net.peers) for (const auto& address : peer.ips)
                        if (address == owner) dns = peer.dns;
                }
            }
            if (failStatus == 0) {
                auto outputs = available();
                auto d = std::find_if(outputs.begin(), outputs.end(),
                                      [&](const auto& display) { return display.id == displayID; });
                if (d == outputs.end()) {
                    failStatus = 404;
                    failMsg = "Display unavailable";
                } else {
                    targetDisplay = *d;
                }
            }
        }
        if (failStatus != 0) { fail(failStatus, failMsg); return; }
        // Construct Session outside `mutex`, as /api/offer does.
        std::shared_ptr<Session> session = std::make_shared<Session>(rtc, targetDisplay, fps, cap, showCursor);
        int rejectStatus = 0;
        const char* rejectMsg = nullptr;
        {
            std::lock_guard lock(mutex);
            if (sessions.size() >= 8) {
                rejectStatus = 429;
                rejectMsg = "Host session limit reached";
            } else if (isDirect && (!directCfg.enabled || !isDirectCookieValid(r, directCfg.token))) {
                rejectStatus = 401;
                rejectMsg = "Authentication required.";
            } else {
                sessions.emplace(key, Active{owner, targetDisplay.id, ip, isDirect, session});
                idleSince.reset();
            }
        }
        if (rejectStatus != 0) { fail(rejectStatus, rejectMsg); return; }
        // Reverse-control: the other desktop is controlling this one.
        bool reverse = false;
        if (!isDirect && !test) reverse = reverseActive(dns, false);
        if (reverse) {
            { std::lock_guard lock(mutex); sessions.erase(key); }
            fail(409, "The other desktop is controlling this one.");
            return;
        }
        bool gone = false;
        { std::lock_guard lock(mutex); gone = !sessions.contains(key); }
        if (gone) { fail(404, "Session closed"); return; }

        auto ws = std::make_shared<ws::WsStream>(socket, std::move(buffered));
        if (!ws::WsStream::sendHandshake(socket, r.get_header_value("sec-websocket-key"))) {
            { std::lock_guard lock(mutex); sessions.erase(key); }
            lastSessionError = "WebSocket handshake failed";
            lastSessionErrorAtMs = GetTickCount64();
            return;
        }
        // Wire Session <-> WsStream. The weak_ptr in Session breaks the cycle:
        // Session -> weak_ptr<WsStream>; this lambda -> shared_ptr<WsStream>.
        // The close handler captures a weak_ptr to the WsStream (not a
        // shared_ptr) so it cannot keep the stream alive forever.
        session->registerWsStream(ws);
        ws->setTextHandler([session](std::string_view text) { session->receiveWsText(text); });
        std::weak_ptr<ws::WsStream> weakWs = ws;
        ws->setCloseHandler([session, weakWs] {
            if (auto held = weakWs.lock()) session->unregisterWsStream(held.get());
        });
        std::string codecName;
        try {
            codecName = session->startWsStream(fps, cap, showCursor, codec);
        } catch (const std::exception& e) {
            { std::lock_guard lock(mutex); sessions.erase(key); }
            lastSessionError = e.what();
            lastSessionErrorAtMs = GetTickCount64();
            return;
        }
        // stream-info must be first: the viewer configures its decoder from it.
        // It is sent from WsStream::run() right after the stream opens (see
        // setOpenHandler): a sendText() here is silently dropped because
        // open_ is still false until run() starts.
        ws->setOpenHandler([weakWs, key, codecName, targetDisplay, fps, cap] {
            if (auto held = weakWs.lock()) {
                held->sendText(std::string("{\"type\":\"stream-info\",\"sessionID\":\"") + key +
                             "\",\"codec\":\"" + codecName +
                             "\",\"width\":" + std::to_string(targetDisplay.bounds.right - targetDisplay.bounds.left) +
                             ",\"height\":" + std::to_string(targetDisplay.bounds.bottom - targetDisplay.bounds.top) +
                             ",\"fps\":" + std::to_string(fps) +
                             ",\"maxBitrate\":" + std::to_string(cap) + "}");
            }
        });
        ws->run(); // blocks until the peer closes, errors, or close() is called
        {
            std::lock_guard lock(mutex);
            sessions.erase(key); // destroys the Session: stops VideoPipeline, loopback, tailrtc; Input::release()
        }
        // Returning here returns from serve(): the accept loop closes the socket.
    });
    auto sessionRoute = [&, ownerOf](const Req& r, Res& res) {
        std::shared_ptr<Session> session;
        std::string ip;
        std::string networkPath;
        bool sessDirect = false;
        {
            std::lock_guard lock(mutex);
            auto i = sessions.find(r.segment);
            if (i == sessions.end() || i->second.owner != ownerOf(r)) return replyError(res, "Session closed", 404);
            session = i->second.session;
            ip = i->second.hostIP.empty() ? net.ip : i->second.hostIP;
            sessDirect = i->second.direct;
            if (!sessDirect) {
                for (const auto& peer : net.peers) {
                    if (std::find(peer.ips.begin(), peer.ips.end(), i->second.owner) != peer.ips.end()) {
                        if (!peer.curAddr.empty()) networkPath = "direct";
                        else if (!peer.relay.empty()) networkPath = "relay:" + peer.relay;
                        break;
                    }
                }
            }
            if (r.method == "DELETE") sessions.erase(i);
        }
        if (r.method == "DELETE") return replyEmpty(res);
        if (r.method == "POST" && r.path.ends_with("/stream")) {
            const auto bodyDoc = parseBody(r.body);
            const auto body = bodyDoc.root();
            std::optional<int> fps, cap;
            std::optional<bool> showCursor;
            if (!body["fps"].isNull()) fps = frameRate(body["fps"]);
            if (body.boolean("updateBitrate",false)) cap = bitrateLimit(body);
            if (body["showCursor"].isBool()) showCursor = body.boolean("showCursor");
            session->updateStream(fps, cap, showCursor);
            return replyEmpty(res);
        }
        if (r.method == "POST" && r.path.ends_with("/display")) {
            if (session->expired()) return replyError(res, "Session closed", 404);
            const auto bodyDoc = parseBody(r.body);
            const auto body = bodyDoc.root();
            if (!body.isObject()) throw std::invalid_argument("Expected a display switch object");
            std::string displayID;
            if (body["displayId"].isString()) displayID = body.str("displayId");
            else if (body["displayID"].isString()) displayID = body.str("displayID");
            if (displayID.empty()) throw std::invalid_argument("Missing displayId");
            std::optional<int> fps, cap;
            std::optional<bool> showCursor;
            if (!body["fps"].isNull()) fps = frameRate(body["fps"]);
            if (body.boolean("updateBitrate", false)) cap = bitrateLimit(body);
            if (body["showCursor"].isBool()) showCursor = body.boolean("showCursor");
            auto outputs = available();
            auto d = std::find_if(outputs.begin(), outputs.end(), [&](const auto& disp) { return disp.id == displayID; });
            if (d == outputs.end()) return replyError(res, "Display unavailable", 404);
            const Display targetDisplay = *d;
            if (!session->switchDisplay(targetDisplay, fps, cap, showCursor)) {
                return replyError(res, session->expired() ? "Session closed" : "Could not switch display",
                                  session->expired() ? 404 : 500);
            }
            {
                std::lock_guard lock(mutex);
                if (auto i = sessions.find(r.segment); i != sessions.end() && i->second.session == session) {
                    i->second.displayID = session->currentDisplayId();
                }
            }
            return replyEmpty(res);
        }
        if (r.method == "POST") {
            // One viewer per session: a WebSocket-backed session cannot be
            // hijacked by a WebRTC offer (and vice versa).
            if (session->hasWsStream()) return replyError(res, "Session is using the WebSocket transport", 409);
            auto bodyDoc = parseBody(r.body);
            if (!bodyDoc["sdp"].isString()) throw std::invalid_argument("Missing sdp");
            auto outDoc = MutJsonDoc::object();
            outDoc.root().set("sdp", session->answer(bodyDoc.root().str("sdp"), ip, true, "", "", sessDirect));
            return reply(res, outDoc);
        }
        auto& s = *session->stats;
        std::lock_guard lock(s.mutex);
        auto doc = MutJsonDoc::object();
        doc.root().set("encoderImplementation", s.backend)
                  .set("powerEfficientEncoder", !s.backend.empty() && s.backend != "h264_mf_software")
                  .set("framesEncoded", s.frames)
                  .set("frameWidth", s.width)
                  .set("frameHeight", s.height)
                  .set("targetBitrate", s.targetBitrate)
                  .set("maxBitrate", s.maxBitrate)
                  .set("captureFps", s.captureFps.load())
                  .set("totalEncodeTime", s.seconds)
                  .set("error", s.error);
        if (!networkPath.empty()) doc.root().set("networkPath", networkPath);
        reply(res, doc);
    };
    srv.Get("/api/clipboard", [&](const Req&, Res& res){
        auto doc = MutJsonDoc::object();
        doc.root().set("text", transfer.clipboardText());
        reply(res, doc);
    });
    srv.Post("/api/clipboard", [&](const Req& r, Res& res){
        auto bodyDoc = parseBody(r.body);
        auto body = bodyDoc.root();
        if (!body.isObject())
            throw std::invalid_argument("Expected clipboard payload");
        if (body["text"].isString()) {
            transfer.setClipboardText(body.str("text"));
        } else if (body["files"].isArray()) {
            std::vector<std::string> files;
            body["files"].forEachArray([&](JsonVal item) {
                if (item.isString()) files.push_back(item.str());
            });
            transfer.setClipboardFiles(files);
        } else {
            throw std::invalid_argument("Expected clipboard text or files");
        }
        replyEmpty(res);
    });
    srv.Post("/api/files/upload", [&](const Req& r, Res& res, const http::ContentReader& reader){
        std::string filename = r.get_header_value("X-Filename");
        if (filename.empty()) filename = "file";
        std::string destination = r.get_header_value("X-Destination");
        for (auto& c : destination) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (destination != "desktop" && destination != "clipboard") destination = "downloads";
        Transfer::UploadFile upload;
        try {
            upload = transfer.createUploadFile(filename, destination);
        } catch (const std::exception& e) {
            replyError(res, e.what(), 500);
            return;
        }
        uint64_t bytes = 0;
        bool writeOk = true;
        bool ok = reader([&](const char* data, size_t len) {
            http::globalTransferPacer().pace(len, res.stopFlag);
            if (res.stopFlag && res.stopFlag->load(std::memory_order_relaxed)) {
                writeOk = false;
                return false;
            }
            size_t offset = 0;
            while (offset < len) {
                DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - offset, 1u << 20));
                DWORD written = 0;
                if (!WriteFile(upload.handle, data + offset, chunk, &written, nullptr) || written == 0) {
                    writeOk = false;
                    return false;
                }
                offset += written;
                bytes += written;
            }
            return true;
        });
        if (!ok || !writeOk) {
            // Delete the exact open handle before closing (avoids path-based deletion as LocalSystem).
            FILE_DISPOSITION_INFO disp{TRUE};
            SetFileInformationByHandle(upload.handle, FileDispositionInfo, &disp, sizeof(disp));
            CloseHandle(upload.handle);
            replyError(res, "File upload failed", 500);
            return;
        }
        CloseHandle(upload.handle);
        auto leaf = upload.path.filename().wstring();
        int n = WideCharToMultiByte(CP_UTF8, 0, leaf.data(), int(leaf.size()), nullptr, 0, nullptr, nullptr);
        std::string utf8Name(n, '\0');
        if (n > 0) WideCharToMultiByte(CP_UTF8, 0, leaf.data(), int(leaf.size()), utf8Name.data(), n, nullptr, nullptr);
        auto doc = MutJsonDoc::object();
        doc.root().set("name", utf8Name).set("destination", destination).set("size", bytes);
        reply(res, doc);
    });
    srv.Get("/api/files/download", [&](const Req& r, Res& res){
        auto token = r.get_param_value("token");
        auto entry = token.empty() ? std::nullopt : transfer.lookupDownload(token);
        if (!entry) return replyError(res, "File is no longer available.", 404);
        if (!res.file(entry->path, "application/octet-stream"))
            return replyError(res, "File is no longer available.", 404);
        std::string ascii, encoded;
        for (unsigned char c : entry->name) {
            ascii.push_back((c >= 32 && c < 127 && c != '"' && c != '\\') ? static_cast<char>(c) : '_');
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                c == '-' || c == '_' || c == '.' || c == '~') {
                encoded.push_back(static_cast<char>(c));
            } else {
                char hex[4];
                std::snprintf(hex, sizeof(hex), "%%%02X", c);
                encoded.append(hex);
            }
        }
        res.set_header("X-Frame-Options", "DENY");
        res.set_header("Content-Disposition", "attachment; filename=\"" + ascii + "\"; filename*=UTF-8''" + encoded);
    });
    srv.Get("/api/sessions/{session}/stats", sessionRoute);
    srv.Post("/api/sessions/{session}/audio", sessionRoute);
    srv.Post("/api/sessions/{session}/stream", sessionRoute);
    srv.Post("/api/sessions/{session}/display", sessionRoute);
    srv.Delete("/api/sessions/{session}", sessionRoute);
    srv.Get("/icon-180.png", [web](const Req&, Res& res){
        if (res.file(web / "icon-180.png", "image/png")) return;
        auto png = cachedAppleTouchIconPng();
        if (png.empty()) { res.status = 404; return; }
        res.set_content(std::move(png), "image/png");
        res.set_header("Cache-Control", "public, max-age=86400");
    });
    auto serveIndexHtml = [&, web, isDirect, buildStatusDoc](const Req& r, Res& res) {
        bool allowInline = !isDirect;
        if (isDirect) {
            std::string tok;
            { std::lock_guard lock(mutex); tok = directCfg.token; }
            allowInline = res.headers.contains("Set-Cookie") || isDirectCookieValid(r, tok);
        }
        if (allowInline && r.method == "GET") {
            std::string html = readSmallFile(web / "index.html");
            auto pos = html.find("<script");
            if (!html.empty() && pos != std::string::npos) {
                try {
                    auto statusDoc = buildStatusDoc(r);
                    std::string safeJson = escapeInlineJson(statusDoc.dump());
                    html.insert(pos, "<script>window.__trInitialStatus=" + safeJson + ";</script>");
                    res.set_header("Cache-Control", "no-store");
                    res.set_content(std::move(html), "text/html; charset=utf-8");
                    return;
                } catch (...) {}
            }
        }
        if (!res.file(web / "index.html", "text/html; charset=utf-8")) res.status = 404;
    };
    srv.Get("/", serveIndexHtml);
    srv.Get("/index.html", serveIndexHtml);
    srv.Get("/display/{id}", serveIndexHtml);
    srv.mount(web);
}
} // namespace tv::host_detail
