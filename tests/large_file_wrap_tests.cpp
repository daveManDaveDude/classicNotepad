#include "large_file_wrap.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace classic_notepad;

void Check(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

void CheckWrap(const std::wstring& text, int columns, int page)
{
    LargeDocument document(LargeFileEncoding::Utf8, {});
    std::wstring error;
    std::uint64_t a = 0, b = 0;
    Check(document.Initialize({}, error), "initialize");
    Check(document.Replace(0, 0, text, 0, 0, a, b, error), "insert");
    const auto measure = [columns](std::wstring_view value) {
        return std::min(value.size(), static_cast<std::size_t>(columns));
    };
    LargeFileWrap layout;
    const auto show = [&](std::uint64_t anchor, int delta) {
        Check(layout.Layout(document, anchor, delta, columns, columns, page, measure, error), "layout");
        Check(layout.Size() >= 1 && layout.Size() <= static_cast<std::size_t>(page + 2), "viewport size");
        for (std::size_t i = 0; i < layout.Size(); ++i) {
            const auto& row = layout[i];
            Check(row.start <= row.End() && row.End() <= row.next && row.next <= text.size(), "valid range");
            Check(text.compare(row.start, row.text.size(), row.text) == 0, "exact source text");
            Check(row.text.find_first_of(L"\r\n") == std::wstring::npos, "no painted hard breaks");
            Check(row.text.empty() || row.text.front() < 0xdc00 || row.text.front() > 0xdfff, "initial scalar");
            Check(row.text.empty() || row.text.back() < 0xd800 || row.text.back() > 0xdbff, "final scalar");
            Check(row.next == text.size() || row.next == 0 ||
                text[row.next - 1] != L'\r' || text[row.next] != L'\n', "CRLF must stay whole");
            if (i == 0) continue;
            const auto& prev = layout[i - 1];
            Check(prev.next == row.start, "no skips or overlaps");
            Check(prev.line + !prev.continues == row.line, "logical line continuity");
            Check(prev.continues ? row.lineStart == prev.lineStart : row.lineStart == row.start, "line origin");
        }
    };

    show(0, 0);
    Check(layout[0].start == 0, "starts at zero");
    std::uint64_t previous = 0;
    for (;;) {
        const auto& last = layout[std::min(layout.Size(), static_cast<std::size_t>(page)) - 1];
        if (last.End() == text.size()) break;
        const auto expected = layout[1].start;
        show(previous, 1);
        Check(layout[0].start == expected && layout[0].start > previous, "forward exactly one row");
        previous = expected;
    }
    Check(layout.ScrollOffset() == layout.ScrollMapping().MaximumTop(), "thumb at bottom");
    while (layout[0].start > 0) {
        const auto old = layout[0].start;
        show(old, -1);
        Check(layout[0].start < old && layout[1].start == old, "reverse exactly one row");
    }
    Check(layout.ScrollOffset() == 0, "thumb at top");
    show(text.size(), 0);
    Check(layout.Find(text.size()) >= 0 && layout.Find(text.size()) < page, "EOF visible");
    show(0, 0);
    Check(layout[0].start == 0, "home");
    Check(document.Replace(0, text.size(), L"new text", 0, 0, a, b, error), "replace");
    Check(layout.Layout(document, 0, 0, 10, 10, 2, measure, error), "relayout after edit");
    Check(layout[0].text.front() == L'n', "stale rows discarded");
}

void LongRows()
{
    LargeDocument document(LargeFileEncoding::Utf8, {});
    std::wstring error;
    std::uint64_t a = 0, b = 0;
    const std::wstring text = std::wstring(900000, L'1') + L"\r\nsecond\n\n" + std::wstring(100000, L'3');
    Check(document.Initialize({}, error), "initialize long rows");
    Check(document.Replace(0, 0, text, 0, 0, a, b, error), "long row insertion");
    LargeFileWrap layout;
    const auto measure = [](std::wstring_view str) { return std::min<std::size_t>(80, str.size()); };
    const auto show = [&](std::uint64_t anchor, int delta) {
        Check(layout.Layout(document, anchor, delta, 800, 80, 32, measure, error), "long layout");
        Check(layout.DecodedUnits() <= 32768 && layout.MeasuredUnits() <= 32768, "bounded local work");
        return layout[0].start;
    };
    const auto deep = show(712345, 0);
    Check(layout[0].Contains(712345) && layout[0].line == 0, "thumb inside first line");
    Check(show(show(deep, 31), -31) == deep, "page reversal deep in first line");
    Check(show(show(deep, -31), 31) == deep, "backwards page reversal");
    Check(show(900001, 0) < 900000 && layout[0].next == 900002, "seek inside CRLF");
    Check(show(900002, 0) == 900002 && layout[0].line == 1, "second line");
    Check(show(900002, -1) > 899900 && layout[0].line == 0, "last continuation of previous line");
    Check(show(0, -1) == 0, "clamp above start");
}

void CoordinateRows()
{
    std::wstring text;
    for (int i = 0; i < 4000; ++i) {
        text += L"-5.013492 51.153201, -4.923344 51.23456, -3.222234 51.11243, ";
    }
    text += L"END3))";
    LargeDocument document(LargeFileEncoding::Utf8, {});
    std::wstring error;
    std::uint64_t a = 0, b = 0;
    Check(document.Initialize({}, error), "initialize coordinates");
    Check(document.Replace(0, 0, text, 0, 0, a, b, error), "coordinate insertion");
    for (int width : {29, 75, 107, 176}) {
        LargeFileWrap layout;
        const auto measure = [width](std::wstring_view s) {
            return std::min(static_cast<std::size_t>(width), s.size());
        };
        const auto show = [&](std::uint64_t anchor, int move) {
            Check(layout.Layout(document, anchor, move, width, width, 31, measure, error), "coordinate seek");
            for (std::size_t i = 0; i < layout.Size(); ++i) {
                const auto& row = layout[i];
                Check(row.start == 0 || text[row.start - 1] == L' ', "no split at a cache boundary");
                Check(row.End() == text.size() || text[row.End() - 1] == L' ', "complete number on each row");
            }
            return layout[0].start;
        };
        auto position = show(text.size(), 0);
        Check(layout.AtBottom(), "fully visible last page");
        for (int i = 0; i < 12; ++i) position = show(position, -30);
        position = show(71536, 0);
        Check(show(show(position, -30), 30) == position, "random seek and return");
    }
}

void IndexBoundaries()
{
    const std::string text = "a\r\nb\rc\nd\r\n\r";
    LargeFilePieceBuilder builder(LargeFileEncoding::Utf8, 0, 1, 1);
    LargeDocument document(LargeFileEncoding::Utf8, {});
    std::wstring error;
    std::uint64_t byte = 0, character = 0;
    std::vector<LargeFilePieceSummary> pieces;
    for (std::size_t i = 0; i < text.size(); ++i) {
        Check(builder.Consume(reinterpret_cast<const std::uint8_t*>(text.data() + i), 1, i, pieces), "index");
        Check(document.AppendIndexedPieces(pieces, text.size(), byte, character, error), "append indexed pieces");
    }
    Check(builder.Finish(pieces) && byte == text.size() && character == byte, "complete index");
    Check(builder.CrlfCount() == 2 && builder.LfCount() == 1 && builder.CrCount() == 2, "source line endings");
    Check(document.LineCount() == 6 && document.MaximumLineColumns() == 1, "indexed summaries");
}

} // namespace

int main()
{
    CheckWrap(L"", 5, 1);
    CheckWrap(L"one two three\r\n\r\nline\nlast\r", 6, 3);
    CheckWrap(L"\r\n\r\n\n\n\r", 1, 2);
    const std::wstring smile{static_cast<wchar_t>(0xd83d), static_cast<wchar_t>(0xde00)};
    CheckWrap(L"ABC" + smile + L"\r\n" + smile, 1, 1);
    CheckWrap(std::wstring(4095, L'x') + smile + L"\r\n" + std::wstring(65000, L'z'), 31, 9);
    LongRows();
    CoordinateRows();
    IndexBoundaries();
    return 0;
}
