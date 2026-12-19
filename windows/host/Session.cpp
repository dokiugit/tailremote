#include "Session.h"
#include "WsStream.h"
#include "HttpServer.h"
#include <timeapi.h>
#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string_view>

namespace tv {
namespace {
std::string toUpperAscii(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}
} // namespace

Rtc::Rtc() {
    hevc = supportsHardwareHEVC();
}

Rtc::~Rtc() = default;

Session::Session(Rtc& rtc, Display display, int fps, int maxBitrate, bool showCursor)
    : rtc_(rtc), display_(std::move(display)), input_(display_.bounds),
      fps_(fps), maxBitrate_(maxBitrate), maxBitrateAtomic_(maxBitrate),
      lastTargetBitrate_(std::min(4000000, std::max(300000, maxBitrate))),
      displayId_(display_.id) {
    double width = display_.bounds.right - display_.bounds.left;
    double height = display_.bounds.bottom - display_.bounds.top;
    stats->captureFps.store(fps, std::memory_order_relaxed);
    stats->showCursor.store(showCursor, std::memory_order_relaxed);
    stats->maxBitrate = maxBitrate;
    startBitrate_ = std::clamp(int(width * height * fps * 0.06), 1500000, 16000000);

    tailrtc_config_t cfg{};
    cfg.user_data = this;
    cfg.on_connected = &Session::onConnectedCb;
    cfg.on_disconnected = &Session::onDisconnectedCb;
    cfg.on_request_keyframe = &Session::onRequestKeyframeCb;
    cfg.on_target_bitrate = &Session::onTargetBitrateCb;
    cfg.on_datachannel_open = &Session::onDataChannelOpenCb;
    cfg.on_datachannel_message = &Session::onDataChannelMessageCb;
    cfg.min_bitrate_bps = 300000u;
    cfg.max_bitrate_bps = static_cast<uint32_t>(std::max(300000, maxBitrate_));
    cfg.mtu = 1200u;
    cfg.tailscale_only = 1;

    transport_ = tailrtc_create(&cfg);
    if (!transport_) {
        throw std::runtime_error("TailRTC initialization failed");
    }
    if (timeBeginPeriod(1) == TIMERR_NOERROR) {
        timerPeriodActive_ = true;
    }
    http::globalTransferPacer().sessionStarted();
}

Session::~Session() {
    http::globalTransferPacer().sessionEnded();
    loopback_.stop();
    std::unique_ptr<VideoPipeline> videoToStop;
    {
        std::lock_guard lock(videoMutex_);
        videoToStop = std::move(video_);
    }
    videoToStop.reset();
    if (transport_) {
        tailrtc_destroy(transport_);
        transport_ = nullptr;
    }
    input_.release();
    if (timerPeriodActive_) {
        timeEndPeriod(1);
        timerPeriodActive_ = false;
    }
}

void Session::onConnectedCb(void* ud) {
    auto* self = static_cast<Session*>(ud);
    self->connected_.store(true, std::memory_order_release);
    self->connectedAtMs_.store(GetTickCount64(), std::memory_order_release);
    self->stats->forceKeyFrame.store(true, std::memory_order_release);
}

void Session::onDisconnectedCb(void* ud) {
    auto* self = static_cast<Session*>(ud);
    self->closed_.store(true, std::memory_order_release);
}

void Session::onRequestKeyframeCb(void* ud) {
    auto* self = static_cast<Session*>(ud);
    self->stats->forceKeyFrame.store(true, std::memory_order_release);
}

void Session::onTargetBitrateCb(void* ud, uint32_t bps) {
    auto* self = static_cast<Session*>(ud);
    const int cap = std::max(300000, self->maxBitrateAtomic_.load(std::memory_order_relaxed));
    const int clamped = std::clamp(static_cast<int>(bps), 300000, cap);
    const int prev = self->lastTargetBitrate_.exchange(clamped, std::memory_order_relaxed);
    const int effectivePrev = std::min(prev, cap);
    if (effectivePrev > 0 && static_cast<int64_t>(clamped) * 100 <= static_cast<int64_t>(effectivePrev) * 95) {
        http::globalTransferPacer().noteCongestion();
    }
    std::lock_guard lock(self->videoMutex_);
    if (self->video_) {
        self->video_->setTargetBitrate(clamped);
    }
}

void Session::onDataChannelOpenCb(void* ud, const char* label) {
    auto* self = static_cast<Session*>(ud);
    if (label && std::strcmp(label, "mouse") == 0) return;
    self->dcOpen_.store(true, std::memory_order_release);
}

void Session::onDataChannelMessageCb(void* ud, const uint8_t* data, size_t len) {
    auto* self = static_cast<Session*>(ud);
    if (!data || len == 0) return;
    std::string_view msg(reinterpret_cast<const char*>(data), len);
    self->handleInputMessage(msg);
}

void Session::handleInputMessage(std::string_view msg) {
    if (msg.empty()) return;
    if (msg == "request-keyframe") {
        const uint64_t now = GetTickCount64();
        uint64_t prev = lastKeyframeReqMs_.load(std::memory_order_relaxed);
        while (prev == 0 || (now >= prev && (now - prev) >= 300ULL)) {
            const uint64_t next = now == 0 ? 1ULL : now;
            if (lastKeyframeReqMs_.compare_exchange_weak(
                    prev, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                stats->forceKeyFrame.store(true, std::memory_order_release);
                break;
            }
        }
        return;
    }
    input_.receive(msg);
}

void Session::startVideoLocked(VideoCodec codec) {
    {
        std::lock_guard lock(videoMutex_);
        if (video_) return;
    }
    const int initialRate = std::min(startBitrate_, maxBitrate_);
    auto pipeline = std::make_unique<VideoPipeline>(
        display_, stats, codec, initialRate,
        [this](const EncodedPacket& p, uint32_t rtpTs90k) {
            if (!transport_ || !p.data || p.size == 0) return;
            tailrtc_video_frame_t vf{};
            vf.codec = negotiatedCodec_;
            vf.data = p.data;
            vf.len = p.size;
            vf.is_avcc = 0; // WMF outputs Annex-B start-code NAL units
            vf.rtp_timestamp_90khz = rtpTs90k;
            vf.is_keyframe = p.key ? 1 : 0;
            tailrtc_send_video_frame_ex(transport_, &vf);
            deliverVideoToFallback(p, rtpTs90k);
        },
        [this](RECT b) { input_.setBounds(b); },
        [this] { closed_.store(true, std::memory_order_release); },
        [this](bool embedded) {
            sendMessage(embedded ? R"({"type":"cursor-embedded","embedded":true})"
                                 : R"({"type":"cursor-embedded","embedded":false})");
        },
        [this](const char* shape) {
            sendMessage(std::string(R"({"type":"cursor-shape","cursor":")") + shape + R"("})");
        });
    std::lock_guard lock(videoMutex_);
    video_ = std::move(pipeline);
}

void Session::syncAudioLocked(bool wantAudio) {
    if (wantAudio) {
        if (!loopback_.running()) {
            loopback_.start([this](const uint8_t* opusData, size_t len, uint32_t rtpTs48k) {
                if (!transport_ || !opusData || len == 0) return;
                tailrtc_send_audio_packet(transport_, opusData, len, rtpTs48k);
            });
        }
    } else if (loopback_.running()) {
        loopback_.stop();
    }
}

std::string Session::answer(const std::string& offer, const std::string& ip, bool audio,
                            const std::string& codec, const std::string& preferredCodec, bool direct) {
    std::lock_guard lock(negotiation_);
    if (!transport_) throw std::runtime_error("Session is closed");
    if (ip.empty()) {
        throw std::runtime_error(direct ? "No local network interface IP available"
                                        : "No Tailscale IPv4 address available");
    }

    auto extractSdpAttr = [](const std::string& sdp, std::string_view key) -> std::string {
        size_t pos = 0;
        while (pos < sdp.size()) {
            size_t end = sdp.find('\n', pos);
            if (end == std::string::npos) end = sdp.size();
            size_t len = end - pos;
            if (len > 0 && sdp[pos + len - 1] == '\r') --len;
            std::string_view line(sdp.data() + pos, len);
            if (line.size() > key.size() && line.substr(0, key.size()) == key) {
                return std::string(line.substr(key.size()));
            }
            pos = end + 1;
        }
        return {};
    };

    const char* hostIps[1] = { ip.c_str() };
    std::string answerBuf(32768, '\0');

    if (!offered_.load(std::memory_order_acquire)) {
        const std::string requested = toUpperAscii(codec);
        const bool autoSelect = requested.empty() || requested == "AUTO";
        const std::string prefUpper = toUpperAscii(preferredCodec);
        const bool wantH265 = (!autoSelect && (requested == "H265" || requested == "HEVC")) ||
                              (autoSelect && (prefUpper == "H265" || prefUpper == "HEVC") && rtc_.hevc);
        if (!autoSelect && (requested == "H265" || requested == "HEVC") && !rtc_.hevc) {
            throw std::invalid_argument("Unsupported host codec: " + requested);
        }
        if (!autoSelect && requested != "H264" && requested != "H265" && requested != "HEVC") {
            throw std::invalid_argument("Unsupported host codec: " + requested);
        }

        tailrtc_set_preferred_codec(transport_, wantH265 ? "H265" : "H264");
        const bool tailscaleOnly = !direct && ip != "127.0.0.1" && ip != "::1";
        tailrtc_set_tailscale_only(transport_, tailscaleOnly ? 1 : 0);
        tailrtc_set_bitrate_limits(transport_, 300000u, static_cast<uint32_t>(std::max(300000, maxBitrate_)));

        int rc = tailrtc_handle_offer(transport_, offer.c_str(), hostIps, 1,
                                      answerBuf.data(), answerBuf.size());
        if (rc != 0) {
            throw std::invalid_argument("Invalid SDP offer (code " + std::to_string(rc) + ")");
        }
        remoteIceUfrag_ = extractSdpAttr(offer, "a=ice-ufrag:");
        remoteIcePwd_ = extractSdpAttr(offer, "a=ice-pwd:");
        offered_.store(true, std::memory_order_release);
        rateConfigured_ = true;

        tailrtc_stats_t st{};
        tailrtc_get_stats(transport_, &st);
        negotiatedCodec_ = st.negotiated_codec;
        const VideoCodec encCodec = (negotiatedCodec_ == TAILRTC_CODEC_H265) ? VideoCodec::H265 : VideoCodec::H264;
        startVideoLocked(encCodec);
        syncAudioLocked(audio && st.audio_enabled != 0);
    } else {
        const std::string newUfrag = extractSdpAttr(offer, "a=ice-ufrag:");
        const std::string newPwd = extractSdpAttr(offer, "a=ice-pwd:");
        if ((!remoteIceUfrag_.empty() && !newUfrag.empty() && newUfrag != remoteIceUfrag_) ||
            (!remoteIcePwd_.empty() && !newPwd.empty() && newPwd != remoteIcePwd_)) {
            throw std::invalid_argument("ICE restart requires a new session");
        }
        int rc = tailrtc_renegotiate_offer(transport_, offer.c_str(), hostIps, 1,
                                           answerBuf.data(), answerBuf.size());
        if (rc != 0) {
            throw std::invalid_argument("SDP renegotiation failed (code " + std::to_string(rc) + ")");
        }
        tailrtc_stats_t st{};
        tailrtc_get_stats(transport_, &st);
        syncAudioLocked(audio && st.audio_enabled != 0);
    }

    answerBuf.resize(std::strlen(answerBuf.c_str()));
    return answerBuf;
}

void Session::configureStream(int fps, int cap) {
    fps_ = fps;
    maxBitrate_ = cap;
    maxBitrateAtomic_.store(cap, std::memory_order_relaxed);
    const int clampedCap = std::max(300000, cap);
    int prevTarget = lastTargetBitrate_.load(std::memory_order_relaxed);
    while (prevTarget > clampedCap &&
           !lastTargetBitrate_.compare_exchange_weak(prevTarget, clampedCap, std::memory_order_relaxed)) {}
    rateConfigured_ = true;
    if (transport_) {
        tailrtc_set_bitrate_limits(transport_, 300000u, static_cast<uint32_t>(clampedCap));
    }
    {
        std::lock_guard lock(videoMutex_);
        if (video_) {
            video_->setTargetBitrate(std::min(startBitrate_, cap));
        }
    }
    std::lock_guard lock(stats->mutex);
    stats->captureFps.store(fps, std::memory_order_relaxed);
    stats->maxBitrate = cap;
}

void Session::updateStream(std::optional<int> fps, std::optional<int> cap, std::optional<bool> showCursor) {
    std::lock_guard lock(negotiation_);
    if (!rateConfigured_) throw std::runtime_error("Stream is not ready");
    if (showCursor) stats->showCursor.store(*showCursor, std::memory_order_relaxed);
    const int nextFps = fps.value_or(fps_), nextCap = cap.value_or(maxBitrate_);
    if (fps_ != nextFps || maxBitrate_ != nextCap) configureStream(nextFps, nextCap);
}

bool Session::switchDisplay(Display display, std::optional<int> fps, std::optional<int> cap,
                            std::optional<bool> showCursor) {
    std::lock_guard lock(negotiation_);
    if (closed_.load(std::memory_order_acquire) || !rateConfigured_) return false;
    VideoPipeline* vp = nullptr;
    {
        std::lock_guard vlock(videoMutex_);
        vp = video_.get();
    }
    if (!vp) return false;

    const int prevFps = fps_;
    const int prevCap = maxBitrate_;
    const int prevStartBitrate = startBitrate_;
    const bool prevCursor = stats->showCursor.load(std::memory_order_relaxed);

    const int nextFps = fps.value_or(fps_);
    const int nextCap = cap.value_or(maxBitrate_);
    const double width = display.bounds.right - display.bounds.left;
    const double height = display.bounds.bottom - display.bounds.top;
    startBitrate_ = std::clamp(int(width * height * nextFps * 0.06), 1500000, 16000000);
    const bool rateChanged = (fps_ != nextFps || maxBitrate_ != nextCap || startBitrate_ != prevStartBitrate);
    if (showCursor) stats->showCursor.store(*showCursor, std::memory_order_relaxed);
    if (rateChanged) {
        configureStream(nextFps, nextCap);
    }

    if (!vp->switchDisplay(display)) {
        startBitrate_ = prevStartBitrate;
        stats->showCursor.store(prevCursor, std::memory_order_relaxed);
        if (rateChanged) {
            configureStream(prevFps, prevCap);
        }
        return false;
    }

    display_ = std::move(display);
    {
        std::lock_guard dlock(displayIdMutex_);
        displayId_ = display_.id;
    }
    input_.setBounds(display_.bounds);
    return true;
}

std::string Session::currentDisplayId() const {
    std::lock_guard dlock(displayIdMutex_);
    return displayId_;
}

void Session::displayChanged() {
    sendMessage("display-configuration-changed");
}

void Session::sendMessage(const std::string& text) {
    if (transport_ && dcOpen_.load(std::memory_order_acquire)) {
        tailrtc_send_datachannel(transport_, text.data(), text.size());
    }
    // WebSocket viewers get the same control JSON (cursor-shape,
    // cursor-embedded, display-configuration-changed) as text frames.
    std::shared_ptr<ws::WsStream> ws;
    {
        std::lock_guard lock(wsMutex_);
        ws = wsStream_.lock();
    }
    if (ws) ws->sendText(text);
}

bool Session::expired() const {
    return closed_.load(std::memory_order_acquire) ||
           (!connected_.load(std::memory_order_acquire) &&
            !wsConnected_.load(std::memory_order_acquire) &&
            std::chrono::steady_clock::now() - created_ > std::chrono::seconds(40));
}

void Session::deliverVideoToFallback(const EncodedPacket& p, uint32_t rtpTs90k) {
    if (!p.data || p.size == 0) return;
    // Fast path: no WebSocket attached (the common WebRTC case) — avoid
    // taking wsMutex_ on every frame.
    if (!wsConnected_.load(std::memory_order_acquire)) return;
    std::shared_ptr<ws::WsStream> ws;
    {
        std::lock_guard lock(wsMutex_);
        ws = wsStream_.lock();
    }
    if (!ws) return;
    // Never blocks the encoder thread: WsStream enqueues into a bounded
    // queue and drops oldest frames when the client is slow.
    ws->sendVideoFrame(p.data, p.size, rtpTs90k, p.key,
                       negotiatedCodec_ == TAILRTC_CODEC_H265 ? ws::kTrvCodecH265 : ws::kTrvCodecH264);
}

std::string Session::startWsStream(int fps, int maxBitrate, bool showCursor, const std::string& codec) {
    std::lock_guard lock(negotiation_);
    if (closed_.load(std::memory_order_acquire)) throw std::runtime_error("Session is closed");
    if (offered_.load(std::memory_order_acquire)) throw std::runtime_error("Session already has a WebRTC peer");
    // Codec selection mirrors answer(): H265 only when explicitly requested
    // and supported. WS defaults to H264 (no auto-select to H265).
    const std::string requested = toUpperAscii(codec);
    const bool wantH265 = (requested == "H265" || requested == "HEVC");
    if (wantH265 && !rtc_.hevc)
        throw std::invalid_argument("Unsupported host codec: " + codec);
    negotiatedCodec_ = wantH265 ? TAILRTC_CODEC_H265 : TAILRTC_CODEC_H264;
    stats->showCursor.store(showCursor, std::memory_order_relaxed);
    configureStream(fps, maxBitrate);
    const VideoCodec encCodec = (negotiatedCodec_ == TAILRTC_CODEC_H265) ? VideoCodec::H265 : VideoCodec::H264;
    startVideoLocked(encCodec);
    stats->forceKeyFrame.store(true, std::memory_order_release); // first frame must be decodable standalone
    wsConnected_.store(true, std::memory_order_release);
    return wantH265 ? "H265" : "H264";
}

void Session::registerWsStream(std::shared_ptr<ws::WsStream> ws) {
    std::lock_guard lock(wsMutex_);
    wsStream_ = std::move(ws);
}

void Session::unregisterWsStream(const ws::WsStream* ws) {
    std::lock_guard lock(wsMutex_);
    if (auto held = wsStream_.lock(); held && held.get() == ws) wsStream_.reset();
    wsConnected_.store(false, std::memory_order_release);
}

bool Session::hasWsStream() const {
    std::lock_guard lock(wsMutex_);
    return !wsStream_.expired();
}

void Session::receiveWsText(std::string_view text) {
    // Same handling as the DataChannel path (onDataChannelMessageCb).
    handleInputMessage(text);
}

SessionDiag Session::diagnostics() const {
    SessionDiag d;
    if (closed_.load(std::memory_order_acquire)) {
        d.connectionState = "closed";
        d.iceState = "closed";
    } else if (transport_) {
        tailrtc_stats_t st{};
        tailrtc_get_stats(transport_, &st);
        if (st.connected) {
            d.connectionState = "connected";
            d.iceState = "connected";
        } else if (st.ice_connected) {
            d.connectionState = "connecting";
            d.iceState = "connected";
        } else if (offered_.load(std::memory_order_acquire)) {
            d.connectionState = "connecting";
            d.iceState = "checking";
        } else {
            d.connectionState = "new";
            d.iceState = "new";
        }
    } else {
        d.connectionState = "new";
        d.iceState = "new";
    }
    d.connectedAtMs = connectedAtMs_.load(std::memory_order_relaxed);
    std::lock_guard lock(stats->mutex);
    d.encoder = stats->backend;
    d.capture = stats->capture;
    d.colorConvert = stats->colorConvert;
    d.error = stats->error;
    d.width = stats->width;
    d.height = stats->height;
    d.fps = stats->captureFps.load(std::memory_order_relaxed);
    d.framesEncoded = stats->frames;
    return d;
}

} // namespace tv
