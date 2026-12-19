#include "Input.h"
#include "DesktopSync.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include "Json.h"

namespace tv {
namespace {
void syncDesktop(bool force = false) {
    thread_local auto lastSync = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    if (!force && lastSync.time_since_epoch().count() != 0 &&
        now - lastSync < std::chrono::milliseconds(500)) {
        return;
    }
    lastSync = now;
    syncThreadInputDesktop();
}
void sendInputs(UINT count, INPUT* events) {
    if (SendInput(count, events, sizeof(INPUT)) == 0) {
        syncDesktop(true);
        SendInput(count, events, sizeof(INPUT));
    }
}
void mouse(DWORD flags, LONG x = 0, LONG y = 0, DWORD wheel = 0) {
    INPUT e{};
    e.type = INPUT_MOUSE;
    e.mi = {x, y, wheel, flags, 0, 0};
    sendInputs(1, &e);
}
void key(WORD vk, bool up, UINT scanOverride = 0) {
    INPUT e{};
    e.type = INPUT_KEYBOARD;
    // Send the hardware scancode, not just the virtual key: apps that read
    // scancode/raw input (e.g. SAP GUI) ignore VK-only SendInput events,
    // while KEYEVENTF_UNICODE text and pointer input still work.
    // MAPVK_VK_TO_VSC_EX puts the E0/E1 prefix in the high byte.
    const UINT scan = scanOverride ? scanOverride : MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
    const UINT prefix = (scan >> 8) & 0xFF;
    if (scan != 0 && (prefix == 0 || prefix == 0xE0)) {
        // With KEYEVENTF_SCANCODE the system ignores wVk; keep it 0.
        e.ki.wVk = 0;
        e.ki.wScan = static_cast<WORD>(scan & 0xFF);
        e.ki.dwFlags = KEYEVENTF_SCANCODE | (up ? KEYEVENTF_KEYUP : 0) |
                       (prefix == 0xE0 ? KEYEVENTF_EXTENDEDKEY : 0);
    } else {
        // No scancode mapping, or an E1 sequence (Pause/Break) that a single
        // scancode event cannot represent: fall back to the virtual key.
        e.ki.wVk = vk;
        e.ki.dwFlags = (up ? KEYEVENTF_KEYUP : 0) | (prefix ? KEYEVENTF_EXTENDEDKEY : 0);
    }
    sendInputs(1, &e);
}
WORD virtualKey(std::string_view code) {
    if (code.size() == 4 && code.starts_with("Key") && code[3] >= 'A' && code[3] <= 'Z') return WORD(code[3]);
    if (code.size() == 6 && code.starts_with("Digit") && code[5] >= '0' && code[5] <= '9') return WORD(code[5]);
    if (code.size() == 7 && code.starts_with("Numpad") && code[6] >= '0' && code[6] <= '9') return WORD(VK_NUMPAD0 + (code[6] - '0'));
    if (code.size() >= 2 && code.size() <= 3 && code[0] == 'F') {
        int n = 0;
        bool ok = true;
        for (size_t i = 1; i < code.size(); ++i) {
            if (code[i] < '0' || code[i] > '9') { ok = false; break; }
            n = n * 10 + (code[i] - '0');
        }
        if (ok && n >= 1 && n <= 24) return WORD(VK_F1 + n - 1);
    }
    struct KeyEntry { std::string_view name; WORD vk; };
    static constexpr KeyEntry keys[] = {
        {"Enter",VK_RETURN},{"NumpadEnter",VK_RETURN},{"Space",VK_SPACE},{"Tab",VK_TAB},{"Escape",VK_ESCAPE},{"Backspace",VK_BACK},
        {"Delete",VK_DELETE},{"Insert",VK_INSERT},{"Home",VK_HOME},{"End",VK_END},{"PageUp",VK_PRIOR},{"PageDown",VK_NEXT},
        {"ArrowLeft",VK_LEFT},{"ArrowRight",VK_RIGHT},{"ArrowUp",VK_UP},{"ArrowDown",VK_DOWN},{"CapsLock",VK_CAPITAL},{"NumLock",VK_NUMLOCK},
        {"ShiftLeft",VK_LSHIFT},{"ShiftRight",VK_RSHIFT},{"ControlLeft",VK_LCONTROL},{"ControlRight",VK_RCONTROL},
        {"AltLeft",VK_LMENU},{"AltRight",VK_RMENU},{"MetaLeft",VK_LWIN},{"MetaRight",VK_RWIN},
        {"Comma",VK_OEM_COMMA},{"Period",VK_OEM_PERIOD},{"Slash",VK_OEM_2},{"Semicolon",VK_OEM_1},
        {"Quote",VK_OEM_7},{"BracketLeft",VK_OEM_4},{"BracketRight",VK_OEM_6},{"Backslash",VK_OEM_5},
        {"Minus",VK_OEM_MINUS},{"Equal",VK_OEM_PLUS},{"Backquote",VK_OEM_3},
        {"NumpadAdd",VK_ADD},{"NumpadSubtract",VK_SUBTRACT},{"NumpadMultiply",VK_MULTIPLY},
        {"NumpadDivide",VK_DIVIDE},{"NumpadDecimal",VK_DECIMAL}};
    for (const auto& entry : keys) {
        if (entry.name == code) return entry.vk;
    }
    return 0;
}
constexpr DWORD downFlags[] = {MOUSEEVENTF_LEFTDOWN,MOUSEEVENTF_MIDDLEDOWN,MOUSEEVENTF_RIGHTDOWN};
constexpr DWORD upFlags[] = {MOUSEEVENTF_LEFTUP,MOUSEEVENTF_MIDDLEUP,MOUSEEVENTF_RIGHTUP};

// Cross-session input lock (fork addition): many viewers may watch, but
// only one session drives the desktop at a time. The first session to send
// a claiming input (key down, text, pointer down, wheel) owns input until
// it disconnects (release()) or stays idle for kInputIdleTimeout; claiming
// and passive input from other sessions is dropped meanwhile, so two bots
// cannot interleave keystrokes. Passive input (moves, key/button up) never
// claims ownership, so a watching viewer moving its mouse cannot steal
// control from the active driver.
constexpr auto kInputIdleTimeout = std::chrono::seconds(15);
std::mutex gInputOwnerMutex;
const void* gInputOwner = nullptr;
int gInputOwnerBot = 0;
std::chrono::steady_clock::time_point gInputOwnerSeen{};
std::chrono::steady_clock::time_point gInputOwnerNotified{};
std::function<void(int)> gOwnerChanged;
std::atomic<int> gNextBotNumber{1};

// Notify outside the owner mutex: the callback broadcasts to sessions.
void notifyOwnerChanged(int bot) {
    std::function<void(int)> callback;
    {
        std::lock_guard lock(gInputOwnerMutex);
        callback = gOwnerChanged;
    }
    if (callback) callback(bot);
}

bool inputAllowed(const void* self, int bot, bool claiming) {
    int notify = -1;
    {
        std::lock_guard lock(gInputOwnerMutex);
        const auto now = std::chrono::steady_clock::now();
        const bool expired = gInputOwner && now - gInputOwnerSeen > kInputIdleTimeout;
        if (gInputOwner && gInputOwner != self && !expired) return false;
        if (claiming) {
            // Broadcast on ownership change, and refresh at most every 5 s
            // while the owner keeps typing so viewers can expire the label.
            if (gInputOwner != self || now - gInputOwnerNotified > std::chrono::seconds(5)) {
                notify = bot;
                gInputOwnerNotified = now;
            }
            gInputOwner = self;
            gInputOwnerBot = bot;
            gInputOwnerSeen = now;
        } else if (gInputOwner == self) {
            gInputOwnerSeen = now;
        }
    }
    if (notify >= 0) notifyOwnerChanged(notify);
    return true;
}
void inputOwnerRelease(const void* self) {
    bool notify = false;
    {
        std::lock_guard lock(gInputOwnerMutex);
        if (gInputOwner == self) {
            gInputOwner = nullptr;
            gInputOwnerBot = 0;
            notify = true;
        }
    }
    if (notify) notifyOwnerChanged(0);
}
}
Input::Input(RECT bounds) : bounds_(bounds), botNumber_(gNextBotNumber.fetch_add(1)) {}
void Input::setOwnerChangedCallback(std::function<void(int)> callback) {
    std::lock_guard lock(gInputOwnerMutex);
    gOwnerChanged = std::move(callback);
}
void Input::receive(std::string_view message) {
    if (message.size() > 8192) return;
    auto doc = JsonDoc::parse(message);
    auto e = doc.root();
    if (!e.isObject()) return;
    std::lock_guard lock(mutex_);
    syncDesktop();
    auto type = e.str("type");
    auto action = e.str("action");
    const bool claiming = type == "text" || type == "wheel" ||
        (type == "key" && action == "down") ||
        (type == "pointer" && action == "down");
    if (!inputAllowed(this, botNumber_, claiming)) return;
    if (type == "key") {
        WORD vk = virtualKey(e.str("code"));
        if (!vk || vk >= 256) return;
        // NumpadEnter shares VK_RETURN with main Enter; only the scancode
        // (E0 1C vs 1C) tells them apart.
        const UINT scanOverride = e.str("code") == "NumpadEnter" ? 0xE01C : 0;
        const uint64_t bit = 1ULL << (vk & 63u);
        uint64_t& word = keys_[vk >> 6u];
        if (action == "down") { key(vk, false, scanOverride); word |= bit; }
        if (action == "up" && (word & bit)) { word &= ~bit; key(vk, true, scanOverride); }
    } else if (type == "text") {
        auto text = e.str("text");
        int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), int(text.size()), nullptr, 0);
        std::wstring chars(size, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), chars.data(), size);
        for (auto c : chars) {
            INPUT pair[2]{};
            for (auto& event : pair) { event.type = INPUT_KEYBOARD; event.ki.wScan = c; event.ki.dwFlags = KEYEVENTF_UNICODE; }
            pair[1].ki.dwFlags |= KEYEVENTF_KEYUP;
            sendInputs(2, pair);
        }
    } else if (type == "pointer" || type == "wheel") {
        auto xv = e["x"], yv = e["y"];
        if (!xv.isNum() || !yv.isNum()) return;
        if (type == "pointer") {
            const int64_t buttons = e.i64("buttons", 0);
            const int64_t rawSeq = e.i64("seq", 0);
            const uint64_t seq = rawSeq > 0 ? static_cast<uint64_t>(rawSeq) : 0;
            if (seq > 0) {
                if (action == "move" && buttons == 0 && seq <= lastPointerSeq_) return;
                if (seq > lastPointerSeq_) lastPointerSeq_ = seq;
            }
        }
        auto coord = [&](JsonVal v, LONG lo, LONG hi, int origin, int extent) {
            const double pixel = lo + std::clamp(v.num(), 0., 1.) * (hi - lo - 1);
            return LONG(std::clamp((pixel - GetSystemMetrics(origin)) * 65535. / std::max(1, GetSystemMetrics(extent)-1), 0., 65535.));
        };
        mouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK,
            coord(xv, bounds_.left, bounds_.right, SM_XVIRTUALSCREEN, SM_CXVIRTUALSCREEN),
            coord(yv, bounds_.top, bounds_.bottom, SM_YVIRTUALSCREEN, SM_CYVIRTUALSCREEN));
        if (type == "wheel") {
            auto dy = LONG(std::clamp(-e.num("dy", 0.), -2000., 2000.));
            auto dx = LONG(std::clamp(e.num("dx", 0.), -2000., 2000.));
            if (dy) mouse(MOUSEEVENTF_WHEEL, 0, 0, dy);
            if (dx) mouse(MOUSEEVENTF_HWHEEL, 0, 0, dx);
        } else {
            int64_t button = e.i64("button", 0);
            if (button < 0 || button > 2) return;
            unsigned btn = static_cast<unsigned>(button);
            const uint8_t mask = static_cast<uint8_t>(1u << btn);
            if (action == "down" && !(buttons_ & mask)) { buttons_ |= mask; mouse(downFlags[btn]); }
            if (action == "up" && (buttons_ & mask)) { buttons_ &= static_cast<uint8_t>(~mask); mouse(upFlags[btn]); }
        }
    }
}
void Input::release() {
    inputOwnerRelease(this);
    std::lock_guard lock(mutex_);
    for (unsigned w = 0; w < 4; ++w) {
        uint64_t bits = keys_[w];
        keys_[w] = 0;
        for (unsigned b = 0; bits; ++b, bits >>= 1u) {
            if (bits & 1ULL) key(static_cast<WORD>(w * 64u + b), true);
        }
    }
    for (unsigned btn = 0; btn < 3; ++btn) {
        if (buttons_ & (1u << btn)) mouse(upFlags[btn]);
    }
    buttons_ = 0;
}
}
