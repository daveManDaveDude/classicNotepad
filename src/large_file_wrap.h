#pragma once

#include "large_document.h"
#include "large_file_scroll.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <string_view>

namespace classic_notepad {

// A sliding window of measured soft lines. Positions are absolute UTF-16
// offsets, including hard line endings. The backing document is never changed.
class LargeFileWrap {
public:
    struct Row {
        std::uint64_t line = 0;
        std::uint64_t lineStart = 0;
        std::uint64_t start = 0;
        std::wstring text;
        std::uint64_t next = 0;
        bool continues = false;

        std::uint64_t End() const { return start + text.size(); }
        bool Contains(std::uint64_t position) const {
            return position >= start && (position < End() || (!continues && position == End()));
        }
    };

    // Return the number of UTF-16 units that fit at the current pixel width.
    // Text starts at the left margin, including on continuation rows.
    using Measure = std::function<std::size_t(std::wstring_view)>;

    // Move by signed visual rows from the row containing anchor. A short
    // last page is filled from above. Two extra rows allow partial painting.
    bool Layout(const LargeDocument& document, std::uint64_t anchor, int move,
        int width, int columns, int page, const Measure& measure, std::wstring& error);
    void Reset();

    std::size_t Size() const { return size_; }
    const Row& operator[](std::size_t index) const { return rows_[first_ + index]; }
    int Find(std::uint64_t position) const;
    bool AtBottom() const;
    bool Visible(std::uint64_t position) const;
    LargeFileScrollMapping ScrollMapping() const;
    std::uint64_t ScrollOffset() const;
    std::uint64_t DecodedUnits() const { return decoded_; }
    std::uint64_t MeasuredUnits() const { return measured_; }

private:
    bool MakeRow(const LargeDocument& document, std::uint64_t start, std::uint64_t limit,
        std::uint64_t line, std::uint64_t lineStart, const Measure& measure, Row& row,
        std::wstring& error);
    bool ExtendAbove(const LargeDocument& document, const Measure& measure, std::wstring& error);
    bool ExtendBelow(const LargeDocument& document, const Measure& measure, std::wstring& error);
    bool Seek(const LargeDocument& document, std::uint64_t anchor, const Measure& measure,
        std::wstring& error);

    const LargeDocument* document_ = nullptr;
    std::uint64_t generation_ = 0;
    std::uint64_t length_ = 0;
    std::uint64_t lines_ = 1;
    int width_ = 0;
    int columns_ = 1;
    int page_ = 1;
    std::deque<Row> rows_;
    std::size_t first_ = 0;
    std::size_t size_ = 0;
    std::wstring buffer_;
    std::uint64_t bufferStart_ = 0;
    std::uint64_t decoded_ = 0;
    std::uint64_t measured_ = 0;
};

} // namespace classic_notepad
