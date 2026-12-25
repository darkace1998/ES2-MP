#pragma once
#include <string>
#include <vector>

// Splitting a long UTF-8 text into reliable-RPC-sized pieces. No engine types here, so scripts/test-logic.sh
// can build and check it without the game.
namespace es2coop {
// Pieces of at most maxBytes, never cut inside a multi-byte sequence (each one is re-decoded on its own on
// both sides; a continuation byte is 10xxxxxx). Announce size() as the total: a guess based on the text's
// length can come out higher than what is really sent, and the receiver then waits forever.
inline std::vector<std::string> SplitUtf8(const std::string& text, size_t maxBytes) {
    std::vector<std::string> out;
    for (size_t off = 0; off < text.size(); ) {
        size_t n = text.size() - off;
        if (n > maxBytes) n = maxBytes;
        if (off + n < text.size())
            while (n > 1 && ((unsigned char)text[off + n] & 0xC0) == 0x80) --n;
        out.push_back(text.substr(off, n));
        off += n;
    }
    return out;
}
}
