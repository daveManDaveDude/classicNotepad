#include "mac_large_file_view.h"

#include "editor_text_semantics.h"
#include "large_file_wrap.h"
#include "mac_file_io.h"
#include "mac_text.h"
#include "spell_text_utils.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <future>

#import <CoreText/CoreText.h>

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

// One bounded slice. Core Text supplies the exact same glyph positions for
// rendering, selection, the caret, spelling annotations and hit testing.
struct Row {
    Offset start = 0, end = 0;
    CGFloat x = kLeft;
    bool continues = false;
    std::wstring text;
    CTLineRef glyphs = nullptr;

    Row() = default;
    Row(const Row&) = delete;
    Row& operator=(const Row&) = delete;
    ~Row() { if (glyphs) CFRelease(glyphs); }

    CGFloat offsetAt(Offset unit) const
    {
        return x + CTLineGetOffsetForStringIndex(glyphs, unit, nullptr);
    }
    Offset positionAt(CGFloat point) const
    {
        if (point <= x || text.empty()) return start;
        auto i = CTLineGetStringIndexForPosition(glyphs, CGPointMake(point - x, 0));
        if (i == kCFNotFound || i >= static_cast<CFIndex>(text.size())) return end;
        if (i > 0 && IsLowSurrogateUnit(text[i])) --i;
        return start + i;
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
    Offset _anchor, _caret, _topPosition;
    BOOL _dragging, _wordWrap, _refreshing, _trailingCaret;
    LargeFileWrap _wrapped;
    NSRect _lastViewport;
    CGFloat _wheelRemainder, _preferredX;
    NSDictionary* _attributes;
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
    const NSRect bounds = self.enclosingScrollView.contentView.bounds;
    if (!NSEqualSizes(bounds.size, _lastViewport.size)) {
        const BOOL keepCaret = [self caretInViewport];
        [self reflowKeepingCaret:keepCaret];
    } else if (!NSEqualPoints(bounds.origin, _lastViewport.origin)) {
        if (_wordWrap) {
            // AppKit supplies a continuous thumb position. Resolve it once to
            // a text offset, then resume scrolling by actual measured rows.
            const CGFloat extent = self.frame.size.height - bounds.size.height;
            if (extent > 0) {
                const auto fraction = std::clamp(bounds.origin.y / extent, 0.0, 1.0);
                [self scrollVertical:5 track:llround(fraction * _wrapped.ScrollMapping().MaximumPosition())];
            }
        } else {
            _lastViewport = bounds;
            _topPosition = [self unwrappedTopPosition];
            ++_layoutVersion;
            [self setNeedsDisplayInRect:self.visibleRect];
        }
    }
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
    _firstUsableMs = _firstPaintMs = _anchor = _caret = _topPosition = 0;
    _preferredX = -1;
    _wrapped.Reset();
    [self refreshFrame];
    return YES;
}

- (void)closeDocument
{
    _file = {};
    _wrapped.Reset();
}

- (void)dealloc
{
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    [_font release];
    [_attributes release];
    [super dealloc];
}

- (int)pageRows
{
    return std::clamp<int>((self.enclosingScrollView.contentSize.height - 2 * kTop) / _lineHeight, 1, 4096);
}

- (CGFloat)rowOrigin
{
    return _wordWrap ? NSMinY(self.visibleRect) : [self topVisibleLine] * _lineHeight;
}

- (int)caretRow
{
    if (_trailingCaret) {
        for (std::size_t i = 0; i < _wrapped.Size(); ++i)
            if (_wrapped[i].continues && _wrapped[i].End() == _caret) return static_cast<int>(i);
    }
    return _wrapped.Find(_caret);
}

- (BOOL)unwrappedPositionVisible:(Offset)position coordinate:(const LargeDocumentLineColumn&)c
{
    // Visual columns scale the horizontal scrollbar for distant seeks. Near
    // the viewport use the actual glyphs, including tabs and proportional text.
    const CGFloat y = kTop + c.line * _lineHeight;
    if (y < NSMinY(_lastViewport) || y + _lineHeight > NSMaxY(_lastViewport)) return NO;
    const auto top = [self topVisibleLine];
    Row row;
    if (c.line < top || ![self readRow:c.line - top into:row] ||
        position < row.start || position > row.end) return NO;
    const CGFloat x = row.offsetAt(position - row.start);
    return x >= NSMinX(_lastViewport) && x + 2 <= NSMaxX(_lastViewport);
}

- (BOOL)caretInViewport
{
    if (!_file.document) return NO;
    if (_wordWrap) {
        const auto row = [self caretRow];
        return row >= 0 && row < [self pageRows];
    }
    LargeDocumentLineColumn c;
    std::wstring error;
    return _file.document->PositionToLineColumn(_caret, c, error) &&
        [self unwrappedPositionVisible:_caret coordinate:c];
}

- (Offset)unwrappedTopPosition
{
    const auto left = ColumnAtX(_lastViewport.origin.x, _characterWidth);
    Offset start, end, next, position, column;
    std::wstring error;
    if (!_file.document->LineRange([self topVisibleLine], start, end, next, error) ||
        !_file.document->SeekVisualColumn(start, end, left, position, column, error)) return 0;
    return position;
}

- (std::size_t)fitText:(std::wstring_view)text width:(CGFloat)width
{
    @autoreleasepool {
        NSAttributedString* string = [[NSAttributedString alloc] initWithString:StringFromUnits(text)
            attributes:_attributes];
        CTTypesetterRef typesetter = CTTypesetterCreateWithAttributedString((CFAttributedStringRef)string);
        const auto fit = CTTypesetterSuggestClusterBreak(typesetter, 0, width);
        CFRelease(typesetter);
        [string release];
        return fit;
    }
}

// The clip view provides native scrollbars. Its height in wrapped mode is
// only a scale for the thumb. The first visible UTF-16 offset and measured
// soft rows, not the clip's Y coordinate, are the source of every row.
- (void)layoutAt:(Offset)anchor move:(int)move
{
    NSScrollView* scroll = self.enclosingScrollView;
    if (!scroll || !_file.document || _refreshing) return;
    const NSSize size = scroll.contentSize;
    const int width = std::max<int>(1, size.width - 2 * kLeft);
    const int page = [self pageRows];
    NSSize frame = size;
    NSPoint origin = scroll.contentView.bounds.origin;
    if (_wordWrap) {
        const int columns = std::max<int>(1, width / _characterWidth);
        std::wstring error;
        if (!_wrapped.Layout(*_file.document, anchor, move, width, columns, page,
            [&](std::wstring_view text) { return [self fitText:text width:width]; }, error)) return;
        _topPosition = _wrapped[0].start;
        const auto mapping = _wrapped.ScrollMapping();
        const CGFloat extent = mapping.MaximumTop() ? std::clamp<CGFloat>(
            std::ceil(size.height * mapping.MaximumTop() / mapping.VisibleRows()), 1, 16000000) : 0;
        frame.height += extent;
        origin.x = 0;
        origin.y = extent ? std::round(extent * _wrapped.ScrollOffset() / mapping.MaximumTop()) : 0;
    } else {
        frame.width = std::max(size.width, 2 * kLeft + [self maximumLineColumns] * _characterWidth);
        frame.height = std::max(size.height, 2 * kTop + [self lineCount] * _lineHeight);
    }

    _refreshing = YES;
    if (!NSEqualSizes(self.frame.size, frame)) [self setFrameSize:frame];
    [scroll.contentView scrollToPoint:origin];
    [scroll reflectScrolledClipView:scroll.contentView];
    _lastViewport = scroll.contentView.bounds;
    _refreshing = NO;
    ++_layoutVersion;
    [self setNeedsDisplayInRect:self.visibleRect];
}

- (void)refreshFrame
{
    [self layoutAt:_topPosition move:0];
}

- (void)scrollRows:(int)rows
{
    if (_wordWrap) {
        [self layoutAt:_topPosition move:rows];
    } else {
        const auto line = std::max<NSInteger>(0, static_cast<NSInteger>([self topVisibleLine]) + rows);
        [self scrollPoint:NSMakePoint(self.visibleRect.origin.x, line * _lineHeight)];
    }
}

- (LargeFileScrollMapping)verticalMapping
{
    return _wordWrap ? _wrapped.ScrollMapping() : LargeFileScrollMapping::Create([self lineCount], [self pageRows]);
}

- (int)verticalPosition
{
    return [self verticalMapping].TopToPosition(_wordWrap ? _wrapped.ScrollOffset() : [self topVisibleLine]);
}

- (void)scrollVertical:(int)command track:(Offset)track
{
    if (command < 4) {
        const int distance = command < 2 ? 1 : [self pageRows];
        [self scrollRows:command % 2 ? distance : -distance];
        return;
    }
    const auto mapping = [self verticalMapping];
    const auto position = command == 6 ? 0 : command == 7 ? mapping.MaximumTop() : mapping.PositionToTop(track);
    if (_wordWrap) [self layoutAt:position move:0];
    else [self scrollPoint:NSMakePoint(self.visibleRect.origin.x, position * _lineHeight)];
}

- (void)scrollWheel:(NSEvent*)event
{
    if (!_wordWrap) { [super scrollWheel:event]; return; }
    if (event.phase == NSEventPhaseBegan) _wheelRemainder = 0;
    _wheelRemainder -= event.scrollingDeltaY / (event.hasPreciseScrollingDeltas ? _lineHeight : 1);
    const int rows = static_cast<int>(std::trunc(_wheelRemainder));
    _wheelRemainder -= rows;
    if (rows) [self scrollRows:std::clamp(rows, -4096, 4096)];
}

- (Offset)viewportStart { return _topPosition; }

- (Offset)viewportEnd
{
    if (!_file.document) return 0;
    if (!_wordWrap) {
        Row row;
        const auto last = std::min<Offset>([self pageRows], [self lineCount] - [self topVisibleLine]);
        return last && [self readRow:last - 1 into:row] ? row.end : _topPosition;
    }
    const auto count = std::min<std::size_t>(_wrapped.Size(), [self pageRows]);
    return count ? _wrapped[count - 1].End() : _topPosition;
}

- (Offset)layoutDecodedUnits { return _wrapped.DecodedUnits(); }
- (Offset)layoutMeasuredUnits { return _wrapped.MeasuredUnits(); }

// Relative row indices refer to the current viewport in both modes.
- (BOOL)readRow:(Offset)index into:(Row&)row
{
    if (!_file.document) return NO;
    if (_wordWrap) {
        if (index >= _wrapped.Size()) return NO;
        const auto& measured = _wrapped[index];
        row.start = measured.start;
        row.text = measured.text;
        row.continues = measured.continues;
    } else {
        const auto line = [self topVisibleLine] + index;
        if (line >= [self lineCount]) return NO;
        Offset start, end, next, column;
        std::wstring error;
        const auto left = ColumnAtX(NSMinX(self.visibleRect), _characterWidth);
        if (!_file.document->LineRange(line, start, end, next, error) ||
            !_file.document->SeekVisualColumn(start, end, left, row.start, column, error)) return NO;
        row.x += column * _characterWidth;
        const auto count = std::min<Offset>({end - row.start, 16384,
            static_cast<Offset>(std::ceil(self.visibleRect.size.width)) + 16});
        if (!_file.document->ReadRange(row.start, count, row.text, error)) return NO;
        if (!row.text.empty() && IsHighSurrogateUnit(row.text.back())) row.text.pop_back();
    }
    row.end = row.start + row.text.size();
    NSAttributedString* string = [[NSAttributedString alloc] initWithString:StringFromUnits(row.text)
        attributes:_attributes];
    row.glyphs = CTLineCreateWithAttributedString((CFAttributedStringRef)string);
    [string release];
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
    const Offset last = _wordWrap ? _wrapped.Size() : [self pageRows] + 2;
    const auto selStart = [self selectionStart], selEnd = [self selectionEnd];
    const CGFloat origin = [self rowOrigin];
    for (Offset index = 0; index < last; ++index) {
        const CGFloat y = kTop + origin + index * _lineHeight;
        if (y >= NSMaxY(dirtyRect) || y + _lineHeight <= NSMinY(dirtyRect)) continue;
        Row row;
        if (![self readRow:index into:row]) continue;
        const auto x = [&](Offset offset) { return row.offsetAt(offset); };
        if (selEnd > row.start && selStart < row.end) {
            const CGFloat left = x(std::max(selStart, row.start) - row.start);
            const CGFloat right = x(std::min(selEnd, row.end) - row.start);
            [[NSColor selectedTextBackgroundColor] setFill];
            NSRectFill(NSMakeRect(left, y, std::max<CGFloat>(2, right - left), _lineHeight));
        }
        CGContextRef context = NSGraphicsContext.currentContext.CGContext;
        CGContextSaveGState(context);
        [[NSColor textColor] setFill];
        CGContextSetTextMatrix(context, CGAffineTransformMakeScale(1, -1));
        CGContextSetTextPosition(context, row.x, y + std::ceil(_font.ascender));
        CTLineDraw(row.glyphs, context);
        CGContextRestoreGState(context);

        if (self.spellingEnabled && !row.text.empty()) {
            NSString* string = StringFromUnits(row.text);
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
        if (self.window.firstResponder == self && _caret >= row.start && _caret <= row.end && _anchor == _caret &&
            (!_wordWrap || [self caretRow] == static_cast<int>(index))) {
            [[NSColor textColor] setFill];
            NSRectFill(NSMakeRect(x(_caret - row.start), y, 1.5, _lineHeight));
        }
    }
    if (!_firstPaintMs) _firstPaintMs = std::max<Offset>(1, NowMilliseconds() - _startedMs);
}

- (Offset)indexAtPoint:(NSPoint)point
{
    const Offset count = _wordWrap ? _wrapped.Size() : [self lineCount] - [self topVisibleLine];
    return count ? std::min(RowAtY(point.y - [self rowOrigin], _lineHeight), count - 1) : 0;
}

- (void)changed
{
    [self setNeedsDisplayInRect:self.visibleRect];
    [self.changeDelegate largeFileViewDidChange:self];
}

- (void)revealPosition:(Offset)position alignStart:(BOOL)align
{
    if (!_file.document || !self.enclosingScrollView) return;
    if (_wordWrap) {
        if (!_wrapped.Size()) [self refreshFrame];
        const int row = position == _caret ? [self caretRow] : _wrapped.Find(position);
        if (align || row < 0 || row >= [self pageRows]) {
            [self layoutAt:position move:(!align && position > _topPosition) ? 1 - [self pageRows] : 0];
        }
        return;
    }
    LargeDocumentLineColumn c;
    std::wstring error;
    if (!_file.document->PositionToLineColumn(position, c, error)) return;
    const CGFloat x = c.visualColumn * _characterWidth, y = c.line * _lineHeight;
    if (align) {
        [self scrollPoint:NSMakePoint(x, y)];
        _topPosition = position;
    } else if (![self unwrappedPositionVisible:position coordinate:c]) {
        [self scrollRectToVisible:NSMakeRect(kLeft + x, kTop + y, 2, _lineHeight)];
    }
}

- (void)reflowKeepingCaret:(BOOL)visible
{
    if (!_file.document || !self.enclosingScrollView) return;
    _preferredX = -1;
    _wheelRemainder = 0;
    const auto anchor = _topPosition;
    [self refreshFrame];
    if (!_wordWrap) [self revealPosition:anchor alignStart:YES];
    if (visible) [self revealPosition:_caret alignStart:NO];
}

- (void)revealCaret
{
    _preferredX = -1;
    _trailingCaret = NO;
    [self revealPosition:_caret alignStart:NO];
}

- (void)moveTo:(Offset)position extend:(BOOL)extend
{
    std::wstring error;
    if (![self setSelectionStart:extend ? _anchor : position end:position error:error]) NSBeep();
}

- (void)selectPosition:(Offset)position inRow:(const Row&)row extend:(BOOL)extend
{
    // The end of a soft row shares its offset with the next row's start.
    // Keep the caret on the row the user actually clicked.
    _caret = position;
    if (!extend) _anchor = _caret;
    _trailingCaret = row.continues && _caret == row.end;
    _preferredX = -1;
    [self revealPosition:_caret alignStart:NO];
    [self changed];
}

- (BOOL)selectAtPoint:(NSPoint)point extend:(BOOL)extend
{
    Row row;
    if (![self readRow:[self indexAtPoint:point] into:row]) return NO;
    [self selectPosition:row.positionAt(point.x) inRow:row extend:extend];
    return YES;
}

- (void)mouseDown:(NSEvent*)event
{
    [self.window makeFirstResponder:self];
    _dragging = [self selectAtPoint:[self convertPoint:event.locationInWindow fromView:nil]
        extend:(event.modifierFlags & NSEventModifierFlagShift) != 0];
}

- (void)mouseDragged:(NSEvent*)event
{
    if (!_dragging) return;
    if (_wordWrap) {
        const CGFloat y = [self convertPoint:event.locationInWindow fromView:nil].y;
        if (y < NSMinY(self.visibleRect)) [self scrollRows:-1];
        if (y >= NSMaxY(self.visibleRect)) [self scrollRows:1];
    } else [self autoscroll:event];
    [self selectAtPoint:[self convertPoint:event.locationInWindow fromView:nil] extend:YES];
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
    if (!_wordWrap) {
        LargeDocumentLineColumn c;
        Offset start, end, next, position, actual;
        std::wstring error;
        if (!_file.document->PositionToLineColumn(_caret, c, error)) return;
        const CGFloat preferred = _preferredX < 0 ? c.visualColumn * _characterWidth : _preferredX;
        const Offset line = std::clamp<NSInteger>(static_cast<NSInteger>(c.line) + delta, 0, [self lineCount] - 1);
        if (!_file.document->LineRange(line, start, end, next, error) ||
            !_file.document->SeekVisualColumn(start, end, llround(preferred / _characterWidth), position, actual, error)) return;
        [self moveTo:position extend:extend];
        _preferredX = preferred;
        return;
    }
    [self revealPosition:_caret alignStart:NO];
    const int current = [self caretRow];
    if (current < 0) return;
    if (_preferredX < 0) {
        Row row;
        if (![self readRow:current into:row]) return;
        _preferredX = row.offsetAt(_caret - row.start);
    }
    const int target = current + static_cast<int>(delta);
    const int visible = std::clamp(target, 0, [self pageRows] - 1);
    if (target != visible) [self scrollRows:target - visible];
    if (!_wrapped.Size()) return;
    Row row;
    if (![self readRow:std::min<Offset>(visible, _wrapped.Size() - 1) into:row]) return;
    _caret = row.positionAt(_preferredX);
    _trailingCaret = row.continues && _caret == row.end;
    if (!extend) _anchor = _caret;
    [self changed];
}

- (void)moveEdge:(BOOL)end document:(BOOL)document extend:(BOOL)extend
{
    if (document) {
        [self moveTo:end ? [self characterCount] : 0 extend:extend];
    } else if (_wordWrap) {
        [self revealPosition:_caret alignStart:NO];
        const int index = [self caretRow];
        if (index < 0) return;
        const auto& row = _wrapped[index];
        _caret = end ? row.End() : row.start;
        _trailingCaret = end && row.continues;
        _preferredX = -1;
        if (!extend) _anchor = _caret;
        [self changed];
    } else {
        LargeDocumentLineColumn c;
        Offset start, finish, next;
        std::wstring error;
        if (!_file.document->PositionToLineColumn(_caret, c, error) ||
            !_file.document->LineRange(c.line, start, finish, next, error)) return;
        [self moveTo:end ? finish : start extend:extend];
    }
}

- (void)keyDown:(NSEvent*)event
{
    const auto flags = event.modifierFlags;
    const BOOL shift = (flags & NSEventModifierFlagShift) != 0;
    const BOOL command = (flags & NSEventModifierFlagCommand) != 0;
    const BOOL option = (flags & NSEventModifierFlagOption) != 0;
    NSString* chars = event.charactersIgnoringModifiers;
    const unichar key = chars.length ? [chars characterAtIndex:0] : 0;
    const NSInteger page = [self pageRows];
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
    _wrapped.Reset();
    [self refreshFrame];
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
    _wrapped.Reset();
    [self refreshFrame];
    [self revealCaret];
    [self changed];
}

- (NSMenu*)menuForEvent:(NSEvent*)event
{
    const NSPoint point = [self convertPoint:event.locationInWindow fromView:nil];
    Row row;
    if (![self readRow:[self indexAtPoint:point] into:row]) return nil;
    const auto position = row.positionAt(point.x);
    if (position < [self selectionStart] || position > [self selectionEnd])
        [self selectPosition:position inRow:row extend:NO];
    NSMenu* menu = [[[NSMenu alloc] initWithTitle:@""] autorelease];
    if (self.spellingEnabled) {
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
    _wrapped.Reset();
    [self refreshFrame];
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
- (Offset)topVisibleLine
{
    if (_wordWrap) return _wrapped.Size() ? _wrapped[0].line : 0;
    return std::min([self lineCount] - 1, RowAtY(self.visibleRect.origin.y + kTop, _lineHeight));
}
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
    const BOOL visible = [self caretInViewport];
    [_font release];
    _font = [font retain];
    _lineHeight = ceil(font.ascender - font.descender + font.leading) + 2;
    _characterWidth = std::max<CGFloat>(1, [@"M" sizeWithAttributes:@{NSFontAttributeName:font}].width);
    NSMutableParagraphStyle* style = [[[NSMutableParagraphStyle alloc] init] autorelease];
    style.tabStops = @[];
    style.defaultTabInterval = 8 * _characterWidth;
    [_attributes release];
    _attributes = [@{NSFontAttributeName:font, NSParagraphStyleAttributeName:style,
        (NSString*)kCTForegroundColorFromContextAttributeName:@YES} retain];
    ++_layoutVersion;
    _wrapped.Reset();
    [self reflowKeepingCaret:visible];
    [self changed];
}

- (void)changeFont:(id)sender { [self setEditorFont:[sender convertFont:_font]]; }
- (BOOL)wordWrapEnabled { return _wordWrap; }

- (void)setWordWrapEnabled:(BOOL)enabled
{
    if (_wordWrap == enabled) return;
    const BOOL visible = [self caretInViewport];
    _wordWrap = enabled;
    ++_layoutVersion;
    _trailingCaret = NO;
    _wrapped.Reset();
    [self reflowKeepingCaret:visible];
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
