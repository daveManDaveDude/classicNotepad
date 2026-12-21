#include "mac_app.h"

#include "document.h"
#include "file_io.h"
#include "app_version.h"
#include "mac_appearance.h"
#include "mac_automation.h"
#include "mac_large_file_view.h"
#include "mac_spelling.h"
#include "mac_text.h"
#include "editor_text_semantics.h"
#include "text_search_semantics.h"
#include "text_metadata.h"

#import <AppKit/AppKit.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <ctime>
#include <clocale>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

using classic_notepad::macos::EditorUnits;
using classic_notepad::macos::StringFromUnits;
using classic_notepad::macos::ValidEditorText;

constexpr CGFloat kInitialWindowWidth = 760.0;
constexpr CGFloat kInitialWindowHeight = 520.0;

enum class DirtyPromptResult {
    Save,
    DontSave,
    Cancel
};

static NSString* NSStringFromWide(const std::wstring& text)
{
    if (text.empty()) {
        return @"";
    }

    static_assert(sizeof(wchar_t) == 4, "macOS wchar_t is expected to be UTF-32.");
    return [[[NSString alloc]
        initWithBytes:text.data()
        length:text.size() * sizeof(wchar_t)
        encoding:NSUTF32LittleEndianStringEncoding] autorelease];
}

static NSString* NSStringFromUtf8(const std::string& text)
{
    return [NSString stringWithUTF8String:text.c_str()];
}

static std::wstring WideFromNSString(NSString* text)
{
    if (text == nil) {
        return {};
    }

    static_assert(sizeof(wchar_t) == 4, "macOS wchar_t is expected to be UTF-32.");
    NSData* data = [text dataUsingEncoding:NSUTF32LittleEndianStringEncoding allowLossyConversion:NO];
    if (data == nil) {
        return {};
    }

    return std::wstring(
        static_cast<const wchar_t*>([data bytes]),
        static_cast<std::size_t>([data length] / sizeof(wchar_t)));
}

static NSString* WindowTitle(const Document& document)
{
    std::wstring title;
    if (document.IsModified()) {
        title += L"*";
    }

    title += document.DisplayName();
    title += L" - Classic Notepad";
    return NSStringFromWide(title);
}

static void ConfigureStandardWindowControls(NSWindow* window)
{
    if (window == nil) {
        return;
    }

    [window setStyleMask:([window styleMask] |
                          NSWindowStyleMaskTitled |
                          NSWindowStyleMaskClosable |
                          NSWindowStyleMaskMiniaturizable |
                          NSWindowStyleMaskResizable)];

    NSArray<NSNumber*>* buttons = @[
        @(NSWindowCloseButton),
        @(NSWindowMiniaturizeButton),
        @(NSWindowZoomButton)
    ];

    for (NSNumber* buttonNumber in buttons) {
        NSButton* button = [window standardWindowButton:static_cast<NSWindowButton>([buttonNumber integerValue])];
        if (button != nil) {
            [button setHidden:NO];
            [button setEnabled:YES];
        }
    }
}

static void ShowError(NSWindow* parent, NSString* message)
{
    NSAlert* alert = [[[NSAlert alloc] init] autorelease];
    [alert setAlertStyle:NSAlertStyleCritical];
    [alert setMessageText:@"Classic Notepad"];
    [alert setInformativeText:message == nil ? @"" : message];
    if (parent != nil) {
        [alert beginSheetModalForWindow:parent completionHandler:nil];
    } else {
        [alert runModal];
    }
}

static std::wstring EditorTextFromTextView(NSTextView* textView)
{
    return WideFromNSString([textView string]);
}

static bool PathExists(const std::wstring& path)
{
    std::error_code error;
    return std::filesystem::exists(std::filesystem::path(path), error);
}

static std::wstring PathFromUrl(NSURL* url)
{
    return url == nil ? std::wstring() : WideFromNSString([url path]);
}

static NSImage* LoadApplicationIcon()
{
    NSString* iconPath = [[NSBundle mainBundle] pathForResource:@"classic_notepad" ofType:@"icns"];
    if (iconPath == nil) {
        return nil;
    }

    return [[NSImage alloc] initWithContentsOfFile:iconPath];
}

static NSImage* LoadMenuIcon()
{
    NSImage* icon = LoadApplicationIcon();
    if (icon != nil) {
        [icon setSize:NSMakeSize(16.0, 16.0)];
    }
    return icon;
}

static std::wstring WideFromUtf8(const std::string& text)
{
    NSString* string = [NSString stringWithUTF8String:text.c_str()];
    return WideFromNSString(string);
}

static bool IsScalarBoundary(NSString* text, NSUInteger index)
{
    return index <= text.length && (index == 0 || index == text.length ||
        !classic_notepad::IsHighSurrogateUnit([text characterAtIndex:index - 1]) ||
        !classic_notepad::IsLowSurrogateUnit([text characterAtIndex:index]));
}

struct TextLocation {
    NSUInteger line = 1;
    NSUInteger column = 1;
    NSUInteger characters = 0;
};

// Keep sparse logical coordinates independent of AppKit's wrapped layout.
// Edits invalidate only the checkpoints from the changed block onward.
class TextLocations {
public:
    void Invalidate(NSUInteger start)
    {
        if (blocks_.size() > start / kBlock) blocks_.resize(start / kBlock);
    }

    TextLocation At(NSString* string, NSUInteger end)
    {
        end = std::min(end, string.length);
        const auto blocks = std::min<NSUInteger>(blocks_.size(), end / kBlock);
        TextLocation result = blocks ? blocks_[blocks - 1] : TextLocation{};
        NSUInteger start = blocks * kBlock;
        unichar previous = start ? [string characterAtIndex:start - 1] : 0;
        unichar buffer[kBlock];
        while (start < end) {
            const auto length = std::min(kBlock, end - start);
            [string getCharacters:buffer range:NSMakeRange(start, length)];
            for (NSUInteger i = 0; i < length; ++i) {
                const auto c = buffer[i];
                const bool crlf = previous == '\r' && c == '\n';
                if (!crlf && !(classic_notepad::IsHighSurrogateUnit(previous) &&
                        classic_notepad::IsLowSurrogateUnit(c))) ++result.characters;
                if (c == '\r' || c == '\n') {
                    if (!crlf) ++result.line;
                    result.column = 1;
                } else ++result.column;
                previous = c;
            }
            start += length;
            if (length == kBlock) blocks_.push_back(result);
        }
        return result;
    }

private:
    static constexpr NSUInteger kBlock = 4096;
    std::vector<TextLocation> blocks_;
};

static std::wstring BuildPrintSinkText(
    const std::wstring& fontDescription,
    const classic_notepad::macos::MacAutomationPageMargins& margins,
    const std::wstring& text)
{
    std::wstring output = L"Classic Notepad Print Sink\n";
    output += L"Platform: macos\n";
    output += L"Pages: 1\n";
    output += L"Font: ";
    output += fontDescription;
    output += L"\nMargins (thousandths inch): ";
    output += std::to_wstring(margins.left);
    output += L",";
    output += std::to_wstring(margins.top);
    output += L",";
    output += std::to_wstring(margins.right);
    output += L",";
    output += std::to_wstring(margins.bottom);
    output += L"\n--- Page 1 ---\n";
    output += text;
    if (!output.empty() && output.back() != L'\n') {
        output += L"\n";
    }
    return output;
}

static int ThousandthsFromPoints(CGFloat points)
{
    return static_cast<int>(std::lround((points * 1000.0) / 72.0));
}

static CGFloat PointsFromThousandths(int thousandths)
{
    return static_cast<CGFloat>((static_cast<double>(thousandths) * 72.0) / 1000.0);
}

@interface ClassicNotepadMacDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate, NSTextViewDelegate, NSTextStorageDelegate, NSMenuItemValidation, MacLargeFileViewDelegate>
@property(nonatomic, strong) NSWindow* window;
@property(nonatomic, strong) NSTextView* textView;
@property(nonatomic, strong) NSScrollView* scrollView;
@property(nonatomic, assign) MacLargeFileView* largeFileView;
@property(nonatomic, strong) NSTextField* statusField;
- (instancetype)initWithInitialPath:(const std::wstring&)initialPath automationMode:(BOOL)automationMode automationVisible:(BOOL)automationVisible;
- (void)createMenus;
- (void)createWindow;
- (void)openInitialPath;
- (BOOL)loadPath:(const std::wstring&)path;
- (BOOL)loadPath:(const std::wstring&)path error:(std::wstring&)error;
- (BOOL)saveAsPath:(const std::wstring&)path errorMessage:(std::wstring&)errorMessage;
- (void)setWordWrap:(bool)enabled;
- (BOOL)largeFileMode;
- (void)updateWindowTitle;
- (void)newDocument:(id)sender;
- (void)openDocument:(id)sender;
- (void)saveDocument:(id)sender;
- (void)saveDocumentAs:(id)sender;
- (void)pageSetupDocument:(id)sender;
- (void)printDocument:(id)sender;
- (void)exitApplication:(id)sender;
- (BOOL)save;
- (BOOL)saveAs;
- (BOOL)confirmContinueAfterDirtyDocument;
- (DirtyPromptResult)showDirtyPrompt;
- (BOOL)confirmCreateMissingPath:(const std::wstring&)path;
- (void)resetUntitledDocument;
- (void)setEditorText:(const std::wstring&)text markModified:(BOOL)modified;
- (void)insertTimeDate:(id)sender;
- (BOOL)insertTextAtSelection:(const std::wstring&)text;
- (void)undo:(id)sender;
- (void)redo:(id)sender;
- (void)findText:(id)sender;
- (void)findNextText:(id)sender;
- (void)replaceText:(id)sender;
- (void)goToLine:(id)sender;
- (void)toggleWordWrap:(id)sender;
- (void)chooseFont:(id)sender;
- (void)toggleStatusBar:(id)sender;
- (void)setAppearanceSystem:(id)sender;
- (void)setAppearanceLight:(id)sender;
- (void)setAppearanceDark:(id)sender;
- (void)updateStatusText;
- (bool)wordWrapEnabled;
- (bool)statusBarVisible;
- (std::wstring)fontDescription;
- (classic_notepad::macos::MacAutomationPageMargins)pageMargins;
- (void)setPageMarginsForAutomation:(const classic_notepad::macos::MacAutomationPageMargins&)margins;
- (bool)goToLineNumber:(long long)lineNumber errorMessage:(std::wstring&)errorMessage;
- (void)syncPageMarginsFromPrintInfo;
- (void)syncPrintInfoFromPageMargins;
- (classic_notepad::macos::MacSpellingConfiguration)spellingConfiguration;
@end

