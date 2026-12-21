#pragma once

#include "appearance.h"
#include "document.h"
#include "spelling.h"
#include "gtk_large_file_view.h"

#include <gtk/gtk.h>

#include <cstddef>
#include <vector>
#include <string>

#ifndef CLASSIC_NOTEPAD_HAS_LIBSPELLING
#define CLASSIC_NOTEPAD_HAS_LIBSPELLING 0
#endif

#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
#include "gtk_spelling.h"

#include <memory>
#endif

namespace classic_notepad::linux_ui {

std::wstring WideFromUtf8(const char* text);
std::wstring WideFromUtf8(const std::string& text);
std::string Utf8FromWide(const std::wstring& text);

class GtkNotepadApp {
public:
    struct AutomationDocumentMetadata {
        std::wstring path;
        std::wstring displayName;
        std::wstring encoding;
        std::wstring lineEnding;
        std::wstring saveLineEnding;
        bool hasPath = false;
    };

    struct AutomationSelection {
        std::size_t start = 0;
        std::size_t end = 0;
    };

    struct AutomationPageMargins {
        int left = 750;
        int top = 750;
        int right = 750;
        int bottom = 750;
    };

    struct AutomationSpellingIssue {
        std::size_t start = 0;
        std::size_t length = 0;
        std::wstring replacement;
        std::wstring action;
    };

    explicit GtkNotepadApp(std::wstring initialPath);
    ~GtkNotepadApp();

    int Run(int argc, char** argv);
    int RunAutomation(bool visible);

    void Activate(GtkApplication* application);
    void PumpEvents();

    GtkApplication* Application() const;
    GtkWindow* Window() const;
    GtkTextBuffer* Buffer() const;
    GtkWidget* TextView() const;
    bool IsAutomationMode() const;
    bool IsLargeFileMode() const;
    GtkLargeFileView::State GetLargeFileState() const;
    bool ScrollLargeFile(int command, int position);
    bool GetLargeFileTextRange(std::uint64_t start, std::uint64_t length, std::wstring& text, std::wstring& errorMessage) const;

    void HandleNew();
    void HandleOpen();
    bool HandleSave();
    bool HandleSaveAs();
    void HandlePageSetup();
    void HandlePrint();
    void HandleExit();
    void HandleUndo();
    void HandleCut();
    void HandleCopy();
    void HandlePaste();
    void HandleDelete();
    void HandleFind();
    void HandleFindNext();
    void HandleReplace();
    void HandleGoTo();
    void HandleSelectAll();
    void HandleTimeDate();
    void HandleToggleWordWrap();
    void HandleChooseFont();
    void HandleToggleStatusBar();
    void HandleAbout();
    void DismissOpenMenus();
    void DismissOpenMenusAndResetModels();
    int AutomationMappedMenuPopoverCount() const;
    bool AutomationActivateMenuLabel(const std::wstring& label);
    void HandleWindowPress(double x, double y);
    void HandleEditorPress(GtkGestureClick* gesture, unsigned int button, double x, double y);
    bool HandleEditorKeyboardContextMenu();
    void HandleLargeEditorContextMenu(double x, double y, std::uint64_t position);
    void OnContextPopoverClosed(GtkWidget* popover);
    void HandleReplaceSpellingSuggestion(std::size_t suggestionIndex);
    void HandleIgnoreContextSpelling();
    void HandleAddContextSpelling();

    bool NewDocument();
    bool OpenFile(const std::wstring& path, std::wstring& errorMessage);
    bool Save(std::wstring& errorMessage);
    bool SaveAs(const std::wstring& path, std::wstring& errorMessage);
    bool ConfirmDiscard();
    void CreateNewDocumentForPath(const std::wstring& path);
    void HandleInitialFilePath(bool createMissingWithoutPrompt);
    void UpdateTitle();
    void UpdateStatus();
    void ShowError(const std::wstring& message);
    void SetBusyCursor(bool busy);

