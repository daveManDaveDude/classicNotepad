#pragma once

#import <Foundation/Foundation.h>

#include "inserted_text_validation.h"

#include <string>
#include <vector>

namespace classic_notepad::macos {

// AppKit ranges and LargeDocument both address UTF-16 units. On macOS file
// paths and the ordinary document codec instead use 32-bit wchar_t scalars.
inline std::wstring EditorUnits(std::wstring_view text)
{
    std::wstring result;
    result.reserve(text.size());
    for (wchar_t c : text) {
        if (c <= 0xFFFF) {
            result.push_back(c);
        } else {
            const auto scalar = c - 0x10000;
            result.push_back(0xD800 + (scalar >> 10));
            result.push_back(0xDC00 + (scalar & 0x3FF));
        }
    }
    return result;
}

inline std::wstring EditorUnits(NSString* string)
{
    std::vector<unichar> buffer(string.length);
    if (!buffer.empty()) [string getCharacters:buffer.data() range:NSMakeRange(0, buffer.size())];
    return std::wstring(buffer.begin(), buffer.end());
}

inline NSString* StringFromUnits(std::wstring_view units)
{
    if (units.empty()) return @"";
    const std::vector<unichar> characters(units.begin(), units.end());
    return [NSString stringWithCharacters:characters.data() length:characters.size()];
}

inline bool ValidEditorText(std::wstring_view text)
{
    return text.find(L'\0') == std::wstring_view::npos && IsValidInsertedText(text);
}

inline constexpr std::uint64_t kMappedClipboardLimit = 16ULL * 1024ULL * 1024ULL;

} // namespace classic_notepad::macos
