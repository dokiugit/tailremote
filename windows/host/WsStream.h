// WsStream.h — WebSocket (RFC 6455) transport for the TailRemote host.
//
// ORIGINAL FILE — written from scratch for the TailRemote WebSocket/TCP
// fallback design (see DESIGN.md in this directory). It is NOT copied from
// the TailRemote repository and does not depend on tailrtc, WebRTC, or any
// third-party WebSocket library.
//
// Role: a single upgraded HTTP connection. The host's HttpServer detects the
// Upgrade request, performs the handshake through this class, and then runs
// WsStream::run() synchronously on the connection's worker thread. Video
// frames are pushed in from the encoder thread via sendVideoFrame() (never
// blocks the encoder: frames go into a bounded queue drained by a sender
// thread). Text frames arriving from the viewer are delivered to the
// registered text handler (the host wires that to Session::receiveWsText).
//
// Socket ownership: HttpServer owns the SOCKET and closes it after serve()
// returns. WsStream NEVER calls closesocket(); close() only shutdown()s the
// socket to unblock the reader/sender threads.
//
// Dependencies: Winsock2 + Windows CNG (BCrypt) for the handshake SHA-1.
// bcrypt.lib / crypt32.lib are already linked into the host via the rtc
// target — no CMake link change is needed. Base64 is hand-rolled (the
// minimal mbedtls build does NOT compile MBEDTLS_BASE64_C; see DESIGN.md §9).
// C++20, same dialect as the host (windows/CMakeLists.txt).

#pragma once

#include "HttpServer.h"

#include <winsock2.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace tv::ws {

// ---------------------------------------------------------------------------
// TRV1 video frame header (host -> viewer, one WebSocket binary message per
// encoded packet). All integers little-endian. See DESIGN.md §3.2.
// ---------------------------------------------------------------------------
inline constexpr char kTrvMagic[4] = {'T', 'R', 'V', '1'};
inline constexpr uint8_t kTrvVersion = 1;
inline constexpr uint8_t kTrvCodecH264 = 0;
inline constexpr uint8_t kTrvCodecH265 = 1;
inline constexpr uint8_t kTrvFlagKeyframe = 0x01;
inline constexpr size_t kTrvHeaderSize = 16; // magic(4) ver(1) flags(1) codec(1) res(1) ts90k(4) len(4)

// WebSocket protocol limits enforced by this class.
inline constexpr size_t kMaxTextMessageBytes = 16 * 1024;   // viewer input JSON; Input::receive caps at 8192
inline constexpr size_t kMaxVideoMessageBytes = 64 * 1024 * 1024;
inline constexpr size_t kMaxSendQueueFrames = 48;            // ~1.6 s at 30 fps
inline constexpr size_t kMaxSendQueueBytes = 24 * 1024 * 1024;
inline constexpr uint64_t kPingIdleMs = 20'000;              // ping if nothing sent for this long
inline constexpr uint64_t kPeerSilentCloseMs = 60'000;       // close if no frame received for this long

// RFC 6455 close codes used here.
inline constexpr uint16_t kCloseNormal = 1000;
inline constexpr uint16_t kCloseGoingAway = 1001;
inline constexpr uint16_t kCloseProtocolError = 1002;
inline constexpr uint16_t kCloseUnsupportedData = 1003;
inline constexpr uint16_t kCloseMessageTooBig = 1009;
inline constexpr uint16_t kCloseInternalError = 1011;

class WsStream : public std::enable_shared_from_this<WsStream> {
public:
    using TextHandler = std::function<void(std::string_view text)>;
    using CloseHandler = std::function<void()>;

    // -- Handshake helpers (called by HttpServer / the upgrade handler) ----
    // True when this request is a WebSocket upgrade for a registered path:
    // GET + "Connection: Upgrade" (token match, case-insensitive) +
    // "Upgrade: websocket" + "Sec-WebSocket-Key" present +
    // "Sec-WebSocket-Version: 13".
    static bool isUpgradeRequest(const http::Request& req);

    // Sec-WebSocket-Accept for a client key:
    // base64( SHA-1( key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11" ) ).
    // Returns empty string when the key is not valid base64 for 16 bytes.
    static std::string computeAcceptKey(const std::string& key);

    // Validate + send the "101 Switching Protocols" response for `key`.
    // Returns false (and sends nothing) when the key is invalid.
    static bool sendHandshake(SOCKET socket, const std::string& key);

    // Send a minimal HTTP error response (status line + JSON body) on a
    // socket that has NOT been upgraded yet. Used by the upgrade handler
    // to reject a WebSocket request with a real HTTP status (403/401/429/
    // 404/400) instead of a bare TCP close. Never called after the 101.
    static void sendHttpError(SOCKET socket, int status, const std::string& message);

