#pragma once
#include "Input.h"
#include "Loopback.h"
#include "RtcMedia.h"
#include <tailrtc.h>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace tv {
namespace ws { class WsStream; } // forward declaration; WsStream.h is included in Session.cpp
struct Rtc {
    Rtc();
    ~Rtc();
    bool hevc = false;
};

struct SessionDiag {
    std::string connectionState;
    std::string iceState;
    std::string encoder;
    std::string capture;
    std::string colorConvert;
    std::string error;
    int width = 0;
    int height = 0;
    int fps = 0;
    int framesEncoded = 0;
    uint64_t connectedAtMs = 0;
};

class Session {
public:
    Session(Rtc&, Display, int fps, int maxBitrate, bool showCursor = false);
    ~Session();

    void updateStream(std::optional<int> fps, std::optional<int> maxBitrate,
                      std::optional<bool> showCursor = std::nullopt);
    bool switchDisplay(Display display, std::optional<int> fps, std::optional<int> maxBitrate,
                       std::optional<bool> showCursor = std::nullopt);
    std::string currentDisplayId() const;
    std::string answer(const std::string& offer, const std::string& ip, bool audio,
                       const std::string& codec = "", const std::string& preferredCodec = "",
                       bool direct = false);
    std::shared_ptr<StreamStats> stats = std::make_shared<StreamStats>();
    SessionDiag diagnostics() const;
    bool expired() const;
    void displayChanged();
    void sendMessage(const std::string& text);

    // --- WebSocket/TCP fallback transport ---
    // Starts video for a WebSocket-backed session: the analogue of the
    // post-offer half of answer(), without SDP/ICE. Returns the negotiated
    // codec name ("H264" or "H265") for the stream-info message.
    std::string startWsStream(int fps, int maxBitrate, bool showCursor, const std::string& codec);
    void registerWsStream(std::shared_ptr<ws::WsStream> ws);
    void unregisterWsStream(const ws::WsStream* ws);
    bool hasWsStream() const;
    // Viewer -> host text over the WebSocket: "request-keyframe" or the
    // same JSON input messages the DataChannel carries.
    void receiveWsText(std::string_view text);

private:
    static void onConnectedCb(void* ud);
    static void onDisconnectedCb(void* ud);
    static void onRequestKeyframeCb(void* ud);
    static void onTargetBitrateCb(void* ud, uint32_t bps);
    static void onDataChannelOpenCb(void* ud, const char* label);
    static void onDataChannelMessageCb(void* ud, const uint8_t* data, size_t len);

    void configureStream(int fps, int maxBitrate);
    void startVideoLocked(VideoCodec codec);
    void syncAudioLocked(bool wantAudio);
    void deliverVideoToFallback(const EncodedPacket& p, uint32_t rtpTs90k);
    // Shared input-message handling for the DataChannel and the WebSocket:
    // "request-keyframe" (rate-limited) or Input::receive() for anything else.
    void handleInputMessage(std::string_view msg);

    Rtc& rtc_;
    Display display_;
    Input input_;
    tailrtc_t* transport_ = nullptr;
    // WebSocket fallback: weak (the upgrade handler in HostRoutes owns the
    // shared_ptr). Guarded by wsMutex_; never dereferenced without lock().
    std::weak_ptr<ws::WsStream> wsStream_;
    mutable std::mutex wsMutex_;
    std::atomic_bool wsConnected_{false};
    tailrtc_video_codec_t negotiatedCodec_ = TAILRTC_CODEC_H264;
    std::unique_ptr<VideoPipeline> video_;
    Loopback loopback_;

    int fps_, maxBitrate_, startBitrate_;
    std::atomic_bool offered_{false};
    bool rateConfigured_ = false;
    std::string remoteIceUfrag_;
    std::string remoteIcePwd_;
    std::chrono::steady_clock::time_point created_ = std::chrono::steady_clock::now();
    std::atomic_bool connected_{false};
    std::atomic_bool closed_{false};
    std::atomic_bool dcOpen_{false};
    std::atomic<uint64_t> connectedAtMs_{0};
    std::atomic<uint64_t> lastKeyframeReqMs_{0};
    bool timerPeriodActive_ = false;
    std::atomic<int> maxBitrateAtomic_{25000000};
    std::atomic<int> lastTargetBitrate_{4000000};
    mutable std::mutex negotiation_;
    std::mutex videoMutex_;
    mutable std::mutex displayIdMutex_;
    std::string displayId_;
};
} // namespace tv
