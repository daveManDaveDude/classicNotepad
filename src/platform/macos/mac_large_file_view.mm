#include "mac_large_file_view.h"

#include "editor_text_semantics.h"
#include "mac_file_io.h"
#include "mac_text.h"
#include "spell_text_utils.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <future>
#include <map>
#include <vector>

using namespace classic_notepad;
using namespace classic_notepad::macos;

namespace {
using Offset = std::uint64_t;
constexpr Offset kActivationThreshold = 48ULL * 1024ULL * 1024ULL;
constexpr CGFloat kLeft = 6;
constexpr CGFloat kTop = 4;
bool operationInProgress = false; // Main thread, while pumping a modal session.

Offset NowMilliseconds()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Keep the document modal until the operation has finished. Only the worker
// touches its candidate, and the caller publishes the result on the main thread.
template<typename Action>
bool RunOperation(NSString* title, Action work, std::wstring& error)
{
    using namespace std::chrono_literals;
    error.clear();
    try {
        NSProgress* progress = [NSProgress discreteProgressWithTotalUnitCount:-1];
        // Only the worker observes cancellation. A late click must never hide
        // a committed save or a recovery path returned by a failed rename.
        bool cancelled = false;
        auto result = std::async(std::launch::async, [&] {
            @autoreleasepool {
                return work([&] {
                    if (progress.cancelled) cancelled = true;
                    return cancelled;
                });
            }
        });
        if (result.wait_for(150ms) != std::future_status::ready && NSApp.keyWindow) {
            NSPanel* panel = [[[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 340, 60)
                styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO] autorelease];
            panel.title = title;
            NSProgressIndicator* indicator = [[[NSProgressIndicator alloc]
                initWithFrame:NSMakeRect(20, 20, 198, 20)] autorelease];
            [panel.contentView addSubview:indicator];
            [indicator startAnimation:nil];
            NSButton* cancel = [NSButton buttonWithTitle:@"Cancel" target:progress action:@selector(cancel)];
            cancel.frame = NSMakeRect(230, 14, 94, 32);
            cancel.keyEquivalent = @"\x1B";
            [panel.contentView addSubview:cancel];
            [panel center];
            operationInProgress = true;
            // Run the normal modal event loop so drawing, accessibility and
            // the Cancel button keep working while the worker owns the data.
            auto* pending = &result;
            NSTimer* timer = [NSTimer timerWithTimeInterval:0.03 repeats:YES block:^(NSTimer*) {
                if (progress.cancelled) cancel.enabled = NO;
                if (NSApp.modalWindow == panel && pending->wait_for(0ms) == std::future_status::ready)
                    [NSApp stopModal];
            }];
            [[NSRunLoop mainRunLoop] addTimer:timer forMode:NSModalPanelRunLoopMode];
            [NSApp runModalForWindow:panel];
            [timer invalidate];
            [indicator stopAnimation:nil];
            [panel orderOut:nil];
            operationInProgress = false;
        }
        const bool succeeded = result.get();
        if (cancelled) error.clear();
        return succeeded;
    } catch (const std::exception&) {
        error = L"The large-file operation could not be completed.";
        return false;
    }
}

struct Row {
    Offset line = 0;
    Offset start = 0;
    Offset end = 0;
    Offset firstColumn = 0;
    Offset originColumn = 0;
    std::wstring text;
    std::vector<Offset> columns;

    Offset positionAt(Offset column) const
    {
        for (std::size_t i = 0; i < text.size();) {
            const auto next = NextScalarBoundary(text, i);
            if (column < (columns[i] + columns[next] + 1) / 2) return start + i;
            i = next;
        }
        return end;
    }
};

Offset ColumnAtX(CGFloat x, CGFloat width)
{
    return static_cast<Offset>(std::max<CGFloat>(0, floor((x - kLeft) / width + 0.5)));
}

Offset RowAtY(CGFloat y, CGFloat height)
{
    return static_cast<Offset>(std::max<CGFloat>(0, floor((y - kTop) / height)));
}

void ReportError(const std::wstring& error, NSWindow* window)
{
    if (error.empty() || !window || window.attachedSheet) { NSBeep(); return; }
    NSAlert* alert = [[[NSAlert alloc] init] autorelease];
    alert.messageText = @"Classic Notepad";
    alert.informativeText = StringFromUnits(EditorUnits(error));
    [alert beginSheetModalForWindow:window completionHandler:nil];
}
} // namespace

@implementation MacLargeFileView {
    MappedFile _file;
    Offset _startedMs, _firstUsableMs, _firstPaintMs, _fullIndexMs;
    Offset _anchor, _caret, _preferredColumn;
    BOOL _dragging, _wordWrap, _refreshing;
    Offset _wrapColumns;
    // Extra rows for measured logical lines. No strings or glyphs are kept.
    std::map<Offset, Offset> _continuations;
    NSFont* _font;
    CGFloat _lineHeight, _characterWidth;
    SpellingContextTarget _context;
    Offset _layoutVersion;
}

