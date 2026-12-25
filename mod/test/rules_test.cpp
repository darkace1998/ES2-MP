// Runs on the build machine, no game needed: scripts/test-logic.sh
#include "../src/rules.h"
#include <cstdio>
#include <deque>
using namespace es2coop;

static int g_failed = 0, g_checks = 0;
static void Check(bool ok, const std::string& what) { ++g_checks; if (!ok) { ++g_failed; printf("FAIL  %s\n", what.c_str()); } }

static void Addresses() {
    for (const char* a : {"192.168.1.5:7777", "steam.76561198000000001:7777"}) {
        Check(LooksLikeConnectAddr(a), std::string("published address: ") + a);
        Check(IsValidConnectAddr(a), std::string("valid address: ") + a);
    }
    for (const char* a : {"192.168.1.5", "my-pc:7777", "my_pc.local", "example.org:7777", "steam.76561198000000001", "[::1]:7777", "[fe80::1]"}) {
        Check(!LooksLikeConnectAddr(a), std::string("not picked out of a command line: ") + a);
        Check(IsValidConnectAddr(a), std::string("may be typed: ") + a);
    }
    for (const char* a : {"", ":7777", "1.2.3.4:", "1.2.3.4:0", "1.2.3.4:70000", "1.2.3.4:7777|quit", "1.2.3.4|quit", "steam.1:7777|quit",
                          "steam.1|quit:7777", "steam.:7777", "steam.abc:7777", "a b", "a;b", "a?listen", "/Game/Map", "../x", "-exec", "a\nb",
                          "a\"b", "1.2.3.4:77x7", "[::1", "[]:1", "[::1]x", "[::1]:", "[::1|quit]:7777", "h\xC3\xB6st"}) {
        Check(!LooksLikeConnectAddr(a), std::string("refused (picked): ") + a);
        Check(!IsValidConnectAddr(a), std::string("refused (typed): ") + a);
    }
}
static void Http() {
    for (const char* l : {"POST / HTTP/1.1", "GET /x?y=1 HTTP/1.0", "OPTIONS * HTTP/1.1", "GET /connect HTTP/1.1"}) Check(LooksLikeHttp(l), l);
    for (const char* l : {"status", "connect 1.2.3.4:7777", "coop say HTTP", "help", "", " HTTP/1.1", "exec stat fps"}) Check(!LooksLikeHttp(l), std::string("command: ") + l);
}
// Everything sent stays unacknowledged for one round trip, or until the level has loaded.
static void Pacing() {
    for (int fps : {20, 60, 240, 1000}) for (double load : {0.0, 7.0}) {
        Pacer p; std::deque<double> flying; size_t peak = 0; int left = 900; uint64_t rx = 0;
        const double dt = 1.0 / fps, rtt = 0.25; double nextT = load, doneAt = -1;
        for (double now = 0; now < load + 30; now += dt) {
            // the player goes silent for 3 s in the middle (a hitch, a level load)
            if (now >= nextT) { if (now < load + 5 || now > load + 8) ++rx; nextT += 0.05; }
            p.Tick(dt, now, rx);
            if (now < load) Check(!p.Ready(), "nothing before the first transform");
            if (now > load + 5.7 && now < load + 8) Check(!p.Ready(), "nothing while the player is silent");
            for (; left && p.Ready(); p.Spend(), --left) { flying.push_back(now + rtt); if (left == 1) doneAt = now; }
            while (!flying.empty() && flying.front() <= now) flying.pop_front();
            if (flying.size() > peak) peak = flying.size();
        }
        Check(left == 0 && doneAt < load + 20, "everything is sent");
        Check(peak < 40, "few in flight");
    }
}
static void Missions() {
    const int kActive = 4, kFailed = 5, kSucceeded = 6, kReward = 9, kInactive = 2;
    Check(IsAhead({kSucceeded, 0, 0}, {kActive, 9, 9}), "finished is ahead of active");
    Check(IsAhead({kSucceeded, 0, 0}, {kReward, 0, 0}), "finished is ahead of an unclaimed reward");
    Check(IsAhead({kActive, 3, 0}, {kActive, 2, 50}), "a later stage is ahead");
    Check(IsAhead({kActive, 2, 5}, {kActive, 2, 4}), "more progress in the same stage is ahead");
    Check(IsAhead({kActive, 1, 0}, {kInactive, 0, 0}), "started is ahead of not started");
    Check(IsAhead({kActive, 1, 0}, {kFailed, 1, 0}), "active is ahead of failed");
    Check(!IsAhead({kActive, 2, 4}, {kActive, 2, 4}), "equal is not ahead");
    Check(!IsAhead({kActive, 2, 4}, {kSucceeded, 0, 0}), "active is behind finished");
    Check(!IsAhead({kSucceeded, 1, 1}, {kSucceeded, 0, 0}), "two finished records are equal");
    Check(!IsAhead({kInactive, 5, 5}, {kFailed, 0, 0}), "nothing to lose when neither is running");
}
static void Pause() {
    int game = 0;                                                   // ES2's own counter
    PauseCount c;
    auto push = [&](bool s) { if (c.Push(s)) ++game; };
    auto pop = [&](bool s) { if (c.Pop(s)) --game; };
    push(false); Check(game == 1, "single player pauses"); pop(false); Check(game == 0, "and resumes");
    push(false); pop(true); Check(game == 0, "opened before the session, closed in it");
    push(true); Check(game == 0, "no pause in a session"); pop(false); Check(game == 0, "opened in a session, closed after it");
    push(false); push(true); pop(true); pop(true); Check(game == 0, "nested across the start of a session");
    c.Reset(); pop(true); Check(game == 0, "an unknown pop is swallowed in a session");
    game = 1; pop(false); Check(game == 0, "and reaches the game in single player");
}
int main() {
    Addresses(); Http(); Pacing(); Missions(); Pause();
    if (g_failed) { printf("%d of %d checks failed\n", g_failed, g_checks); return 1; }
    printf("rules_test: %d checks passed\n", g_checks);
    return 0;
}
