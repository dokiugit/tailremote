#pragma once
#include "Desktop.h"
#include <cstdint>
#include <functional>
#include <mutex>
#include <string_view>

namespace tv {
class Input {
public:
    explicit Input(RECT bounds);
    void setBounds(RECT bounds) { std::lock_guard lock(mutex_); bounds_ = bounds; }
    void receive(std::string_view message);
    void release();
    // Session label shown in the viewer ("Bot 1", "Bot 2", ...), assigned
    // in connect order for the life of this Input.
    int botNumber() const { return botNumber_; }
    // Cross-session input lock: the host registers a callback invoked with
    // the owning bot number (0 = nobody) whenever ownership changes, so it
    // can broadcast {"type":"input-owner",...} to every viewer.
    static void setOwnerChangedCallback(std::function<void(int)> callback);
private:
    RECT bounds_;
    std::mutex mutex_;
    uint64_t keys_[4]{};
    uint8_t buttons_ = 0;
    uint64_t lastPointerSeq_ = 0;
    int botNumber_ = 0;
};
}
