#include <winsock2.h>
#include "Host.h"
#include "HostInternal.h"
#include "DisplayModes.h"
#include "Service.h"
#include "VirtualDisplay.h"
#include <iphlpapi.h>
#include <algorithm>
#include <cctype>
#include <limits>
#include <roapi.h>
#include <thread>
#include <vector>

namespace tv {
namespace host_detail {
void reply(Res& res, const MutJsonDoc& body, int status) {
    res.status = status;
    res.set_content(body.dump(), "application/json");
}
void replyError(Res& res, std::string_view msg, int status) {
    auto doc = MutJsonDoc::object();
    doc.root().set("error", msg);
    reply(res, doc, status);
}
JsonDoc parseBody(const std::string& text) {
    auto doc = JsonDoc::parse(text);
    if (!doc) throw std::invalid_argument("Invalid JSON body");
    return doc;
}
static std::string trim(std::string s) {
    auto start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    return s.substr(start, s.find_last_not_of(" \t\r\n") - start + 1);
}
static std::string toLowerCopy(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string peerIP(const Req& req) {
    auto chain = req.get_header_value("X-Forwarded-For");
    auto pos = chain.find_last_of(',');
    if (pos != std::string::npos) chain.erase(0, pos + 1);
    return trim(chain);
}
std::string directPeerIP(const Req& req) {
    return req.remote_addr.empty() ? "unknown" : req.remote_addr;
}
bool isDirectCookieValid(const Req& req, const std::string& token) {
    if (token.empty() || !req.has_header("Cookie")) return false;
    std::string header = req.get_header_value("Cookie");
    size_t pos = 0;
    while (pos <= header.size()) {
        size_t semi = header.find(';', pos);
        std::string part = trim(header.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos));
        auto eq = part.find('=');
        if (eq != std::string::npos && part.substr(0, eq) == "tr_direct") {
            return constantTimeEqual(part.substr(eq + 1), token);
        }
        if (semi == std::string::npos) break;
        pos = semi + 1;
    }
    return false;
}
} // namespace host_detail
using namespace host_detail;
namespace {
void replyAuthError(Res& res, std::string_view msg, int status) {
    auto doc = MutJsonDoc::object();
    doc.root().set("error", msg).set("authRequired", true).set("language", resolvedLanguage());
    reply(res, doc, status);
}
bool originMatches(const std::string& actual, const std::string& expected) {
    return !actual.empty() && toLowerCopy(actual) == toLowerCopy(expected);
}
std::string makeDirectCookie(const std::string& token, bool secure) {
    std::string c = "tr_direct=" + token + "; HttpOnly; SameSite=Lax; Path=/";
    if (secure) c += "; Secure";
    return c;
}
bool isLoopbackPeerSystemTailscaled(int clientPort, int serverPort) {
    if (clientPort <= 0 || clientPort > 65535 || serverPort <= 0 || serverPort > 65535) return false;
    ULONG size = 0;
    if (GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0) !=
            ERROR_INSUFFICIENT_BUFFER ||
        size == 0) {
        return false;
    }
    std::vector<BYTE> buf(size);
    if (GetExtendedTcpTable(buf.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0) != NO_ERROR) {
        return false;
    }
    const auto* table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
    const DWORD loopbackNet = htonl(INADDR_LOOPBACK);
    const u_short clientPortNet = htons(static_cast<u_short>(clientPort));
    const u_short serverPortNet = htons(static_cast<u_short>(serverPort));
    DWORD peerPid = 0;
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const auto& row = table->table[i];
        if (row.dwLocalAddr == loopbackNet && row.dwRemoteAddr == loopbackNet &&
            static_cast<u_short>(row.dwLocalPort) == clientPortNet &&
            static_cast<u_short>(row.dwRemotePort) == serverPortNet) {
            peerPid = row.dwOwningPid;
            break;
        }
    }
    if (peerPid == 0) return false;

    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, peerPid);
    if (!proc) return false;
    wchar_t imgBuf[MAX_PATH]{};
    DWORD imgLen = ARRAYSIZE(imgBuf);
    bool imageOk = false;
    if (QueryFullProcessImageNameW(proc, 0, imgBuf, &imgLen)) {
        std::filesystem::path imgPath(imgBuf, imgBuf + imgLen);
        imageOk = (_wcsicmp(imgPath.filename().c_str(), L"tailscaled.exe") == 0);
    }
    bool isSystem = false;
    if (imageOk) {
        HANDLE tok = nullptr;
        if (OpenProcessToken(proc, TOKEN_QUERY, &tok)) {
            DWORD tokSize = 0;
            GetTokenInformation(tok, TokenUser, nullptr, 0, &tokSize);
            if (tokSize > 0) {
                std::vector<BYTE> tokBuf(tokSize);
                if (GetTokenInformation(tok, TokenUser, tokBuf.data(), tokSize, &tokSize)) {
                    const auto* user = reinterpret_cast<const TOKEN_USER*>(tokBuf.data());
                    isSystem = user->User.Sid && IsWellKnownSid(user->User.Sid, WinLocalSystemSid);
                }
            }
            CloseHandle(tok);
        }
    }
    CloseHandle(proc);
    return imageOk && isSystem;
}

