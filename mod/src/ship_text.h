// Editing an exported FShipDataState (UE ExportText) as text. No game types: covered by mod/test/ship_text_test.cpp.
#pragma once
#include <string>
namespace es2coop {

// End of the value that starts at `i`: the ',' or ')' that closes it. Parentheses nest and quotes hide both.
inline size_t ExportValueEnd(const std::string& s, size_t i) {
    int depth = 0;
    bool quoted = false;
    for (; i < s.size(); ++i) {
        const char c = s[i];
        if (quoted) {
            if (c == '\\') ++i;
            else if (c == '"') quoted = false;
        } else if (c == '"') quoted = true;
        else if (c == '(') ++depth;
        else if (c == ')') { if (depth-- == 0) return i; }
        else if (c == ',' && depth == 0) return i;
    }
    return s.size();
}

// `text` without any `name=value` field, at every nesting level.
inline std::string WithoutExportField(const std::string& text, const std::string& name) {
    std::string out;
    bool quoted = false;
    for (size_t i = 0; i < text.size(); ) {
        const char c = text[i];
        if (!quoted && (i == 0 || text[i - 1] == '(' || text[i - 1] == ',') &&
            text.compare(i, name.size(), name) == 0 && i + name.size() < text.size() && text[i + name.size()] == '=') {
            i = ExportValueEnd(text, i + name.size() + 1);
            if (i < text.size() && text[i] == ',') ++i;                 // the next field takes its place
            else if (!out.empty() && out.back() == ',') out.pop_back(); // it was the last one
            continue;
        }
        if (quoted && c == '\\' && i + 1 < text.size()) { out += c; out += text[i + 1]; i += 2; continue; }
        if (c == '"') quoted = !quoted;
        out += c;
        ++i;
    }
    return out;
}

// What makes two exports of a ship the same ship for the host. `supplies` also compares consumables and wear: those
// matter after a station visit (restocked), but not every time a menu closes. Ammunition has its own message (AMMO).
inline std::string ShipKey(const std::string& text, bool supplies) {
    std::string key = text;
    for (const char* f : {"Cargo", "Ammo", "Health", "ArmorRatio", "UltimateRatio", "SelectedSecondaryIndex", "SelectedConsumableIndex",
                          "TimestampInventoryAdd", "TimestampOverheated", "WasModified", "GenericSaveData"})
        key = WithoutExportField(key, f);
    if (!supplies)
        for (const char* f : {"Amount", "Consumables", "Condition"}) key = WithoutExportField(key, f);
    return key;
}
}
