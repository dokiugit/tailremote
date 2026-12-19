// WsStream.cpp — WebSocket (RFC 6455) transport for the TailRemote host.
//
// ORIGINAL FILE — written from scratch for the TailRemote WebSocket/TCP
// fallback design (see DESIGN.md). Not copied from the TailRemote repo.
//
// Implementation notes:
//  * SHA-1 for the handshake comes from Windows CNG (BCrypt). The minimal
//    mbedtls build does have MBEDTLS_SHA1_C, but its base64 module is NOT
//    compiled (no MBEDTLS_BASE64_C), and whether the mbedtls include dir
//    propagates to the host target was not verified — so this file depends
//    on nothing outside Winsock2 + BCrypt, both already linked into the
//    host. To swap in mbedtls, replace detail::sha1() with
//    mbedtls_sha1_ret() (mbedtls/sha1.h); the base64 code stays.
//  * Base64 encode/decode is hand-rolled (~30 lines, standard alphabet).
//  * Server -> client frames are never masked (RFC 6455 §5.1: only clients
//    mask). Client -> server frames MUST be masked; an unmasked client
//    frame is a protocol error (close 1002).
//  * The SOCKET is owned by HttpServer. This file never calls closesocket().
//    close() only sends a Close frame and shutdown()s the socket.
//  * All send() calls are serialised by sendMutex_ (sender thread, ping
//    timer, and close path share it). The encoder thread never touches the
//    socket: sendVideoFrame() only enqueues.

#include "WsStream.h"

#include <bcrypt.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <utility>