@implementation ClassicNotepadMacDelegate {
    Document _document;
    std::wstring _initialPath;
    bool _automationMode;
    bool _automationVisible;
    bool _wordWrap;
    bool _statusBarVisible;
    bool _closingWindow;
    bool _installingText;
    NSUInteger _activeCaret;
    NSUInteger _readingAnchor;
    NSRect _readingViewport;
    NSString* _savedText;
    TextLocations _locations;
    TextLocation _totals;
    std::wstring _findText;
    bool _findMatchCase;
    bool _findWholeWord;
    bool _findForward;
    std::wstring _fontDescription;
    classic_notepad::macos::MacAutomationPageMargins _pageMargins;
    NSPrintInfo* _printInfo;
    classic_notepad::macos::MacAppearanceConfiguration _appearanceConfiguration;
    classic_notepad::macos::MacSpellingConfiguration _spellingConfiguration;
    classic_notepad::AppearanceTheme _appearanceTheme;
}

- (instancetype)initWithInitialPath:(const std::wstring&)initialPath automationMode:(BOOL)automationMode automationVisible:(BOOL)automationVisible
{
    self = [super init];
    if (self != nil) {
        _initialPath = initialPath;
        _document.ResetUntitled();
        _automationMode = automationMode;
        _automationVisible = automationVisible;
        _wordWrap = true;
        _readingAnchor = NSNotFound;
        _statusBarVisible = true;
        _fontDescription = L"Menlo 13";
        _findMatchCase = false;
        _findWholeWord = false;
        _findForward = true;
        _printInfo = [[NSPrintInfo sharedPrintInfo] copy];
        [self syncPageMarginsFromPrintInfo];
        _appearanceTheme = classic_notepad::macos::AppearanceThemeFromEnvironment();
    }
    return self;
}