bool checkBodyLimit(const Req& r, Res& res) {
    if (r.method == "GET" || r.method == "HEAD" || r.path == "/api/files/upload") return true;
    if (r.has_header("Transfer-Encoding") && !trim(r.get_header_value("Transfer-Encoding")).empty()) {
        replyError(res, "Chunked transfer encoding is not supported on this endpoint", 411);
        return false;
    }
    const size_t limit = r.path == "/api/clipboard" ? (4 * 1024 * 1024) : (512 * 1024);
    if (r.contentLength > limit) {
        replyError(res, "Request body too large", 413);
        return false;
    }
    return true;
}
}
void serve(bool test, std::atomic_bool& quitting, void* fixtureWindow, const char* testOutput, const HostTestOptions* options) {
    if (!test) options = nullptr;
    const bool physicalModes = !test || testOutput;
    int port = options ? options->port : (test ? 17582 : 17581);
    std::string localHost = "127.0.0.1:" + std::to_string(port);
    auto web = options && !options->webDirOverride.empty() ? options->webDirOverride : executableDirectory() / "Web";
    if (!std::filesystem::exists(web / "index.html")) throw std::runtime_error("Missing Web assets");
    http::Server server;
    std::mutex mutex;
    std::mutex directServerMutex;
    Tailnet net;
    DirectConfig directCfg = test ? DirectConfig{} : loadDirectConfig();
    if (!test && directCfg.enabled && directCfg.token.empty()) {
        directCfg.token = generateDirectToken();
        try { saveDirectConfig(directCfg); } catch (...) {}
    }
    std::string directError;
    std::string lastSessionError;
    uint64_t lastSessionErrorAtMs = 0;
    uint16_t boundDirectPort = 0;
    std::unique_ptr<http::Server> directServer;
    std::thread directThread;
    std::map<std::string, std::vector<std::chrono::steady_clock::time_point>> authFailures;
    Rtc rtc;
    Transfer transfer(options ? options->transferDirectory : std::filesystem::path{});
    std::map<std::string, Active> sessions;
    auto refresh = [&] {
        Tailnet current;
        try {
            if (test) current.ip = "127.0.0.1";
            else { current = readTailnet(); configureServe(current); }
        } catch (const std::exception& e) { current.authority.clear(); current.error = e.what(); }
        std::lock_guard lock(mutex);
        net = std::move(current);
    };
    const std::function<std::vector<Display>()> available = [&] {
        auto outputs = displays();
        if (test && testOutput)
            std::erase_if(outputs,[&](const auto& d){return d.primary || d.id!=testOutput;});
        if (test && fixtureWindow) {
            auto window = static_cast<HWND>(fixtureWindow);
            auto monitor = MonitorFromWindow(window,MONITOR_DEFAULTTONEAREST);
            std::erase_if(outputs,[&](auto& d) { DXGI_OUTPUT_DESC info{}; d.output->GetDesc(&info); return info.Monitor != monitor; });
            if (!outputs.empty()) {
                auto& d=outputs.front();
                d.id="fixture"; d.primary=true; d.window=window;
                GetClientRect(window,&d.bounds);
            }
        }
        return outputs;
    };
    auto restoreModes = [&] {
        bool complete=true;
        try {
            for (auto& d : available()) if (!modes::restore(d)) complete=false;
        } catch (...) { complete=false; }
        return complete;
    };
    using Clock = std::chrono::steady_clock;
    std::optional<Clock::time_point> idleSince;
    bool restorePending=physicalModes;
    const std::function<bool(const Req&)> local = [&](const Req& r){ return r.get_header_value("Host") == localHost && !r.has_header("X-Forwarded-For"); };
    server.set_pre_routing_handler([&](const Req& r, Res& res) {
        bool hostLocal = local(r);
        auto host = r.get_header_value("Host");
        bool allowed = hostLocal;
        if (!allowed && !test && !r.has_header("Tailscale-Funnel-Request")) {
            // Only trust Tailscale proxy headers / tailnet Host when the loopback peer is
            // the SYSTEM-privileged tailscaled.exe reverse proxy.
            if (isLoopbackPeerSystemTailscaled(r.remote_port, port)) {
                std::lock_guard lock(mutex);
                if (host == net.authority && !host.empty()) {
                    auto ip = peerIP(r);
                    for (const auto& p : net.peers)
                        if (std::find(p.ips.begin(), p.ips.end(), ip) != p.ips.end()) {allowed = true; break;}
                }
            }
        }
        if (!allowed || r.has_header("Tailscale-Funnel-Request") ||
            (r.method != "GET" && r.method != "HEAD" && r.get_header_value("Origin") != (hostLocal ? "http://" : "https://") + host)) {
            replyError(res, "Private same-origin connection required", 403);
            return http::Server::HandlerResponse::Handled;
        }
        if (!checkBodyLimit(r, res)) {
            return http::Server::HandlerResponse::Handled;
        }
        return http::Server::HandlerResponse::Unhandled;
    });
    updater::RemoteManager updaterMgr;
    updaterMgr.setOnStateChanged([&](const updater::RemoteSnapshot& snap) {
        if (quitting) return;
        auto msgDoc = MutJsonDoc::object();
        msgDoc.root().set("type", "host-update-state");
        host_detail::writeUpdateStatus(msgDoc.root().addObj("update"), snap);
        const std::string msg = msgDoc.dump();
        std::vector<std::shared_ptr<Session>> targets;
        {
            std::lock_guard lock(mutex);
            targets.reserve(sessions.size());
            for (const auto& [k, active] : sessions) targets.push_back(active.session);
        }
        for (const auto& s : targets) s->sendMessage(msg);
    });
    // Input-owner label: broadcast who is typing ("Bot 1", "Bot 2", or
    // nobody) to every viewer; the web viewer shows it top-right and
    // expires it to "No bot typing" after the 15 s idle timeout.
    Input::setOwnerChangedCallback([&](int bot) {
        if (quitting) return;
        const std::string msg = std::string(R"({"type":"input-owner","bot":)") +
            std::to_string(bot) + R"(,"idleMs":15000})";
        std::vector<std::shared_ptr<Session>> targets;
        {
            std::lock_guard lock(mutex);
            targets.reserve(sessions.size());
            for (const auto& [k, active] : sessions) targets.push_back(active.session);
        }
        for (const auto& s : targets) s->sendMessage(msg);
    });
    auto registerCommonRoutes = [&](http::Server& srv, bool isDirect) {
        host_detail::registerCommonRoutes(srv, isDirect, test, physicalModes, web, local, available,
                                          mutex, net, rtc, transfer, updaterMgr, sessions, directCfg,
                                          directError, lastSessionError, lastSessionErrorAtMs,
                                          restorePending, idleSince);
    };

    auto stopDirectServer = [&] {
        std::lock_guard dlock(directServerMutex);
        if (directServer) {
            directServer->stop();
        }
        if (directThread.joinable()) directThread.join();
        directServer.reset();
        boundDirectPort = 0;
    };

    auto applyDirectConfigLocked = [&](const DirectConfig& next, bool persist) {
        if (!next.enabled) {
            if (persist) saveDirectConfig(next);
            if (directServer) directServer->stop();
            if (directThread.joinable()) directThread.join();
            directServer.reset();
            boundDirectPort = 0;
            std::lock_guard lock(mutex);
            directCfg = next;
            directError.clear();
            return;
        }
        if (directServer && boundDirectPort == next.port) {
            if (persist) saveDirectConfig(next);
            std::lock_guard lock(mutex);
            directCfg = next;
            directError.clear();
            return;
        }

        auto srv = std::make_unique<http::Server>();
        srv->set_pre_routing_handler([&](const Req& r, Res& res) {
            DirectConfig cfgCopy;
            {
                std::lock_guard lock(mutex);
                cfgCopy = directCfg;
            }
            if (!cfgCopy.enabled || cfgCopy.token.empty()) {
                replyError(res, "Direct Network is disabled.", 403);
                return http::Server::HandlerResponse::Handled;
            }
            auto host = r.get_header_value("Host");
            if (r.has_header("Tailscale-Funnel-Request") || host.empty()) {
                replyError(res, "Direct connection required.", 403);
                return http::Server::HandlerResponse::Handled;
            }
            const bool isHTTPS = false;
            const std::string origin = "http://" + host;
            const std::string peer = directPeerIP(r);

            if (r.method == "GET" && !r.path.starts_with("/api/") && r.has_param("token")) {
                const auto now = Clock::now();
                const auto queryToken = r.get_param_value("token");
                int authOutcome = 0; // 0 = wrong, 1 = ok, 2 = rate limited
                std::string matchedToken;
                {
                    std::lock_guard lock(mutex);
                    auto& list = authFailures[peer];
                    std::erase_if(list, [&](const auto& t) { return now - t >= std::chrono::seconds(60); });
                    if (list.size() >= 5) {
                        authOutcome = 2;
                    } else if (constantTimeEqual(queryToken, directCfg.token)) {
                        authFailures.erase(peer);
                        matchedToken = directCfg.token;
                        authOutcome = 1;
                    } else {
                        list.push_back(now);
                        authOutcome = 0;
                    }
                }
                if (authOutcome == 2) {
                    replyAuthError(res, "Too many failed attempts. Try again in a minute.", 429);
                    return http::Server::HandlerResponse::Handled;
                }
                if (authOutcome == 1) {
                    if (r.path == "/" || r.path == "/index.html" || r.path.starts_with("/display/")) {
                        res.set_header("Cache-Control", "no-store");
                        res.set_header("Set-Cookie", makeDirectCookie(matchedToken, isHTTPS));
                        res.set_header("Referrer-Policy", "no-referrer");
                        return http::Server::HandlerResponse::Unhandled;
                    }
                    std::string safeLoc = "/";
                    if (r.path.size() > 1 && r.path.starts_with("/") && !r.path.starts_with("//") &&
                        r.path.find('\\') == std::string::npos) {
                        safeLoc = r.path;
                    }
                    res.status = 302;
                    res.set_header("Location", safeLoc);
                    res.set_header("Cache-Control", "no-store");
                    res.set_header("Set-Cookie", makeDirectCookie(matchedToken, isHTTPS));
                    res.set_header("X-Frame-Options", "DENY");
                    res.set_content("", "text/plain");
                    return http::Server::HandlerResponse::Handled;
                }
            }

            if (r.path == "/api/auth" && r.method == "POST") {
                if (!originMatches(r.get_header_value("Origin"), origin)) {
                    replyError(res, "Open this action from TailRemote.", 403);
                    return http::Server::HandlerResponse::Handled;
                }
                if (!checkBodyLimit(r, res)) {
                    return http::Server::HandlerResponse::Handled;
                }
                return http::Server::HandlerResponse::Unhandled;
            }

            if (r.path == "/api/direct" || r.path == "/api/settings" || r.path == "/api/peers") {
                replyError(res, "Local access required.", 403);
                return http::Server::HandlerResponse::Handled;
            }

            if (r.path.starts_with("/api/")) {
                if (!isDirectCookieValid(r, cfgCopy.token)) {
                    replyAuthError(res, "Authentication required.", 401);
                    return http::Server::HandlerResponse::Handled;
                }
                if (r.method != "GET" && r.method != "HEAD") {
                    if (!originMatches(r.get_header_value("Origin"), origin)) {
                        replyError(res, "Open this action from TailRemote.", 403);
                        return http::Server::HandlerResponse::Handled;
                    }
                    if (!checkBodyLimit(r, res)) {
                        return http::Server::HandlerResponse::Handled;
                    }
                }
            }
            return http::Server::HandlerResponse::Unhandled;
        });

        srv->Post("/api/auth", [&](const Req& r, Res& res) {
            const auto now = Clock::now();
            const std::string peer = directPeerIP(r);
            auto bodyDoc = JsonDoc::parse(r.body);
            auto body = bodyDoc.root();
            const bool validBody = body.isObject() && body["token"].isString();
            std::string candidate = validBody ? trim(body.str("token")) : std::string{};
            int authOutcome = 0; // 0 = wrong, 1 = ok, 2 = rate limited, 3 = bad body
            std::string matchedToken;
            {
                std::lock_guard lock(mutex);
                auto& list = authFailures[peer];
                std::erase_if(list, [&](const auto& t) { return now - t >= std::chrono::seconds(60); });
                if (list.size() >= 5) {
                    authOutcome = 2;
                } else if (!validBody) {
                    if (list.empty()) authFailures.erase(peer);
                    authOutcome = 3;
                } else if (constantTimeEqual(candidate, directCfg.token)) {
                    authFailures.erase(peer);
                    matchedToken = directCfg.token;
                    authOutcome = 1;
                } else {
                    list.push_back(now);
                    authOutcome = 0;
                }
            }
            if (authOutcome == 2) {
                replyAuthError(res, "Too many failed attempts. Try again in a minute.", 429);
                return;
            }
            if (authOutcome == 3) {
                replyAuthError(res, "Enter the passcode to connect.", 400);
                return;
            }
            if (authOutcome == 0) {
                replyAuthError(res, "Incorrect passcode.", 401);
                return;
            }
            res.set_header("Set-Cookie", makeDirectCookie(matchedToken, false));
            auto okDoc = MutJsonDoc::object();
            okDoc.root().set("ok", true);
            reply(res, okDoc, 200);
        });

        registerCommonRoutes(*srv, true);

        if (!srv->bind_to_port(options ? "127.0.0.1" : "0.0.0.0", next.port)) {
            std::string err = "Could not bind Direct Network port " + std::to_string(next.port);
            std::lock_guard lock(mutex);
            directError = err;
            throw std::runtime_error(err);
        }
        // Persist before tearing down the old listener so save failure cleanly rolls back `srv`.
        if (persist) saveDirectConfig(next);
        if (directServer) directServer->stop();
        if (directThread.joinable()) directThread.join();
        directServer.reset();
        boundDirectPort = 0;
        http::Server* raw = srv.get();
        std::thread nextThread;
        try {
            nextThread = std::thread([raw] { raw->listen_after_bind(); });
        } catch (...) {
            srv->stop();
            std::lock_guard lock(mutex);
            directCfg.enabled = false;
            directError = "Could not start Direct Network listener thread";
            throw;
        }
        {
            std::lock_guard lock(mutex);
            directCfg = next;
            directError.clear();
        }
        directServer = std::move(srv);
        boundDirectPort = next.port;
        directThread = std::move(nextThread);
    };

    struct ProgressiveDiscovery {
        std::mutex mu;
        std::condition_variable cv;
        bool running = false;
        bool finished = false;
        std::vector<TailnetPeer> partial;
        std::thread worker;
    } progDisc;
    auto joinProgDisc = [&] {
        std::thread toJoin;
        {
            std::lock_guard lock(progDisc.mu);
            progDisc.cv.notify_all();
            if (progDisc.worker.joinable()) toJoin = std::move(progDisc.worker);
        }
        if (toJoin.joinable()) toJoin.join();
    };

    registerCommonRoutes(server, false);
    server.Get("/api/peers", [&](const Req& r, Res& res){
        if (!local(r)) return replyError(res, "Local settings required", 403);
        if (!test) updaterMgr.checkIfStale(resolvedLanguage(), skippedUpdateVersion());
        std::vector<TailnetPeer> peers;
        bool online = false;
        {std::lock_guard lock(mutex); online = !net.authority.empty(); peers = net.peers;}
        auto writePeers = [&](const std::vector<TailnetPeer>& list, bool complete) {
            auto outDoc = MutJsonDoc::array();
            for (const auto& p : list) {
                auto row = outDoc.root().pushObj();
                row.set("id", p.id)
                   .set("name", p.name)
                   .set("dns", p.dns)
                   .set("os", p.os)
                   .set("url", p.url.empty() ? ("https://" + p.dns + ":7443") : p.url)
                   .set("deviceType", p.deviceType.empty() ? "laptop" : p.deviceType)
                   .set("viewing", p.viewing);
                if (p.latencyMs) row.set("latencyMs", *p.latencyMs);
                if (!p.networkPath.empty()) row.set("networkPath", p.networkPath);
            }
            res.set_header("X-Discovery-Complete", complete ? "1" : "0");
            reply(res, outDoc);
        };
        if (!online) return writePeers({}, true);

        const bool progressive = r.has_param("progressive") && r.get_param_value("progressive") == "1";
        if (!progressive) {
            auto found = availableDesktops(peers);
            return writePeers(found, true);
        }

        size_t seen = 0;
        if (r.has_param("seen")) {
            try { seen = static_cast<size_t>(std::stoull(r.get_param_value("seen"))); } catch (...) { seen = 0; }
        }
        std::thread prevWorker;
        std::vector<TailnetPeer> snapshot;
        bool complete = true;
        {
            std::unique_lock lock(progDisc.mu);
            if (!progDisc.running && (!progDisc.finished || seen == 0)) {
                if (progDisc.worker.joinable()) prevWorker = std::move(progDisc.worker);
                progDisc.running = true;
                progDisc.finished = false;
                progDisc.partial.clear();
                progDisc.worker = std::thread([&progDisc, peers = std::move(peers)]() {
                    auto finalList = availableDesktops(peers, [&](const std::vector<TailnetPeer>& partial) {
                        std::lock_guard lk(progDisc.mu);
                        progDisc.partial = partial;
                        progDisc.cv.notify_all();
                    });
                    std::lock_guard lk(progDisc.mu);
                    progDisc.partial = std::move(finalList);
                    progDisc.running = false;
                    progDisc.finished = true;
                    progDisc.cv.notify_all();
                });
            }
            if (prevWorker.joinable()) {
                lock.unlock();
                prevWorker.join();
                lock.lock();
            }
            progDisc.cv.wait_for(lock, std::chrono::seconds(15), [&] {
                return quitting.load() || !progDisc.running || progDisc.partial.size() > seen;
            });
            snapshot = progDisc.partial;
            complete = !progDisc.running || quitting.load();
        }
        writePeers(snapshot, complete);
    });
    server.Post("/api/settings", [&](const Req& r,Res& res){
        if (!local(r) || test) return replyError(res, "Local settings required", 403);
        auto bodyDoc = parseBody(r.body);
        auto body = bodyDoc.root();
        const bool langChanged = body.isObject() && body.contains("language");
        saveSettings(body);
        const std::string resolved = resolvedLanguage();
        if (langChanged) {
            auto msgDoc = MutJsonDoc::object();
            msgDoc.root().set("type", "host-language").set("language", resolved);
            const std::string msg = msgDoc.dump();
            std::vector<std::shared_ptr<Session>> targets;
            {
                std::lock_guard lock(mutex);
                targets.reserve(sessions.size());
                for (const auto& [k, active] : sessions) targets.push_back(active.session);
            }
            for (const auto& s : targets) s->sendMessage(msg);
            if (!test) updaterMgr.checkAsync(resolved, skippedUpdateVersion());
        }
        auto outDoc = MutJsonDoc::object();
        outDoc.root().set("language", resolved).set("languagePreference", languagePreference());
        reply(res, outDoc);
    });
    server.Post("/api/direct", [&](const Req& r, Res& res){
        if (!local(r) || (test && !options)) return replyError(res, "Local access required.", 403);
        auto bodyDoc = parseBody(r.body);
        auto body = bodyDoc.root();
        if (!body.isObject()) throw std::invalid_argument("Expected a JSON object");
        std::vector<std::shared_ptr<Session>> revoked;
        {
            std::lock_guard dlock(directServerMutex);
            DirectConfig prev;
            {
                std::lock_guard lock(mutex);
                prev = directCfg;
            }
            DirectConfig next = prev;
            if (body["enabled"].isBool())
                next.enabled = body.boolean("enabled");
            if (auto pv = body["port"]; !pv.isNull()) {
                if (!pv.isInt())
                    return replyError(res, "Direct port must be between 1024 and 65535 (excluding 7443 and 17581).", 400);
                int p = pv.i32();
                if (!isValidDirectPort(p))
                    return replyError(res, "Direct port must be between 1024 and 65535 (excluding 7443 and 17581).", 400);
                next.port = static_cast<uint16_t>(p);
            }
            if (body.boolean("rotateToken", false) || (next.enabled && next.token.empty()))
                next.token = generateDirectToken();
            const bool revokeDirect = (!next.enabled && prev.enabled) || (next.token != prev.token);
            try {
                applyDirectConfigLocked(next, !test);
            } catch (const std::exception& e) {
                return replyError(res, e.what(), 500);
            }
            if (revokeDirect) {
                std::lock_guard lock(mutex);
                for (auto it = sessions.begin(); it != sessions.end(); ) {
                    if (it->second.direct) {
                        revoked.push_back(std::move(it->second.session));
                        it = sessions.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            std::lock_guard lock(mutex);
            reply(res, directStatusDoc(directCfg, directError, true));
        }
        // Dropping `revoked` outside both locks closes Direct WebRTC sessions cleanly.
    });
    if (port == 0) port = server.bind_to_any_port("127.0.0.1");
    else if (!server.bind_to_port("127.0.0.1", port)) port = -1;
    if (port <= 0) throw std::runtime_error("TailRemote port is already in use");
    localHost = "127.0.0.1:" + std::to_string(port);
    if (!test && directCfg.enabled) {
        std::lock_guard dlock(directServerMutex);
        try { applyDirectConfigLocked(directCfg, false); } catch (...) {}
    }
    if (test) refresh();
    std::jthread maintenance([&](std::stop_token stop){
        if (!test && !stop.stop_requested() && !quitting) refresh();
        unsigned ticks = 0;
        bool powerActive = false;
        while (!stop.stop_requested() && !quitting) {
            Sleep(200);
            bool hasSessions = false;
            if (++ticks % 5 == 0) {
                std::vector<std::shared_ptr<Session>> expired;
                {
                    std::lock_guard lock(mutex);
                    for (const auto& [k, active] : sessions) {
                        auto d = active.session->diagnostics();
                        if (!d.error.empty()) {
                            lastSessionError = d.error;
                            lastSessionErrorAtMs = GetTickCount64();
                        } else if (d.connectedAtMs > lastSessionErrorAtMs) {
                            lastSessionError.clear();
                        }
                    }
                    for (auto it = sessions.begin(); it != sessions.end(); ) {
                        if (it->second.session->expired()) {
                            expired.push_back(std::move(it->second.session));
                            it = sessions.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    hasSessions = !sessions.empty();
                    if (restorePending && sessions.empty()) {
                        auto now=Clock::now();
                        if (!idleSince) idleSince=now;
                        if (now-*idleSince >= std::chrono::seconds(3)) {
                            restorePending=!restoreModes();
                            idleSince=now;
                        }
                    }
                }
                // Dropping `expired` outside `mutex` tears down expired WebRTC sessions cleanly.
            } else {
                std::lock_guard lock(mutex);
                hasSessions = !sessions.empty();
            }
            if (hasSessions != powerActive) {
                powerActive = hasSessions;
                if (powerActive) {
                    transfer.syncSequence();
                    if (!test) updaterMgr.checkIfStale(resolvedLanguage(), skippedUpdateVersion());
                }
                SetThreadExecutionState(powerActive
                    ? (ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED)
                    : ES_CONTINUOUS);
            }
            if (!test && (ticks == 50 || ticks % 108000 == 0)) {
                updaterMgr.checkAsync(resolvedLanguage(), skippedUpdateVersion());
            }
            if (hasSessions && ticks % 2 == 0) {
                if (auto event = transfer.pollClipboard()) {
                    std::vector<std::shared_ptr<Session>> targets;
                    {
                        std::lock_guard lock(mutex);
                        targets.reserve(sessions.size());
                        for (const auto& [k, active] : sessions) targets.push_back(active.session);
                    }
                    for (const auto& s : targets) s->sendMessage(*event);
                }
            }
            if (ticks % 100 == 0) {
                const auto now = Clock::now();
                std::lock_guard lock(mutex);
                for (auto it = authFailures.begin(); it != authFailures.end();) {
                    std::erase_if(it->second, [&](const auto& t) { return now - t >= std::chrono::seconds(60); });
                    if (it->second.empty()) it = authFailures.erase(it);
                    else ++it;
                }
            }
            bool online = false;
            {
                std::lock_guard lock(mutex);
                online = !net.authority.empty();
            }
            if ((online && ticks % 100 == 0) || (!online && ticks % 40 == 0)) refresh();
        }
        if (powerActive) SetThreadExecutionState(ES_CONTINUOUS);
        server.stop();
    });
    if (options && options->listening) options->listening(port);
    server.listen_after_bind();
    stopDirectServer();
    maintenance.request_stop();
    maintenance.join();
    joinProgDisc();
    sessions.clear();
    if (physicalModes) restoreModes();
}
}
