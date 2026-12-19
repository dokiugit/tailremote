#pragma once
#include <winsock2.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace tv::http {
class TransferPacer {
public:
    static constexpr uint64_t initialYieldCapBytesPerSec = 2ull * 1024 * 1024;
    static constexpr uint64_t minYieldCapBytesPerSec = 512ull * 1024;
    static constexpr uint64_t maxYieldCapBytesPerSec = 32ull * 1024 * 1024;
    static constexpr uint64_t decreaseCooldownNs = 500'000'000ull;
    static constexpr uint64_t recoveryDelayNs = 2'000'000'000ull;
    static constexpr uint64_t recoveryStepIntervalNs = 1'000'000'000ull;
    static constexpr uint64_t maxBurstNs = 20'000'000ull;
    static constexpr uint64_t maxSingleWaitNs = 250'000'000ull;

    void sessionStarted();
    void sessionEnded();
    void noteCongestion();
    uint64_t reserveDeadlineNs(size_t bytes);
    uint64_t reserveDelayNs(size_t bytes);
    void pace(size_t bytes, const std::atomic<bool>* abort = nullptr);
    uint64_t currentCapBytesPerSec() const { return capBytesPerSec_.load(std::memory_order_acquire); }

private:
    static uint64_t monotonicNowNs();

    std::atomic<uint64_t> capBytesPerSec_{0};
    std::mutex mutex_;
    int activeSessions_ = 0;
    uint64_t lastCongestionNs_ = 0;
    uint64_t lastAdjustNs_ = 0;
    uint64_t nextAllowedNs_ = 0;
};

TransferPacer& globalTransferPacer();

using Fields = std::map<std::string, std::string>;
struct Request {
    std::string method, path, segment, body, remote_addr;
    int remote_port{};
    uint64_t contentLength{};
    Fields headers, params;
    bool has_header(std::string_view key) const;
    std::string get_header_value(std::string_view key) const;
    bool has_param(const std::string& key) const { return params.contains(key); }
    std::string get_param_value(const std::string& key) const;
};
using Sink = std::function<bool(const char*, size_t)>;
using ContentReader = std::function<bool(const Sink&)>;
struct Response {
    int status = 200;
    Fields headers;
    std::string body;
    uint64_t fileSize{};
    std::function<bool(const Sink&)> provider;
    const std::atomic<bool>* stopFlag = nullptr;
    void set_header(std::string key, std::string value) { headers[std::move(key)] = std::move(value); }
    void set_content(std::string data, std::string type);
    bool file(const std::filesystem::path& path, std::string type);
};

class Server {
public:
    enum class HandlerResponse { Handled, Unhandled };
    using Handler = std::function<void(const Request&, Response&)>;
    using StreamHandler = std::function<void(const Request&, Response&, const ContentReader&)>;
    using PreRoute = std::function<HandlerResponse(const Request&, Response&)>;
    using ErrorHandler = std::function<void(const Request&, Response&, std::exception_ptr)>;
    Server();
    ~Server();
    void Get(std::string path, Handler h) { routes.push_back({"GET", std::move(path), std::move(h), {}}); }
    void Delete(std::string path, Handler h) { routes.push_back({"DELETE", std::move(path), std::move(h), {}}); }
    void Post(std::string path, Handler h) { routes.push_back({"POST", std::move(path), std::move(h), {}}); }
    void Post(std::string path, StreamHandler h) { routes.push_back({"POST", std::move(path), {}, std::move(h)}); }
    // WebSocket upgrade: handler takes ownership of the connection for the
    // rest of its life. It runs synchronously inside serve(); when it
    // returns, serve() returns and the socket is closed by the accept loop.
    // `buffered` are bytes already read past the HTTP header block.
    using UpgradeHandler = std::function<void(SOCKET, const Request&, std::vector<uint8_t>)>;
    void set_upgrade_handler(std::string path, UpgradeHandler h) {
        upgrades.push_back({std::move(path), std::move(h)});
    }
    void set_pre_routing_handler(PreRoute h) { pre = std::move(h); }
    void set_exception_handler(ErrorHandler h) { error = std::move(h); }
    void mount(const std::filesystem::path& path) { root = std::filesystem::canonical(path); }
    int bind_to_any_port(const char* address) { return bind(address, 0); }
    bool bind_to_port(const char* address, int port) { return bind(address, port) > 0; }
    void listen_after_bind();
    void stop();
private:
    struct Route { std::string method, path; Handler handler; StreamHandler stream; };
    struct UpgradeRoute { std::string path; UpgradeHandler handler; };
    int bind(const char*, int);
    void serve(SOCKET, std::string, int);
    bool staticFile(const std::string&, Response&) const;
    std::filesystem::path root;
    std::vector<Route> routes;
    std::vector<UpgradeRoute> upgrades;
    PreRoute pre;
    ErrorHandler error;
    SOCKET listener = INVALID_SOCKET;
    std::atomic<bool> stopping_{false};
    std::mutex mutex;
    std::condition_variable done;
    std::set<SOCKET> workers;
};
} // namespace tv::http