- (void)applicationDidFinishLaunching:(NSNotification*)notification
{
    (void)notification;

    if ([NSWindow respondsToSelector:@selector(setAllowsAutomaticWindowTabbing:)]) {
        [NSWindow setAllowsAutomaticWindowTabbing:NO];
    }

    NSImage* appIcon = LoadApplicationIcon();
    if (appIcon != nil) {
        [NSApp setApplicationIconImage:appIcon];
    }

    _appearanceConfiguration = classic_notepad::macos::ApplyApplicationAppearance(NSApp, _appearanceTheme);

    [self createMenus];
    [self createWindow];

    if (!_initialPath.empty()) {
        if (_automationMode && !PathExists(_initialPath)) {
            _document.ResetNewFile(_initialPath);
            [self setEditorText:L"" markModified:NO];
        } else {
            [self openInitialPath];
        }
    }
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)sender
{
    (void)sender;
    return YES;
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender
{
    (void)sender;
    return (_closingWindow || [self confirmContinueAfterDirtyDocument]) ? NSTerminateNow : NSTerminateCancel;
}

- (BOOL)windowShouldClose:(id)sender
{
    (void)sender;
    _closingWindow = [self confirmContinueAfterDirtyDocument];
    return _closingWindow;
}

- (void)rememberSavedText
{
    [_savedText release];
    _savedText = [self.textView.string copy];
    [self.textView breakUndoCoalescing];
}

- (void)textStorage:(NSTextStorage*)storage didProcessEditing:(NSTextStorageEditActions)actions
    range:(NSRange)range changeInLength:(NSInteger)delta
{
    if (actions & NSTextStorageEditedCharacters) {
        _locations.Invalidate(range.location);
        _readingAnchor = NSNotFound;
    }
}

- (void)textDidChange:(NSNotification*)notification
{
    if (_installingText || [self largeFileMode]) return;
    [self refreshOrdinaryDocument];
}

// AppKit can finish an Undo group without a final textDidChange notification.
// Read the restored string once the undo manager has applied the whole edit.
- (void)refreshOrdinaryDocument
{
    NSString* text = self.textView.string;
    _totals = _locations.At(text, text.length);
    _document.SetModified(![text isEqualToString:_savedText ?: @""]);
    [self updateWindowTitle];
    [self updateStatusText];
}

- (void)textViewDidChangeSelection:(NSNotification*)notification
{
    if (_installingText || [self largeFileMode]) return;
    const NSRange range = self.textView.selectedRange;
    const NSRange old = [notification.userInfo[@"NSOldSelectedCharacterRange"] rangeValue];
    _activeCaret = range.length && NSMaxRange(range) == NSMaxRange(old) ? range.location : NSMaxRange(range);
    [self updateStatusText];
}

- (BOOL)textView:(NSTextView*)view shouldChangeTextInRange:(NSRange)range replacementString:(NSString*)text
{
    if (!IsScalarBoundary(view.string, range.location) || !IsScalarBoundary(view.string, NSMaxRange(range))) return NO;
    return !text || ValidEditorText(EditorUnits(text));
}

- (BOOL)application:(NSApplication*)application openFile:(NSString*)filename
{
    (void)application;
    if (!self.window) {
        _initialPath = WideFromNSString(filename);
        return YES;
    }
    if (![self confirmContinueAfterDirtyDocument]) {
        return NO;
    }

    return [self loadPath:WideFromNSString(filename)];
}

- (void)createMenus
{
    NSMenu* mainMenu = [[NSMenu alloc] initWithTitle:@""];

    NSMenuItem* appItem = [[NSMenuItem alloc] initWithTitle:@"" action:nil keyEquivalent:@""];
    [mainMenu addItem:appItem];
    NSMenu* appMenu = [[NSMenu alloc] initWithTitle:@"Classic Notepad"];
    [appItem setSubmenu:appMenu];
    NSMenuItem* aboutAppItem = [appMenu addItemWithTitle:@"About Classic Notepad" action:@selector(showAbout:) keyEquivalent:@""];
    [aboutAppItem setTarget:self];
    [aboutAppItem setImage:LoadMenuIcon()];
    [appMenu addItem:[NSMenuItem separatorItem]];
    NSMenuItem* quitItem = [appMenu addItemWithTitle:@"Quit Classic Notepad" action:@selector(exitApplication:) keyEquivalent:@"q"];
    [quitItem setTarget:self];

    NSMenuItem* fileItem = [[NSMenuItem alloc] initWithTitle:@"File" action:nil keyEquivalent:@""];
    [mainMenu addItem:fileItem];
    NSMenu* fileMenu = [[NSMenu alloc] initWithTitle:@"File"];
    [fileItem setSubmenu:fileMenu];
    NSMenuItem* newItem = [fileMenu addItemWithTitle:@"New" action:@selector(newDocument:) keyEquivalent:@"n"];
    [newItem setTarget:self];
    NSMenuItem* openItem = [fileMenu addItemWithTitle:@"Open..." action:@selector(openDocument:) keyEquivalent:@"o"];
    [openItem setTarget:self];
    NSMenuItem* saveItem = [fileMenu addItemWithTitle:@"Save" action:@selector(saveDocument:) keyEquivalent:@"s"];
    [saveItem setTarget:self];
    NSMenuItem* saveAsItem = [fileMenu addItemWithTitle:@"Save As..." action:@selector(saveDocumentAs:) keyEquivalent:@"S"];
    [saveAsItem setTarget:self];
    [saveAsItem setKeyEquivalentModifierMask:NSEventModifierFlagCommand | NSEventModifierFlagShift];
    [fileMenu addItem:[NSMenuItem separatorItem]];
    NSMenuItem* pageSetupItem = [fileMenu addItemWithTitle:@"Page Setup..." action:@selector(pageSetupDocument:) keyEquivalent:@""];
    [pageSetupItem setTarget:self];
    NSMenuItem* printItem = [fileMenu addItemWithTitle:@"Print..." action:@selector(printDocument:) keyEquivalent:@"p"];
    [printItem setTarget:self];

    NSMenuItem* editItem = [[NSMenuItem alloc] initWithTitle:@"Edit" action:nil keyEquivalent:@""];
    [mainMenu addItem:editItem];
    NSMenu* editMenu = [[NSMenu alloc] initWithTitle:@"Edit"];
    [editItem setSubmenu:editMenu];
    NSMenuItem* undoItem = [editMenu addItemWithTitle:@"Undo" action:@selector(undo:) keyEquivalent:@"z"];
    [undoItem setTarget:self];
    NSMenuItem* redoItem = [editMenu addItemWithTitle:@"Redo" action:@selector(redo:) keyEquivalent:@"Z"];
    [redoItem setTarget:self];
    [editMenu addItem:[NSMenuItem separatorItem]];
    [editMenu addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
    [editMenu addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
    [editMenu addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
    [editMenu addItemWithTitle:@"Delete" action:@selector(delete:) keyEquivalent:@""];
    [editMenu addItem:[NSMenuItem separatorItem]];
    NSMenuItem* findItem = [editMenu addItemWithTitle:@"Find..." action:@selector(findText:) keyEquivalent:@"f"];
    [findItem setTarget:self];
    NSMenuItem* findNextItem = [editMenu addItemWithTitle:@"Find Next" action:@selector(findNextText:) keyEquivalent:@"g"];
    [findNextItem setTarget:self];
    NSMenuItem* replaceItem = [editMenu addItemWithTitle:@"Replace..." action:@selector(replaceText:) keyEquivalent:@"h"];
    [replaceItem setTarget:self];
    NSMenuItem* goToItem = [editMenu addItemWithTitle:@"Go To..." action:@selector(goToLine:) keyEquivalent:@"l"];
    [goToItem setTarget:self];
    [editMenu addItem:[NSMenuItem separatorItem]];
    [editMenu addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
    NSMenuItem* timeDateItem = [editMenu addItemWithTitle:@"Time/Date" action:@selector(insertTimeDate:) keyEquivalent:@""];
    [timeDateItem setTarget:self];

    NSMenuItem* formatItem = [[NSMenuItem alloc] initWithTitle:@"Format" action:nil keyEquivalent:@""];
    [mainMenu addItem:formatItem];
    NSMenu* formatMenu = [[NSMenu alloc] initWithTitle:@"Format"];
    [formatItem setSubmenu:formatMenu];
    NSMenuItem* wordWrapItem = [formatMenu addItemWithTitle:@"Word Wrap" action:@selector(toggleWordWrap:) keyEquivalent:@""];
    [wordWrapItem setTarget:self];
    NSMenuItem* fontItem = [formatMenu addItemWithTitle:@"Font..." action:@selector(chooseFont:) keyEquivalent:@""];
    [fontItem setTarget:self];

    NSMenuItem* viewItem = [[NSMenuItem alloc] initWithTitle:@"View" action:nil keyEquivalent:@""];
    [mainMenu addItem:viewItem];
    NSMenu* viewMenu = [[NSMenu alloc] initWithTitle:@"View"];
    [viewItem setSubmenu:viewMenu];
    NSMenuItem* statusItem = [viewMenu addItemWithTitle:@"Status Bar" action:@selector(toggleStatusBar:) keyEquivalent:@""];
    [statusItem setTarget:self];
    NSMenu* appearanceMenu = [[NSMenu alloc] initWithTitle:@"Appearance"];
    NSMenuItem* appearanceItem = [[NSMenuItem alloc] initWithTitle:@"Appearance" action:nil keyEquivalent:@""];
    [appearanceItem setSubmenu:appearanceMenu];
    [viewMenu addItem:appearanceItem];
    NSMenuItem* systemAppearanceItem = [appearanceMenu addItemWithTitle:@"System" action:@selector(setAppearanceSystem:) keyEquivalent:@""];
    [systemAppearanceItem setTarget:self];
    NSMenuItem* lightAppearanceItem = [appearanceMenu addItemWithTitle:@"Light" action:@selector(setAppearanceLight:) keyEquivalent:@""];
    [lightAppearanceItem setTarget:self];
    NSMenuItem* darkAppearanceItem = [appearanceMenu addItemWithTitle:@"Dark" action:@selector(setAppearanceDark:) keyEquivalent:@""];
    [darkAppearanceItem setTarget:self];

    NSMenuItem* helpItem = [[NSMenuItem alloc] initWithTitle:@"Help" action:nil keyEquivalent:@""];
    [mainMenu addItem:helpItem];
    NSMenu* helpMenu = [[NSMenu alloc] initWithTitle:@"Help"];
    [helpItem setSubmenu:helpMenu];
    NSMenuItem* aboutHelpItem = [helpMenu addItemWithTitle:@"About Classic Notepad" action:@selector(showAbout:) keyEquivalent:@""];
    [aboutHelpItem setTarget:self];
    [aboutHelpItem setImage:LoadMenuIcon()];

    [NSApp setMainMenu:mainMenu];
}

- (BOOL)validateMenuItem:(NSMenuItem*)menuItem
{
    if ([MacLargeFileView operationInProgress]) return NO;
    const SEL action = [menuItem action];
    if (action == @selector(toggleWordWrap:)) {
        [menuItem setState:_wordWrap ? NSControlStateValueOn : NSControlStateValueOff];
        return YES;
    }
    if (action == @selector(toggleStatusBar:)) {
        [menuItem setState:_statusBarVisible ? NSControlStateValueOn : NSControlStateValueOff];
        return YES;
    }
    if (action == @selector(pageSetupDocument:) || action == @selector(printDocument:)) {
        return !_automationMode && ![self largeFileMode];
    }
    if (action == @selector(undo:)) {
        if ([self largeFileMode]) return [self.largeFileView canUndo];
        return [[self.textView undoManager] canUndo];
    }
    if (action == @selector(redo:)) {
        return ![self largeFileMode] && [[self.textView undoManager] canRedo];
    }
    if (action == @selector(setAppearanceSystem:)) {
        [menuItem setState:_appearanceTheme == classic_notepad::AppearanceTheme::System ? NSControlStateValueOn : NSControlStateValueOff];
        return YES;
    }
    if (action == @selector(setAppearanceLight:)) {
        [menuItem setState:_appearanceTheme == classic_notepad::AppearanceTheme::Light ? NSControlStateValueOn : NSControlStateValueOff];
        return YES;
    }
    if (action == @selector(setAppearanceDark:)) {
        [menuItem setState:_appearanceTheme == classic_notepad::AppearanceTheme::Dark ? NSControlStateValueOn : NSControlStateValueOff];
        return YES;
    }
    return YES;
}

- (void)createWindow
{
    NSRect frame = NSMakeRect(0, 0, kInitialWindowWidth, kInitialWindowHeight);
    self.window = [[NSWindow alloc]
        initWithContentRect:frame
        styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable |
                   NSWindowStyleMaskResizable)
        backing:NSBackingStoreBuffered
        defer:NO];

    [self.window setDelegate:self];
    [self.window center];
    ConfigureStandardWindowControls(self.window);

    NSView* contentView = [self.window contentView];
    const CGFloat statusHeight = 24.0;
    NSRect contentBounds = [contentView bounds];
    self.scrollView = [[NSScrollView alloc] initWithFrame:NSMakeRect(
        0,
        statusHeight,
        contentBounds.size.width,
        contentBounds.size.height - statusHeight)];
    [self.scrollView setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
    [self.scrollView setBorderType:NSNoBorder];
    [self.scrollView setHasVerticalScroller:YES];
    [self.scrollView setHasHorizontalScroller:!_wordWrap];
    [self.scrollView setAutohidesScrollers:NO];

    NSSize contentSize = [self.scrollView contentSize];
    self.textView = [[NSTextView alloc] initWithFrame:NSMakeRect(0, 0, contentSize.width, contentSize.height)];
    [self.textView setDelegate:self];
    self.textView.textStorage.delegate = self;
    [self.textView setMinSize:NSMakeSize(0.0, contentSize.height)];
    [self.textView setMaxSize:NSMakeSize(CGFLOAT_MAX, CGFLOAT_MAX)];
    [self.textView setVerticallyResizable:YES];
    [self.textView setHorizontallyResizable:YES];
    [self.textView setAutoresizingMask:NSViewWidthSizable];
    [[self.textView textContainer] setContainerSize:NSMakeSize(CGFLOAT_MAX, CGFLOAT_MAX)];
    [[self.textView textContainer] setWidthTracksTextView:NO];
    [self.textView setRichText:NO];
    [self.textView setImportsGraphics:NO];
    [self.textView setAllowsUndo:YES];
    [self.textView setUsesFindBar:YES];
    [self.textView setFont:[NSFont userFixedPitchFontOfSize:13.0]];

    classic_notepad::macos::ConfigurePlainTextViewAppearance(self.textView);
    _spellingConfiguration = classic_notepad::macos::ConfigureTextViewSpelling(self.textView);
    _appearanceConfiguration = classic_notepad::macos::ApplyWindowAppearance(self.window, _appearanceTheme);

    [self.scrollView setDocumentView:self.textView];
    [contentView addSubview:self.scrollView];

    self.statusField = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, contentBounds.size.width, statusHeight)];
    [self.statusField setAutoresizingMask:NSViewWidthSizable | NSViewMaxYMargin];
    [self.statusField setEditable:NO];
    [self.statusField setSelectable:NO];
    [self.statusField setBezeled:NO];
    [self.statusField setDrawsBackground:YES];
    [self.statusField setBackgroundColor:[NSColor windowBackgroundColor]];
    [self.statusField setTextColor:[NSColor labelColor]];
    [self.statusField setFont:[NSFont systemFontOfSize:12.0]];
    [contentView addSubview:self.statusField];

    [self rememberSavedText];
    [self setWordWrap:_wordWrap];
    [self setStatusBarVisible:_statusBarVisible];
    [self updateWindowTitle];
    [self updateStatusText];
    if (!_automationMode || _automationVisible) {
        [self.window makeKeyAndOrderFront:nil];
        [self.window makeFirstResponder:self.textView];
    }
}

- (void)openInitialPath
{
    if (PathExists(_initialPath)) {
        [self loadPath:_initialPath];
        return;
    }

    if ([self confirmCreateMissingPath:_initialPath]) {
        _document.ResetNewFile(_initialPath);
        [self setEditorText:L"" markModified:NO];
    }
}

- (BOOL)loadPath:(const std::wstring&)path
{
    std::wstring error;
    if ([self loadPath:path error:error]) return YES;
    if (!_automationMode && !error.empty()) ShowError(self.window, NSStringFromWide(error));
    return NO;
}

- (void)installEditor:(MacLargeFileView*)view
{
    MacLargeFileView* previous = self.largeFileView;
    previous.changeDelegate = nil;
    self.largeFileView = view;
    NSView* editor = view ? (NSView*)view : self.textView;
    if (self.scrollView.documentView != editor) {
        self.scrollView.findBarVisible = NO;
        [self.scrollView setDocumentView:editor];
    }
    [previous closeDocument];
    [previous release];
    [self setWordWrap:_wordWrap];
    [self.scrollView.contentView scrollToPoint:NSZeroPoint];
    [self.window makeFirstResponder:editor];
    [editor setNeedsDisplay:YES];
}

- (BOOL)loadPath:(const std::wstring&)path error:(std::wstring&)error
{
    std::uint64_t size = 0;
    const bool large = [MacLargeFileView shouldUseForPath:path size:size error:error];
    if (!error.empty()) return NO;
    Document::StagedLoad staged;
    if (!large && !_document.PrepareLoad(path, staged, error)) return NO;
    if (large || staged.NeedsLongLineEditor()) {
        // Release the decoded probe before building the private mapped snapshot.
        // Neither editor is replaced until the candidate has validated.
        staged = {};
        const NSSize bounds = self.scrollView.contentSize;
        MacLargeFileView* view = [[MacLargeFileView alloc] initWithFrame:NSMakeRect(0, 0, bounds.width, bounds.height)];
        if (![view openPath:path error:error]) {
            [view release];
            return NO;
        }
        auto metadata = [view metadata];
        [view setEditorFont:self.textView.font];
        [view setWordWrapEnabled:_wordWrap];
        view.spellingEnabled = _spellingConfiguration.capability == classic_notepad::SpellCapability::Available;
        _document.CommitReadOnlyLargeFile(std::move(metadata));
        [[self.textView undoManager] removeAllActions];
        [self installEditor:view];
        view.changeDelegate = self;
        [self.textView setString:@""];
        [_savedText release];
        _savedText = nil;
        [self updateWindowTitle];
        [self updateStatusText];
        [view markFirstUsable];
        if (self.window.visible) [view displayIfNeeded];
        return YES;
    }
    NSString* text = NSStringFromWide(staged.editorText);
    if (!text) {
        error = L"The document could not be converted to Unicode.";
        return NO;
    }
    _document.CommitLoad(std::move(staged));
    [self installEditor:nil];
    [self installText:text markModified:NO];
    return YES;
}

- (BOOL)largeFileMode
{
    return self.largeFileView != nil;
}

- (void)largeFileViewDidChange:(MacLargeFileView*)view
{
    if (view != self.largeFileView) return;
    [self updateWindowTitle];
    [self updateStatusText];
}

- (void)updateWindowTitle
{
    if ([self largeFileMode]) _document.SetModified([self.largeFileView isModified]);
    [self.window setTitle:WindowTitle(_document)];
    [self.window setDocumentEdited:_document.IsModified()];
}

- (void)newDocument:(id)sender
{
    (void)sender;
    if (![self confirmContinueAfterDirtyDocument]) {
        return;
    }

    [self resetUntitledDocument];
}

- (void)openDocument:(id)sender
{
    (void)sender;
    if (![self confirmContinueAfterDirtyDocument]) {
        return;
    }

    NSOpenPanel* panel = [NSOpenPanel openPanel];
    [panel setCanChooseFiles:YES];
    [panel setCanChooseDirectories:NO];
    [panel setAllowsMultipleSelection:NO];

    if ([panel runModal] != NSModalResponseOK) {
        return;
    }

    [self loadPath:PathFromUrl([panel URL])];
}

- (void)saveDocument:(id)sender
{
    (void)sender;
    [self save];
}

- (void)saveDocumentAs:(id)sender
{
    (void)sender;
    [self saveAs];
}

- (void)pageSetupDocument:(id)sender
{
    (void)sender;
    if (_automationMode || [self largeFileMode]) {
        return;
    }

    NSPageLayout* pageLayout = [NSPageLayout pageLayout];
    const NSInteger result = [pageLayout runModalWithPrintInfo:_printInfo];
    if (result == NSModalResponseOK) {
        [self syncPageMarginsFromPrintInfo];
    }
}

- (void)printDocument:(id)sender
{
    (void)sender;
    if (_automationMode || [self largeFileMode]) {
        return;
    }

    NSPrintOperation* operation = [NSPrintOperation printOperationWithView:self.textView printInfo:_printInfo];
    [operation setJobTitle:@"Classic Notepad"];
    [operation runOperationModalForWindow:self.window
                                 delegate:nil
                           didRunSelector:nil
                              contextInfo:nil];
    [self syncPageMarginsFromPrintInfo];
}

- (void)exitApplication:(id)sender
{
    (void)sender;
    [NSApp terminate:self];
}

- (void)showAbout:(id)sender
{
    (void)sender;

    NSAlert* alert = [[[NSAlert alloc] init] autorelease];
    [alert setAlertStyle:NSAlertStyleInformational];
    [alert setMessageText:@"Classic Notepad"];

    std::wstring text = CLASSIC_NOTEPAD_VERSION_DISPLAY_W;
    text += L"\n\n";
    text += L"Native AppKit build with classic menus, local files, find/replace, Go To, word wrap, font selection, status metadata, page setup, and printing.";
    text += L"\n\n";
    text += L"No tabs, cloud features, telemetry, or modern editor extras.";
    [alert setInformativeText:NSStringFromWide(text)];

    NSImage* icon = LoadApplicationIcon();
    if (icon == nil) {
        icon = [NSApp applicationIconImage];
    }
    if (icon != nil) {
        [alert setIcon:icon];
    }

    [alert addButtonWithTitle:@"OK"];
    [alert runModal];
}

- (BOOL)save
{
    if (!_document.HasPath()) return [self saveAs];
    std::wstring error;
    if ([self saveAsPath:_document.Path() errorMessage:error]) return YES;
    if (!_automationMode && !error.empty()) ShowError(self.window, NSStringFromWide(error));
    return NO;
}

- (BOOL)saveAs
{
    NSSavePanel* panel = [NSSavePanel savePanel];
    [panel setCanCreateDirectories:YES];
    [panel setNameFieldStringValue:NSStringFromWide(_document.DisplayName())];
    if ([panel runModal] != NSModalResponseOK) return NO;
    std::wstring error;
    if ([self saveAsPath:PathFromUrl(panel.URL) errorMessage:error]) return YES;
    if (!error.empty()) ShowError(self.window, NSStringFromWide(error));
    return NO;
}

- (BOOL)saveAsPath:(const std::wstring&)path errorMessage:(std::wstring&)error
{
    if (path.empty()) { error = L"No file path has been selected."; return NO; }
    if ([self largeFileMode]) {
        std::wstring destination = path;
        if (![self.largeFileView saveToPath:destination error:error]) return NO;
        _document.AdoptLargeFileSaveAs(std::move(destination));
    } else {
        const auto text = EditorTextFromTextView(self.textView);
        if ((text.empty() && self.textView.string.length) || !ValidEditorText(text)) {
            error = L"The document contains invalid Unicode or an embedded NUL.";
            return NO;
        }
        if (!_document.SaveAs(path, text, error)) return NO;
        [self rememberSavedText];
    }
    [self updateWindowTitle];
    [self updateStatusText];
    return YES;
}

- (BOOL)confirmContinueAfterDirtyDocument
{
    if ([MacLargeFileView operationInProgress]) return NO;
    if (!_document.IsModified()) {
        return YES;
    }

    switch ([self showDirtyPrompt]) {
    case DirtyPromptResult::Save:
        return [self save];
    case DirtyPromptResult::DontSave:
        return YES;
    case DirtyPromptResult::Cancel:
    default:
        return NO;
    }
}

- (DirtyPromptResult)showDirtyPrompt
{
    NSAlert* alert = [[[NSAlert alloc] init] autorelease];
    [alert setAlertStyle:NSAlertStyleWarning];
    [alert setMessageText:[NSString stringWithFormat:@"Do you want to save changes to %@?", NSStringFromWide(_document.DisplayName())]];
    [alert setInformativeText:@"Your changes will be lost if you don't save them."];
    [alert addButtonWithTitle:@"Save"];
    [alert addButtonWithTitle:@"Don't Save"];
    [alert addButtonWithTitle:@"Cancel"];

    const NSModalResponse response = [alert runModal];
    if (response == NSAlertFirstButtonReturn) {
        return DirtyPromptResult::Save;
    }
    if (response == NSAlertSecondButtonReturn) {
        return DirtyPromptResult::DontSave;
    }
    return DirtyPromptResult::Cancel;
}

- (BOOL)confirmCreateMissingPath:(const std::wstring&)path
{
    NSAlert* alert = [[[NSAlert alloc] init] autorelease];
    [alert setAlertStyle:NSAlertStyleWarning];
    [alert setMessageText:@"File not found"];
    [alert setInformativeText:[NSString stringWithFormat:@"Cannot find %@. Do you want to create a new file?", NSStringFromWide(path)]];
    [alert addButtonWithTitle:@"Create"];
    [alert addButtonWithTitle:@"Cancel"];
    return [alert runModal] == NSAlertFirstButtonReturn;
}

- (void)resetUntitledDocument
{
    _document.ResetUntitled();
    [self installEditor:nil];
    [self setEditorText:L"" markModified:NO];
}

- (void)installText:(NSString*)text markModified:(BOOL)modified
{
    _installingText = true;
    _locations.Invalidate(0);
    [self.textView setString:text];
    [self.textView setSelectedRange:NSMakeRange(0, 0)];
    [[self.textView undoManager] removeAllActions];
    _activeCaret = 0;
    _totals = _locations.At(text, text.length);
    if (!modified) [self rememberSavedText];
    _document.SetModified(modified);
    _installingText = false;
    [self updateWindowTitle];
    [self updateStatusText];
}

- (void)setEditorText:(const std::wstring&)text markModified:(BOOL)modified
{
    [self installText:StringFromUnits(EditorUnits(text)) markModified:modified];
}

- (void)insertTimeDate:(id)sender
{
    (void)sender;
    if (![self insertTextAtSelection:[self buildTimeDateText]]) NSBeep();
}

- (void)undo:(id)sender
{
    (void)sender;
    if ([self largeFileMode]) {
        [self.largeFileView undo:nil];
        return;
    }
    NSUndoManager* undoManager = [self.textView undoManager];
    if ([undoManager canUndo]) {
        [undoManager undo];
        [self refreshOrdinaryDocument];
    }
}

- (void)redo:(id)sender
{
    (void)sender;
    if ([self largeFileMode]) return;
    NSUndoManager* undoManager = [self.textView undoManager];
    if ([undoManager canRedo]) {
        [undoManager redo];
        [self refreshOrdinaryDocument];
    }
}

- (void)performFinderAction:(NSTextFinderAction)action
{
    NSMenuItem* actionItem = [[[NSMenuItem alloc] initWithTitle:@"" action:@selector(performTextFinderAction:) keyEquivalent:@""] autorelease];
    [actionItem setTag:static_cast<NSInteger>(action)];
    [self.window makeFirstResponder:self.textView];
    [self.textView performTextFinderAction:actionItem];
}

- (void)findText:(id)sender
{
    (void)sender;
    if ([self largeFileMode]) {
        NSAlert* alert = [[[NSAlert alloc] init] autorelease];
        [alert setMessageText:@"Find"];
        NSView* accessory=[[NSView alloc] initWithFrame:NSMakeRect(0,0,300,82)];
        NSTextField* input = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 56, 300, 24)];
        NSButton* match=[[NSButton alloc] initWithFrame:NSMakeRect(0,28,120,22)];[match setButtonType:NSButtonTypeSwitch];[match setTitle:@"Match case"];[match setState:_findMatchCase?NSControlStateValueOn:NSControlStateValueOff];
        NSButton* whole=[[NSButton alloc] initWithFrame:NSMakeRect(130,28,120,22)];[whole setButtonType:NSButtonTypeSwitch];[whole setTitle:@"Whole word"];[whole setState:_findWholeWord?NSControlStateValueOn:NSControlStateValueOff];
        NSPopUpButton* direction=[[NSPopUpButton alloc] initWithFrame:NSMakeRect(0,0,120,24) pullsDown:NO];[direction addItemsWithTitles:@[@"Forward",@"Backward"]];[direction selectItemAtIndex:_findForward?0:1];
        [accessory addSubview:input];[accessory addSubview:match];[accessory addSubview:whole];[accessory addSubview:direction];
        [alert setAccessoryView:accessory]; [alert addButtonWithTitle:@"Find Next"]; [alert addButtonWithTitle:@"Cancel"];
        if ([alert runModal] == NSAlertFirstButtonReturn) {
            _findText = WideFromNSString(input.stringValue);_findMatchCase=match.state==NSControlStateValueOn;_findWholeWord=whole.state==NSControlStateValueOn;_findForward=direction.indexOfSelectedItem==0;std::wstring error;
            if (![self.largeFileView findText:_findText matchCase:_findMatchCase wholeWord:_findWholeWord forward:_findForward error:error] && !error.empty()) ShowError(self.window, NSStringFromWide(error));
        }
        [self.window makeFirstResponder:self.largeFileView];
        return;
    }
    [self performFinderAction:NSTextFinderActionShowFindInterface];
}

- (void)findNextText:(id)sender
{
    (void)sender;
    if ([self largeFileMode]) { std::wstring error; if (!_findText.empty()) [self.largeFileView findText:_findText matchCase:_findMatchCase wholeWord:_findWholeWord forward:_findForward error:error]; return; }
    [self performFinderAction:NSTextFinderActionNextMatch];
}

- (void)replaceText:(id)sender
{
    (void)sender;
    if ([self largeFileMode]) {
        NSAlert* alert=[[NSAlert alloc] init];[alert setMessageText:@"Replace"];
        NSView* accessory=[[NSView alloc] initWithFrame:NSMakeRect(0,0,320,108)];
        NSTextField* find=[[NSTextField alloc] initWithFrame:NSMakeRect(0,82,320,24)];
        NSTextField* replacement=[[NSTextField alloc] initWithFrame:NSMakeRect(0,52,320,24)];
        NSButton* match=[[NSButton alloc] initWithFrame:NSMakeRect(0,24,120,22)];[match setButtonType:NSButtonTypeSwitch];[match setTitle:@"Match case"];
        NSButton* whole=[[NSButton alloc] initWithFrame:NSMakeRect(130,24,120,22)];[whole setButtonType:NSButtonTypeSwitch];[whole setTitle:@"Whole word"];
        [find setPlaceholderString:@"Find"];[replacement setPlaceholderString:@"Replace with"];
        [accessory addSubview:find];[accessory addSubview:replacement];[accessory addSubview:match];[accessory addSubview:whole];[alert setAccessoryView:accessory];
        [alert addButtonWithTitle:@"Replace"];[alert addButtonWithTitle:@"Replace All"];[alert addButtonWithTitle:@"Cancel"];
        const NSModalResponse response=[alert runModal];std::wstring error;
        const std::wstring needle=WideFromNSString(find.stringValue), value=WideFromNSString(replacement.stringValue);
        const BOOL matchCase=match.state==NSControlStateValueOn,wholeWord=whole.state==NSControlStateValueOn;
        if (response == NSAlertFirstButtonReturn) {
            if ([self.largeFileView selectionMatches:needle matchCase:matchCase wholeWord:wholeWord] ||
                [self.largeFileView findText:needle matchCase:matchCase wholeWord:wholeWord forward:YES error:error])
                [self.largeFileView replaceSelectionWithWideText:value error:error];
        }
        else if(response==NSAlertSecondButtonReturn)[self.largeFileView replaceAllText:needle replacement:value matchCase:matchCase wholeWord:wholeWord error:error];
        if(!error.empty())ShowError(self.window,NSStringFromWide(error));
        [self.window makeFirstResponder:self.largeFileView];return;
    }
    [self performFinderAction:NSTextFinderActionShowReplaceInterface];
}

- (void)goToLine:(id)sender
{
    (void)sender;
    const std::size_t lineCount = [self largeFileMode] ? [self.largeFileView lineCount] : _totals.line;
    const auto line = [self largeFileMode] ? [self.largeFileView caretLine] + 1 :
        _locations.At(self.textView.string, _activeCaret).line;

    NSAlert* alert = [[[NSAlert alloc] init] autorelease];
    [alert setMessageText:@"Go To Line"];
    [alert setInformativeText:[NSString stringWithFormat:@"Line number (1-%zu):", lineCount]];
    [alert addButtonWithTitle:@"Go To"];
    [alert addButtonWithTitle:@"Cancel"];

    NSTextField* input = [[[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 220, 24)] autorelease];
    [input setStringValue:[@(line) stringValue]];
    [alert setAccessoryView:input];
    [[alert window] setInitialFirstResponder:input];

    if ([alert runModal] != NSAlertFirstButtonReturn) {
        [self.window makeFirstResponder:self.scrollView.documentView];
        return;
    }

    NSScanner* scanner = [NSScanner scannerWithString:input.stringValue];
    long long lineNumber = 0;
    if (![scanner scanLongLong:&lineNumber] || !scanner.isAtEnd) lineNumber = 0;
    std::wstring errorMessage;
    if (![self goToLineNumber:lineNumber errorMessage:errorMessage]) {
        ShowError(self.window, NSStringFromWide(errorMessage));
    }
    [self.window makeFirstResponder:[self largeFileMode] ? (NSResponder*)self.largeFileView : (NSResponder*)self.textView];
}

- (void)toggleWordWrap:(id)sender
{
    (void)sender;
    [self setWordWrap:!_wordWrap];
}

- (void)chooseFont:(id)sender
{
    (void)sender;
    [[NSFontManager sharedFontManager] orderFrontFontPanel:self];
}

- (void)toggleStatusBar:(id)sender
{
    (void)sender;
    [self setStatusBarVisible:!_statusBarVisible];
}

- (void)setAppearanceSystem:(id)sender
{
    (void)sender;
    [self setAppearanceThemeForAutomation:classic_notepad::AppearanceTheme::System];
}

- (void)setAppearanceLight:(id)sender
{
    (void)sender;
    [self setAppearanceThemeForAutomation:classic_notepad::AppearanceTheme::Light];
}

- (void)setAppearanceDark:(id)sender
{
    (void)sender;
    [self setAppearanceThemeForAutomation:classic_notepad::AppearanceTheme::Dark];
}

- (void)updateStatusText
{
    if (self.statusField == nil || !_statusBarVisible) {
        return;
    }

    [self.statusField setStringValue:NSStringFromWide([self buildStatusText])];
}

- (std::wstring)getText
{
    if ([self largeFileMode]) return {};
    return EditorUnits(self.textView.string);
}

- (void)setTextForAutomation:(const std::wstring&)text
{
    [self setEditorText:text markModified:YES];
}

- (BOOL)insertTextAtSelection:(const std::wstring&)text
{
    if ([self largeFileMode]) {
        std::wstring error;
        return [self.largeFileView replaceSelectionWithWideText:text error:error];
    }
    auto units = EditorUnits(text);
    if (!ValidEditorText(units)) return NO;
    [self.textView breakUndoCoalescing];
    [self.textView insertText:StringFromUnits(units) replacementRange:self.textView.selectedRange];
    [self.textView breakUndoCoalescing];
    return YES;
}

- (classic_notepad::macos::MacAutomationSelection)getSelectionForAutomation
{
    if ([self largeFileMode]) return {static_cast<std::size_t>([self.largeFileView selectionStart]), static_cast<std::size_t>([self.largeFileView selectionEnd])};
    const NSRange range = [self.textView selectedRange];
    return {static_cast<std::size_t>(range.location), static_cast<std::size_t>(range.location + range.length)};
}

- (BOOL)setSelectionStart:(std::size_t)start end:(std::size_t)end
{
    if ([self largeFileMode]) {
        std::wstring error;
        return [self.largeFileView setSelectionStart:start end:end error:error];
    }
    NSString* text = self.textView.string;
    if (!IsScalarBoundary(text, start) || !IsScalarBoundary(text, end)) return NO;
    const NSRange range = NSMakeRange(std::min(start, end), std::max(start, end) - std::min(start, end));
    [self.textView setSelectedRange:range];
    [self.textView scrollRangeToVisible:range];
    _activeCaret = end;
    [self updateStatusText];
    return YES;
}

- (void)deleteSelectionForAutomation
{
    const auto selection = [self getSelectionForAutomation];
    if (selection.start != selection.end) [self insertTextAtSelection:L""];
}

- (void)deleteForAutomation:(BOOL)backward
{
    if ([self largeFileMode]) {
        if (backward) [self.largeFileView deleteBackward:nil];
        else [self.largeFileView deleteForward:nil];
        return;
    }
    NSRange range = self.textView.selectedRange;
    if (range.length == 0) {
        const NSUInteger start = range.location > 2 ? range.location - 2 : 0;
        const auto units = EditorUnits([self.textView.string substringWithRange:
            NSMakeRange(start, std::min<NSUInteger>(4, self.textView.string.length - start))]);
        classic_notepad::TextUnitRange adjacent;
        if (!classic_notepad::CollapsedDeleteRange(units, range.location - start, backward, adjacent) ||
            adjacent.start == adjacent.end) return;
        range = NSMakeRange(start + adjacent.start, adjacent.end - adjacent.start);
    }
    [self.textView insertText:@"" replacementRange:range];
}

- (bool)findText:(const std::wstring&)needle matchCase:(bool)matchCase wholeWord:(bool)wholeWord searchDown:(bool)searchDown
{
    if (needle.empty()) return false;
    _findText = EditorUnits(needle);
    const auto before = [self getSelectionForAutomation];
    const auto edge = searchDown ? 0 : ([self largeFileMode] ? [self.largeFileView characterCount] : self.textView.string.length);
    [self setSelectionStart:edge end:edge];
    if ([self findStoredTextMatchCase:matchCase wholeWord:wholeWord searchDown:searchDown]) return true;
    [self setSelectionStart:before.start end:before.end];
    return false;
}

- (bool)findStoredTextMatchCase:(bool)matchCase wholeWord:(bool)wholeWord searchDown:(bool)searchDown
{
    if (_findText.empty()) return false;
    if ([self largeFileMode]) {
        std::wstring error;
        return [self.largeFileView findText:_findText matchCase:matchCase wholeWord:wholeWord forward:searchDown error:error];
    }
    const auto source = [self getText];
    const auto selection = [self getSelectionForAutomation];
    const auto limit = searchDown ? source.size() : selection.start;
    if (_findText.size() > limit) return false;
    auto position = searchDown ? selection.end : limit - _findText.size();
    while (position <= limit - _findText.size()) {
        if (classic_notepad::SearchTextMatchesAt(source, position, _findText, matchCase, wholeWord))
            return [self setSelectionStart:position end:position + _findText.size()];
        if (!searchDown && !position) break;
        if (searchDown) ++position; else --position;
    }
    return false;
}

- (bool)replaceText:(const std::wstring&)needle replacement:(const std::wstring&)replacement
    matchCase:(bool)matchCase wholeWord:(bool)wholeWord searchDown:(bool)searchDown
{
    const auto units = EditorUnits(needle);
    const auto selection = [self getSelectionForAutomation];
    const bool selected = [self largeFileMode] ?
        [self.largeFileView selectionMatches:units matchCase:matchCase wholeWord:wholeWord] :
        selection.end - selection.start == units.size() &&
        classic_notepad::SearchTextMatchesAt([self getText], selection.start, units, matchCase, wholeWord);
    if (!selected && ![self findText:units matchCase:matchCase wholeWord:wholeWord searchDown:searchDown]) return false;
    return [self insertTextAtSelection:replacement];
}

- (std::size_t)replaceAllText:(const std::wstring&)needle replacement:(const std::wstring&)replacement
    matchCase:(bool)matchCase wholeWord:(bool)wholeWord
{
    if (needle.empty()) return 0;
    if ([self largeFileMode]) {
        std::wstring error;
        return [self.largeFileView replaceAllText:needle replacement:replacement matchCase:matchCase wholeWord:wholeWord error:error];
    }
    const auto source = [self getText];
    const auto search = EditorUnits(needle);
    const auto value = EditorUnits(replacement);
    std::wstring result;
    std::size_t count = 0;
    for (std::size_t cursor = 0; cursor < source.size();) {
        if (classic_notepad::SearchTextMatchesAt(source, cursor, search, matchCase, wholeWord)) {
            result += value;
            cursor += search.size();
            ++count;
        } else result.push_back(source[cursor++]);
    }
    if (count) {
        [self.textView breakUndoCoalescing];
        [self.textView insertText:StringFromUnits(result) replacementRange:NSMakeRange(0, source.size())];
        [self.textView breakUndoCoalescing];
    }
    return count;
}

- (bool)goToLineNumber:(long long)lineNumber errorMessage:(std::wstring&)error
{
    const auto count = [self largeFileMode] ? [self.largeFileView lineCount] : _totals.line;
    if (lineNumber < 1 || static_cast<std::uint64_t>(lineNumber) > count) {
        error = L"Line number must be between 1 and " + std::to_wstring(count) + L".";
        return false;
    }
    if ([self largeFileMode]) return [self.largeFileView goToLine:lineNumber error:error];
    NSString* text = self.textView.string;
    NSUInteger position = 0;
    for (long long line = 1; line < lineNumber;) {
        const auto c = [text characterAtIndex:position++];
        if (c == '\r' && position < text.length && [text characterAtIndex:position] == '\n') ++position;
        if (c == '\r' || c == '\n') ++line;
    }
    return [self setSelectionStart:position end:position];
}

- (std::wstring)buildTimeDateText
{
    std::time_t now = std::time(nullptr);
    std::tm localTime{};
    localtime_r(&now, &localTime);
    wchar_t buffer[128]{};
    std::wcsftime(buffer, std::size(buffer), L"%H:%M %d/%m/%Y", &localTime);
    return buffer;
}

- (void)setWordWrap:(bool)enabled
{
    const bool toggled = enabled != _wordWrap;
    _wordWrap = enabled;
    if ([self largeFileMode]) {
        [self.scrollView setHasHorizontalScroller:!enabled];
        [self.largeFileView setWordWrapEnabled:enabled];
        [[NSApp mainMenu] update]; return;
    }
    NSTextView* view = self.textView;
    NSTextContainer* container = view.textContainer;
    NSLayoutManager* layout = view.layoutManager;
    const BOOL preserve = toggled && view.string.length;
    if (preserve && (_readingAnchor == NSNotFound || !NSEqualRects(_readingViewport, view.visibleRect))) {
        // A short unwrapped document may have fewer rows than the window.
        // Reuse the previous anchor until the user actually scrolls or edits.
        NSPoint point = view.visibleRect.origin;
        point.x += container.lineFragmentPadding + 1;
        point.y += 1;
        _readingAnchor = [layout characterIndexForPoint:point inTextContainer:container
            fractionOfDistanceBetweenInsertionPoints:nullptr];
    }
    if (enabled) {
        [self.textView setHorizontallyResizable:NO];
        [self.textView setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
        [container setContainerSize:NSMakeSize([[self.textView enclosingScrollView] contentSize].width, CGFLOAT_MAX)];
        [container setWidthTracksTextView:YES];
        [[self.textView enclosingScrollView] setHasHorizontalScroller:NO];
    } else {
        [self.textView setHorizontallyResizable:YES];
        [self.textView setAutoresizingMask:NSViewWidthSizable];
        [container setContainerSize:NSMakeSize(CGFLOAT_MAX, CGFLOAT_MAX)];
        [container setWidthTracksTextView:NO];
        [[self.textView enclosingScrollView] setHasHorizontalScroller:YES];
    }
    if (preserve && _readingAnchor < view.string.length) {
        [view scrollRangeToVisible:NSMakeRange(_readingAnchor, 0)];
        const auto glyph = [layout glyphIndexForCharacterAtIndex:_readingAnchor];
        const auto rect = [layout boundingRectForGlyphRange:NSMakeRange(glyph, 1) inTextContainer:container];
        [view scrollPoint:NSMakePoint(enabled ? 0 : std::max<CGFloat>(0, NSMinX(rect) - container.lineFragmentPadding),
            NSMinY(rect))];
        _readingViewport = view.visibleRect;
    }
    [[NSApp mainMenu] update];
}

- (void)setStatusBarVisible:(bool)visible
{
    _statusBarVisible = visible;
    if (self.statusField == nil) {
        return;
    }

    [self.statusField setHidden:!visible];
    if (visible) [self updateStatusText];
    NSScrollView* scrollView = self.scrollView;
    NSRect contentBounds = [[self.window contentView] bounds];
    const CGFloat statusHeight = visible ? 24.0 : 0.0;
    [scrollView setFrame:NSMakeRect(0, statusHeight, contentBounds.size.width, contentBounds.size.height - statusHeight)];
    [[NSApp mainMenu] update];
}

- (bool)setFontDescription:(const std::wstring&)font errorMessage:(std::wstring&)errorMessage
{
    (void)errorMessage;
    if (font.empty()) {
        errorMessage = L"Font description cannot be empty.";
        return false;
    }
    _fontDescription = font;
    NSString* name = NSStringFromWide(font);
    NSRange space = [name rangeOfString:@" " options:NSBackwardsSearch];
    CGFloat size = 13;
    if (space.location != NSNotFound) {
        const auto requested = [name substringFromIndex:NSMaxRange(space)].doubleValue;
        if (requested > 0 && std::isfinite(requested)) {
            size = std::clamp<CGFloat>(requested, 1, 512);
            name = [name substringToIndex:space.location];
        }
    }
    NSFont* selected = [NSFont fontWithName:name size:size] ?: [NSFont userFixedPitchFontOfSize:size];
    self.textView.font = selected;
    [self.largeFileView setEditorFont:selected];
    return true;
}

- (std::wstring)buildStatusText
{
    const bool mapped = [self largeFileMode];
    const auto location = mapped ? TextLocation{} :
        _locations.At(self.textView.string, std::min(_activeCaret, self.textView.string.length));
    const auto line = mapped ? [self.largeFileView caretLine] + 1 : location.line;
    const auto column = mapped ? [self.largeFileView caretColumn] + 1 : location.column;
    const auto count = mapped ? [self.largeFileView displayedCharacterCount] : _totals.characters;
    return L"Ln " + classic_notepad::FormatNumberWithSeparators(line) +
        L", Col " + classic_notepad::FormatNumberWithSeparators(column) + L" | " +
        classic_notepad::FormatCharacterCount(count) + L" | " +
        classic_notepad::FormatLineEnding(_document.LineEnding()) + L" | " +
        classic_notepad::FormatEncoding(_document.Encoding());
}

- (classic_notepad::macos::MacAutomationDocumentMetadata)getMetadataForAutomation
{
    classic_notepad::macos::MacAutomationDocumentMetadata metadata;
    metadata.path = _document.Path();
    metadata.displayName = _document.DisplayName();
    metadata.hasPath = _document.HasPath();
    metadata.encoding = classic_notepad::FormatEncoding(_document.Encoding());
    metadata.lineEnding = classic_notepad::FormatLineEnding(_document.LineEnding());
    metadata.saveLineEnding = classic_notepad::FormatLineEnding(_document.SaveLineEnding());
    return metadata;
}

- (bool)printToTestSink:(const std::wstring&)path errorMessage:(std::wstring&)errorMessage
{
    std::vector<std::uint8_t> bytes;
    if ([self largeFileMode]) {
        errorMessage = L"Printing is unavailable for large documents.";
        return false;
    }
    const std::wstring sinkText = BuildPrintSinkText(_fontDescription, _pageMargins, [self getText]);
    if (!classic_notepad::EncodeTextBytes(sinkText, classic_notepad::TextEncoding::Utf8NoBom, bytes, errorMessage)) {
        return false;
    }
    return classic_notepad::WriteFileBytesAtomically(path, bytes, errorMessage);
}

- (void)setAppearanceThemeForAutomation:(classic_notepad::AppearanceTheme)theme
{
    _appearanceTheme = theme;
    _appearanceConfiguration = classic_notepad::macos::ApplyApplicationAppearance(NSApp, _appearanceTheme);
    _appearanceConfiguration = classic_notepad::macos::ApplyWindowAppearance(self.window, _appearanceTheme);
    classic_notepad::macos::ConfigurePlainTextViewAppearance(self.textView);
    [[NSApp mainMenu] update];
}

- (classic_notepad::macos::MacAutomationAppearance)getAppearanceForAutomation
{
    classic_notepad::macos::MacAutomationAppearance appearance;
    appearance.theme = _appearanceTheme;
    appearance.darkMode = _appearanceConfiguration.darkMode;
    appearance.highContrast = false;
    appearance.effectiveAppearance = _appearanceConfiguration.darkMode ? L"dark" : L"light";
    return appearance;
}

- (std::vector<classic_notepad::macos::MacAutomationSpellingIssue>)checkSpellingText:(const std::wstring&)text
{
    std::vector<classic_notepad::macos::MacAutomationSpellingIssue> issues;
    if (_spellingConfiguration.capability != classic_notepad::SpellCapability::Available) {
        return issues;
    }

    NSString* string = StringFromUnits(EditorUnits(text));
    NSSpellChecker* checker = [NSSpellChecker sharedSpellChecker];
    NSInteger offset = 0;
    while (offset < static_cast<NSInteger>([string length])) {
        const NSRange range = [checker checkSpellingOfString:string startingAt:offset language:NSStringFromUtf8(_spellingConfiguration.languageCode) wrap:NO inSpellDocumentWithTag:0 wordCount:nil];
        if (range.location == NSNotFound) {
            break;
        }
        classic_notepad::macos::MacAutomationSpellingIssue issue;
        issue.start = range.location;
        issue.length = range.length;
        issue.action = L"flag";
        issues.push_back(issue);
        offset = static_cast<NSInteger>(range.location + std::max<NSUInteger>(range.length, 1));
    }
    return issues;
}

- (std::vector<std::wstring>)suggestSpellingForWord:(const std::wstring&)word limit:(std::size_t)limit
{
    std::vector<std::wstring> suggestions;
    if (_spellingConfiguration.capability != classic_notepad::SpellCapability::Available) {
        return suggestions;
    }

    NSArray<NSString*>* guesses = [[NSSpellChecker sharedSpellChecker]
        guessesForWordRange:NSMakeRange(0, [NSStringFromWide(word) length])
        inString:NSStringFromWide(word)
        language:NSStringFromUtf8(_spellingConfiguration.languageCode)
        inSpellDocumentWithTag:0];
    for (NSString* guess in guesses) {
        if (suggestions.size() >= limit) {
            break;
        }
        suggestions.push_back(WideFromNSString(guess));
    }
    return suggestions;
}

- (bool)wordWrapEnabled
{
    return _wordWrap;
}

- (bool)statusBarVisible
{
    return _statusBarVisible;
}

- (std::wstring)fontDescription
{
    return _fontDescription;
}

- (classic_notepad::macos::MacAutomationPageMargins)pageMargins
{
    return _pageMargins;
}

- (void)setPageMarginsForAutomation:(const classic_notepad::macos::MacAutomationPageMargins&)margins
{
    _pageMargins = margins;
    [self syncPrintInfoFromPageMargins];
}

- (void)syncPageMarginsFromPrintInfo
{
    if (_printInfo == nil) {
        return;
    }

    _pageMargins.left = ThousandthsFromPoints([_printInfo leftMargin]);
    _pageMargins.top = ThousandthsFromPoints([_printInfo topMargin]);
    _pageMargins.right = ThousandthsFromPoints([_printInfo rightMargin]);
    _pageMargins.bottom = ThousandthsFromPoints([_printInfo bottomMargin]);
}

- (void)syncPrintInfoFromPageMargins
{
    if (_printInfo == nil) {
        return;
    }

    [_printInfo setLeftMargin:PointsFromThousandths(_pageMargins.left)];
    [_printInfo setTopMargin:PointsFromThousandths(_pageMargins.top)];
    [_printInfo setRightMargin:PointsFromThousandths(_pageMargins.right)];
    [_printInfo setBottomMargin:PointsFromThousandths(_pageMargins.bottom)];
}

- (classic_notepad::macos::MacSpellingConfiguration)spellingConfiguration
{
    return _spellingConfiguration;
}

@end

class MacAutomationDelegateHost final : public classic_notepad::macos::MacAutomationHost {
public:
    explicit MacAutomationDelegateHost(ClassicNotepadMacDelegate* delegate)
        : delegate_(delegate)
    {
    }

    void PumpEvents() override
    {
        for (;;) {
            NSEvent* event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                                untilDate:[NSDate distantPast]
                                                   inMode:NSDefaultRunLoopMode
                                                  dequeue:YES];
            if (event == nil) {
                break;
            }
            [NSApp sendEvent:event];
        }
        [NSApp updateWindows];
    }

    void NewDocument() override { [delegate_ resetUntitledDocument]; }
    bool OpenFile(const std::wstring& path, std::wstring& errorMessage) override
    {
        return [delegate_ loadPath:path error:errorMessage] == YES;
    }
    bool Save(std::wstring& errorMessage) override
    {
        return [delegate_ saveAsPath:[delegate_ getMetadataForAutomation].path errorMessage:errorMessage];
    }
    bool SaveAs(const std::wstring& path, std::wstring& errorMessage) override
    {
        return [delegate_ saveAsPath:path errorMessage:errorMessage] == YES;
    }
    void SetText(const std::wstring& text) override { [delegate_ setTextForAutomation:text]; }
    bool InsertText(const std::wstring& text) override { return [delegate_ insertTextAtSelection:text]; }
    bool SelectedText(std::wstring& result, std::wstring& error) const override
    {
        if ([delegate_ largeFileMode]) result = [delegate_.largeFileView selectedWideText:error];
        else result = EditorUnits([delegate_.textView.string substringWithRange:delegate_.textView.selectedRange]);
        return error.empty();
    }
    std::wstring GetText() const override { return [delegate_ getText]; }
    std::wstring GetTitle() const override { return WideFromNSString([delegate_.window title]); }
    bool IsModified() const override { return [delegate_.window isDocumentEdited] == YES; }
    classic_notepad::macos::MacAutomationDocumentMetadata GetDocumentMetadata() const override
    {
        return [delegate_ getMetadataForAutomation];
    }
    std::wstring GetStatusText() const override { return [delegate_ buildStatusText]; }
    classic_notepad::macos::MacAutomationSelection GetSelection() const override
    {
        return [delegate_ getSelectionForAutomation];
    }
    bool SetSelection(std::size_t start, std::size_t end) override { return [delegate_ setSelectionStart:start end:end]; }
    void SelectAll() override { [delegate_.scrollView.documentView selectAll:nil]; }
    void Undo() override { [delegate_ undo:nil]; }
    void Redo() override { [delegate_ redo:nil]; }
    void ScrollVertical(int command, std::uint64_t track) override
    {
        [delegate_.largeFileView scrollVertical:command track:track];
    }
    void DeleteSelection() override { [delegate_ deleteSelectionForAutomation]; }
    void Delete(bool backward) override { [delegate_ deleteForAutomation:backward]; }
    bool Find(const std::wstring& text, bool matchCase, bool wholeWord, bool searchDown) override
    {
        return [delegate_ findText:text matchCase:matchCase wholeWord:wholeWord searchDown:searchDown];
    }
    bool FindNext(bool matchCase, bool wholeWord, bool searchDown) override
    {
        return [delegate_ findStoredTextMatchCase:matchCase wholeWord:wholeWord searchDown:searchDown];
    }
    bool Replace(
        const std::wstring& text,
        const std::wstring& replacement,
        bool matchCase,
        bool wholeWord,
        bool searchDown) override
    {
        return [delegate_ replaceText:text replacement:replacement matchCase:matchCase wholeWord:wholeWord searchDown:searchDown];
    }
    std::size_t ReplaceAll(const std::wstring& text, const std::wstring& replacement, bool matchCase, bool wholeWord) override
    {
        return [delegate_ replaceAllText:text replacement:replacement matchCase:matchCase wholeWord:wholeWord];
    }
    bool GoToLine(long long lineNumber, std::wstring& errorMessage) override
    {
        return [delegate_ goToLineNumber:lineNumber errorMessage:errorMessage];
    }
    void InsertTimeDate() override { [delegate_ insertTextAtSelection:[delegate_ buildTimeDateText]]; }
    void SetWordWrap(bool enabled) override { [delegate_ setWordWrap:enabled]; }
    bool GetWordWrap() const override { return [delegate_ wordWrapEnabled]; }
    void SetStatusBarVisible(bool visible) override { [delegate_ setStatusBarVisible:visible]; }
    bool GetStatusBarVisible() const override { return [delegate_ statusBarVisible]; }
    bool SetFont(const std::wstring& font, std::wstring& errorMessage) override
    {
        return [delegate_ setFontDescription:font errorMessage:errorMessage];
    }
    std::wstring GetFont() const override { return [delegate_ fontDescription]; }
    classic_notepad::macos::MacAutomationPageMargins GetPageMargins() const override { return [delegate_ pageMargins]; }
    bool SetPageMargins(const classic_notepad::macos::MacAutomationPageMargins& margins, std::wstring& errorMessage) override
    {
        (void)errorMessage;
        [delegate_ setPageMarginsForAutomation:margins];
        return true;
    }
    bool PrintToTestSink(const std::wstring& path, std::wstring& errorMessage) const override
    {
        return [delegate_ printToTestSink:path errorMessage:errorMessage];
    }
    classic_notepad::macos::MacAutomationAppearance GetAppearance() const override
    {
        return [delegate_ getAppearanceForAutomation];
    }
    void SetAppearanceTheme(classic_notepad::AppearanceTheme theme) override
    {
        [delegate_ setAppearanceThemeForAutomation:theme];
    }
    classic_notepad::SpellCapability SpellCheckCapability() const override { return [delegate_ spellingConfiguration].capability; }
    std::wstring SpellCheckLanguage() const override { return WideFromUtf8([delegate_ spellingConfiguration].languageCode); }
    std::vector<classic_notepad::macos::MacAutomationSpellingIssue> CheckSpelling(const std::wstring& text) const override
    {
        return [delegate_ checkSpellingText:text];
    }
    std::vector<std::wstring> SuggestSpelling(const std::wstring& word, std::size_t limit) const override
    {
        return [delegate_ suggestSpellingForWord:word limit:limit];
    }
    bool IgnoreSpelling(const std::wstring& word, std::wstring& errorMessage) override
    {
        (void)errorMessage;
        [[NSSpellChecker sharedSpellChecker] ignoreWord:NSStringFromWide(word) inSpellDocumentWithTag:0];
        return true;
    }
    bool AddSpelling(const std::wstring& word, bool dryRun, std::wstring& errorMessage) override
    {
        (void)errorMessage;
        if (!dryRun) {
            [[NSSpellChecker sharedSpellChecker] learnWord:NSStringFromWide(word)];
        }
        return true;
    }
    classic_notepad::macos::MacAutomationLargeFileState GetLargeFileState() const override
    {
        classic_notepad::macos::MacAutomationLargeFileState state;
        MacLargeFileView* view = delegate_.largeFileView;
        if (!view) return state;
        state.active = true;
        state.editable = view.isEncodingValid;
        state.indexingComplete = view.isIndexingComplete;
        state.encodingValid = view.isEncodingValid;
        state.modified = view.isModified;
        state.fileSize = view.fileSize;
        state.indexedBytes = view.indexedBytes;
        state.characterCount = view.characterCount;
        state.lineCount = view.lineCount;
        state.maximumLineColumns = view.maximumLineColumns;
        state.caret = view.caretPosition;
        state.selectionStart = view.selectionStart;
        state.selectionEnd = view.selectionEnd;
        state.topLine = view.topVisibleLine;
        state.wordWrap = view.wordWrapEnabled;
        state.viewportStart = view.viewportStart;
        state.viewportEnd = view.viewportEnd;
        state.decodedUnits = view.layoutDecodedUnits;
        state.measuredUnits = view.layoutMeasuredUnits;
        const auto mapping = view.verticalMapping;
        state.verticalRangeMaximum = mapping.RangeMaximum();
        state.verticalPage = mapping.Page();
        state.verticalPosition = view.verticalPosition;
        state.pieceCount = view.pieceCount;
        state.insertedBufferBytes = view.insertedBufferBytes;
        state.firstUsableMilliseconds = view.firstUsableMilliseconds;
        state.firstViewportPaintMilliseconds = view.firstViewportPaintMilliseconds;
        state.fullIndexMilliseconds = view.fullIndexMilliseconds;
        return state;
    }
    bool GetLargeFileRange(std::uint64_t start, std::uint64_t length, std::wstring& text,
        std::wstring& errorMessage) const override
    {
        if (!delegate_.largeFileView) {
            errorMessage = L"Large-file mode is not active.";
            return false;
        }
        if (length > 1024U * 1024U) {
            errorMessage = L"Automation large-file ranges are limited to 1 Mi UTF-16 units.";
            return false;
        }
        text = [delegate_.largeFileView boundedTextFrom:start length:length error:errorMessage];
        if (!classic_notepad::IsValidInsertedText(text)) errorMessage = L"The range splits a surrogate pair.";
        return errorMessage.empty();
    }

private:
    ClassicNotepadMacDelegate* delegate_;
};

namespace classic_notepad::macos {

int ClassicNotepadMacApp::Run(int argc, char* argv[])
{
    // Shared search and spelling classify non-ASCII letters through wctype.
    std::setlocale(LC_CTYPE, "UTF-8");
    bool automationMode = false;
    bool automationVisible = false;
    for (int index = 1; index < argc; ++index) {
        if (argv[index] == nullptr) {
            continue;
        }
        const std::string argument = argv[index];
        if (argument == "--automation") {
            automationMode = true;
        } else if (argument == "--automation-visible") {
            automationVisible = true;
        } else if (initialPath_.empty()) {
            initialPath_ = std::filesystem::path(argument).wstring();
        }
    }

    @autoreleasepool {
        NSApplication* application = [NSApplication sharedApplication];
        [application setActivationPolicy:automationMode && !automationVisible ?
            NSApplicationActivationPolicyAccessory : NSApplicationActivationPolicyRegular];

        ClassicNotepadMacDelegate* delegate = [[ClassicNotepadMacDelegate alloc]
            initWithInitialPath:initialPath_
                 automationMode:automationMode
              automationVisible:automationVisible];
        [application setDelegate:delegate];
        if (automationMode) {
            [application finishLaunching];
            MacAutomationDelegateHost host(delegate);
            // AppKit can deliver didFinishLaunching on the first event pump.
            host.PumpEvents();
            MacAutomationController controller(host);
            return controller.Run();
        }

        [application activateIgnoringOtherApps:YES];
        [application run];
    }

    return 0;
}

} // namespace classic_notepad::macos
