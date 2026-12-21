#pragma once

#include "document.h"
#include "large_document.h"

#include <functional>

namespace classic_notepad::macos {

struct MappedFile {
    std::unique_ptr<LargeDocument> document;
    Document::StagedLargeLoad metadata;
    std::uint64_t size = 0;
};

bool LoadMappedFile(const std::wstring& path, MappedFile& file, std::wstring& error,
    const std::function<bool()>& shouldCancel = {});
bool SaveMappedFile(const std::wstring& path, const LargeDocument& document,
    TextEncoding encoding, LineEndingStyle lineEnding, std::uint64_t& size, std::wstring& error,
    const std::function<bool()>& shouldCancel = {});

} // namespace classic_notepad::macos