    void SetText(const std::wstring& text);
    void InsertText(const std::wstring& text);
    std::wstring GetText() const;
    std::wstring GetTitle() const;
    bool IsModified() const;
    AutomationDocumentMetadata GetDocumentMetadata() const;
    std::wstring GetStatusText() const;
    AutomationSelection GetSelection() const;
    bool GetSelectedText(std::wstring& text, std::wstring& errorMessage) const;
    void SetSelection(std::size_t selectionStart, std::size_t selectionEnd);
    void SelectAll();
    void Undo();
    void Cut();
    bool Copy();
    void Paste();
    void DeleteSelection();
    bool Find(const std::wstring& text, bool matchCase, bool wholeWord, bool searchDown);
    bool FindNext(bool matchCase, bool wholeWord, bool searchDown);
    bool Replace(
        const std::wstring& text,
        const std::wstring& replacement,
        bool matchCase,
        bool wholeWord,
        bool searchDown);
    std::size_t ReplaceAll(const std::wstring& text, const std::wstring& replacement, bool matchCase, bool wholeWord);
    bool GoToLine(int lineNumber, std::wstring& errorMessage);
    void InsertTimeDate();
    void SetWordWrap(bool enabled);
    bool GetWordWrap() const;
    void SetStatusBarVisible(bool visible);
    bool GetStatusBarVisible() const;
    bool SetFont(const std::wstring& fontDescription, std::wstring& errorMessage);
    std::wstring GetFont() const;
    bool SetPageMargins(const AutomationPageMargins& margins, std::wstring& errorMessage);
    AutomationPageMargins GetPageMargins() const;
    bool PrintToTestSink(const std::wstring& path, std::wstring& errorMessage) const;
    classic_notepad::AppearanceTheme AppearanceTheme() const;
    bool DarkModeEnabled() const;
    bool HighContrastThemeActive() const;
    void SetAppearanceTheme(classic_notepad::AppearanceTheme theme);
    void RefreshAppearanceFromSystem();
    classic_notepad::SpellCapability SpellCheckCapability() const;
    std::wstring SpellCheckLanguage() const;
    bool SpellCheckAvailable() const;
    std::vector<AutomationSpellingIssue> CheckSpelling(const std::wstring& text) const;
    std::vector<std::wstring> SuggestSpelling(const std::wstring& word, std::size_t limit) const;
    bool IgnoreSpelling(const std::wstring& word, std::wstring& errorMessage);
    bool AddSpelling(const std::wstring& word, bool dryRun, std::wstring& errorMessage);

    void OnBufferChanged();
    void OnCursorMoved();
    void OnWindowDestroyed();

private:
    void BuildWindow(GtkApplication* application);
    void SetBufferText(const std::wstring& text, bool markModified);
    void SetInitialTitleAndStatus();
    void ShowNormalEditor();
    void SetNormalEditorVisible(bool visible);
    bool OpenLargeFile(const std::wstring& path, std::wstring& errorMessage);
    bool MissingFilePath(const std::wstring& path) const;
    std::wstring SuggestedSaveName() const;
    std::wstring GetRawText() const;
    void ReplaceSelection(const std::wstring& text);
    std::wstring BuildTimeDateText() const;
    int CurrentLine() const;
    int MaxLine() const;
    void ApplyFont();
    void ApplyAppearance();
    void EnsureThemeProvider();
    bool SystemPrefersDark() const;
    bool DetectHighContrastTheme() const;
    void InstallContextMenu();
    void RebuildContextMenu();
    GtkWidget* CreateEditorContextMenuContent();
    void ShowEditorContextMenuAt(const GdkRectangle& point);
    bool PrepareSpellingContextAtCursor();
    bool PrepareSpellingContextAtPosition(std::uint64_t position);
    void ClearSpellingContext();
    bool ReplaceSpellingWord(std::size_t start, std::size_t length, const std::wstring& replacement);
    GtkPageSetup* EnsurePageSetup();
    GtkPrintSettings* EnsurePrintSettings();
    void StorePageSetup(GtkPageSetup* pageSetup);

    Document document_;
    std::wstring initialPath_;
    std::wstring title_;
    std::wstring statusText_;
    std::wstring findText_;
    std::wstring replaceText_;
    std::wstring contextSpellingWord_;
    std::size_t contextSpellingStart_ = 0;
    std::size_t contextSpellingLength_ = 0;
    std::vector<std::wstring> contextSpellingSuggestions_;
    bool findMatchCase_ = false;
    bool findWholeWord_ = false;
    bool findSearchDown_ = true;
    std::wstring fontDescription_ = L"Monospace 11";

    GtkApplication* application_ = nullptr;
    GtkWidget* window_ = nullptr;
    GtkWidget* root_ = nullptr;
    GtkWidget* menuBar_ = nullptr;
    GtkWidget* editorContainer_ = nullptr;
    GtkWidget* textView_ = nullptr;
    GtkWidget* contextPopover_ = nullptr;
    GMenuModel* contextMenuModel_ = nullptr;
    GtkTextBuffer* buffer_ = nullptr;
    GtkWidget* statusBar_ = nullptr;
    GtkWidget* statusLabel_ = nullptr;
    GtkCssProvider* fontProvider_ = nullptr;
    GtkCssProvider* themeProvider_ = nullptr;
    GtkPageSetup* pageSetup_ = nullptr;
    GtkPrintSettings* printSettings_ = nullptr;
    std::unique_ptr<GtkLargeFileView> largeFileView_;

#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
    std::unique_ptr<GtkSpellingService> spelling_;
#endif

    bool suppressChange_ = false;
    bool automationMode_ = false;
    bool automationVisible_ = false;
    bool wordWrap_ = true;
    bool statusBarVisible_ = true;
    classic_notepad::AppearanceTheme appearanceTheme_ = classic_notepad::AppearanceTheme::System;
    bool darkModeEnabled_ = false;
    bool highContrastThemeActive_ = false;
    int automationOpenMenuDepth_ = 0;
    AutomationPageMargins pageMargins_;
};

} // namespace classic_notepad::linux_ui