+ (BOOL)operationInProgress { return operationInProgress; }

+ (BOOL)shouldUseForPath:(const std::wstring&)path size:(Offset&)size error:(std::wstring&)error
{
    std::error_code ec;
    size = std::filesystem::file_size(std::filesystem::path(path), ec);
    if (ec) {
        size = 0;
        error = L"The file size could not be determined.";
        return NO;
    }
    error.clear();
    return size >= kActivationThreshold;
}

- (instancetype)initWithFrame:(NSRect)frame
{
    self = [super initWithFrame:frame];
    if (self) {
        _layoutVersion = 1;
        [self setEditorFont:[NSFont userFixedPitchFontOfSize:13]];
        [self setAccessibilityElement:YES];
        [self setAccessibilityRole:NSAccessibilityTextAreaRole];
        [self setAccessibilityLabel:@"Large document editor"];
    }
    return self;
}

- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)becomeFirstResponder { [self setNeedsDisplay:YES]; return YES; }
- (BOOL)resignFirstResponder { [self setNeedsDisplay:YES]; return YES; }
- (BOOL)isOpaque { return YES; }

- (void)viewDidMoveToSuperview
{
    [super viewDidMoveToSuperview];
    NSNotificationCenter* center = [NSNotificationCenter defaultCenter];
    [center removeObserver:self];
    NSClipView* clip = self.enclosingScrollView.contentView;
    if (!clip) return;
    clip.postsBoundsChangedNotifications = YES;
    clip.postsFrameChangedNotifications = YES;
    [center addObserver:self selector:@selector(clipBoundsChanged:) name:NSViewBoundsDidChangeNotification object:clip];
    [center addObserver:self selector:@selector(clipBoundsChanged:) name:NSViewFrameDidChangeNotification object:clip];
    [self refreshFrame];
}

- (void)clipBoundsChanged:(NSNotification*)notification
{
    if (_refreshing || !_file.document) return;
    ++_layoutVersion;
    [self refreshFrame];
    [self setNeedsDisplayInRect:self.visibleRect];
}

- (BOOL)openPath:(const std::wstring&)path error:(std::wstring&)error
{
    _startedMs = NowMilliseconds();
    MappedFile candidate;
    if (!RunOperation(@"Opening document…", [&](const auto& shouldCancel) {
        return LoadMappedFile(path, candidate, error, shouldCancel);
    }, error)) return NO;
    _file = std::move(candidate);
    _fullIndexMs = NowMilliseconds() - _startedMs;
    _firstUsableMs = _firstPaintMs = _anchor = _caret = _preferredColumn = 0;
    _continuations.clear();
    [self refreshFrame];
    return YES;
}

- (void)closeDocument
{
    _file = {};
    _continuations.clear();
}

- (void)dealloc
{
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    [_font release];
    [super dealloc];
}

- (Offset)rowForLine:(Offset)line
{
    Offset row = line;
    for (const auto& entry : _continuations) {
        if (entry.first >= line) break;
        row += entry.second;
    }
    return row;
}

- (Offset)lineForRow:(Offset)row
{
    for (const auto& entry : _continuations) {
        if (entry.first >= row) break;
        row -= std::min(row - entry.first, entry.second);
    }
    return std::min(row, [self lineCount] - 1);
}

- (void)measureLine:(Offset)line
{
    if (!_wordWrap || !_wrapColumns || _continuations.count(line)) return;
    Offset start, end, next, position, width;
    std::wstring error;
    if (!_file.document->LineRange(line, start, end, next, error) || start == end ||
        !_file.document->SeekVisualColumn(start, end, UINT64_MAX, position, width, error)) return;
    if (width > _wrapColumns) _continuations[line] = (width - 1) / _wrapColumns;
}

- (void)refreshFrame
{
    if (!_file.document || _refreshing || !self.enclosingScrollView) return;
    _refreshing = YES;
    const NSSize size = self.enclosingScrollView.contentSize;
    const Offset columns = std::max<CGFloat>(1, floor((size.width - 2 * kLeft) / _characterWidth));
    if (_wrapColumns != columns) {
        _wrapColumns = columns;
        _continuations.clear();
    }
    if (_wordWrap && [self maximumLineColumns] > columns) {
        const Offset first = [self topVisibleLine];
        const Offset last = std::min([self lineCount], first + static_cast<Offset>(ceil(size.height / _lineHeight)) + 2);
        for (Offset line = first; line < last; ++line) [self measureLine:line];
    }
    const CGFloat width = _wordWrap ? size.width :
        std::max(size.width, 2 * kLeft + [self maximumLineColumns] * _characterWidth);
    const CGFloat height = std::max(size.height, 2 * kTop + [self rowForLine:[self lineCount]] * _lineHeight);
    if (width != self.frame.size.width || height != self.frame.size.height) {
        [self setFrameSize:NSMakeSize(width, height)];
    }
    _refreshing = NO;
}

