#include "platform/macos/mac_file_io.h"
#include "platform/macos/mac_large_file_view.h"
#include "platform/macos/mac_text.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace fs = std::filesystem;
using classic_notepad::macos::EditorUnits;

namespace {
void Expect(bool condition, const char* description)
{
    if (!condition) throw std::runtime_error(description);
}

void Key(MacLargeFileView* view, unichar key, NSEventModifierFlags flags = 0)
{
    NSString* chars = [NSString stringWithCharacters:&key length:1];
    [view keyDown:[NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:flags
        timestamp:0 windowNumber:view.window.windowNumber context:nil characters:chars
        charactersIgnoringModifiers:chars isARepeat:NO keyCode:0]];
}

void ClickFirstRow(MacLargeFileView* view, CGFloat x)
{
    const NSPoint point = [view convertPoint:NSMakePoint(x, NSMinY(view.visibleRect) + 8) toView:nil];
    [view mouseDown:[NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:point modifierFlags:0
        timestamp:0 windowNumber:view.window.windowNumber context:nil eventNumber:0 clickCount:1 pressure:1]];
    [view mouseUp:[NSEvent mouseEventWithType:NSEventTypeLeftMouseUp location:point modifierFlags:0
        timestamp:0 windowNumber:view.window.windowNumber context:nil eventNumber:1 clickCount:1 pressure:0]];
}

void TestEditor(const fs::path& root)
{
    const auto path = root / "source.txt";
    // One CRLF straddles a streaming output chunk. The source ends with
    // a lone CR, and the first line spans more than one source piece.
    const std::string prefix = "A😀\tZ";
    const std::string first = prefix + std::string(131071 - 5, 'x');
    const std::string source = first + "\r\nnext\nlast\nend\r";
    std::ofstream(path, std::ios::binary) << "\xef\xbb\xbf" << source;

    const NSRect frame = NSMakeRect(0, 0, 420, 180);
    auto* window = [[[NSWindow alloc] initWithContentRect:frame styleMask:NSWindowStyleMaskTitled
        backing:NSBackingStoreBuffered defer:NO] autorelease];
    auto* scroll = [[[NSScrollView alloc] initWithFrame:frame] autorelease];
    auto* view = [[[MacLargeFileView alloc] initWithFrame:frame] autorelease];
    window.contentView = scroll;
    scroll.documentView = view;
    std::wstring error;
    Expect([view openPath:path.wstring() error:error], "Open a mapped Unicode document");
    Expect([window makeFirstResponder:view], "Mapped view accepts first responder");
    Expect(view.metadata.encoding == Document::TextEncoding::Utf8Bom &&
        view.metadata.lineEnding == Document::LineEndingStyle::Mixed &&
        view.metadata.saveLineEnding == Document::LineEndingStyle::Lf, "Detect BOM and dominant style");
    Expect(view.maximumLineColumns == 131075 && view.lineCount == 5, "Measure long lines with tabs");
    Expect(view.characterCount == view.displayedCharacterCount + 2, "Display counts collapse CRLF and emoji");

    // The original can be truncated by another application while we edit.
    std::ofstream(path, std::ios::trunc) << "external";
    Expect([view boundedTextFrom:0 length:5 error:error] == EditorUnits(@"A😀\tZ"), "Snapshot survives truncation");
    Expect(![view setSelectionStart:2 end:2 error:error] && view.caretPosition == 0,
        "Reject a caret between surrogate halves");
    Key(view, 0x1B);
    Key(view, NSF1FunctionKey);
    Expect(!view.isModified && view.caretPosition == 0, "Escape and function keys do not insert control characters");
    Key(view, NSRightArrowFunctionKey);
    Key(view, NSRightArrowFunctionKey, NSEventModifierFlagShift);
    Expect(view.selectionStart == 1 && view.selectionEnd == 3, "Shift+Right selects the entire scalar");
    Key(view, NSDeleteCharacter);
    Expect([view boundedTextFrom:0 length:3 error:error] == L"A\tZ", "Delete the selected emoji");
    [view undo:nil];
    Expect(!view.isModified && view.selectionStart == 1 && view.selectionEnd == 3, "Undo restores clean selection");
    Key(view, NSRightArrowFunctionKey);
    Key(view, NSDeleteCharacter);
    Expect(view.caretPosition == 1 && view.characterCount + 2 == source.size() - 2, "Backspace removes the scalar");
    [view undo:nil];

    Expect([view goToLine:2 error:error] && view.caretPosition == 131073, "Go To addresses logical rows");
    Key(view, NSLeftArrowFunctionKey);
    Expect(view.caretPosition == 131071 && view.visibleRect.origin.x > 65536, "Move across CRLF and reveal the far end");
    Key(view, NSDeleteFunctionKey);
    Expect(view.lineCount == 4 && view.maximumLineColumns == 131079, "Delete joins rows and updates the maximum");
    [view undo:nil];
    Expect(view.maximumLineColumns == 131075 && view.caretPosition == 131071, "Undo restores the old width and caret");
    ClickFirstRow(view, NSMaxX(view.visibleRect) - 50);
    Expect(view.caretPosition > 131050 && view.caretPosition < 131071, "Click uses the horizontally scrolled row");
    const auto clicked = view.caretPosition;
    [view setWordWrapEnabled:YES];
    Expect(view.caretPosition == clicked && view.visibleRect.origin.y > 0, "Wrapping keeps the far caret visible");
    [view scrollVertical:5 track:48000];
    const auto reading = view.viewportStart;
    Expect(reading <= 48000 && view.viewportEnd > 48000, "Thumb enters the middle of a single line");
    [view setEditorFont:[NSFont fontWithName:@"Helvetica" size:17]];
    [window setContentSize:NSMakeSize(260, 180)];
    Expect(view.viewportStart <= reading && view.viewportEnd > reading && view.caretPosition == clicked,
        "A proportional font and narrower window keep the reading position away from the caret");
    [view setWordWrapEnabled:NO];
    Expect(view.visibleRect.origin.x > 65536, "Unwrapping reveals the same passage horizontally");
    [view setWordWrapEnabled:YES];
    Expect(view.viewportStart <= reading && view.viewportEnd > reading && view.caretPosition == clicked,
        "Restoring wrap keeps the visible text and offscreen caret");

    const auto firstRow = view.viewportStart;
    ClickFirstRow(view, NSMaxX(view.visibleRect) - 1);
    const auto secondRow = view.caretPosition;
    Expect(secondRow > firstRow && secondRow < view.viewportEnd, "Click reaches the soft break");
    Key(view, NSLeftArrowFunctionKey, NSEventModifierFlagCommand);
    Expect(view.caretPosition == firstRow, "Command+Left stays on the clicked row at a soft break");
    Key(view, NSDownArrowFunctionKey, NSEventModifierFlagShift);
    Expect(view.selectionStart == firstRow && view.caretPosition == secondRow,
        "Shift+Down selects exactly the measured first row");
    Key(view, NSUpArrowFunctionKey, NSEventModifierFlagShift);
    Expect(view.caretPosition == firstRow && view.selectionEnd == firstRow, "Shift+Up restores the starting caret");
    [view setWordWrapEnabled:NO];
    const auto left = NSMinX(view.visibleRect);
    ClickFirstRow(view, NSMaxX(view.visibleRect) - 24);
    Expect(view.caretPosition > firstRow && NSMinX(view.visibleRect) == left,
        "Clicking a visible proportional glyph does not scroll the unwrapped line");
    [view setWordWrapEnabled:YES];
    Expect([view setSelectionStart:3 end:1 error:error], "Select the emoji in reverse");
    [window setContentSize:frame.size];
    Expect(view.caretPosition == 1 && view.selectionEnd == 3 && !view.isModified,
        "Resize preserves reverse selection and clean state");
    Key(view, NSDownArrowFunctionKey, NSEventModifierFlagCommand);
    Expect(view.caretPosition == view.characterCount && view.caretLine == 4, "Command+Down reaches EOF");
    [view setWordWrapEnabled:NO];

    Expect([view findText:L"😀" matchCase:YES wholeWord:NO forward:NO error:error] &&
        view.selectionStart == 1 && view.selectionEnd == 3, "Find uses UTF-16 coordinates");
    Expect([view replaceAllText:L"😀" replacement:L"🚀🚀" matchCase:YES wholeWord:NO error:error] == 1 &&
        view.characterCount == source.size(), "Replacement text uses UTF-16 coordinates");
    [view undo:nil];
    Expect(!view.isModified, "Undo restores the original saved state");
    Expect([view setSelectionStart:0 end:0 error:error] &&
        [view replaceSelectionWithWideText:L"📝" error:error] && view.caretPosition == 2, "Insert counts scalar units");
    Expect(![view saveToPath:root.wstring() error:error] && fs::is_directory(root) &&
        view.documentPath == path.wstring() && view.isModified, "Failed Save As retains the active document");
    [view undo:nil];
    const auto output = root / "copy.txt";
    Expect([view saveToPath:output.wstring() error:error], "Retry mapped save");
    std::ifstream input(output, std::ios::binary);
    const std::string saved((std::istreambuf_iterator<char>(input)), {});
    Expect(saved == "\xef\xbb\xbf" + first + "\nnext\nlast\nend\n", "Normalize split CRLF and trailing CR exactly");
    Expect(view.fileSize == saved.size() && view.documentPath == output.wstring() && !view.isModified,
        "Commit path and size only after a successful save");

    [view selectAll:nil];
    Expect([view replaceSelectionWithWideText:L"" error:error] && [view saveToPath:output.wstring() error:error] &&
        fs::file_size(output) == 3, "An empty edited document retains the UTF-8 BOM");
    [view closeDocument];
    scroll.documentView = nil;
}

void TestOrdinarySave(const fs::path& root)
{
    Document doc;
    std::wstring error;
    const auto destination = root / "ordinary.txt";
    Expect(doc.SaveAs(destination.wstring(), L"original", error), "Initial ordinary save");
    doc.SetModified(true);
    const auto directory = root / "empty-directory";
    fs::create_directory(directory);
    Expect(!doc.SaveAs(directory.wstring(), L"new", error) && fs::is_directory(directory) &&
        doc.Path() == destination.wstring() && doc.IsModified(), "Never remove an existing directory on failed save");
    fs::permissions(destination, fs::perms::owner_read);
    Expect(!doc.Save(L"new", error) && fs::file_size(destination) == 8 && doc.IsModified(),
        "Read-only output stays unchanged");
    fs::permissions(destination, fs::perms::owner_read | fs::perms::owner_write);
    Expect(doc.Save(L"retry", error) && fs::file_size(destination) == 5 && !doc.IsModified(), "Ordinary save can retry");
}

void TestCancellation(const fs::path& root)
{
    using namespace classic_notepad::macos;
    const auto source = root / "large.txt";
    const auto destination = root / "existing.txt";
    std::ofstream(source) << std::string(1024 * 1024 + 1, 'x');
    std::ofstream(destination) << "unchanged";
    MappedFile file;
    std::wstring error;
    Expect(LoadMappedFile(source.wstring(), file, error), "Load a document before cancellation");
    const auto* previous = file.document.get();
    Expect(!LoadMappedFile(destination.wstring(), file, error, [] { return true; }) &&
        file.document.get() == previous && file.metadata.path == source.wstring(), "Cancelled open retains the active file");

    const auto bytesInProgress = [&]() -> std::uintmax_t {
        for (const auto& entry : fs::directory_iterator(root)) {
            if (entry.path().filename().string().find(".classic-notepad-save-") == 0) return entry.file_size();
        }
        return 0;
    };
    std::uint64_t size = file.size;
    for (const auto threshold : {std::uint64_t{1}, file.size}) {
        bool cancelled = false;
        const auto stop = [&] {
            cancelled = bytesInProgress() >= threshold;
            return cancelled;
        };
        Expect(!SaveMappedFile(destination.wstring(), *file.document, file.metadata.encoding,
            file.metadata.saveLineEnding, size, error, stop) && cancelled, "Cancel after partial or complete output");
        std::string contents;
        std::ifstream(destination) >> contents;
        Expect(contents == "unchanged" && bytesInProgress() == 0 && size == file.size,
            "Cancelled save removes temporary output and preserves the destination");
    }
}
} // namespace

int main()
{
    @autoreleasepool {
        [NSApplication sharedApplication];
        auto pattern = (fs::temp_directory_path() / "classic-notepad-test-XXXXXX").string();
        if (!mkdtemp(pattern.data())) return 1;
        const fs::path root(pattern);
        int result = 0;
        try {
            TestOrdinarySave(root);
            TestEditor(root);
            TestCancellation(root);
        } catch (const std::exception& exception) {
            std::cerr << exception.what() << '\n';
            result = 1;
        }
        fs::remove_all(root);
        return result;
    }
}
