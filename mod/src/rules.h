#pragma once
#include <cctype>
#include <cstdint>
#include <string>

// Small decisions that need no engine, kept apart so scripts/test-logic.sh can check them without the game.
namespace es2coop {

// ---------------------------------------------------------------- join addresses
// An address ends up inside a UE console line (`open <addr>`), where a stray character could start another
// command, and it can come from outside: a Steam connect string is whatever its publisher made it.
inline bool IsPort(const std::string& s) {
    if (s.empty() || s.size() > 5) return false;
    int v = 0;
    for (unsigned char c : s) { if (!isdigit(c)) return false; v = v * 10 + (c - '0'); }
    return v > 0 && v <= 65535;
}
inline bool AllDigits(const std::string& s) {
    for (unsigned char c : s) if (!isdigit(c)) return false;
    return !s.empty();
}
// steam.<id>[:port], or an IP or host name with an optional port ("[v6]:port" for IPv6).
inline bool IsValidConnectAddr(const std::string& t) {
    if (t.empty() || t.size() > 255) return false;
    std::string host = t;
    const size_t c = t.rfind(':');
    if (t[0] == '[') {
        const size_t end = t.find(']');
        if (end == std::string::npos || end < 3) return false;
        if (end + 1 != t.size() && (t[end + 1] != ':' || !IsPort(t.substr(end + 2)))) return false;
        for (size_t i = 1; i < end; ++i) if (!isxdigit((unsigned char)t[i]) && t[i] != ':' && t[i] != '.') return false;
        return true;
    }
    if (c != std::string::npos) {
        if (!IsPort(t.substr(c + 1))) return false;
        host = t.substr(0, c);
    }
    if (host.rfind("steam.", 0) == 0) return AllDigits(host.substr(6));
    if (host.empty() || !isalnum((unsigned char)host[0])) return false;
    for (unsigned char ch : host) if (!isalnum(ch) && ch != '.' && ch != '-' && ch != '_') return false;
    return true;
}
// Stricter, for picking an address out of a command line: only what a host publishes itself, with its port.
inline bool LooksLikeConnectAddr(const std::string& t) {
    const size_t c = t.rfind(':');
    if (c == std::string::npos || !IsValidConnectAddr(t)) return false;
    if (t.rfind("steam.", 0) == 0) return true;
    if (t.find('.') == std::string::npos || t.find('.') > c) return false;
    for (size_t i = 0; i < c; ++i) if (!isdigit((unsigned char)t[i]) && t[i] != '.') return false;
    return true;
}

// ---------------------------------------------------------------- console input
// A web page can make a browser POST to 127.0.0.1, and the body would run as console commands. Whatever a
// browser sends starts with an HTTP request line.
inline bool LooksLikeHttp(const std::string& firstLine) {
    const size_t p = firstLine.rfind(" HTTP/");
    return p != std::string::npos && p > 0 && p + 6 < firstLine.size() && isdigit((unsigned char)firstLine[p + 6]);
}

// ---------------------------------------------------------------- pacing
// How many bulk messages may go to one player now. UE drops a connection with more than 256 reliable
// messages in flight, and a client acknowledges nothing while its level loads. Its transforms are the sign
// that it is awake, so nothing goes out before the first one or while they stop.
struct Pacer {
    static constexpr double kRate = 60.0;      // messages per second
    static constexpr double kBurst = 8.0;      // at most this many at once, after a hitch
    static constexpr double kSilence = 0.5;    // s without a transform: wait until they resume
    double budget = 0;
    uint64_t seenRx = 0;
    double seenAt = 0;
    // Every tick, with the player's transform count; then send while Ready(), with a Spend() for each.
    void Tick(double dt, double now, uint64_t rx) {
        if (rx != seenRx) { seenRx = rx; seenAt = now; }
        if (!seenRx || now - seenAt > kSilence) { budget = 0; return; }
        budget += dt * kRate;
        if (budget > kBurst) budget = kBurst;
    }
    bool Ready() const { return budget >= 1.0; }
    void Spend() { budget -= 1.0; }
};

// ---------------------------------------------------------------- mission progress
// EMissionTaskState: 4 Active, 6 Succeeded, 9 RewardPending; the rest are not started or ended badly.
struct TaskProgress { int state = 0, stage = 0, progress = 0; };
inline int TaskRank(int state) { return state == 6 ? 3 : state == 9 ? 2 : state == 4 ? 1 : 0; }
// Is a player's own record further along than the host's?
inline bool IsAhead(const TaskProgress& own, const TaskProgress& host) {
    const int a = TaskRank(own.state), b = TaskRank(host.state);
    if (a != b) return a > b;
    if (a != 1) return false;                  // only an active task has progress to lose
    if (own.stage != host.stage) return own.stage > host.stage;
    return own.progress > host.progress;
}

// ---------------------------------------------------------------- pause
// ES2 counts pauses. A session must not pause, so pushes are swallowed there, and each pop has to meet the
// same fate as its push: a pause opened before the session is still counted by the game and must be let go,
// while the pop of a swallowed push must not reach it. Both return true when the game should see the call.
struct PauseCount {
    int passed = 0, swallowed = 0;
    bool Push(bool inSession) {
        if (inSession) { ++swallowed; return false; }
        ++passed;
        return true;
    }
    bool Pop(bool inSession) {
        if (swallowed > 0) { --swallowed; return false; }
        if (passed > 0) { --passed; return true; }
        return !inSession;                     // one we never saw pushed: single player stays as the game made it
    }
    void Reset() { passed = swallowed = 0; }
};
}