// Drawing, spelling, hit testing and selection share one bounded slice of a
// line. Its column offsets are absolute, even far beyond the first 64 KiB.
- (BOOL)readRow:(Offset)index into:(Row&)row
{
    if (!_file.document) return NO;
    row.line = [self lineForRow:index];
    const Offset continuation = index - [self rowForLine:row.line];
    if (continuation && (!_wordWrap || !_continuations.count(row.line) || continuation > _continuations.at(row.line))) return NO;
    Offset start, end, next;
    std::wstring error;
    if (!_file.document->LineRange(row.line, start, end, next, error)) return NO;
    const NSRect visible = self.visibleRect;
    row.originColumn = _wordWrap ? continuation * _wrapColumns : 0;
    const Offset left = _wordWrap ? row.originColumn : ColumnAtX(NSMinX(visible), _characterWidth);
    const Offset right = _wordWrap ? left + _wrapColumns : ColumnAtX(NSMaxX(visible), _characterWidth) + 2;
    row.start = start;
    if (left && !_file.document->SeekVisualColumn(start, end, left, row.start, row.firstColumn, error)) return NO;
    const Offset count = std::min<Offset>({end - row.start, right - row.firstColumn + 1, 65536});
    if (!_file.document->ReadRange(row.start, count, row.text, error)) return NO;
    if (!row.text.empty() && IsHighSurrogateUnit(row.text.back())) row.text.pop_back();
    Offset column = row.firstColumn;
    row.columns.push_back(column);
    for (std::size_t i = 0; i < row.text.size(); ++i) {
        if (column >= right) {
            row.text.resize(i);
            break;
        }
        column += row.text[i] == L'\t' ? 8 - column % 8 : 1;
        row.columns.push_back(column);
    }
    if (!row.text.empty() && IsHighSurrogateUnit(row.text.back())) {
        row.text.pop_back();
        row.columns.pop_back();
    }
    row.end = row.start + row.text.size();
    return YES;
}

- (SpellingTextWindow)spellingWindowForRow:(const Row&)row
{
    SpellingTextWindow window;
    window.revision = {1, _file.document->Generation(), _layoutVersion};
    window.absoluteStart = row.start;
    window.text = row.text;
    std::wstring error;
    wchar_t neighbor;
    const bool left = row.start && _file.document->CharacterAt(row.start - 1, neighbor, error) &&
        IsSpellingWordContinuationUnit(neighbor);
    const bool right = row.end < [self characterCount] && _file.document->CharacterAt(row.end, neighbor, error) &&
        IsSpellingWordContinuationUnit(neighbor);
    SetSpellingEligibleBounds(window, left, right);
    return window;
}

