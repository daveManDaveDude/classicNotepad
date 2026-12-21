#include "large_file_wrap.h"

#include <algorithm>
#include <cwctype>
#include <limits>
#include <vector>

namespace classic_notepad {
namespace {

constexpr std::size_t kReadAhead = 4096;
constexpr std::size_t kMaxRow = 16384;
constexpr std::size_t kHistoryRows = 2048;
constexpr std::uint64_t kHistoryUnits = 128 * 1024;

bool LowSurrogate(wchar_t ch) { return ch >= 0xdc00 && ch <= 0xdfff; }

// Both the thumb and a bounded look-behind may land inside a scalar or CRLF.
bool AlignLeft(const LargeDocument& document, std::uint64_t& position, std::wstring& error)
{
    if (position == 0 || position == document.CharacterCount()) return true;
    std::wstring pair;
    if (!document.ReadRange(position - 1, 2, pair, error)) return false;
    if (LowSurrogate(pair[1]) || (pair[0] == L'\r' && pair[1] == L'\n')) --position;
    return true;
}

// A random seek or a reverse fill creates a new cache edge. Keep that
// edge between words, since it may later be visible when scrolling back.
bool StartAtWord(const LargeDocument& document, std::uint64_t lineStart, int columns,
    std::uint64_t& start, std::uint64_t& decoded, std::wstring& error)
{
    if (start == lineStart) return true;
    const auto available = std::min<std::uint64_t>(start - lineStart, std::min(256, columns));
    std::wstring prefix;
    if (!document.ReadRange(start - available, available, prefix, error)) return false;
    decoded += prefix.size();
    const auto gap = std::find_if(prefix.rbegin(), prefix.rend(), [](wchar_t ch) {
        return std::iswspace(ch) != 0;
    });
    if (gap != prefix.rend()) start -= static_cast<std::uint64_t>(gap - prefix.rbegin());
    else if (available == start - lineStart) start = lineStart;
    return true;
}

} // namespace

void LargeFileWrap::Reset()
{
    document_ = nullptr;
    rows_.clear();
    buffer_.clear();
    first_ = size_ = 0;
}

bool LargeFileWrap::MakeRow(const LargeDocument& document, std::uint64_t start,
    std::uint64_t limit, std::uint64_t line, std::uint64_t lineStart,
    const Measure& measure, Row& row, std::wstring& error)
{
    row = {line, lineStart, start, {}, start, false};
    if (start == limit) return true;

    // Ask for a little more than one row, growing only for unusually narrow
    // glyphs. Reuse decoded text across rows. Look ahead through CRLF and
    // surrogate pairs even when they straddle the end of a read.
    std::size_t probe = std::min<std::size_t>(kMaxRow, 2U * columns_ + 16U);
    for (;;) {
        const auto wanted = static_cast<std::size_t>(std::min<std::uint64_t>(limit - start, probe + 2));
        if (start < bufferStart_ || start + wanted > bufferStart_ + buffer_.size()) {
            buffer_.clear();
            bufferStart_ = start;
            if (!document.ReadRange(start, std::max(kReadAhead, wanted), buffer_, error)) return false;
            decoded_ += buffer_.size();
        }
        std::wstring_view part(buffer_.data() + (start - bufferStart_), wanted);
        std::size_t count = std::min(probe, part.size());
        if (count < part.size() && LowSurrogate(part[count])) ++count;
        const auto newline = part.substr(0, count).find_first_of(L"\r\n");
        if (newline != std::wstring_view::npos) count = newline;
        const bool atEnd = count == part.size() || part[count] == L'\r' || part[count] == L'\n';
        measured_ += count;
        std::size_t fit = count == 0 ? 0 : std::min(count, measure(part.substr(0, count)));
        if (fit == count && !atEnd && probe < kMaxRow) {
            probe = std::min(kMaxRow, probe * 2);
            continue;
        }
        if (fit != 0 && fit < count && LowSurrogate(part[fit])) --fit;
        if (fit != 0 && (fit < count || !atEnd)) {
            std::size_t word = fit;
            while (word > 0 && !std::iswspace(part[word - 1])) --word;
            if (word != 0) fit = word;
        }
        if (fit == 0 && count != 0) fit = count > 1 && LowSurrogate(part[1]) ? 2 : 1;
        row.text.assign(part.data(), fit);
        row.next = start + fit;
        if (fit == count && count < part.size() && atEnd) {
            ++row.next;
            if (part[count] == L'\r' && count + 1 < part.size() && part[count + 1] == L'\n') ++row.next;
        } else {
            row.continues = row.next < length_;
        }
        return true;
    }
}

bool LargeFileWrap::ExtendBelow(const LargeDocument& document, const Measure& measure, std::wstring& error)
{
    const Row& last = rows_.back();
    Row row;
    if (!MakeRow(document, last.next, length_, last.line + (last.continues ? 0 : 1),
            last.continues ? last.lineStart : last.next, measure, row, error)) return false;
    rows_.push_back(std::move(row));
    return true;
}

bool LargeFileWrap::ExtendAbove(const LargeDocument& document, const Measure& measure, std::wstring& error)
{
    const auto limit = rows_.front().start;
    const auto& first = rows_.front();
    const auto units = first.continues && first.text.size() >= static_cast<std::size_t>(columns_ / 2 + 1)
        ? first.text.size() : static_cast<std::size_t>(columns_);
    const auto span = std::min<std::uint64_t>(kMaxRow, 32ULL * units);
    std::uint64_t start = limit > span ? limit - span : 0;
    if (!AlignLeft(document, start, error)) return false;
    LargeDocumentLineColumn coordinate;
    if (!document.PositionToLineColumn(start, coordinate, error)) return false;
    auto line = coordinate.line;
    auto lineStart = start - coordinate.column;
    if (coordinate.column < static_cast<std::uint64_t>(columns_)) start = lineStart;
    else if (!StartAtWord(document, lineStart, columns_, start, decoded_, error)) return false;

    // Finish at the existing break. Extending the cache backwards must never
    // change the text already on screen, even after a random thumb jump.
    std::vector<Row> preceding;
    while (start < limit) {
        Row row;
        if (!MakeRow(document, start, limit, line, lineStart, measure, row, error)) return false;
        start = row.next;
        if (!row.continues) {
            ++line;
            lineStart = start;
        }
        preceding.push_back(std::move(row));
    }
    for (auto it = preceding.rbegin(); it != preceding.rend(); ++it) {
        rows_.push_front(std::move(*it));
        ++first_;
    }
    return true;
}

bool LargeFileWrap::Seek(const LargeDocument& document, std::uint64_t anchor,
    const Measure& measure, std::wstring& error)
{
    if (!rows_.empty() && rows_.front().start <= anchor &&
        (anchor < rows_.back().next || rows_.back().Contains(anchor))) {
        const auto after = std::upper_bound(rows_.begin(), rows_.end(), anchor,
            [](std::uint64_t position, const Row& row) { return position < row.start; });
        first_ = static_cast<std::size_t>(after - rows_.begin() - 1);
        return true;
    }
    if (!AlignLeft(document, anchor, error)) return false;
    LargeDocumentLineColumn coordinate;
    if (!document.PositionToLineColumn(anchor, coordinate, error)) return false;
    const auto lineStart = anchor - coordinate.column;
    // A distant seek starts a few rows before the target, never at the
    // beginning of a multi-megabyte paragraph. Nearby moves reuse real breaks.
    const auto chunks = coordinate.column / columns_;
    // Near EOF lay out the last page together, so the join with older
    // cached rows stays above the viewport even for a single giant line.
    const auto tailRows = std::min<std::uint64_t>(page_ + 2, kMaxRow / columns_);
    const auto back = length_ - anchor < tailRows * columns_ ? std::max<std::uint64_t>(2, tailRows) : 2;
    auto start = chunks > back ? lineStart + (chunks - back) * columns_ : lineStart;
    if (!AlignLeft(document, start, error) ||
        !StartAtWord(document, lineStart, columns_, start, decoded_, error)) return false;
    Row row;
    if (!MakeRow(document, start, length_, coordinate.line, lineStart, measure, row, error)) return false;
    rows_.clear();
    rows_.push_back(std::move(row));
    while (rows_.back().next <= anchor && !rows_.back().Contains(anchor)) {
        if (!ExtendBelow(document, measure, error)) return false;
    }
    first_ = rows_.size() - 1;
    return true;
}

bool LargeFileWrap::Layout(const LargeDocument& document, std::uint64_t anchor, int move,
    int width, int columns, int page, const Measure& measure, std::wstring& error)
{
    error.clear();
    decoded_ = measured_ = 0;
    columns = std::clamp(columns, 1, static_cast<int>(kMaxRow));
    page_ = std::clamp(page, 1, 4096);
    if (document_ != &document || generation_ != document.Generation() ||
        width_ != width || columns_ != columns) {
        Reset();
        document_ = &document;
        generation_ = document.Generation();
        length_ = document.CharacterCount();
        lines_ = document.LineCount();
        width_ = width;
        columns_ = columns;
    }
    size_ = 0;
    if (!Seek(document, std::min(length_, anchor), measure, error)) return false;
    for (; move > 0 && rows_[first_].End() < length_; --move) {
        if (first_ + 1 == rows_.size() && !ExtendBelow(document, measure, error)) return false;
        ++first_;
    }
    for (; move < 0 && rows_[first_].start > 0; ++move) {
        if (first_ == 0 && !ExtendAbove(document, measure, error)) return false;
        --first_;
    }

    const auto visible = static_cast<std::size_t>(page_);
    while (rows_.size() - first_ < visible + 2 && rows_.back().End() < length_) {
        if (!ExtendBelow(document, measure, error)) return false;
    }
    while (rows_.size() - first_ < visible && rows_[first_].start > 0) {
        if (first_ == 0 && !ExtendAbove(document, measure, error)) return false;
        --first_;
    }
    size_ = std::min(visible + 2, rows_.size() - first_);

    while (first_ > 0 && (first_ > kHistoryRows || rows_[first_].start - rows_.front().start > kHistoryUnits)) {
        rows_.pop_front();
        --first_;
    }
    while (rows_.size() > first_ + size_ && (rows_.size() - first_ - size_ > kHistoryRows ||
            rows_.back().next - rows_[first_ + size_ - 1].next > kHistoryUnits)) {
        rows_.pop_back();
    }
    return true;
}

int LargeFileWrap::Find(std::uint64_t position) const
{
    for (std::size_t i = 0; i < size_; ++i) {
        if ((*this)[i].Contains(position)) return static_cast<int>(i);
    }
    return -1;
}

bool LargeFileWrap::AtBottom() const
{
    return size_ != 0 && size_ <= static_cast<std::size_t>(page_) && (*this)[size_ - 1].End() == length_;
}

bool LargeFileWrap::Visible(std::uint64_t position) const
{
    const int index = Find(position);
    return index >= 0 && index < page_;
}

LargeFileScrollMapping LargeFileWrap::ScrollMapping() const
{
    if (!size_ || ((*this)[0].start == 0 && AtBottom())) return LargeFileScrollMapping::Create(1, 1);
    // Use document positions for the thumb, independent of the number of
    // hard newlines. Estimate only its size, never a line or page step.
    const auto average = std::clamp<std::uint64_t>(length_ / lines_, 1, columns_);
    const auto page = std::min<std::uint64_t>(average * page_, (std::numeric_limits<std::uint64_t>::max)() - length_);
    return LargeFileScrollMapping::Create(length_ + page, page);
}

std::uint64_t LargeFileWrap::ScrollOffset() const
{
    if (size_ == 0 || (*this)[0].start == 0) return 0;
    if (AtBottom()) return length_;
    return (*this)[0].start;
}

} // namespace classic_notepad