    // -- Connection ---------------------------------------------------------
    // `buffered` are bytes already read past the HTTP header block by
    // HttpServer (Input::pending). They belong to the first WebSocket frame
    // and must be consumed before reading from the socket.
    explicit WsStream(SOCKET socket, std::vector<uint8_t> buffered = {});
    ~WsStream();

    WsStream(const WsStream&) = delete;
    WsStream& operator=(const WsStream&) = delete;

    // Text frames from the viewer arrive here (reader thread). Set before run().
    void setTextHandler(TextHandler handler) { textHandler_ = std::move(handler); }
    // Invoked exactly once from run(), right after the stream is marked open
    // and before the sender thread starts, so the handler can send the first
    // control frame (stream-info) before any video frame can go out.
    // Set before run(). The handler must not call run() or close().
    // (Sending stream-info before run() is silently dropped: sendText()
    // refuses while open_ is still false.)
    using OpenHandler = std::function<void()>;
    void setOpenHandler(OpenHandler handler) { openHandler_ = std::move(handler); }
    // Invoked exactly once when the stream ends (any cause), after the sender
    // thread has been joined. Set before run(). Used by the host to unregister
    // the stream from the Session and erase the session.
    void setCloseHandler(CloseHandler handler) { closeHandler_ = std::move(handler); }

    // Blocking read loop. Runs on the calling thread (the HttpServer worker
    // thread) until the peer closes, a protocol error occurs, or close() is
    // called from another thread. Returns only after the sender thread has
    // been joined and the close handler has run. The WsStream must be owned
    // by a std::shared_ptr (run() uses shared_from_this() for the sender
    // thread); the upgrade handler creates it with std::make_shared.
    void run();

    // Ask the stream to shut down: sends a Close frame (best effort) and
    // shutdown()s the socket so run() returns promptly. Safe from any thread.
    // Does NOT closesocket() — the socket belongs to HttpServer.
    void close(uint16_t code = kCloseNormal);

    bool isOpen() const { return open_.load(std::memory_order_acquire); }

    // -- Host -> viewer ------------------------------------------------------
    // Queue one encoded video packet as a single binary message:
    // 16-byte TRV1 header + `data` verbatim (Annex-B). Never blocks the
    // caller: if the bounded queue is full, the oldest non-keyframe is
    // dropped (see enqueueOrDrop). Returns false only when the stream is
    // already closed.
    bool sendVideoFrame(const uint8_t* data, size_t len, uint32_t rtpTs90k,
                        bool keyframe, uint8_t codec);

    // Send a text frame (host -> viewer control JSON). Queued like video.
    bool sendText(std::string_view text);

    // Frames dropped by the bounded queue because the client was too slow.
    uint64_t droppedFrames() const { return droppedFrames_.load(std::memory_order_relaxed); }
    uint64_t bytesSent() const { return bytesSent_.load(std::memory_order_relaxed); }

private:
    // -- Wire helpers --------------------------------------------------------
    bool sendFrame(uint8_t opcode, const uint8_t* payload, size_t len); // unmasked, server -> client
    bool sendCloseFrame(uint16_t code);
    bool sendPingFrame();
    bool sendAll(const uint8_t* data, size_t len); // looped send(); false on any failure
    bool readExact(uint8_t* out, size_t len);      // drains `buffered_` first; recv() timeouts retry
    void senderLoop();                              // sender thread: drain queue, ping, silence watchdog
    void enqueueOrDrop(std::shared_ptr<const std::vector<uint8_t>> message, bool isKeyframe);
    void requestClose(uint16_t code);               // send Close frame, then shutdown() to unblock run()

    SOCKET socket_;
    std::vector<uint8_t> buffered_; // bytes HttpServer already read past the headers
    size_t bufferedPos_ = 0;

    TextHandler textHandler_;
    OpenHandler openHandler_;
    CloseHandler closeHandler_;

    std::atomic_bool open_{false};
    std::atomic_bool closeSent_{false};
    std::atomic_bool closeHandlerRan_{false};
    std::atomic<uint64_t> droppedFrames_{0};
    std::atomic<uint64_t> bytesSent_{0};
    std::atomic<uint64_t> lastRxMs_{0};   // last time any frame was received
    std::atomic<uint64_t> lastTxMs_{0};   // last time any frame was sent
    std::atomic<uint64_t> lastPingMs_{0}; // last time a Ping frame was sent

    // Bounded send queue (sender thread drains it).
    std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::deque<std::shared_ptr<const std::vector<uint8_t>>> queue_;
    size_t queueBytes_ = 0;
    std::thread senderThread_;

    // Serialises all send() calls (sender thread + ping + close).
    std::mutex sendMutex_;
};

} // namespace tv::ws