- (void)drawRect:(NSRect)dirtyRect
{
    [[NSColor textBackgroundColor] setFill];
    NSRectFill(dirtyRect);
    if (!_file.document) return;
    const NSRect visible = self.visibleRect;
    const Offset first = RowAtY(NSMinY(visible), _lineHeight);
    const Offset last = std::min([self rowForLine:[self lineCount]], RowAtY(NSMaxY(visible), _lineHeight) + 1);
    NSDictionary* attrs = @{NSFontAttributeName:_font, NSForegroundColorAttributeName:[NSColor textColor]};
    const auto selStart = [self selectionStart], selEnd = [self selectionEnd];
    for (Offset index = first; index < last; ++index) {
        Row row;
        if (![self readRow:index into:row]) continue;
        const CGFloat y = kTop + index * _lineHeight;
        const auto x = [&](Offset offset) {
            return kLeft + (static_cast<CGFloat>(row.columns[offset]) - row.originColumn) * _characterWidth;
        };
        if (selEnd > row.start && selStart < row.end) {
            const CGFloat left = x(std::max(selStart, row.start) - row.start);
            const CGFloat right = x(std::min(selEnd, row.end) - row.start);
            [[NSColor selectedTextBackgroundColor] setFill];
            NSRectFill(NSMakeRect(left, y, std::max<CGFloat>(2, right - left), _lineHeight));
        }
        NSString* string = StringFromUnits(row.text);
        for (std::size_t start = 0; start < row.text.size();) {
            if (row.text[start] == L'\t') { ++start; continue; }
            auto end = NextScalarBoundary(row.text, start);
            if (_font.isFixedPitch && row.text[start] < 128) {
                while (end < row.text.size() && row.text[end] < 128 && row.text[end] != L'\t') ++end;
            }
            [[string substringWithRange:NSMakeRange(start, end - start)]
                drawAtPoint:NSMakePoint(x(start), y) withAttributes:attrs];
            start = end;
        }

        if (self.spellingEnabled && !row.text.empty()) {
            const auto window = [self spellingWindowForRow:row];
            NSSpellChecker* checker = [NSSpellChecker sharedSpellChecker];
            NSUInteger offset = window.eligibleStart;
            while (offset < window.eligibleEnd) {
                NSRange range = [checker checkSpellingOfString:string startingAt:offset language:checker.language
                    wrap:NO inSpellDocumentWithTag:0 wordCount:nil];
                if (range.location == NSNotFound || !range.length || range.location < offset ||
                    NSMaxRange(range) > window.eligibleEnd) break;
                offset = NSMaxRange(range);
                const CGFloat underlineY = y + _lineHeight - 2;
                NSBezierPath* wave = [NSBezierPath bezierPath];
                [wave moveToPoint:NSMakePoint(x(range.location), underlineY)];
                BOOL up = YES;
                for (CGFloat point = x(range.location) + 2; point <= x(offset); point += 2) {
                    [wave lineToPoint:NSMakePoint(point, underlineY + (up ? -1.5 : 1.5))];
                    up = !up;
                }
                [[NSColor systemRedColor] setStroke];
                [wave stroke];
            }
        }
        if (self.window.firstResponder == self && _caret >= row.start && _caret <= row.end && _anchor == _caret) {
            [[NSColor textColor] setFill];
            NSRectFill(NSMakeRect(x(_caret - row.start), y, 1.5, _lineHeight));
        }
    }
    if (!_firstPaintMs) _firstPaintMs = std::max<Offset>(1, NowMilliseconds() - _startedMs);
}

- (BOOL)hitPoint:(NSPoint)point position:(Offset&)position
{
    Row row;
    const Offset index = std::min(RowAtY(point.y, _lineHeight), [self rowForLine:[self lineCount]] - 1);
    if (![self readRow:index into:row]) return NO;
    position = row.positionAt(row.originColumn + ColumnAtX(point.x, _characterWidth));
    return YES;
}

- (void)changed
{
    [self refreshFrame];
    [self setNeedsDisplay:YES];
    [self.changeDelegate largeFileViewDidChange:self];
}

- (void)revealCaret
{
    LargeDocumentLineColumn c;
    std::wstring error;
    if (!_file.document || !_file.document->PositionToLineColumn(_caret, c, error)) return;
    [self refreshFrame];
    Offset row = [self rowForLine:c.line];
    _preferredColumn = c.visualColumn;
    if (_wordWrap && _wrapColumns) {
        [self measureLine:c.line];
        auto entry = _continuations.find(c.line);
        if (entry != _continuations.end()) {
            const Offset extra = std::min(c.visualColumn / _wrapColumns, entry->second);
            row += extra;
            _preferredColumn -= extra * _wrapColumns;
            [self refreshFrame];
        }
    }
    [self scrollRectToVisible:NSMakeRect(kLeft + _preferredColumn * _characterWidth,
        kTop + row * _lineHeight, 2, _lineHeight)];
}

- (void)moveTo:(Offset)position extend:(BOOL)extend
{
    std::wstring error;
    if (![self setSelectionStart:extend ? _anchor : position end:position error:error]) NSBeep();
}

- (void)mouseDown:(NSEvent*)event
{
    [self.window makeFirstResponder:self];
    Offset position;
    if ([self hitPoint:[self convertPoint:event.locationInWindow fromView:nil] position:position]) {
        _dragging = YES;
        [self moveTo:position extend:(event.modifierFlags & NSEventModifierFlagShift) != 0];
    }
}

- (void)mouseDragged:(NSEvent*)event
{
    if (!_dragging) return;
    [self autoscroll:event];
    Offset position;
    if ([self hitPoint:[self convertPoint:event.locationInWindow fromView:nil] position:position])
        [self moveTo:position extend:YES];
}

- (void)mouseUp:(NSEvent*)event { _dragging = NO; }

// The same small neighborhood supplies movement and deletion. This also
// handles CRLF and supplementary characters split across two pieces.
- (TextUnitRange)adjacentRange:(BOOL)backward
{
    const auto start = _caret > 2 ? _caret - 2 : 0;
    std::wstring units, error;
    TextUnitRange range;
    if (!_file.document->ReadRange(start, 4, units, error) ||
        !CollapsedDeleteRange(units, _caret - start, backward, range)) return {_caret, _caret};
    return {start + range.start, start + range.end};
}

