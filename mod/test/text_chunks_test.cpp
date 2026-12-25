// Runs on the build machine, no game needed: scripts/test-logic.sh
#include "../src/text_chunks.h"
#include <cstdio>
#include <random>

static int g_failed = 0;
static void Check(bool ok, const char* what, size_t size) {
    if (!ok) { ++g_failed; if (g_failed <= 10) printf("FAIL  %s (text of %zu bytes)\n", what, size); }
}

// loadout.cpp's receive rule: the ship is complete once seq + 1 >= total.
static void CheckTransfer(const std::string& text, size_t maxBytes) {
    const std::vector<std::string> chunks = es2coop::SplitUtf8(text, maxBytes);
    std::string buf;
    int completed = 0;
    for (size_t seq = 0; seq < chunks.size(); ++seq) {
        Check(!chunks[seq].empty() && chunks[seq].size() <= maxBytes, "chunk size", text.size());
        Check(((unsigned char)chunks[seq][0] & 0xC0) != 0x80, "chunk starts inside a character", text.size());
        if (seq == 0) buf.clear();
        buf += chunks[seq];
        if (seq + 1 >= chunks.size()) { ++completed; Check(buf == text, "received text differs", text.size()); }
    }
    Check(completed == (text.empty() ? 0 : 1), "completes exactly once", text.size());
}

int main() {
    // Every size around the ones real ships have (15-25 KB), and well past them.
    for (size_t n = 0; n <= 60000; n += (n < 3000 ? 1 : 7)) CheckTransfer(std::string(n, 'x'), 480);
    std::mt19937 rng(1);
    const char* parts[] = {"a", "=", "\xC3\xA9", "\xE2\x84\xA2", "\xF0\x9F\x9A\x80"};   // 1 to 4 byte characters
    for (int i = 0; i < 2000; ++i) {
        std::string s;
        const size_t want = rng() % 26000;
        while (s.size() < want) s += parts[rng() % 5];
        CheckTransfer(s, 480);
    }
    printf(g_failed ? "%d check(s) FAILED\n" : "text_chunks: all checks passed\n", g_failed);
    return g_failed ? 1 : 0;
}