namespace tv::ws {
namespace {

// ---------------------------------------------------------------------------
// Small utilities
// ---------------------------------------------------------------------------
uint64_t nowMs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

std::string lowerAscii(std::string_view s) {
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

// True when a comma-separated header value contains `token` (case-insensitive).
bool headerHasToken(const std::string& value, const char* token) {
    std::string low = lowerAscii(value);
    const std::string want = lowerAscii(token);
    size_t pos = 0;
    while (pos <= low.size()) {
        size_t comma = low.find(',', pos);
        std::string_view part(low.data() + pos,
                              (comma == std::string::npos ? low.size() : comma) - pos);
        while (!part.empty() && (part.front() == ' ' || part.front() == '\t')) part.remove_prefix(1);
        while (!part.empty() && (part.back() == ' ' || part.back() == '\t')) part.remove_suffix(1);
        if (part == want) return true;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Base64 (RFC 4648, standard alphabet). Hand-rolled: the minimal mbedtls
// build does not compile MBEDTLS_BASE64_C.
// ---------------------------------------------------------------------------
constexpr char kB64Alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string base64Encode(const uint8_t* data, size_t len) {
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        const size_t rem = len - i;
        const uint32_t n = (static_cast<uint32_t>(data[i]) << 16) |
                           (rem > 1 ? (static_cast<uint32_t>(data[i + 1]) << 8) : 0u) |
                           (rem > 2 ? static_cast<uint32_t>(data[i + 2]) : 0u);
        out += kB64Alphabet[(n >> 18) & 63];
        out += kB64Alphabet[(n >> 12) & 63];
        out += rem > 1 ? kB64Alphabet[(n >> 6) & 63] : '=';
        out += rem > 2 ? kB64Alphabet[n & 63] : '=';
    }
    return out;
}

int base64Value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

// Decodes standard base64 (with padding) into `out`. Returns false on any
// malformed input, including wrong length or non-canonical padding.
bool base64Decode(const std::string& in, std::vector<uint8_t>& out) {
    out.clear();
    if (in.empty() || in.size() % 4 != 0) return false;
    size_t pad = 0;
    if (in.back() == '=') ++pad;
    if (in.size() >= 2 && in[in.size() - 2] == '=') ++pad;
    for (size_t i = 0; i < in.size(); ++i) {
        char c = in[i];
        if (c == '=') {
            if (i < in.size() - pad) return false; // '=' only as trailing padding
        } else if (base64Value(c) < 0) {
            return false;
        }
    }
    out.reserve((in.size() / 4) * 3);
    for (size_t i = 0; i < in.size(); i += 4) {
        const int a = base64Value(in[i]);
        const int b = base64Value(in[i + 1]);
        const int c = in[i + 2] == '=' ? 0 : base64Value(in[i + 2]);
        const int d = in[i + 3] == '=' ? 0 : base64Value(in[i + 3]);
        const uint32_t n = (static_cast<uint32_t>(a) << 18) | (static_cast<uint32_t>(b) << 12) |
                           (static_cast<uint32_t>(c) << 6) | static_cast<uint32_t>(d);
        out.push_back(static_cast<uint8_t>((n >> 16) & 0xFF));
        if (in[i + 2] != '=') out.push_back(static_cast<uint8_t>((n >> 8) & 0xFF));
        if (in[i + 3] != '=') out.push_back(static_cast<uint8_t>(n & 0xFF));
    }
    return true;
}

// ---------------------------------------------------------------------------
// SHA-1 via Windows CNG. Swap body for mbedtls_sha1_ret() if preferred
// (see header comment); the interface (data, len, 20-byte digest) is the same.
// ---------------------------------------------------------------------------
bool sha1(const uint8_t* data, size_t len, uint8_t digest[20]) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, nullptr, 0) != 0) return false;
    if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
        if (BCryptHashData(hash, const_cast<PUCHAR>(data), static_cast<ULONG>(len), 0) == 0) {
            ok = BCryptFinishHash(hash, digest, 20, 0) == 0;
        }
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

constexpr char kWsGuid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

// WebSocket opcodes (RFC 6455 §5.2, §11.8).
constexpr uint8_t kOpContinuation = 0x0;
constexpr uint8_t kOpText = 0x1;
constexpr uint8_t kOpBinary = 0x2;
constexpr uint8_t kOpClose = 0x8;
constexpr uint8_t kOpPing = 0x9;
constexpr uint8_t kOpPong = 0xA;

void putU16BE(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v & 0xFF);
}
void putU32LE(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

} // namespace

// ---------------------------------------------------------------------------
// Handshake
// ---------------------------------------------------------------------------
bool WsStream::isUpgradeRequest(const http::Request& req) {
    if (req.method != "GET") return false;
    if (!headerHasToken(req.get_header_value("connection"), "upgrade")) return false;
    if (lowerAscii(req.get_header_value("upgrade")) != "websocket") return false;
    if (req.get_header_value("sec-websocket-key").empty()) return false;
    if (req.get_header_value("sec-websocket-version") != "13") return false;
    return true;
}

std::string WsStream::computeAcceptKey(const std::string& key) {
    std::vector<uint8_t> raw;
    if (!base64Decode(key, raw) || raw.size() != 16) return {};
    const std::string material = key + kWsGuid;
    uint8_t digest[20]{};
    if (!sha1(reinterpret_cast<const uint8_t*>(material.data()), material.size(), digest)) return {};
    return base64Encode(digest, sizeof(digest));
}

bool WsStream::sendHandshake(SOCKET socket, const std::string& key) {
    const std::string accept = computeAcceptKey(key);
    if (accept.empty()) return false;
    const std::string response =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: " + accept + "\r\n"
        "\r\n";
    size_t sent = 0;
    while (sent < response.size()) {
        const int n = send(socket, response.data() + sent,
                           static_cast<int>(std::min<size_t>(response.size() - sent, 65536)), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

void WsStream::sendHttpError(SOCKET socket, int status, const std::string& message) {
    // Minimal HTTP error response, same JSON shape as the host's replyError.
    // Only valid before the 101 handshake; after the upgrade the socket is
    // a WebSocket and this must never be called.
    std::string body = "{\"error\":\"" + message + "\"}";
    // The message comes from fixed literals in the upgrade handler (no user
    // input), so no JSON escaping is needed here.
    const std::string response =
        "HTTP/1.1 " + std::to_string(status) + " Error\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: " + std::to_string(body.size()) + "\r\n"
        "Connection: close\r\n"
        "\r\n" + body;
    size_t sent = 0;
    while (sent < response.size()) {
        const int n = send(socket, response.data() + sent,
                           static_cast<int>(std::min<size_t>(response.size() - sent, 65536)), 0);
        if (n <= 0) return;
        sent += static_cast<size_t>(n);
    }
}

// ---------------------------------------------------------------------------
// Lifetime
// ---------------------------------------------------------------------------
WsStream::WsStream(SOCKET socket, std::vector<uint8_t> buffered)
    : socket_(socket), buffered_(std::move(buffered)) {}

WsStream::~WsStream() {
    close();
    if (senderThread_.joinable()) senderThread_.join();
}

void WsStream::close(uint16_t code) {
    // Send the Close frame FIRST, while the stream is still open: sendFrame
    // refuses to send once open_ is false, so setting it false first would
    // silently drop the Close frame (the peer would only see a TCP FIN).
    // closeSent_ guards against two threads sending a Close each.
    if (!open_.load(std::memory_order_acquire)) {
        // Already closed; still make sure a blocked recv() wakes up.
        shutdown(socket_, SD_BOTH);
        return;
    }
    sendCloseFrame(code);
    open_.store(false, std::memory_order_release);
    {
        std::lock_guard lock(queueMutex_);
        queue_.clear();
        queueBytes_ = 0;
    }
    queueCv_.notify_all();
    shutdown(socket_, SD_BOTH);
}

void WsStream::requestClose(uint16_t code) {
    // Send the Close frame first (best effort), then shutdown() so the
    // reader thread's recv() returns and run() can finish. Never closesocket().
    sendCloseFrame(code);
    {
        std::lock_guard lock(queueMutex_);
        queue_.clear();
        queueBytes_ = 0;
    }
    queueCv_.notify_all();
    shutdown(socket_, SD_BOTH);
}

// ---------------------------------------------------------------------------
// Sending
// ---------------------------------------------------------------------------
bool WsStream::sendAll(const uint8_t* data, size_t len) {
    while (len > 0) {
        const int n = send(socket_, reinterpret_cast<const char*>(data),
                           static_cast<int>(std::min<size_t>(len, 65536)), 0);
        if (n <= 0) return false;
        data += n;
        len -= static_cast<size_t>(n);
        bytesSent_.fetch_add(static_cast<uint64_t>(n), std::memory_order_relaxed);
    }
    return true;
}

bool WsStream::sendFrame(uint8_t opcode, const uint8_t* payload, size_t len) {
    std::lock_guard lock(sendMutex_);
    if (!open_.load(std::memory_order_acquire)) return false;
    uint8_t header[10]{};
    header[0] = static_cast<uint8_t>(0x80 | opcode); // FIN set, no fragmentation from server
    size_t headerLen = 2;
    if (len < 126) {
        header[1] = static_cast<uint8_t>(len);
    } else if (len <= 0xFFFF) {
        header[1] = 126;
        putU16BE(header + 2, static_cast<uint16_t>(len));
        headerLen = 4;
    } else {
        header[1] = 127;
        // 64-bit length, network byte order. len < 2^63 always holds here.
        for (int i = 0; i < 8; ++i)
            header[2 + i] = static_cast<uint8_t>((len >> (56 - 8 * i)) & 0xFF);
        headerLen = 10;
    }
    if (!sendAll(header, headerLen)) return false;
    if (len > 0 && !sendAll(payload, len)) return false;
    lastTxMs_.store(nowMs(), std::memory_order_relaxed);
    return true;
}

bool WsStream::sendCloseFrame(uint16_t code) {
    bool expected = false;
    if (!closeSent_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return false;
    uint8_t payload[2]{};
    putU16BE(payload, code);
    return sendFrame(kOpClose, payload, sizeof(payload));
}

bool WsStream::sendPingFrame() { return sendFrame(kOpPing, nullptr, 0); }

bool WsStream::sendText(std::string_view text) {
    if (!open_.load(std::memory_order_acquire)) return false;
    // Text frames are small and rare (cursor/shape/status JSON), so they are
    // sent inline under sendMutex_ rather than through the video queue.
    return sendFrame(kOpText, reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

bool WsStream::sendVideoFrame(const uint8_t* data, size_t len, uint32_t rtpTs90k,
                              bool keyframe, uint8_t codec) {
    if (!open_.load(std::memory_order_acquire) || !data || len == 0) return false;
    if (len > kMaxVideoMessageBytes - kTrvHeaderSize) {
        droppedFrames_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    auto message = std::make_shared<std::vector<uint8_t>>();
    message->resize(kTrvHeaderSize + len);
    uint8_t* h = message->data();
    std::memcpy(h, kTrvMagic, 4);
    h[4] = kTrvVersion;
    h[5] = keyframe ? kTrvFlagKeyframe : 0;
    h[6] = codec;
    h[7] = 0;
    putU32LE(h + 8, rtpTs90k);
    putU32LE(h + 12, static_cast<uint32_t>(len));
    std::memcpy(h + kTrvHeaderSize, data, len);
    enqueueOrDrop(std::shared_ptr<const std::vector<uint8_t>>(std::move(message)), keyframe);
    return true;
}

void WsStream::enqueueOrDrop(std::shared_ptr<const std::vector<uint8_t>> message, bool isKeyframe) {
    const size_t size = message->size();
    std::lock_guard lock(queueMutex_);
    if (!open_.load(std::memory_order_acquire)) return;
    // Shed load: while over either bound, drop the oldest queued frame.
    // Never drop the only queued keyframe to make room for a non-keyframe:
    // if the incoming frame is not a keyframe and the queue head IS one,
    // drop the incoming frame instead.
    while (!queue_.empty() &&
           (queue_.size() >= kMaxSendQueueFrames || queueBytes_ + size > kMaxSendQueueBytes)) {
        const auto& head = queue_.front();
        const bool headIsKeyframe =
            head->size() >= kTrvHeaderSize && ((*head)[5] & kTrvFlagKeyframe) != 0;
        if (!isKeyframe && headIsKeyframe && queue_.size() == 1) break;
        queueBytes_ -= head->size();
        queue_.pop_front();
        droppedFrames_.fetch_add(1, std::memory_order_relaxed);
    }
    if ((queue_.size() >= kMaxSendQueueFrames || queueBytes_ + size > kMaxSendQueueBytes) &&
        !isKeyframe) {
        // Still over budget and this frame is expendable: drop it.
        droppedFrames_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    queueBytes_ += size;
    queue_.push_back(std::move(message));
    queueCv_.notify_one();
}

void WsStream::senderLoop() {
    for (;;) {
        std::shared_ptr<const std::vector<uint8_t>> message;
        {
            std::unique_lock lock(queueMutex_);
            // Wake every 1 s so the liveness check below runs even with no traffic.
            queueCv_.wait_for(lock, std::chrono::seconds(1), [&] {
                return !queue_.empty() || !open_.load(std::memory_order_acquire);
            });
            if (!queue_.empty()) {
                message = queue_.front();
                queue_.pop_front();
                queueBytes_ -= message->size();
            } else if (!open_.load(std::memory_order_acquire)) {
                return;
            }
        }
        if (message) {
            if (!sendFrame(kOpBinary, message->data(), message->size())) {
                requestClose(kCloseInternalError);
                return;
            }
        }
        // Liveness check — runs on EVERY iteration, not just when idle.
        // During active video the queue is rarely empty, so a check that
        // only ran on the idle path would never ping a silent-but-alive
        // viewer while frames flow, and the 60 s watchdog would then fire
        // the first time the queue drained. Instead: ping a peer that has
        // sent nothing for 20 s (browsers and the websockets library
        // answer pings automatically), at most one ping per 20 s; close
        // only if it stays silent for 60 s despite being pinged. A live
        // idle viewer therefore never trips the watchdog, while a dead
        // peer is detected within ~60 s.
        const uint64_t now = nowMs();
        const uint64_t silentMs = now - lastRxMs_.load(std::memory_order_relaxed);
        if (silentMs > kPeerSilentCloseMs) {
            requestClose(kCloseGoingAway); // peer silent for 60 s
            return;
        }
        if (silentMs > kPingIdleMs &&
            now - lastPingMs_.load(std::memory_order_relaxed) > kPingIdleMs) {
            lastPingMs_.store(now, std::memory_order_relaxed);
            if (!sendPingFrame()) {
                requestClose(kCloseInternalError);
                return;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Receiving
// ---------------------------------------------------------------------------
bool WsStream::readExact(uint8_t* out, size_t len) {
    while (len > 0) {
        if (bufferedPos_ < buffered_.size()) {
            const size_t avail = buffered_.size() - bufferedPos_;
            const size_t n = std::min(avail, len);
            std::memcpy(out, buffered_.data() + bufferedPos_, n);
            bufferedPos_ += n;
            out += n;
            len -= n;
            continue;
        }
        const int n = recv(socket_, reinterpret_cast<char*>(out), static_cast<int>(std::min<size_t>(len, 65536)), 0);
        if (n > 0) {
            out += n;
            len -= static_cast<size_t>(n);
            continue;
        }
        if (n == 0) return false; // orderly shutdown by peer
        const int err = WSAGetLastError();
        if (err == WSAETIMEDOUT || err == WSAEWOULDBLOCK) {
            // Accepted sockets carry a 30 s SO_RCVTIMEO. A timeout is not a
            // disconnect: keep waiting unless close() was requested.
            if (!open_.load(std::memory_order_acquire)) return false;
            continue;
        }
        return false;
    }
    return true;
}

void WsStream::run() {
    const uint64_t start = nowMs();
    lastRxMs_.store(start, std::memory_order_relaxed);
    lastTxMs_.store(start, std::memory_order_relaxed);
    lastPingMs_.store(start, std::memory_order_relaxed);
    open_.store(true, std::memory_order_release);

    // The open handler (stream-info) runs here, before the sender thread
    // starts, so no queued video frame can overtake the first control frame.
    if (openHandler_) openHandler_();

    // Best effort: disable Nagle for low-latency frame delivery.
    const BOOL noDelay = TRUE;
    setsockopt(socket_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));

    senderThread_ = std::thread([self = shared_from_this()] { self->senderLoop(); });

    // Fragmented-message reassembly state (RFC 6455 §5.4).
    std::vector<uint8_t> frag;
    uint8_t fragOpcode = 0;
    bool fragInProgress = false;
    uint16_t closeCode = kCloseNormal;
    bool peerClosed = false;

    auto fail = [&](uint16_t code) {
        closeCode = code;
        requestClose(code);
    };

    while (open_.load(std::memory_order_acquire)) {
        uint8_t head[2]{};
        if (!readExact(head, 2)) break; // closed / error / shutdown
        const bool fin = (head[0] & 0x80) != 0;
        const uint8_t opcode = head[0] & 0x0F;
        const bool masked = (head[1] & 0x80) != 0;
        uint64_t len = head[1] & 0x7F;
        if ((head[0] & 0x70) != 0) { fail(kCloseProtocolError); break; } // RSV bits must be 0
        if (opcode >= 0x3 && opcode <= 0x7) { fail(kCloseProtocolError); break; } // reserved opcodes
        if (opcode >= 0x8 && !fin) { fail(kCloseProtocolError); break; } // control frames are never fragmented
        if (len == 126) {
            uint8_t ext[2]{};
            if (!readExact(ext, 2)) break;
            len = (static_cast<uint64_t>(ext[0]) << 8) | ext[1];
        } else if (len == 127) {
            uint8_t ext[8]{};
            if (!readExact(ext, 8)) break;
            len = 0;
            for (int i = 0; i < 8; ++i) len = (len << 8) | ext[i];
            if ((len >> 63) != 0) { fail(kCloseProtocolError); break; } // top bit must be 0
        }
        if (opcode >= 0x8 && len > 125) { fail(kCloseProtocolError); break; } // control payload cap
        uint8_t maskKey[4]{};
        if (masked) {
            if (!readExact(maskKey, 4)) break;
        } else {
            // RFC 6455 §5.1: all client-to-server frames MUST be masked.
            fail(kCloseProtocolError);
            break;
        }
        // Cap total message size before allocating.
        const uint64_t cap = (opcode == kOpText || opcode == kOpContinuation)
                                 ? kMaxTextMessageBytes
                                 : kMaxVideoMessageBytes;
        if (len > cap || (fragInProgress && frag.size() + len > cap)) {
            fail(kCloseMessageTooBig);
            break;
        }
        std::vector<uint8_t> payload(static_cast<size_t>(len));
        if (len > 0 && !readExact(payload.data(), static_cast<size_t>(len))) break;
        for (size_t i = 0; i < payload.size(); ++i) payload[i] ^= maskKey[i % 4];
        lastRxMs_.store(nowMs(), std::memory_order_relaxed);

        if (opcode == kOpClose) {
            peerClosed = true;
            if (payload.size() >= 2)
                closeCode = static_cast<uint16_t>((payload[0] << 8) | payload[1]);
            break; // requestClose() below echoes the Close frame
        }
        if (opcode == kOpPing) {
            // Reply with an identical Pong (control frames are small).
            std::lock_guard lock(sendMutex_);
            if (open_.load(std::memory_order_acquire)) {
                uint8_t pongHead[2]{static_cast<uint8_t>(0x80 | kOpPong),
                                    static_cast<uint8_t>(payload.size())};
                if (!sendAll(pongHead, 2) ||
                    (!payload.empty() && !sendAll(payload.data(), payload.size()))) {
                    break;
                }
                lastTxMs_.store(nowMs(), std::memory_order_relaxed);
            }
            continue;
        }
        if (opcode == kOpPong) continue; // liveness only (lastRxMs_ already updated)
        if (opcode == kOpBinary) { fail(kCloseUnsupportedData); break; } // viewer never sends binary

        // Text / continuation: reassemble, then deliver whole messages.
        if (opcode == kOpContinuation) {
            if (!fragInProgress) { fail(kCloseProtocolError); break; }
        } else { // kOpText starts a (possibly fragmented) message
            if (fragInProgress) { fail(kCloseProtocolError); break; }
            fragOpcode = opcode;
            fragInProgress = true;
        }
        frag.insert(frag.end(), payload.begin(), payload.end());
        if (!fin) continue;
        fragInProgress = false;
        if (fragOpcode == kOpText) {
            if (frag.size() > kMaxTextMessageBytes) { fail(kCloseMessageTooBig); break; }
            if (textHandler_) {
                textHandler_(std::string_view(reinterpret_cast<const char*>(frag.data()), frag.size()));
            }
        }
        frag.clear();
    }

    // Epilogue: answer a peer Close (echo), stop the sender, run the close handler once.
    if (peerClosed) sendCloseFrame(closeCode);
    open_.store(false, std::memory_order_release);
    queueCv_.notify_all();
    shutdown(socket_, SD_BOTH); // unblock senderLoop if it is stuck in send()
    if (senderThread_.joinable()) senderThread_.join();
    if (!closeHandlerRan_.exchange(true, std::memory_order_acq_rel) && closeHandler_) closeHandler_();
}

} // namespace tv::ws