- (void)moveHorizontal:(BOOL)right byWord:(BOOL)byWord extend:(BOOL)extend
{
    Offset wanted = _caret;
    if (!extend && _anchor != _caret) {
        wanted = right ? [self selectionEnd] : [self selectionStart];
    } else if (!byWord) {
        const auto range = [self adjacentRange:!right];
        wanted = right ? range.end : range.start;
    } else {
        bool skipWord = right;
        std::wstring units, error;
        while (right ? wanted < [self characterCount] : wanted > 0) {
            const Offset start = right ? wanted : (wanted > 4096 ? wanted - 4096 : 0);
            if (!_file.document->ReadRange(start, right ? 4096 : wanted - start, units, error) || units.empty()) break;
            bool done = false;
            for (std::size_t i = 0; i < units.size(); ++i) {
                const auto c = units[right ? i : units.size() - i - 1];
                if (IsWordCharacterUnit(c) != skipWord) {
                    if (skipWord != right) { done = true; break; }
                    skipWord = !skipWord;
                }
                if (right) ++wanted; else --wanted;
            }
            if (done) break;
        }
    }
    [self moveTo:wanted extend:extend];
}

- (void)moveVertical:(NSInteger)delta extend:(BOOL)extend
{
    const Offset preferred = _preferredColumn;
    LargeDocumentLineColumn c;
    std::wstring error;
    if (!_file.document->PositionToLineColumn(_caret, c, error)) return;
    Offset line = c.line, column = c.visualColumn - std::min(c.visualColumn, preferred);
    const Offset width = _wordWrap ? _wrapColumns : 0;
    for (NSInteger i = 0; i < std::abs(delta); ++i) {
        if (width) [self measureLine:line];
        if (delta < 0) {
            if (width && column >= width) column -= width;
            else if (line) {
                --line;
                if (width) [self measureLine:line];
                column = width && _continuations.count(line) ? width * _continuations.at(line) : 0;
            } else break;
        } else {
            if (width && _continuations.count(line) && column / width < _continuations.at(line)) column += width;
            else if (line + 1 < [self lineCount]) { ++line; column = 0; }
            else break;
        }
    }
    Offset start, end, next, position, actual;
    if (!_file.document->LineRange(line, start, end, next, error) ||
        !_file.document->SeekVisualColumn(start, end, column + preferred, position, actual, error)) return;
    [self moveTo:position extend:extend];
    _preferredColumn = preferred;
}

- (void)moveEdge:(BOOL)end document:(BOOL)document extend:(BOOL)extend
{
    Offset wanted = end ? [self characterCount] : 0;
    if (!document) {
        LargeDocumentLineColumn c;
        Offset start, finish, next;
        std::wstring error;
        if (!_file.document->PositionToLineColumn(_caret, c, error) ||
            !_file.document->LineRange(c.line, start, finish, next, error)) return;
        wanted = end ? finish : start;
    }
    [self moveTo:wanted extend:extend];
}

- (void)keyDown:(NSEvent*)event
{
    const auto flags = event.modifierFlags;
    const BOOL shift = (flags & NSEventModifierFlagShift) != 0;
    const BOOL command = (flags & NSEventModifierFlagCommand) != 0;
    const BOOL option = (flags & NSEventModifierFlagOption) != 0;
    NSString* chars = event.charactersIgnoringModifiers;
    const unichar key = chars.length ? [chars characterAtIndex:0] : 0;
    const NSInteger page = std::max<NSInteger>(1, self.visibleRect.size.height / _lineHeight);
    switch (key) {
    case NSLeftArrowFunctionKey:
    case NSRightArrowFunctionKey:
        if (command) [self moveEdge:key == NSRightArrowFunctionKey document:NO extend:shift];
        else [self moveHorizontal:key == NSRightArrowFunctionKey byWord:option extend:shift];
        return;
    case NSUpArrowFunctionKey:
    case NSDownArrowFunctionKey:
        if (command) [self moveEdge:key == NSDownArrowFunctionKey document:YES extend:shift];
        else [self moveVertical:key == NSDownArrowFunctionKey ? 1 : -1 extend:shift];
        return;
    case NSHomeFunctionKey: [self moveEdge:NO document:NO extend:shift]; return;
    case NSEndFunctionKey: [self moveEdge:YES document:NO extend:shift]; return;
    case NSPageUpFunctionKey: [self moveVertical:-page extend:shift]; return;
    case NSPageDownFunctionKey: [self moveVertical:page extend:shift]; return;
    case NSDeleteCharacter: [self deleteBackward:nil]; return;
    case NSDeleteFunctionKey: [self deleteForward:nil]; return;
    case '\r': case '\n': [self insertText:@"\n" replacementRange:NSMakeRange(NSNotFound, 0)]; return;
    case '\t': [self insertText:@"\t" replacementRange:NSMakeRange(NSNotFound, 0)]; return;
    }
    // Escape and unhandled function keys are commands, never literal text.
    if (key == 0x1B || (key >= NSUpArrowFunctionKey && key <= NSModeSwitchFunctionKey)) return;
    if (!command && !(flags & NSEventModifierFlagControl) && event.characters.length)
        [self insertText:event.characters replacementRange:NSMakeRange(NSNotFound, 0)];
    else [super keyDown:event];
}

- (BOOL)replaceFrom:(Offset)start to:(Offset)end units:(const std::wstring&)units error:(std::wstring&)error
{
    if (units.empty() && start == end) return YES;
    if (!ValidEditorText(units)) {
        error = L"The text contains an invalid Unicode character or an embedded NUL.";
        return NO;
    }
    Offset afterStart, afterEnd;
    if (!_file.document->Replace(start, end, units, _anchor, _caret, afterStart, afterEnd, error)) return NO;
    _anchor = _caret = afterEnd;
    _continuations.clear();
    [self revealCaret];
    [self changed];
    return YES;
}

- (BOOL)replaceSelectionWithWideText:(const std::wstring&)text error:(std::wstring&)error
{
    auto units = EditorUnits(text);
    NormalizeLineEndingsForEditorInPlace(units);
    return [self replaceFrom:[self selectionStart] to:[self selectionEnd] units:units error:error];
}

- (void)insertText:(id)string replacementRange:(NSRange)range
{
    NSString* text = [string isKindOfClass:[NSAttributedString class]] ? [string string] : string;
    if (!text.length) return;
    std::wstring error;
    if (![self replaceSelectionWithWideText:EditorUnits(text) error:error]) ReportError(error, self.window);
}

- (void)deleteBackward:(id)sender { [self deleteAdjacent:YES]; }
- (void)deleteForward:(id)sender { [self deleteAdjacent:NO]; }
- (void)delete:(id)sender { [self deleteAdjacent:NO]; }

- (void)deleteAdjacent:(BOOL)backward
{
    TextUnitRange range{[self selectionStart], [self selectionEnd]};
    if (range.start == range.end) range = [self adjacentRange:backward];
    std::wstring error;
    if (![self replaceFrom:range.start to:range.end units:L"" error:error]) ReportError(error, self.window);
}

- (void)selectAll:(id)sender
{
    _anchor = 0;
    _caret = [self characterCount];
    [self changed];
}

- (BOOL)copySelection
{
    if (_anchor == _caret) return NO;
    std::wstring error;
    const auto units = [self selectedWideText:error];
    if (!error.empty()) { ReportError(error, self.window); return NO; }
    NSPasteboard* board = [NSPasteboard generalPasteboard];
    [board clearContents];
    if (![board setString:StringFromUnits(units) forType:NSPasteboardTypeString]) {
        ReportError(L"The selected text could not be copied.", self.window);
        return NO;
    }
    return YES;
}

- (void)copy:(id)sender { [self copySelection]; }
- (void)cut:(id)sender { if ([self copySelection]) [self deleteForward:sender]; }

- (void)paste:(id)sender
{
    NSString* text = [[NSPasteboard generalPasteboard] stringForType:NSPasteboardTypeString];
    if (text.length > kMappedClipboardLimit) {
        ReportError(L"Paste is limited to 16 Mi UTF-16 units in large-file mode.", self.window);
        return;
    }
    [self insertText:text replacementRange:NSMakeRange(NSNotFound, 0)];
}

- (void)undo:(id)sender
{
    std::wstring error;
    if (!_file.document->Undo(_anchor, _caret, error)) return;
    _continuations.clear();
    [self revealCaret];
    [self changed];
}

- (NSMenu*)menuForEvent:(NSEvent*)event
{
    const NSPoint point = [self convertPoint:event.locationInWindow fromView:nil];
    Offset position;
    if (![self hitPoint:point position:position]) return nil;
    if (position < [self selectionStart] || position > [self selectionEnd]) [self moveTo:position extend:NO];
    NSMenu* menu = [[[NSMenu alloc] initWithTitle:@""] autorelease];
    Row row;
    if (self.spellingEnabled && [self readRow:RowAtY(point.y, _lineHeight) into:row]) {
        auto window = [self spellingWindowForRow:row];
        if (ResolveSpellingContextTarget({window}, window.revision, position, true, _context)) {
            NSString* word = StringFromUnits(_context.text);
            NSSpellChecker* checker = [NSSpellChecker sharedSpellChecker];
            NSRange misspelled = [checker checkSpellingOfString:word startingAt:0 language:checker.language
                wrap:NO inSpellDocumentWithTag:0 wordCount:nil];
            if (NSEqualRanges(misspelled, NSMakeRange(0, word.length))) {
                NSArray* guesses = [checker guessesForWordRange:misspelled inString:word
                    language:checker.language inSpellDocumentWithTag:0];
                for (NSString* guess in guesses) {
                    NSMenuItem* item = [menu addItemWithTitle:guess action:@selector(replaceContextSpelling:) keyEquivalent:@""];
                    item.target = self;
                    item.representedObject = guess;
                    if (menu.numberOfItems >= 5) break;
                }
                if (menu.numberOfItems) [menu addItem:[NSMenuItem separatorItem]];
            }
        }
    }
    [menu addItemWithTitle:@"Undo" action:@selector(undo:) keyEquivalent:@""].target = self;
    [menu addItem:[NSMenuItem separatorItem]];
    for (NSArray* spec in @[@[@"Cut", @"cut:"], @[@"Copy", @"copy:"], @[@"Paste", @"paste:"],
                           @[@"Delete", @"delete:"], @[@"Select All", @"selectAll:"]]) {
        [menu addItemWithTitle:spec[0] action:NSSelectorFromString(spec[1]) keyEquivalent:@""].target = self;
    }
    return menu;
}

- (BOOL)validateMenuItem:(NSMenuItem*)item
{
    if (item.action == @selector(undo:)) return [self canUndo];
    if (item.action == @selector(copy:) || item.action == @selector(cut:)) return _anchor != _caret;
    return YES;
}

- (void)replaceContextSpelling:(NSMenuItem*)sender
{
    std::wstring error;
    if (!SpellingRevisionMatches(_context.revision, {1, _file.document->Generation(), _layoutVersion}) ||
        !_file.document->MatchesAt(_context.start, _context.text, true, false, error)) return;
    if (![self replaceFrom:_context.start to:_context.start + _context.length
        units:EditorUnits((NSString*)sender.representedObject) error:error]) ReportError(error, self.window);
}

- (BOOL)setSelectionStart:(Offset)start end:(Offset)end error:(std::wstring&)error
{
    if (!_file.document->IsCharacterBoundary(start, error) ||
        !_file.document->IsCharacterBoundary(end, error)) return NO;
    _anchor = start;
    _caret = end;
    [self revealCaret];
    [self changed];
    return YES;
}

- (BOOL)goToLine:(Offset)line error:(std::wstring&)error
{
    Offset position;
    if (!line || !_file.document->LineStart(line - 1, position, error)) return NO;
    return [self setSelectionStart:position end:position error:error];
}

- (BOOL)selectionMatches:(const std::wstring&)needle matchCase:(BOOL)matchCase wholeWord:(BOOL)wholeWord
{
    std::wstring error;
    const auto units = EditorUnits(needle);
    return [self selectionEnd] - [self selectionStart] == units.size() &&
        _file.document->MatchesAt([self selectionStart], units, matchCase, wholeWord, error);
}

- (BOOL)findText:(const std::wstring&)text matchCase:(BOOL)matchCase wholeWord:(BOOL)wholeWord
    forward:(BOOL)forward error:(std::wstring&)error
{
    const auto needle = EditorUnits(text);
    const auto start = forward ? [self selectionEnd] : [self selectionStart];
    const auto anchor = _anchor, caret = _caret;
    auto snapshot = _file.document->Clone();
    LargeDocumentMatch match;
    if (!RunOperation(@"Finding text…", [&](const auto& shouldCancel) {
        return snapshot->Find(needle, start, matchCase, wholeWord, forward, match, error, shouldCancel);
    }, error)) return NO;
    if (_anchor != anchor || _caret != caret || snapshot->Generation() != _file.document->Generation()) return NO;
    return [self setSelectionStart:match.start end:match.start + match.length error:error];
}

- (Offset)replaceAllText:(const std::wstring&)text replacement:(const std::wstring&)replacement
    matchCase:(BOOL)matchCase wholeWord:(BOOL)wholeWord error:(std::wstring&)error
{
    const auto needle = EditorUnits(text);
    auto units = EditorUnits(replacement);
    if (needle.empty() || !ValidEditorText(units)) return 0;
    NormalizeLineEndingsForEditorInPlace(units);
    auto candidate = _file.document->Clone();
    const auto generation = candidate->Generation();
    Offset count = 0;
    if (!RunOperation(@"Replacing text…", [&](const auto& shouldCancel) {
        bool cancelled = false;
        count = candidate->ReplaceAll(needle, units, matchCase, wholeWord, cancelled, shouldCancel, error);
        return !cancelled && count != 0;
    }, error)) return 0;
    if (generation != _file.document->Generation()) {
        error = L"The document changed before the replacements could be applied.";
        return 0;
    }
    _file.document = std::move(candidate);
    _anchor = _caret = 0;
    _continuations.clear();
    [self revealCaret];
    [self changed];
    return count;
}

- (std::wstring)selectedWideText:(std::wstring&)error
{
    const Offset length = [self selectionEnd] - [self selectionStart];
    if (length > kMappedClipboardLimit) {
        error = L"Copy is limited to 16 Mi UTF-16 units in large-file mode.";
        return {};
    }
    return [self boundedTextFrom:[self selectionStart] length:length error:error];
}

- (std::wstring)boundedTextFrom:(Offset)start length:(Offset)length error:(std::wstring&)error
{
    std::wstring result;
    if (!_file.document->ReadRange(start, length, result, error)) return {};
    return result;
}

- (BOOL)saveToPath:(const std::wstring&)path error:(std::wstring&)error
{
    auto snapshot = _file.document->Clone();
    const auto encoding = _file.metadata.encoding;
    const auto ending = _file.metadata.saveLineEnding;
    auto destination = path;
    Offset size = 0;
    const bool saved = RunOperation(@"Saving document…", [&](const auto& shouldCancel) {
        return SaveMappedFile(destination, *snapshot, encoding, ending, size, error, shouldCancel);
    }, error);
    if (!saved) return NO;
    if (snapshot->Generation() != _file.document->Generation()) {
        error = L"The earlier copy was saved. The current document still has unsaved changes.";
        return NO;
    }
    _file.document->MarkSaved();
    _file.metadata.path = std::move(destination);
    _file.size = size;
    [self changed];
    return YES;
}

- (const std::wstring&)documentPath { return _file.metadata.path; }
- (const Document::StagedLargeLoad&)metadata { return _file.metadata; }
- (BOOL)isModified { return _file.document && _file.document->IsModified(); }
- (BOOL)canUndo { return _file.document && _file.document->CanUndo(); }
- (BOOL)isIndexingComplete { return _file.document != nullptr; }
- (BOOL)isEncodingValid { return _file.document != nullptr; }
- (Offset)fileSize { return _file.size; }
- (Offset)indexedBytes { return _file.size; }
- (Offset)characterCount { return _file.document ? _file.document->CharacterCount() : 0; }
- (Offset)displayedCharacterCount { return _file.document ? _file.document->DisplayedCharacterCount() : 0; }
- (Offset)lineCount { return _file.document ? _file.document->LineCount() : 1; }
- (Offset)maximumLineColumns { return _file.document ? _file.document->MaximumLineColumns() : 0; }
- (Offset)topVisibleLine { return [self lineForRow:RowAtY(self.visibleRect.origin.y, _lineHeight)]; }
- (Offset)pieceCount { return _file.document ? _file.document->PieceCount() : 0; }
- (Offset)insertedBufferBytes { return _file.document ? _file.document->InsertedBufferBytes() : 0; }
- (Offset)firstUsableMilliseconds { return _firstUsableMs; }
- (Offset)firstViewportPaintMilliseconds { return _firstPaintMs; }
- (void)markFirstUsable { _firstUsableMs = NowMilliseconds() - _startedMs; }
- (Offset)fullIndexMilliseconds { return _fullIndexMs; }
- (Offset)caretPosition { return _caret; }
- (Offset)selectionStart { return std::min(_anchor, _caret); }
- (Offset)selectionEnd { return std::max(_anchor, _caret); }

- (LargeDocumentLineColumn)caretCoordinate
{
    LargeDocumentLineColumn c;
    std::wstring error;
    if (_file.document) _file.document->PositionToLineColumn(_caret, c, error);
    return c;
}

- (Offset)caretLine { return [self caretCoordinate].line; }
- (Offset)caretColumn { return [self caretCoordinate].column; }

- (void)setEditorFont:(NSFont*)font
{
    if (!font || font == _font) return;
    [_font release];
    _font = [font retain];
    _lineHeight = ceil(font.ascender - font.descender + font.leading) + 2;
    _characterWidth = std::max<CGFloat>(1, [@"M" sizeWithAttributes:@{NSFontAttributeName:font}].width);
    ++_layoutVersion;
    [self revealCaret];
    [self changed];
}

- (void)changeFont:(id)sender { [self setEditorFont:[sender convertFont:_font]]; }
- (BOOL)wordWrapEnabled { return _wordWrap; }

- (void)setWordWrapEnabled:(BOOL)enabled
{
    if (_wordWrap == enabled) return;
    _wordWrap = enabled;
    ++_layoutVersion;
    _continuations.clear();
    [self revealCaret];
    [self changed];
}

- (id)accessibilityValue
{
    std::wstring error;
    Offset start, end, next;
    if (!_file.document || !_file.document->LineRange([self caretLine], start, end, next, error)) return @"";
    auto units = [self boundedTextFrom:start length:std::min<Offset>(end - start, 4096) error:error];
    if (!units.empty() && IsHighSurrogateUnit(units.back())) units.pop_back();
    return StringFromUnits(units);
}

@end
