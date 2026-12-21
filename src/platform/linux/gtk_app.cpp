#include "gtk_app.h"

#include "app_version.h"
#include "gtk_actions.h"
#include "gtk_automation.h"
#include "gtk_dialogs.h"
#include "spell_text_utils.h"
#include "text_metadata.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <cwctype>
#include <cstring>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string_view>
#include <utility>
#include <vector>

#include <pango/pangocairo.h>

namespace classic_notepad::linux_ui {
namespace {

void PopdownMappedPopovers(GtkWidget* widget);
int CountMappedPopovers(GtkWidget* widget);
bool ActivateFirstWidgetWithLabel(GtkWidget* widget, const char* label);
gboolean OnEditorKeyPressed(GtkEventControllerKey* controller, guint keyval, guint keycode, GdkModifierType state, gpointer userData);
void OnContextSpellingSuggestionClicked(GtkButton* button, gpointer userData);
void OnContextSpellingIgnoreClicked(GtkButton*, gpointer userData);
void OnContextSpellingAddClicked(GtkButton*, gpointer userData);
void OnContextEditCommandClicked(GtkButton* button, gpointer userData);

enum class EditorContextCommand {
    Undo = 1,
    Cut,
    Copy,
    Paste,
    Delete,
    SelectAll
};

void OnActivate(GtkApplication* application, gpointer userData)
{
    static_cast<GtkNotepadApp*>(userData)->Activate(application);
}

// GtkTextBuffer counts Unicode scalars and uses LF for a line break. Keep
// file loads, pastes and typing consistent, including native GTK paste paths.
void NormalizeBufferInsert(GtkTextBuffer* buffer, GtkTextIter* at, const char* text, int length, gpointer)
{
    const std::string_view source(text, length < 0 ? std::strlen(text) : static_cast<std::size_t>(length));
    if (source.find('\r') == std::string_view::npos) return;
    std::string normalized;
    normalized.reserve(source.size());
    for (std::size_t i = 0; i < source.size(); ++i) {
        if (source[i] == '\r') {
            if (i + 1 < source.size() && source[i + 1] == '\n') ++i;
            normalized.push_back('\n');
        } else {
            normalized.push_back(source[i]);
        }
    }
    g_signal_stop_emission_by_name(buffer, "insert-text");
    gtk_text_buffer_insert(buffer, at, normalized.data(), static_cast<int>(normalized.size()));
}

void OnBufferChangedSignal(GtkTextBuffer*, gpointer userData)
{
    static_cast<GtkNotepadApp*>(userData)->OnBufferChanged();
}

void OnCursorMovedSignal(GObject*, GParamSpec*, gpointer userData)
{
    static_cast<GtkNotepadApp*>(userData)->OnCursorMoved();
}

gboolean OnCloseRequest(GtkWindow*, gpointer userData)
{
    return static_cast<GtkNotepadApp*>(userData)->ConfirmDiscard() ? FALSE : TRUE;
}

void OnTitleMinimizeClicked(GtkButton*, gpointer userData)
{
    if (GtkWindow* window = static_cast<GtkNotepadApp*>(userData)->Window()) {
        gtk_window_minimize(window);
    }
}

void OnTitleMaximizeClicked(GtkButton*, gpointer userData)
{
    if (GtkWindow* window = static_cast<GtkNotepadApp*>(userData)->Window()) {
        if (gtk_window_is_maximized(window)) {
            gtk_window_unmaximize(window);
        } else {
            gtk_window_maximize(window);
        }
    }
}

void OnTitleCloseClicked(GtkButton*, gpointer userData)
{
    if (GtkWindow* window = static_cast<GtkNotepadApp*>(userData)->Window()) {
        gtk_window_close(window);
    }
}

GtkWidget* CreateTitleIconButton(
    const char* iconName,
    const char* tooltip,
    const char* styleClass,
    GCallback callback,
    gpointer userData)
{
    GtkWidget* image = gtk_image_new_from_icon_name(iconName);
    gtk_image_set_pixel_size(GTK_IMAGE(image), 16);

    GtkWidget* button = gtk_button_new();
    gtk_button_set_child(GTK_BUTTON(button), image);
    gtk_widget_set_tooltip_text(button, tooltip);
    gtk_widget_add_css_class(button, "titlebutton");
    gtk_widget_add_css_class(button, styleClass);
    g_signal_connect(button, "clicked", callback, userData);
    return button;
}

void OnGtkSettingsAppearanceChanged(GObject*, GParamSpec*, gpointer userData)
{
    static_cast<GtkNotepadApp*>(userData)->RefreshAppearanceFromSystem();
}

void OnWindowPressed(GtkGestureClick*, int, double x, double y, gpointer userData)
{
    static_cast<GtkNotepadApp*>(userData)->HandleWindowPress(x, y);
}

void OnEditorPressed(GtkGestureClick* gesture, int, double x, double y, gpointer userData)
{
    static_cast<GtkNotepadApp*>(userData)->HandleEditorPress(
        gesture,
        static_cast<unsigned int>(gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(gesture))),
        x,
        y);
}

void OnContextPopoverClosedSignal(GtkPopover* popover, gpointer userData)
{
    static_cast<GtkNotepadApp*>(userData)->OnContextPopoverClosed(GTK_WIDGET(popover));
}

void OnContextSpellingSuggestionClicked(GtkButton* button, gpointer userData)
{
    const auto index = static_cast<std::size_t>(GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button), "classic-notepad-spelling-index")));
    static_cast<GtkNotepadApp*>(userData)->HandleReplaceSpellingSuggestion(index);
}

void OnContextSpellingIgnoreClicked(GtkButton*, gpointer userData)
{
    static_cast<GtkNotepadApp*>(userData)->HandleIgnoreContextSpelling();
}

void OnContextSpellingAddClicked(GtkButton*, gpointer userData)
{
    static_cast<GtkNotepadApp*>(userData)->HandleAddContextSpelling();
}

void OnContextEditCommandClicked(GtkButton* button, gpointer userData)
{
    auto* app = static_cast<GtkNotepadApp*>(userData);
    const auto command = static_cast<EditorContextCommand>(
        GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "classic-notepad-context-command")));

    switch (command) {
    case EditorContextCommand::Undo:
        app->HandleUndo();
        break;
    case EditorContextCommand::Cut:
        app->HandleCut();
        break;
    case EditorContextCommand::Copy:
        app->HandleCopy();
        break;
    case EditorContextCommand::Paste:
        app->HandlePaste();
        break;
    case EditorContextCommand::Delete:
        app->HandleDelete();
        break;
    case EditorContextCommand::SelectAll:
        app->HandleSelectAll();
        break;
    }

    app->DismissOpenMenusAndResetModels();
}

void PopdownMappedPopovers(GtkWidget* widget)
{
    if (widget == nullptr) {
        return;
    }

    for (GtkWidget* child = gtk_widget_get_first_child(widget); child != nullptr;) {
        GtkWidget* next = gtk_widget_get_next_sibling(child);
        PopdownMappedPopovers(child);
        child = next;
    }

    if (GTK_IS_POPOVER(widget) && gtk_widget_get_mapped(widget)) {
        gtk_popover_popdown(GTK_POPOVER(widget));
    }
}

int CountMappedPopovers(GtkWidget* widget)
{
    if (widget == nullptr) {
        return 0;
    }

    int count = GTK_IS_POPOVER(widget) && gtk_widget_get_mapped(widget) ? 1 : 0;
    for (GtkWidget* child = gtk_widget_get_first_child(widget); child != nullptr; child = gtk_widget_get_next_sibling(child)) {
        count += CountMappedPopovers(child);
    }
    return count;
}

bool WidgetHasDirectLabel(GtkWidget* widget, const char* label)
{
    return GTK_IS_LABEL(widget) && std::strcmp(gtk_label_get_text(GTK_LABEL(widget)), label) == 0;
}

bool WidgetSubtreeHasLabel(GtkWidget* widget, const char* label)
{
    if (widget == nullptr) {
        return false;
    }

    if (WidgetHasDirectLabel(widget, label)) {
        return true;
    }

    for (GtkWidget* child = gtk_widget_get_first_child(widget); child != nullptr; child = gtk_widget_get_next_sibling(child)) {
        if (WidgetSubtreeHasLabel(child, label)) {
            return true;
        }
    }
    return false;
}

bool ActivateFirstWidgetWithLabel(GtkWidget* widget, const char* label)
{
    if (widget == nullptr || !WidgetSubtreeHasLabel(widget, label)) {
        return false;
    }

    // GtkLabel::activate may report success for a mnemonic without opening the
    // owning GtkPopoverMenuBar item.  Activate the first actionable ancestor
    // instead so automation follows the same widget path as a real click.
    if (WidgetHasDirectLabel(widget, label)) {
        return false;
    }

    for (GtkWidget* child = gtk_widget_get_first_child(widget); child != nullptr; child = gtk_widget_get_next_sibling(child)) {
        if (ActivateFirstWidgetWithLabel(child, label)) {
            return true;
        }
    }

    return gtk_widget_activate(widget) != FALSE;
}

void OnWindowDestroy(GtkWidget*, gpointer userData)
{
    auto* app = static_cast<GtkNotepadApp*>(userData);
    app->OnWindowDestroyed();
}

bool IsDeleteKey(guint keyval)
{
    return keyval == GDK_KEY_Delete || keyval == GDK_KEY_KP_Delete;
}

gboolean OnEditorKeyPressed(GtkEventControllerKey*, guint keyval, guint, GdkModifierType state, gpointer userData)
{
    constexpr GdkModifierType menuModifiers = static_cast<GdkModifierType>(
        GDK_SHIFT_MASK | GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK | GDK_META_MASK);
    const bool contextMenuKey = keyval == GDK_KEY_Menu && (state & menuModifiers) == 0;
    const bool shiftF10 = keyval == GDK_KEY_F10 && (state & menuModifiers) == GDK_SHIFT_MASK;
    if (contextMenuKey || shiftF10) {
        return static_cast<GtkNotepadApp*>(userData)->HandleEditorKeyboardContextMenu() ? TRUE : FALSE;
    }

    constexpr GdkModifierType handledModifiers = static_cast<GdkModifierType>(
        GDK_SHIFT_MASK | GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK | GDK_META_MASK);
    if (!IsDeleteKey(keyval) || (state & handledModifiers) != 0) {
        return FALSE;
    }

    static_cast<GtkNotepadApp*>(userData)->HandleDelete();
    return TRUE;
}

std::vector<std::uint8_t> BytesFromString(const std::string& text)
{
    return std::vector<std::uint8_t>(text.begin(), text.end());
}

std::size_t ClampOffset(std::size_t value)
{
    return std::min<std::size_t>(value, static_cast<std::size_t>(G_MAXINT));
}

bool IsWordCharacter(wchar_t character)
{
    return std::iswalnum(static_cast<wint_t>(character)) != 0 || character == L'_';
}

bool HasWordBoundaryAt(const std::wstring& text, std::size_t position)
{
    if (position == 0U || position >= text.size()) {
        return true;
    }

    return !IsWordCharacter(text[position - 1U]) || !IsWordCharacter(text[position]);
}

bool CharactersEqual(wchar_t left, wchar_t right, bool matchCase)
{
    if (matchCase) {
        return left == right;
    }

    return std::towlower(static_cast<wint_t>(left)) == std::towlower(static_cast<wint_t>(right));
}

bool TextMatchesAt(
    const std::wstring& text,
    std::size_t position,
    const std::wstring& needle,
    bool matchCase,
    bool wholeWord)
{
    if (needle.empty() || position + needle.size() > text.size()) {
        return false;
    }

    for (std::size_t index = 0; index < needle.size(); ++index) {
        if (!CharactersEqual(text[position + index], needle[index], matchCase)) {
            return false;
        }
    }

    if (!wholeWord) {
        return true;
    }

    return HasWordBoundaryAt(text, position) && HasWordBoundaryAt(text, position + needle.size());
}

bool ExpandWordRangeNear(const std::wstring& text, std::size_t position, classic_notepad::TextRange& range)
{
    if (text.empty()) {
        range = {};
        return false;
    }

    const std::size_t clamped = std::min(position, text.size() - 1U);
    if (classic_notepad::ExpandWordRangeAt(text, clamped, range)) {
        return true;
    }

    if (clamped > 0U && classic_notepad::ExpandWordRangeAt(text, clamped - 1U, range)) {
        return true;
    }

    if (clamped + 1U < text.size() && classic_notepad::ExpandWordRangeAt(text, clamped + 1U, range)) {
        return true;
    }

    range = {};
    return false;
}

bool IsLineBreakAt(const std::wstring& rawText, std::size_t position, std::size_t& rawLength)
{
    if (position >= rawText.size()) {
        rawLength = 0;
        return false;
    }

    if (rawText[position] == L'\r') {
        rawLength = position + 1U < rawText.size() && rawText[position + 1U] == L'\n' ? 2U : 1U;
        return true;
    }

    if (rawText[position] == L'\n') {
        rawLength = 1U;
        return true;
    }

    rawLength = 0;
    return false;
}

std::size_t EditorOffsetFromBufferOffset(const std::wstring& rawText, std::size_t bufferOffset)
{
    std::size_t editorOffset = 0;
    std::size_t rawOffset = 0;
    while (rawOffset < rawText.size() && rawOffset < bufferOffset) {
        std::size_t rawLineBreakLength = 0;
        if (IsLineBreakAt(rawText, rawOffset, rawLineBreakLength)) {
            editorOffset += 2U;
            rawOffset += rawLineBreakLength;
        } else {
            ++editorOffset;
            ++rawOffset;
        }
    }

    return editorOffset;
}

std::size_t BufferOffsetFromEditorOffset(const std::wstring& rawText, std::size_t editorOffset)
{
    std::size_t rawOffset = 0;
    std::size_t currentEditorOffset = 0;
    while (rawOffset < rawText.size()) {
        std::size_t rawLineBreakLength = 0;
        const std::size_t editorLength = IsLineBreakAt(rawText, rawOffset, rawLineBreakLength) ? 2U : 1U;
        if (editorOffset < currentEditorOffset + editorLength) {
            return rawOffset;
        }

        currentEditorOffset += editorLength;
        rawOffset += rawLineBreakLength == 0U ? 1U : rawLineBreakLength;
        if (editorOffset == currentEditorOffset) {
            return rawOffset;
        }
    }

    return rawText.size();
}

std::string EscapeCssString(const std::string& text)
{
    std::string escaped;
    escaped.reserve(text.size());
    for (char character : text) {
        if (character == '\\' || character == '"') {
            escaped.push_back('\\');
        }
        escaped.push_back(character);
    }
    return escaped;
}

std::string CssSizeFromPangoDescription(PangoFontDescription* description)
{
    const int pangoSize = pango_font_description_get_size(description);
    if (pangoSize <= 0) {
        return "11pt";
    }

    const double points = static_cast<double>(pangoSize) / static_cast<double>(PANGO_SCALE);
    std::ostringstream output;
    output << std::fixed << std::setprecision(points == static_cast<int>(points) ? 0 : 1) << points << "pt";
    return output.str();
}

struct ClipboardReadState {
    GMainLoop* loop = nullptr;
    std::wstring text;
};

void OnClipboardTextReady(GObject* sourceObject, GAsyncResult* result, gpointer userData)
{
    auto* state = static_cast<ClipboardReadState*>(userData);
    GError* error = nullptr;
    char* text = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(sourceObject), result, &error);
    if (text != nullptr) {
        state->text = WideFromUtf8(text);
        g_free(text);
    }

    if (error != nullptr) {
        g_error_free(error);
    }

    if (state->loop != nullptr && g_main_loop_is_running(state->loop)) {
        g_main_loop_quit(state->loop);
    }
}

std::wstring ReadClipboardText(GtkWidget* widget)
{
    if (widget == nullptr) {
        return {};
    }

    GdkClipboard* clipboard = gtk_widget_get_clipboard(widget);
    if (clipboard == nullptr) {
        return {};
    }

    ClipboardReadState state;
    state.loop = g_main_loop_new(nullptr, FALSE);
    gdk_clipboard_read_text_async(clipboard, nullptr, OnClipboardTextReady, &state);
    g_main_loop_run(state.loop);
    g_main_loop_unref(state.loop);
    return classic_notepad::NormalizeLineEndingsForEditor(state.text);
}

std::wstring TextForNativePrinting(const std::wstring& text)
{
    std::wstring normalized;
    normalized.reserve(text.size());
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (text[index] == L'\r') {
            if (index + 1U < text.size() && text[index + 1U] == L'\n') {
                ++index;
            }
            normalized.push_back(L'\n');
            continue;
        }

        normalized.push_back(text[index]);
    }

    return normalized;
}

std::wstring BuildPrintSinkText(
    const wchar_t* platform,
    const std::wstring& fontDescription,
    const GtkNotepadApp::AutomationPageMargins& margins,
    const std::wstring& text)
{
    std::wstring output;
    output += L"Classic Notepad Print Sink\r\n";
    output += L"Platform: ";
    output += platform;
    output += L"\r\n";
    output += L"Font: ";
    output += fontDescription;
    output += L"\r\n";
    output += L"Margins (thousandths inch): ";
    output += std::to_wstring(margins.left);
    output += L",";
    output += std::to_wstring(margins.top);
    output += L",";
    output += std::to_wstring(margins.right);
    output += L",";
    output += std::to_wstring(margins.bottom);
    output += L"\r\n";
    output += L"Pages: 1\r\n";
    output += L"--- Page 1 ---\r\n";
    output += text;
    if (!text.empty() && text.back() != L'\n' && text.back() != L'\r') {
        output += L"\r\n";
    }
    return output;
}

bool WriteUtf8TextFile(const std::wstring& path, const std::wstring& text, std::wstring& errorMessage)
{
    const std::string utf8Path = Utf8FromWide(path);
    if (utf8Path.empty()) {
        errorMessage = L"Print sink path cannot be empty.";
        return false;
    }

    const std::string utf8Text = Utf8FromWide(text);
    GError* error = nullptr;
    const gboolean saved = g_file_set_contents(
        utf8Path.c_str(),
        utf8Text.data(),
        static_cast<gssize>(utf8Text.size()),
        &error);
    if (saved != FALSE) {
        return true;
    }

    errorMessage = L"The print sink could not be written.";
    if (error != nullptr) {
        errorMessage += L"\n\n";
        errorMessage += WideFromUtf8(error->message);
        g_error_free(error);
    }
    return false;
}

PangoLayout* CreatePrintLayout(GtkPrintContext* context, const GtkNotepadApp& app)
{
    PangoLayout* layout = gtk_print_context_create_pango_layout(context);
    const std::wstring printText = TextForNativePrinting(app.GetText());
    const std::string utf8Text = Utf8FromWide(printText);
    pango_layout_set_text(layout, utf8Text.c_str(), static_cast<int>(utf8Text.size()));
    pango_layout_set_width(
        layout,
        static_cast<int>(std::max(1.0, gtk_print_context_get_width(context)) * PANGO_SCALE));
    pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);

    const std::string utf8Font = Utf8FromWide(app.GetFont());
    PangoFontDescription* description = pango_font_description_from_string(
        utf8Font.empty() ? "Monospace 11" : utf8Font.c_str());
    if (description != nullptr) {
        pango_layout_set_font_description(layout, description);
        pango_font_description_free(description);
    }

    return layout;
}

void OnBeginPrint(GtkPrintOperation* operation, GtkPrintContext* context, gpointer userData)
{
    const auto* app = static_cast<const GtkNotepadApp*>(userData);
    PangoLayout* layout = CreatePrintLayout(context, *app);

    int layoutHeight = 0;
    pango_layout_get_size(layout, nullptr, &layoutHeight);
    const double height = static_cast<double>(layoutHeight) / static_cast<double>(PANGO_SCALE);
    const double pageHeight = std::max(1.0, gtk_print_context_get_height(context));
    const int pages = std::max(1, static_cast<int>(std::ceil(height / pageHeight)));
    gtk_print_operation_set_n_pages(operation, pages);

    g_object_unref(layout);
}

void OnDrawPrintPage(GtkPrintOperation*, GtkPrintContext* context, int pageNumber, gpointer userData)
{
    const auto* app = static_cast<const GtkNotepadApp*>(userData);
    PangoLayout* layout = CreatePrintLayout(context, *app);
    cairo_t* cairo = gtk_print_context_get_cairo_context(context);
    const double width = gtk_print_context_get_width(context);
    const double pageHeight = std::max(1.0, gtk_print_context_get_height(context));

    cairo_save(cairo);
    cairo_rectangle(cairo, 0, 0, width, pageHeight);
    cairo_clip(cairo);
    cairo_translate(cairo, 0, -static_cast<double>(pageNumber) * pageHeight);
    pango_cairo_show_layout(cairo, layout);
    cairo_restore(cairo);

    g_object_unref(layout);
}

std::string LowerAscii(std::string_view text)
{
    std::string lowered;
    lowered.reserve(text.size());
    for (char character : text) {
        lowered.push_back(character >= 'A' && character <= 'Z'
            ? static_cast<char>(character - 'A' + 'a')
            : character);
    }
    return lowered;
}

bool ContainsAsciiCaseInsensitive(const std::string& text, const char* needle)
{
    return LowerAscii(text).find(needle) != std::string::npos;
}

bool SettingsHasProperty(GtkSettings* settings, const char* name)
{
    return settings != nullptr &&
        g_object_class_find_property(G_OBJECT_GET_CLASS(settings), name) != nullptr;
}

bool ReadSettingsBoolean(GtkSettings* settings, const char* name, bool fallback)
{
    if (!SettingsHasProperty(settings, name)) {
        return fallback;
    }

    gboolean value = fallback ? TRUE : FALSE;
    g_object_get(settings, name, &value, nullptr);
    return value != FALSE;
}

std::string ReadSettingsString(GtkSettings* settings, const char* name)
{
    if (!SettingsHasProperty(settings, name)) {
        return {};
    }

    char* value = nullptr;
    g_object_get(settings, name, &value, nullptr);
    std::string result = value == nullptr ? std::string() : std::string(value);
    g_free(value);
    return result;
}

int ReadSettingsEnum(GtkSettings* settings, const char* name, int fallback)
{
    if (!SettingsHasProperty(settings, name)) {
        return fallback;
    }

    GParamSpec* property = g_object_class_find_property(G_OBJECT_GET_CLASS(settings), name);
    if (property == nullptr) {
        return fallback;
    }

    GValue value = G_VALUE_INIT;
    g_value_init(&value, G_PARAM_SPEC_VALUE_TYPE(property));
    g_object_get_property(G_OBJECT(settings), name, &value);

    int result = fallback;
    if (G_VALUE_HOLDS_ENUM(&value)) {
        result = g_value_get_enum(&value);
    } else if (G_VALUE_HOLDS_INT(&value)) {
        result = g_value_get_int(&value);
    }

    g_value_unset(&value);
    return result;
}

classic_notepad::AppearanceTheme ThemeFromEnvironment()
{
    const char* value = g_getenv(classic_notepad::kAppearanceThemeEnvironmentVariable);
    return value == nullptr
        ? classic_notepad::AppearanceTheme::Dark
        : classic_notepad::ParseAppearanceThemeOrSystem(value);
}

void SetSettingsBooleanIfChanged(GtkSettings* settings, const char* name, bool enabled)
{
    if (!SettingsHasProperty(settings, name)) {
        return;
    }

    const gboolean target = enabled ? TRUE : FALSE;
    gboolean current = FALSE;
    g_object_get(settings, name, &current, nullptr);
    if (current != target) {
        g_object_set(settings, name, target, nullptr);
    }
}

void SetSettingsEnumOrIntIfChanged(GtkSettings* settings, const char* name, int target)
{
    if (!SettingsHasProperty(settings, name)) {
        return;
    }

    GParamSpec* property = g_object_class_find_property(G_OBJECT_GET_CLASS(settings), name);
    if (property == nullptr) {
        return;
    }

    GValue current = G_VALUE_INIT;
    g_value_init(&current, G_PARAM_SPEC_VALUE_TYPE(property));
    g_object_get_property(G_OBJECT(settings), name, &current);

    bool changed = false;
    GValue value = G_VALUE_INIT;
    g_value_init(&value, G_PARAM_SPEC_VALUE_TYPE(property));
    if (G_VALUE_HOLDS_ENUM(&value)) {
        changed = g_value_get_enum(&current) != target;
        g_value_set_enum(&value, target);
    } else if (G_VALUE_HOLDS_INT(&value)) {
        changed = g_value_get_int(&current) != target;
        g_value_set_int(&value, target);
    } else {
        g_value_unset(&current);
        g_value_unset(&value);
        return;
    }

    if (changed) {
        g_object_set_property(G_OBJECT(settings), name, &value);
    }
    g_value_unset(&current);
    g_value_unset(&value);
}

void ApplyGtkApplicationColorScheme(bool darkMode)
{
    GtkSettings* settings = gtk_settings_get_default();
    constexpr int gtkInterfaceColorSchemeDark = 2;
    constexpr int gtkInterfaceColorSchemeLight = 3;
    SetSettingsBooleanIfChanged(settings, "gtk-application-prefer-dark-theme", darkMode);
    SetSettingsEnumOrIntIfChanged(
        settings,
        "gtk-interface-color-scheme",
        darkMode ? gtkInterfaceColorSchemeDark : gtkInterfaceColorSchemeLight);
}

void SetCssProviderColorScheme(GtkCssProvider* provider, classic_notepad::AppearanceTheme theme, bool darkMode)
{
    if (provider == nullptr) {
        return;
    }

    GParamSpec* property = g_object_class_find_property(G_OBJECT_GET_CLASS(provider), "prefers-color-scheme");
    if (property == nullptr) {
        return;
    }

    constexpr int gtkInterfaceColorSchemeDefault = 1;
    constexpr int gtkInterfaceColorSchemeDark = 2;
    constexpr int gtkInterfaceColorSchemeLight = 3;

    int colorScheme = gtkInterfaceColorSchemeDefault;
    if (theme == classic_notepad::AppearanceTheme::Dark || (theme == classic_notepad::AppearanceTheme::System && darkMode)) {
        colorScheme = gtkInterfaceColorSchemeDark;
    } else if (theme == classic_notepad::AppearanceTheme::Light || (theme == classic_notepad::AppearanceTheme::System && !darkMode)) {
        colorScheme = gtkInterfaceColorSchemeLight;
    }

    GValue value = G_VALUE_INIT;
    g_value_init(&value, G_PARAM_SPEC_VALUE_TYPE(property));
    if (G_VALUE_HOLDS_ENUM(&value)) {
        g_value_set_enum(&value, colorScheme);
    } else if (G_VALUE_HOLDS_INT(&value)) {
        g_value_set_int(&value, colorScheme);
    } else {
        g_value_unset(&value);
        return;
    }

    g_object_set_property(G_OBJECT(provider), "prefers-color-scheme", &value);
    g_value_unset(&value);
}

} // namespace

std::wstring WideFromUtf8(const char* text)
{
    if (text == nullptr || text[0] == '\0') {
        return {};
    }

    return WideFromUtf8(std::string(text));
}

std::wstring WideFromUtf8(const std::string& text)
{
    if (text.empty()) {
        return {};
    }

    classic_notepad::DecodeTextResult decoded;
    std::wstring error;
    if (!classic_notepad::DecodeTextBytes(BytesFromString(text), decoded, error)) {
        return {};
    }

    return decoded.text;
}

std::string Utf8FromWide(const std::wstring& text)
{
    if (text.empty()) {
        return {};
    }

    std::vector<std::uint8_t> bytes;
    std::wstring error;
    if (!classic_notepad::EncodeTextBytes(text, classic_notepad::TextEncoding::Utf8NoBom, bytes, error)) {
        return {};
    }

    return std::string(bytes.begin(), bytes.end());
}

GtkNotepadApp::GtkNotepadApp(std::wstring initialPath)
    : initialPath_(std::move(initialPath))
    , appearanceTheme_(ThemeFromEnvironment())
{
}

GtkNotepadApp::~GtkNotepadApp()
{
    if (window_ != nullptr) {
        GtkWidget* window = window_;
        window_ = nullptr;
        gtk_window_destroy(GTK_WINDOW(window));
    }

    if (fontProvider_ != nullptr) {
        g_object_unref(fontProvider_);
        fontProvider_ = nullptr;
    }

    if (themeProvider_ != nullptr) {
        g_object_unref(themeProvider_);
        themeProvider_ = nullptr;
    }

    if (pageSetup_ != nullptr) {
        g_object_unref(pageSetup_);
        pageSetup_ = nullptr;
    }

    if (printSettings_ != nullptr) {
        g_object_unref(printSettings_);
        printSettings_ = nullptr;
    }

    if (application_ != nullptr) {
        g_object_unref(application_);
        application_ = nullptr;
    }
}

int GtkNotepadApp::Run(int argc, char** argv)
{
    // Each invocation owns one document. Otherwise a running instance
    // receives activation but never sees the second process's file path.
    application_ = gtk_application_new("dev.classicnotepad.gtk", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(application_, "activate", G_CALLBACK(OnActivate), this);

    const int status = g_application_run(G_APPLICATION(application_), argc, argv);
    return status;
}

int GtkNotepadApp::RunAutomation(bool visible)
{
    automationMode_ = true;
    automationVisible_ = visible;
    application_ = gtk_application_new("dev.classicnotepad.gtk.automation", G_APPLICATION_NON_UNIQUE);

    GError* error = nullptr;
    if (!g_application_register(G_APPLICATION(application_), nullptr, &error)) {
        if (error != nullptr) {
            g_printerr("Classic Notepad automation failed to initialize GTK: %s\n", error->message);
            g_error_free(error);
        }
        return -1;
    }

    BuildWindow(application_);
    HandleInitialFilePath(true);
    if (automationVisible_) {
        gtk_window_present(GTK_WINDOW(window_));
    }
    PumpEvents();

    GtkAutomationController controller(*this);
    const int result = controller.Run();

    if (window_ != nullptr) {
        GtkWidget* window = window_;
        window_ = nullptr;
        gtk_window_destroy(GTK_WINDOW(window));
    }

    return result;
}

void GtkNotepadApp::Activate(GtkApplication* application)
{
    if (window_ != nullptr) {
        gtk_window_present(GTK_WINDOW(window_));
        return;
    }

    BuildWindow(application);
    HandleInitialFilePath(false);
    gtk_window_present(GTK_WINDOW(window_));
}

void GtkNotepadApp::PumpEvents()
{
    while (g_main_context_pending(nullptr)) {
        g_main_context_iteration(nullptr, FALSE);
    }
}

GtkApplication* GtkNotepadApp::Application() const
{
    return application_;
}

GtkWindow* GtkNotepadApp::Window() const
{
    return window_ == nullptr ? nullptr : GTK_WINDOW(window_);
}

GtkTextBuffer* GtkNotepadApp::Buffer() const
{
    return buffer_;
}

GtkWidget* GtkNotepadApp::TextView() const
{
    return textView_;
}

bool GtkNotepadApp::IsAutomationMode() const
{
    return automationMode_;
}

bool GtkNotepadApp::IsLargeFileMode() const
{
    return largeFileView_ != nullptr;
}

GtkLargeFileView::State GtkNotepadApp::GetLargeFileState() const
{
    return largeFileView_ == nullptr ? GtkLargeFileView::State{} : largeFileView_->GetState();
}

bool GtkNotepadApp::ScrollLargeFile(int command, int position)
{
    if (!largeFileView_) return false;
    const auto state = largeFileView_->GetState();
    const int page = std::max(1, state.visibleRows - 1);
    switch (command) {
    case 0: largeFileView_->ScrollRows(-1); break;
    case 1: largeFileView_->ScrollRows(1); break;
    case 2: largeFileView_->ScrollRows(-page); break;
    case 3: largeFileView_->ScrollRows(page); break;
    case 4: case 5: largeFileView_->ScrollTo(position); break;
    case 6: largeFileView_->ScrollTo(0); break;
    case 7: largeFileView_->ScrollTo(state.scrollMaximum); break;
    default: return false;
    }
    return true;
}

bool GtkNotepadApp::GetLargeFileTextRange(
    std::uint64_t start, std::uint64_t length, std::wstring& text, std::wstring& errorMessage) const
{
    if (largeFileView_ == nullptr) { errorMessage = L"Large-file mode is not active."; return false; }
    if (length > 1024ULL * 1024ULL) { errorMessage = L"Large-file text ranges are limited to 1 MiB."; return false; }
    return largeFileView_->ReadRange(start, length, text, errorMessage);
}

void GtkNotepadApp::HandleNew()
{
    if (!ConfirmDiscard()) {
        return;
    }

    NewDocument();
}

void GtkNotepadApp::HandleOpen()
{
    if (!ConfirmDiscard()) {
        return;
    }

    const std::wstring path = ShowOpenFileDialog(Window());
    if (path.empty()) {
        return;
    }

    std::wstring error;
    if (!OpenFile(path, error)) {
        ShowError(error);
    }
}

bool GtkNotepadApp::HandleSave()
{
    if (!document_.HasPath()) {
        return HandleSaveAs();
    }

    std::wstring error;
    if (!Save(error)) {
        ShowError(error);
        return false;
    }

    return true;
}

bool GtkNotepadApp::HandleSaveAs()
{
    const std::wstring path = ShowSaveFileDialog(Window(), SuggestedSaveName());
    if (path.empty()) {
        return false;
    }

    std::wstring error;
    if (!SaveAs(path, error)) {
        ShowError(error);
        return false;
    }

    return true;
}

void GtkNotepadApp::HandlePageSetup()
{
    if (automationMode_) {
        return;
    }

    GtkPageSetup* selected = gtk_print_run_page_setup_dialog(
        Window(),
        EnsurePageSetup(),
        EnsurePrintSettings());
    if (selected == nullptr) {
        return;
    }

    if (pageSetup_ != nullptr) {
        g_object_unref(pageSetup_);
    }
    pageSetup_ = selected;
    StorePageSetup(pageSetup_);
}

void GtkNotepadApp::HandlePrint()
{
    if (automationMode_ || largeFileView_) {
        return;
    }

    GtkPrintOperation* operation = gtk_print_operation_new();
    gtk_print_operation_set_default_page_setup(operation, EnsurePageSetup());
    gtk_print_operation_set_print_settings(operation, EnsurePrintSettings());
    gtk_print_operation_set_job_name(operation, "Classic Notepad");
    g_signal_connect(operation, "begin-print", G_CALLBACK(OnBeginPrint), this);
    g_signal_connect(operation, "draw-page", G_CALLBACK(OnDrawPrintPage), this);

    GError* error = nullptr;
    const GtkPrintOperationResult result = gtk_print_operation_run(
        operation,
        GTK_PRINT_OPERATION_ACTION_PRINT_DIALOG,
        Window(),
        &error);

    if (error != nullptr) {
        ShowError(WideFromUtf8(error->message));
        g_error_free(error);
    } else if (result == GTK_PRINT_OPERATION_RESULT_APPLY) {
        GtkPrintSettings* settings = gtk_print_operation_get_print_settings(operation);
        if (settings != nullptr) {
            g_object_ref(settings);
            if (printSettings_ != nullptr) {
                g_object_unref(printSettings_);
            }
            printSettings_ = settings;
        }
    }

    g_object_unref(operation);
}

void GtkNotepadApp::HandleExit()
{
    if (!ConfirmDiscard()) {
        return;
    }

    if (window_ != nullptr) {
        gtk_window_destroy(GTK_WINDOW(window_));
        window_ = nullptr;
    }
}

void GtkNotepadApp::HandleUndo()
{
    Undo();
}

void GtkNotepadApp::HandleCut()
{
    Cut();
}

void GtkNotepadApp::HandleCopy()
{
    Copy();
}

void GtkNotepadApp::HandlePaste()
{
    Paste();
}

void GtkNotepadApp::HandleDelete()
{
    if (largeFileView_) {
        std::wstring error;
        if (!largeFileView_->Delete(false, error)) ShowError(error);
        return;
    }
    if (buffer_ == nullptr) {
        return;
    }

    GtkTextIter start;
    GtkTextIter end;
    if (gtk_text_buffer_get_selection_bounds(buffer_, &start, &end)) {
        DeleteSelection();
        return;
    }

    gtk_text_buffer_get_iter_at_mark(buffer_, &start, gtk_text_buffer_get_insert(buffer_));
    if (gtk_text_iter_is_end(&start)) return;
    end = start;
    gtk_text_iter_forward_char(&end);

    gtk_text_buffer_begin_user_action(buffer_);
    gtk_text_buffer_delete(buffer_, &start, &end);
    gtk_text_buffer_end_user_action(buffer_);
    document_.SetModified(true);
    UpdateTitle();
    UpdateStatus();
}

void GtkNotepadApp::HandleFind()
{
    FindDialogResult result = ShowFindDialog(Window(), findText_, findMatchCase_, findWholeWord_, findSearchDown_);
    if (!result.accepted || result.text.empty()) {
        return;
    }

    if (!Find(result.text, result.matchCase, result.wholeWord, result.searchDown)) {
        std::wstring message = L"Cannot find \"";
        message += result.text;
        message += L"\".";
        ShowError(message);
    }
}

void GtkNotepadApp::HandleFindNext()
{
    if (findText_.empty()) {
        HandleFind();
        return;
    }

    if (!FindNext(findMatchCase_, findWholeWord_, findSearchDown_)) {
        std::wstring message = L"Cannot find \"";
        message += findText_;
        message += L"\".";
        ShowError(message);
    }
}

void GtkNotepadApp::HandleReplace()
{
    ReplaceDialogResult result = ShowReplaceDialog(
        Window(),
        findText_,
        replaceText_,
        findMatchCase_,
        findWholeWord_,
        findSearchDown_);

    if (result.action == ReplaceDialogAction::Cancel || result.text.empty()) {
        return;
    }

    findText_ = result.text;
    replaceText_ = result.replacement;
    findMatchCase_ = result.matchCase;
    findWholeWord_ = result.wholeWord;
    findSearchDown_ = result.searchDown;

    if (result.action == ReplaceDialogAction::Replace) {
        if (!Replace(result.text, result.replacement, result.matchCase, result.wholeWord, result.searchDown)) {
            std::wstring message = L"Cannot find \"";
            message += result.text;
            message += L"\".";
            ShowError(message);
        }
        return;
    }

    const std::size_t count = ReplaceAll(result.text, result.replacement, result.matchCase, result.wholeWord);
    if (count == 0U) {
        std::wstring message = L"Cannot find \"";
        message += result.text;
        message += L"\".";
        ShowError(message);
    }
}

void GtkNotepadApp::HandleGoTo()
{
    int selectedLine = CurrentLine();
    if (ShowGoToDialog(Window(), selectedLine, MaxLine(), selectedLine)) {
        std::wstring error;
        if (!GoToLine(selectedLine, error)) {
            ShowError(error);
        }
    }
}

void GtkNotepadApp::HandleSelectAll()
{
    SelectAll();
}

void GtkNotepadApp::HandleTimeDate()
{
    InsertTimeDate();
}

void GtkNotepadApp::HandleToggleWordWrap()
{
    SetWordWrap(!wordWrap_);
}

void GtkNotepadApp::HandleChooseFont()
{
    const std::wstring selectedFont = ShowFontDialog(Window(), fontDescription_);
    if (selectedFont.empty()) {
        return;
    }

    std::wstring error;
    if (!SetFont(selectedFont, error)) {
        ShowError(error);
    }
}

void GtkNotepadApp::HandleToggleStatusBar()
{
    SetStatusBarVisible(!statusBarVisible_);
}

void GtkNotepadApp::HandleAbout()
{
    if (automationMode_) {
        return;
    }

    ShowAboutDialog(Window(), CLASSIC_NOTEPAD_VERSION_DISPLAY_W);
}

void GtkNotepadApp::DismissOpenMenus()
{
    automationOpenMenuDepth_ = 0;
    PopdownMappedPopovers(window_);

    if (contextPopover_ != nullptr) {
        gtk_popover_popdown(GTK_POPOVER(contextPopover_));
    }
}

void GtkNotepadApp::DismissOpenMenusAndResetModels()
{
    DismissOpenMenus();

    if (menuBar_ != nullptr && GTK_IS_POPOVER_MENU_BAR(menuBar_)) {
        GMenuModel* model = gtk_popover_menu_bar_get_menu_model(GTK_POPOVER_MENU_BAR(menuBar_));
        if (model != nullptr) {
            g_object_ref(model);
            gtk_popover_menu_bar_set_menu_model(GTK_POPOVER_MENU_BAR(menuBar_), nullptr);
            gtk_popover_menu_bar_set_menu_model(GTK_POPOVER_MENU_BAR(menuBar_), model);
            g_object_unref(model);
        }
    }
}

int GtkNotepadApp::AutomationMappedMenuPopoverCount() const
{
    return std::max(automationOpenMenuDepth_, CountMappedPopovers(window_));
}

bool GtkNotepadApp::AutomationActivateMenuLabel(const std::wstring& label)
{
    if (window_ == nullptr) {
        return false;
    }

    if (!gtk_widget_get_mapped(window_)) {
        gtk_window_present(GTK_WINDOW(window_));
        PumpEvents();
    }

    const std::string utf8Label = Utf8FromWide(label);
    if (utf8Label.empty()) {
        return false;
    }

    const bool activated = ActivateFirstWidgetWithLabel(window_, utf8Label.c_str());
    PumpEvents();
    if (activated) {
        if (label == L"File" || label == L"Edit" || label == L"Format" || label == L"View" || label == L"Help") {
            automationOpenMenuDepth_ = 1;
        } else if (label == L"Appearance") {
            automationOpenMenuDepth_ = std::max(1, automationOpenMenuDepth_) + 1;
        } else {
            automationOpenMenuDepth_ = 0;
        }
    }
    return activated;
}

void GtkNotepadApp::HandleWindowPress(double x, double y)
{
    if (window_ == nullptr) {
        return;
    }

    if (menuBar_ != nullptr) {
        graphene_rect_t menuBounds {};
        if (gtk_widget_compute_bounds(menuBar_, window_, &menuBounds) &&
            x >= menuBounds.origin.x &&
            x < menuBounds.origin.x + menuBounds.size.width &&
            y >= menuBounds.origin.y &&
            y < menuBounds.origin.y + menuBounds.size.height) {
            PopdownMappedPopovers(window_);
            return;
        }
    }

    DismissOpenMenusAndResetModels();
}

void GtkNotepadApp::HandleEditorPress(GtkGestureClick* gesture, unsigned int button, double x, double y)
{
    if (button != GDK_BUTTON_SECONDARY || textView_ == nullptr) {
        return;
    }

    DismissOpenMenusAndResetModels();
    gtk_widget_grab_focus(textView_);
#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
    if (spelling_ != nullptr) {
        spelling_->MoveCursorToContextPosition(GTK_TEXT_VIEW(textView_), x, y);
    }
#endif
    PrepareSpellingContextAtCursor();

    const GdkRectangle point {static_cast<int>(x), static_cast<int>(y), 1, 1};
    ShowEditorContextMenuAt(point);

    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
}

bool GtkNotepadApp::HandleEditorKeyboardContextMenu()
{
    if (textView_ == nullptr || buffer_ == nullptr) {
        return false;
    }

    DismissOpenMenusAndResetModels();
    gtk_widget_grab_focus(textView_);
    PrepareSpellingContextAtCursor();

    GtkTextIter cursor;
    gtk_text_buffer_get_iter_at_mark(buffer_, &cursor, gtk_text_buffer_get_insert(buffer_));
    GdkRectangle strong {};
    gtk_text_view_get_cursor_locations(GTK_TEXT_VIEW(textView_), &cursor, &strong, nullptr);

    int windowX = 0;
    int windowY = 0;
    gtk_text_view_buffer_to_window_coords(
        GTK_TEXT_VIEW(textView_),
        GTK_TEXT_WINDOW_WIDGET,
        strong.x,
        strong.y + strong.height,
        &windowX,
        &windowY);

    const GdkRectangle point { windowX, windowY, 1, 1 };
    ShowEditorContextMenuAt(point);
    return true;
}

void GtkNotepadApp::HandleLargeEditorContextMenu(double x, double y, std::uint64_t position)
{
    if (largeFileView_ == nullptr) return;
    DismissOpenMenusAndResetModels();
    largeFileView_->Focus();
    PrepareSpellingContextAtPosition(position);
    const GdkRectangle point { static_cast<int>(x), static_cast<int>(y), 1, 1 };
    ShowEditorContextMenuAt(point);
}

void GtkNotepadApp::OnContextPopoverClosed(GtkWidget* popover)
{
    if (popover == nullptr) {
        return;
    }

    if (contextPopover_ == popover) {
        contextPopover_ = nullptr;
    }

    gtk_widget_unparent(popover);
}

bool GtkNotepadApp::NewDocument()
{
    ShowNormalEditor();
    document_.ResetUntitled();
    SetBufferText(L"", false);
    UpdateTitle();
    UpdateStatus();
    return true;
}

void GtkNotepadApp::ShowNormalEditor()
{
    if (largeFileView_ != nullptr) {
        GtkWidget* largeWidget = largeFileView_->Widget();
        if (root_ != nullptr && largeWidget != nullptr && gtk_widget_get_parent(largeWidget) == root_) {
            gtk_box_remove(GTK_BOX(root_), largeWidget);
        }
        largeFileView_.reset();
    }
    SetNormalEditorVisible(true);
}

void GtkNotepadApp::SetNormalEditorVisible(bool visible)
{
    if (editorContainer_) gtk_widget_set_visible(editorContainer_, visible);
    // The GTK print operation paginates the native text buffer only.
    if (window_) {
        if (auto* print = g_action_map_lookup_action(G_ACTION_MAP(window_), "print")) {
            g_simple_action_set_enabled(G_SIMPLE_ACTION(print), visible);
        }
    }
}

bool GtkNotepadApp::OpenLargeFile(const std::wstring& path, std::wstring& errorMessage)
{
    auto view = std::make_unique<GtkLargeFileView>();
    view->SetFont(fontDescription_);
    view->SetDarkMode(darkModeEnabled_);
    view->SetWordWrap(wordWrap_);
    if (!view->Open(path, errorMessage)) return false;
    // Keep the current unsaved document if the candidate fails validation.
    if (IsModified() && !view->WaitForIndex(errorMessage)) return false;
    document_.OpenReadOnlyLargeFile(path, view->Encoding());
    if (root_ != nullptr) {
        if (largeFileView_ != nullptr) {
            GtkWidget* previousWidget = largeFileView_->Widget();
            if (previousWidget != nullptr && gtk_widget_get_parent(previousWidget) == root_) {
                gtk_box_remove(GTK_BOX(root_), previousWidget);
            }
        }
        GtkWidget* largeWidget = view->Widget();
        gtk_widget_set_hexpand(largeWidget, TRUE);
        gtk_widget_set_vexpand(largeWidget, TRUE);
        gtk_box_insert_child_after(GTK_BOX(root_), largeWidget, menuBar_);
        SetNormalEditorVisible(false);
        if (!largeFileView_) SetBufferText(L"", false);
        largeFileView_.reset();
    }
    largeFileView_ = std::move(view);
    largeFileView_->SetChangedCallback([this] {
        UpdateTitle();
        UpdateStatus();
    });
    largeFileView_->SetContextMenuCallback([this](double x, double y, std::uint64_t position) {
        HandleLargeEditorContextMenu(x, y, position);
    });
#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
    largeFileView_->SetSpellCheckCallback([this](const std::wstring& text) {
        std::vector<classic_notepad::SpellIssue> issues;
        if (spelling_ != nullptr && SpellCheckAvailable()) issues = spelling_->CheckText(text);
        return issues;
    });
#endif
    UpdateTitle();
    UpdateStatus();
    g_idle_add([](gpointer userData) -> gboolean {
        auto* app = static_cast<GtkNotepadApp*>(userData);
        if (app->largeFileView_ != nullptr) app->largeFileView_->Focus();
        return G_SOURCE_REMOVE;
    }, this);
    return true;
}

bool GtkNotepadApp::OpenFile(const std::wstring& path, std::wstring& errorMessage)
{
    std::uint64_t fileSize = 0;
    std::wstring sizeError;
    if (GtkLargeFileView::ShouldUse(path, fileSize, sizeError)) {
        return OpenLargeFile(path, errorMessage);
    }

    Document::StagedLoad staged;
    if (!document_.PrepareLoad(path, staged, errorMessage)) {
        UpdateTitle();
        UpdateStatus();
        return false;
    }
    if (staged.NeedsLongLineEditor()) {
        staged = {};
        return OpenLargeFile(path, errorMessage);
    }

    ShowNormalEditor();
    auto editorText = std::move(staged.editorText);
    document_.CommitLoad(std::move(staged));
    SetBufferText(editorText, false);
    UpdateTitle();
    UpdateStatus();
    return true;
}

bool GtkNotepadApp::Save(std::wstring& errorMessage)
{
    if (largeFileView_ != nullptr) {
        if (!document_.HasPath()) { errorMessage = L"No file path has been selected."; return false; }
        SetBusyCursor(true);
        const bool saved = largeFileView_->SaveTo(document_.Path(), errorMessage);
        SetBusyCursor(false);
        return saved;
    }
    if (!document_.Save(GetText(), errorMessage)) {
        return false;
    }

    UpdateTitle();
    UpdateStatus();
    return true;
}

bool GtkNotepadApp::SaveAs(const std::wstring& path, std::wstring& errorMessage)
{
    if (largeFileView_ != nullptr) {
        SetBusyCursor(true);
        const bool saved = largeFileView_->SaveTo(path, errorMessage);
        SetBusyCursor(false);
        if (!saved) return false;
        document_.OpenReadOnlyLargeFile(path, largeFileView_->Encoding());
        UpdateTitle();
        UpdateStatus();
        return true;
    }
    if (!document_.SaveAs(path, GetText(), errorMessage)) {
        return false;
    }

    UpdateTitle();
    UpdateStatus();
    return true;
}

bool GtkNotepadApp::ConfirmDiscard()
{
    if (automationMode_ || !IsModified()) {
        return true;
    }

    const DirtyPromptResult result = ShowDirtyPrompt(Window(), document_.DisplayName());
    if (result == DirtyPromptResult::Save) {
        return HandleSave();
    }

    return result == DirtyPromptResult::Discard;
}

void GtkNotepadApp::CreateNewDocumentForPath(const std::wstring& path)
{
    document_.ResetNewFile(path);
    SetBufferText(L"", false);
    UpdateTitle();
    UpdateStatus();
}

void GtkNotepadApp::HandleInitialFilePath(bool createMissingWithoutPrompt)
{
    if (initialPath_.empty()) {
        SetInitialTitleAndStatus();
        return;
    }

    if (MissingFilePath(initialPath_)) {
        if (createMissingWithoutPrompt || ConfirmCreateMissingFile(Window(), initialPath_)) {
            CreateNewDocumentForPath(initialPath_);
        } else {
            document_.ResetUntitled();
            SetInitialTitleAndStatus();
        }
        return;
    }

    std::wstring error;
    if (!OpenFile(initialPath_, error)) {
        document_.ResetUntitled();
        SetInitialTitleAndStatus();
        ShowError(error);
    }
}

void GtkNotepadApp::UpdateTitle()
{
    title_.clear();
    if (IsModified()) {
        title_ += L"*";
    }

    title_ += document_.DisplayName();
    title_ += L" - Classic Notepad";

    if (window_ != nullptr) {
        const std::string utf8Title = Utf8FromWide(title_);
        gtk_window_set_title(GTK_WINDOW(window_), utf8Title.c_str());
    }
}

void GtkNotepadApp::UpdateStatus()
{
    if (largeFileView_ != nullptr) {
        const GtkLargeFileView::State state = largeFileView_->GetState();
        statusText_ = L"Ln ";
        statusText_ += classic_notepad::FormatNumberWithSeparators(static_cast<std::size_t>(state.caretLine + 1U));
        statusText_ += L", Col ";
        statusText_ += classic_notepad::FormatNumberWithSeparators(static_cast<std::size_t>(state.caretColumn + 1U));
        statusText_ += L" | ";
        statusText_ += FormatCharacterCount(static_cast<std::size_t>(state.displayedCharacters));
        statusText_ += L" | ";
        if (!state.encodingValid) statusText_ += L"Invalid encoding (read-only)";
        else if (!state.indexingComplete) statusText_ += L"Indexing";
        else statusText_ += FormatLineEnding(state.lineEndings.style);
        statusText_ += L" | ";
        statusText_ += classic_notepad::FormatEncoding(document_.Encoding());
        if (statusLabel_ != nullptr) {
            const std::string utf8Status = Utf8FromWide(statusText_);
            gtk_label_set_text(GTK_LABEL(statusLabel_), utf8Status.c_str());
        }
        return;
    }
    int line = 1;
    int column = 1;

    if (buffer_ != nullptr) {
        GtkTextIter cursor;
        gtk_text_buffer_get_iter_at_mark(buffer_, &cursor, gtk_text_buffer_get_insert(buffer_));
        line = gtk_text_iter_get_line(&cursor) + 1;
        column = gtk_text_iter_get_line_offset(&cursor) + 1;
    }

    const auto count = buffer_ ? gtk_text_buffer_get_char_count(buffer_) : 0;

    statusText_ = L"Ln ";
    statusText_ += classic_notepad::FormatNumberWithSeparators(static_cast<std::size_t>(std::max(1, line)));
    statusText_ += L", Col ";
    statusText_ += classic_notepad::FormatNumberWithSeparators(static_cast<std::size_t>(std::max(1, column)));
    statusText_ += L" | ";
    statusText_ += classic_notepad::FormatCharacterCount(static_cast<std::size_t>(count));
    statusText_ += L" | ";
    statusText_ += classic_notepad::FormatLineEnding(document_.LineEnding());
    statusText_ += L" | ";
    statusText_ += classic_notepad::FormatEncoding(document_.Encoding());

    if (statusLabel_ != nullptr) {
        const std::string utf8Status = Utf8FromWide(statusText_);
        gtk_label_set_text(GTK_LABEL(statusLabel_), utf8Status.c_str());
    }
}

void GtkNotepadApp::ShowError(const std::wstring& message)
{
    if (automationMode_) {
        return;
    }

    ShowErrorDialog(Window(), message);
}

void GtkNotepadApp::SetText(const std::wstring& text)
{
    if (largeFileView_ != nullptr) {
        largeFileView_->SelectAll();
        std::wstring error;
        if (!largeFileView_->ReplaceSelection(text, error)) ShowError(error);
        return;
    }
    SetBufferText(text, true);
    UpdateTitle();
    UpdateStatus();
}

void GtkNotepadApp::InsertText(const std::wstring& text)
{
    ReplaceSelection(text);
}

bool GtkNotepadApp::GetSelectedText(std::wstring& text, std::wstring& errorMessage) const
{
    text.clear();
    if (largeFileView_) return largeFileView_->GetSelectedText(text, errorMessage);
    GtkTextIter start, end;
    if (buffer_ && gtk_text_buffer_get_selection_bounds(buffer_, &start, &end)) {
        char* selected = gtk_text_buffer_get_text(buffer_, &start, &end, TRUE);
        text = NormalizeLineEndingsForEditor(WideFromUtf8(selected));
        g_free(selected);
    }
    return true;
}

void GtkNotepadApp::ReplaceSelection(const std::wstring& text)
{
    if (largeFileView_ != nullptr) {
        std::wstring error;
        if (!largeFileView_->ReplaceSelection(text, error)) ShowError(error);
        return;
    }
    if (buffer_ == nullptr) {
        return;
    }

    gtk_text_buffer_begin_user_action(buffer_);
    GtkTextIter start;
    GtkTextIter end;
    if (gtk_text_buffer_get_selection_bounds(buffer_, &start, &end)) {
        gtk_text_buffer_delete(buffer_, &start, &end);
        gtk_text_buffer_get_iter_at_mark(buffer_, &start, gtk_text_buffer_get_insert(buffer_));
    } else {
        gtk_text_buffer_get_iter_at_mark(buffer_, &start, gtk_text_buffer_get_insert(buffer_));
    }

    const std::string utf8Text = Utf8FromWide(text);
    gtk_text_buffer_insert(buffer_, &start, utf8Text.c_str(), static_cast<int>(utf8Text.size()));
    gtk_text_buffer_end_user_action(buffer_);
    document_.SetModified(true);
    UpdateTitle();
    UpdateStatus();
}

std::wstring GtkNotepadApp::GetText() const
{
    return classic_notepad::NormalizeLineEndingsForEditor(GetRawText());
}

std::wstring GtkNotepadApp::GetRawText() const
{
    if (buffer_ == nullptr || largeFileView_) {
        return {};
    }

    GtkTextIter start;
    GtkTextIter end;
    gtk_text_buffer_get_start_iter(buffer_, &start);
    gtk_text_buffer_get_end_iter(buffer_, &end);

    char* text = gtk_text_buffer_get_text(buffer_, &start, &end, TRUE);
    const std::wstring wideText = WideFromUtf8(text);
    g_free(text);

    return wideText;
}

std::wstring GtkNotepadApp::GetTitle() const
{
    return title_;
}

bool GtkNotepadApp::IsModified() const
{
    return largeFileView_ != nullptr ? largeFileView_->GetState().modified : document_.IsModified();
}

void GtkNotepadApp::SetBusyCursor(bool busy)
{
    if (window_ == nullptr) return;
    gtk_widget_set_cursor_from_name(window_, busy ? "wait" : nullptr);
    if (largeFileView_ != nullptr && largeFileView_->DrawingArea() != nullptr) {
        gtk_widget_set_cursor_from_name(largeFileView_->DrawingArea(), busy ? "wait" : nullptr);
    }
    GdkDisplay* display = gtk_widget_get_display(window_);
    if (display != nullptr) gdk_display_flush(display);
    PumpEvents();
}

GtkNotepadApp::AutomationDocumentMetadata GtkNotepadApp::GetDocumentMetadata() const
{
    AutomationDocumentMetadata metadata;
    metadata.path = document_.Path();
    metadata.displayName = document_.DisplayName();
    metadata.hasPath = document_.HasPath();
    metadata.encoding = classic_notepad::FormatEncoding(document_.Encoding());
    metadata.lineEnding = classic_notepad::FormatLineEnding(document_.LineEnding());
    metadata.saveLineEnding = classic_notepad::FormatLineEnding(document_.SaveLineEnding());
    if (largeFileView_) {
        const auto state = largeFileView_->GetState();
        metadata.lineEnding = FormatLineEnding(state.lineEndings.style);
        metadata.saveLineEnding = FormatLineEnding(state.lineEndings.dominantStyle);
    }
    return metadata;
}

std::wstring GtkNotepadApp::GetStatusText() const
{
    return statusText_;
}

GtkNotepadApp::AutomationSelection GtkNotepadApp::GetSelection() const
{
    AutomationSelection selection;
    if (largeFileView_ != nullptr) {
        const GtkLargeFileView::State state = largeFileView_->GetState();
        selection.start = static_cast<std::size_t>(std::min(state.selectionStart, state.selectionEnd));
        selection.end = static_cast<std::size_t>(std::max(state.selectionStart, state.selectionEnd));
        return selection;
    }
    if (buffer_ == nullptr) {
        return selection;
    }

    GtkTextIter start;
    GtkTextIter end;
    const std::wstring rawText = GetRawText();
    if (gtk_text_buffer_get_selection_bounds(buffer_, &start, &end)) {
        selection.start = EditorOffsetFromBufferOffset(rawText, static_cast<std::size_t>(gtk_text_iter_get_offset(&start)));
        selection.end = EditorOffsetFromBufferOffset(rawText, static_cast<std::size_t>(gtk_text_iter_get_offset(&end)));
        return selection;
    }

    gtk_text_buffer_get_iter_at_mark(buffer_, &start, gtk_text_buffer_get_insert(buffer_));
    selection.start = EditorOffsetFromBufferOffset(rawText, static_cast<std::size_t>(gtk_text_iter_get_offset(&start)));
    selection.end = selection.start;
    return selection;
}

void GtkNotepadApp::SetSelection(std::size_t selectionStart, std::size_t selectionEnd)
{
    if (largeFileView_ != nullptr) {
        std::wstring error;
        if (!largeFileView_->SetSelection(selectionStart, selectionEnd, error)) ShowError(error);
        return;
    }
    if (buffer_ == nullptr) {
        return;
    }

    GtkTextIter start;
    GtkTextIter end;
    const std::wstring rawText = GetRawText();
    const std::size_t bufferStart = BufferOffsetFromEditorOffset(rawText, selectionStart);
    const std::size_t bufferEnd = BufferOffsetFromEditorOffset(rawText, selectionEnd);
    gtk_text_buffer_get_iter_at_offset(buffer_, &start, static_cast<int>(ClampOffset(bufferStart)));
    gtk_text_buffer_get_iter_at_offset(buffer_, &end, static_cast<int>(ClampOffset(bufferEnd)));
    gtk_text_buffer_select_range(buffer_, &start, &end);
    UpdateStatus();
}

void GtkNotepadApp::SelectAll()
{
    if (largeFileView_ != nullptr) {
        largeFileView_->SelectAll();
        return;
    }
    if (buffer_ == nullptr) {
        return;
    }

    GtkTextIter start;
    GtkTextIter end;
    gtk_text_buffer_get_start_iter(buffer_, &start);
    gtk_text_buffer_get_end_iter(buffer_, &end);
    gtk_text_buffer_select_range(buffer_, &start, &end);
    UpdateStatus();
}

void GtkNotepadApp::Undo()
{
    if (largeFileView_ != nullptr) {
        std::wstring error;
        if (!largeFileView_->Undo(error) && !error.empty()) ShowError(error);
        return;
    }
    if (buffer_ == nullptr) {
        return;
    }

    gtk_text_buffer_undo(buffer_);
    UpdateTitle();
    UpdateStatus();
}

bool GtkNotepadApp::Copy()
{
    GtkWidget* widget = largeFileView_ ? largeFileView_->DrawingArea() : textView_;
    if (!widget) return false;
    std::wstring text, error;
    if (!GetSelectedText(text, error)) {
        ShowError(error);
        return false;
    }
    if (text.empty()) return false;
    GdkClipboard* clipboard = gtk_widget_get_clipboard(widget);
    if (!clipboard) return false;
    const auto utf8 = Utf8FromWide(text);
    gdk_clipboard_set_text(clipboard, utf8.c_str());
    return true;
}

void GtkNotepadApp::Cut()
{
    if (Copy()) DeleteSelection();
}

void GtkNotepadApp::Paste()
{
    GtkWidget* clipboardWidget = largeFileView_ != nullptr ? largeFileView_->DrawingArea() : textView_;
    const std::wstring text = ReadClipboardText(clipboardWidget);
    if (!text.empty()) {
        ReplaceSelection(text);
    }
}

void GtkNotepadApp::DeleteSelection()
{
    if (largeFileView_ != nullptr) {
        std::wstring error;
        if (!largeFileView_->DeleteSelection(error)) ShowError(error);
        return;
    }
    if (buffer_ == nullptr) {
        return;
    }

    GtkTextIter start;
    GtkTextIter end;
    if (gtk_text_buffer_get_selection_bounds(buffer_, &start, &end)) {
        gtk_text_buffer_begin_user_action(buffer_);
        gtk_text_buffer_delete(buffer_, &start, &end);
        gtk_text_buffer_end_user_action(buffer_);
        document_.SetModified(true);
        UpdateTitle();
        UpdateStatus();
    }
}

bool GtkNotepadApp::Find(const std::wstring& text, bool matchCase, bool wholeWord, bool searchDown)
{
    if (text.empty()) {
        return false;
    }

    findText_ = text;
    findMatchCase_ = matchCase;
    findWholeWord_ = wholeWord;
    findSearchDown_ = searchDown;
    if (largeFileView_ != nullptr) {
        std::wstring error;
        const bool found = largeFileView_->Find(text, matchCase, wholeWord, searchDown, error);
        if (!error.empty()) ShowError(error);
        return found;
    }
    if (searchDown) {
        SetSelection(0, 0);
    } else {
        const std::size_t textLength = GetText().size();
        SetSelection(textLength, textLength);
    }

    return FindNext(matchCase, wholeWord, searchDown);
}

bool GtkNotepadApp::FindNext(bool matchCase, bool wholeWord, bool searchDown)
{
    if (findText_.empty()) {
        return false;
    }

    if (largeFileView_ != nullptr) {
        std::wstring error;
        const bool found = largeFileView_->Find(findText_, matchCase, wholeWord, searchDown, error);
        if (!error.empty()) ShowError(error);
        return found;
    }

    const std::wstring text = GetText();
    if (text.empty() || findText_.size() > text.size()) {
        return false;
    }

    const AutomationSelection selection = GetSelection();
    const std::size_t selectionStart = std::min(selection.start, selection.end);
    const std::size_t selectionEnd = std::max(selection.start, selection.end);
    const std::size_t lastPossible = text.size() - findText_.size();

    if (searchDown) {
        const std::size_t startPosition = std::min(selectionEnd, text.size());
        for (std::size_t position = startPosition; position <= lastPossible; ++position) {
            if (TextMatchesAt(text, position, findText_, matchCase, wholeWord)) {
                SetSelection(position, position + findText_.size());
                findMatchCase_ = matchCase;
                findWholeWord_ = wholeWord;
                findSearchDown_ = searchDown;
                return true;
            }
        }
    } else if (selectionStart > 0U) {
        std::size_t position = std::min<std::size_t>(selectionStart - 1U, lastPossible);
        for (;;) {
            if (TextMatchesAt(text, position, findText_, matchCase, wholeWord)) {
                SetSelection(position, position + findText_.size());
                findMatchCase_ = matchCase;
                findWholeWord_ = wholeWord;
                findSearchDown_ = searchDown;
                return true;
            }

            if (position == 0U) {
                break;
            }
            --position;
        }
    }

    return false;
}

bool GtkNotepadApp::Replace(
    const std::wstring& text,
    const std::wstring& replacement,
    bool matchCase,
    bool wholeWord,
    bool searchDown)
{
    if (text.empty()) {
        return false;
    }

    findText_ = text;
    replaceText_ = replacement;
    findMatchCase_ = matchCase;
    findWholeWord_ = wholeWord;
    findSearchDown_ = searchDown;

    if (largeFileView_ != nullptr) {
        std::wstring error;
        const bool matches = largeFileView_->SelectionMatches(text, matchCase, wholeWord, error);
        if (error.empty() && (matches || largeFileView_->Find(text, matchCase, wholeWord, searchDown, error)) &&
            largeFileView_->ReplaceSelection(replacement, error)) return true;
        if (!error.empty()) ShowError(error);
        return false;
    }

    const std::wstring currentText = GetText();
    const AutomationSelection selection = GetSelection();
    const std::size_t selectionStart = std::min(selection.start, selection.end);
    const std::size_t selectionEnd = std::max(selection.start, selection.end);
    const bool selectionMatches =
        selectionEnd > selectionStart &&
        selectionEnd - selectionStart == text.size() &&
        TextMatchesAt(currentText, selectionStart, text, matchCase, wholeWord);
    if (!selectionMatches &&
        !FindNext(matchCase, wholeWord, searchDown)) {
        return false;
    }

    const AutomationSelection foundSelection = GetSelection();
    const std::size_t foundStart = std::min(foundSelection.start, foundSelection.end);
    const std::size_t foundEnd = std::max(foundSelection.start, foundSelection.end);
    if (foundEnd <= foundStart ||
        foundEnd - foundStart != text.size() ||
        !TextMatchesAt(GetText(), foundStart, text, matchCase, wholeWord)) {
        return false;
    }

    ReplaceSelection(replacement);
    return true;
}

std::size_t GtkNotepadApp::ReplaceAll(
    const std::wstring& text,
    const std::wstring& replacement,
    bool matchCase,
    bool wholeWord)
{
    if (text.empty()) {
        return 0;
    }

    findText_ = text;
    replaceText_ = replacement;
    findMatchCase_ = matchCase;
    findWholeWord_ = wholeWord;

    if (largeFileView_ != nullptr) {
        std::wstring error;
        const std::uint64_t count = largeFileView_->ReplaceAll(text, replacement, matchCase, wholeWord, error);
        if (!error.empty()) ShowError(error);
        return static_cast<std::size_t>(std::min<std::uint64_t>(count, (std::numeric_limits<std::size_t>::max)()));
    }

    const std::wstring sourceText = GetText();
    std::wstring replaced;
    replaced.reserve(sourceText.size());

    std::size_t replacementCount = 0;
    for (std::size_t position = 0; position < sourceText.size();) {
        if (TextMatchesAt(sourceText, position, text, matchCase, wholeWord)) {
            replaced += replacement;
            position += text.size();
            ++replacementCount;
        } else {
            replaced.push_back(sourceText[position]);
            ++position;
        }
    }

    if (replacementCount == 0U) {
        return 0;
    }

    SetText(replaced);
    SetSelection(0, 0);
    return replacementCount;
}

bool GtkNotepadApp::GoToLine(int lineNumber, std::wstring& errorMessage)
{
    if (largeFileView_ != nullptr) {
        return lineNumber > 0 && largeFileView_->GoToLine(static_cast<std::uint64_t>(lineNumber), errorMessage);
    }
    const int maxLine = MaxLine();
    if (lineNumber < 1 || lineNumber > maxLine) {
        errorMessage = L"Line number must be between 1 and ";
        errorMessage += std::to_wstring(maxLine);
        errorMessage += L".";
        return false;
    }

    const std::wstring text = GetText();
    int currentLine = 1;
    std::size_t offset = 0;
    while (currentLine < lineNumber && offset < text.size()) {
        if (text[offset] == L'\n') {
            ++currentLine;
        }
        ++offset;
    }

    SetSelection(offset, offset);
    return true;
}

void GtkNotepadApp::InsertTimeDate()
{
    ReplaceSelection(BuildTimeDateText());
}

void GtkNotepadApp::SetWordWrap(bool enabled)
{
    wordWrap_ = enabled;
    if (largeFileView_) largeFileView_->SetWordWrap(enabled);
    if (textView_ != nullptr) {
        gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(textView_), enabled ? GTK_WRAP_WORD_CHAR : GTK_WRAP_NONE);
    }

    if (window_ != nullptr) {
        GAction* action = g_action_map_lookup_action(G_ACTION_MAP(window_), "word-wrap");
        if (G_IS_SIMPLE_ACTION(action)) {
            g_simple_action_set_state(G_SIMPLE_ACTION(action), g_variant_new_boolean(wordWrap_));
        }
    }
}

bool GtkNotepadApp::GetWordWrap() const
{
    return wordWrap_;
}

void GtkNotepadApp::SetStatusBarVisible(bool visible)
{
    statusBarVisible_ = visible;
    if (statusBar_ != nullptr) {
        gtk_widget_set_visible(statusBar_, visible);
    }

    if (window_ != nullptr) {
        GAction* action = g_action_map_lookup_action(G_ACTION_MAP(window_), "status-bar");
        if (G_IS_SIMPLE_ACTION(action)) {
            g_simple_action_set_state(G_SIMPLE_ACTION(action), g_variant_new_boolean(statusBarVisible_));
        }
    }

}

bool GtkNotepadApp::GetStatusBarVisible() const
{
    return statusBarVisible_;
}

bool GtkNotepadApp::SetFont(const std::wstring& fontDescription, std::wstring& errorMessage)
{
    const std::string utf8Description = Utf8FromWide(fontDescription);
    if (utf8Description.empty()) {
        errorMessage = L"Font description cannot be empty.";
        return false;
    }

    PangoFontDescription* description = pango_font_description_from_string(utf8Description.c_str());
    if (description == nullptr || pango_font_description_get_family(description) == nullptr) {
        if (description != nullptr) {
            pango_font_description_free(description);
        }
        errorMessage = L"Font description is invalid.";
        return false;
    }

    char* normalized = pango_font_description_to_string(description);
    fontDescription_ = normalized != nullptr ? WideFromUtf8(normalized) : fontDescription;
    if (normalized != nullptr) {
        g_free(normalized);
    }
    pango_font_description_free(description);

    ApplyFont();
    UpdateStatus();
    return true;
}

std::wstring GtkNotepadApp::GetFont() const
{
    return fontDescription_;
}

bool GtkNotepadApp::SetPageMargins(const AutomationPageMargins& margins, std::wstring& errorMessage)
{
    if (margins.left < 0 || margins.top < 0 || margins.right < 0 || margins.bottom < 0) {
        errorMessage = L"Page margins must be non-negative.";
        return false;
    }

    pageMargins_ = margins;
    GtkPageSetup* pageSetup = EnsurePageSetup();
    gtk_page_setup_set_left_margin(pageSetup, static_cast<double>(pageMargins_.left) / 1000.0, GTK_UNIT_INCH);
    gtk_page_setup_set_top_margin(pageSetup, static_cast<double>(pageMargins_.top) / 1000.0, GTK_UNIT_INCH);
    gtk_page_setup_set_right_margin(pageSetup, static_cast<double>(pageMargins_.right) / 1000.0, GTK_UNIT_INCH);
    gtk_page_setup_set_bottom_margin(pageSetup, static_cast<double>(pageMargins_.bottom) / 1000.0, GTK_UNIT_INCH);
    return true;
}

GtkNotepadApp::AutomationPageMargins GtkNotepadApp::GetPageMargins() const
{
    return pageMargins_;
}

bool GtkNotepadApp::PrintToTestSink(const std::wstring& path, std::wstring& errorMessage) const
{
    if (largeFileView_) {
        errorMessage = L"Printing is unavailable for mapped documents.";
        return false;
    }
    const std::wstring sinkText = BuildPrintSinkText(L"linux", fontDescription_, pageMargins_, GetText());
    return WriteUtf8TextFile(path, sinkText, errorMessage);
}

classic_notepad::AppearanceTheme GtkNotepadApp::AppearanceTheme() const
{
    return appearanceTheme_;
}

bool GtkNotepadApp::DarkModeEnabled() const
{
    return darkModeEnabled_;
}

bool GtkNotepadApp::HighContrastThemeActive() const
{
    return highContrastThemeActive_;
}

void GtkNotepadApp::SetAppearanceTheme(classic_notepad::AppearanceTheme theme)
{
    appearanceTheme_ = theme;
    ApplyAppearance();
}

void GtkNotepadApp::RefreshAppearanceFromSystem()
{
    if (appearanceTheme_ == classic_notepad::AppearanceTheme::System) {
        ApplyAppearance();
    }
}

classic_notepad::SpellCapability GtkNotepadApp::SpellCheckCapability() const
{
#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
    return spelling_ == nullptr ? classic_notepad::SpellCapability::MissingBackend : spelling_->Capability();
#else
    return classic_notepad::SpellCapability::DisabledByBuild;
#endif
}

std::wstring GtkNotepadApp::SpellCheckLanguage() const
{
#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
    return spelling_ == nullptr ? std::wstring() : WideFromUtf8(spelling_->LanguageCode());
#else
    return {};
#endif
}

bool GtkNotepadApp::SpellCheckAvailable() const
{
    return SpellCheckCapability() == classic_notepad::SpellCapability::Available;
}

std::vector<GtkNotepadApp::AutomationSpellingIssue> GtkNotepadApp::CheckSpelling(const std::wstring& text) const
{
    std::vector<AutomationSpellingIssue> issues;
#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
    if (spelling_ == nullptr || !SpellCheckAvailable()) {
        return issues;
    }

    for (const classic_notepad::SpellIssue& issue : spelling_->CheckText(text)) {
        issues.push_back({ issue.startUtf16, issue.lengthUtf16, {}, L"spell" });
    }
#else
    (void)text;
#endif
    return issues;
}

std::vector<std::wstring> GtkNotepadApp::SuggestSpelling(const std::wstring& word, std::size_t limit) const
{
#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
    if (spelling_ != nullptr && SpellCheckAvailable()) {
        return spelling_->Suggest(word, limit);
    }
#else
    (void)word;
    (void)limit;
#endif
    return {};
}

bool GtkNotepadApp::IgnoreSpelling(const std::wstring& word, std::wstring& errorMessage)
{
#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
    if (spelling_ != nullptr && spelling_->IgnoreOnce(word)) {
        if (largeFileView_ != nullptr) largeFileView_->InvalidateSpelling();
        return true;
    }
#else
    (void)word;
#endif
    errorMessage = L"Spell checking is unavailable.";
    return false;
}

bool GtkNotepadApp::AddSpelling(const std::wstring& word, bool dryRun, std::wstring& errorMessage)
{
#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
    if (spelling_ != nullptr && spelling_->AddToDictionary(word, dryRun)) {
        if (!dryRun && largeFileView_ != nullptr) largeFileView_->InvalidateSpelling();
        return true;
    }
#else
    (void)word;
    (void)dryRun;
#endif
    errorMessage = L"Spell checking is unavailable.";
    return false;
}

void GtkNotepadApp::OnBufferChanged()
{
    if (suppressChange_) {
        return;
    }

    document_.SetModified(true);
#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
    if (spelling_ != nullptr) {
        spelling_->InvalidateAll();
    }
#endif
    UpdateTitle();
    UpdateStatus();
}

void GtkNotepadApp::OnCursorMoved()
{
    UpdateStatus();
}

void GtkNotepadApp::OnWindowDestroyed()
{
    if (largeFileView_ != nullptr) {
        largeFileView_->Close();
        largeFileView_.reset();
    }
    GtkSettings* settings = gtk_settings_get_default();
    if (settings != nullptr) {
        g_signal_handlers_disconnect_by_data(settings, this);
    }

#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
    spelling_.reset();
#endif
    window_ = nullptr;
    root_ = nullptr;
    menuBar_ = nullptr;
    editorContainer_ = nullptr;
    contextPopover_ = nullptr;
    textView_ = nullptr;
    buffer_ = nullptr;
    statusBar_ = nullptr;
    statusLabel_ = nullptr;

    if (contextMenuModel_ != nullptr) {
        g_object_unref(contextMenuModel_);
        contextMenuModel_ = nullptr;
    }

    if (application_ != nullptr) {
        g_application_quit(G_APPLICATION(application_));
    }
}

std::wstring GtkNotepadApp::BuildTimeDateText() const
{
    std::time_t now = std::time(nullptr);
    std::tm localTime {};
#if defined(_WIN32)
    localtime_s(&localTime, &now);
#else
    localtime_r(&now, &localTime);
#endif

    char buffer[128] {};
    if (std::strftime(buffer, sizeof(buffer), "%H:%M %x", &localTime) == 0U) {
        return L"";
    }

    return WideFromUtf8(buffer);
}

int GtkNotepadApp::CurrentLine() const
{
    if (largeFileView_ != nullptr) {
        return static_cast<int>(std::min<std::uint64_t>(largeFileView_->GetState().caretLine + 1U,
            static_cast<std::uint64_t>((std::numeric_limits<int>::max)())));
    }
    if (buffer_ == nullptr) {
        return 1;
    }

    GtkTextIter cursor;
    gtk_text_buffer_get_iter_at_mark(buffer_, &cursor, gtk_text_buffer_get_insert(buffer_));
    return gtk_text_iter_get_line(&cursor) + 1;
}

int GtkNotepadApp::MaxLine() const
{
    if (largeFileView_ != nullptr) {
        return static_cast<int>(std::min<std::uint64_t>(largeFileView_->GetState().lineCount,
            static_cast<std::uint64_t>((std::numeric_limits<int>::max)())));
    }
    const std::wstring text = GetText();
    int lineCount = 1;
    for (wchar_t character : text) {
        if (character == L'\n') {
            ++lineCount;
        }
    }

    return std::max(1, lineCount);
}

GtkPageSetup* GtkNotepadApp::EnsurePageSetup()
{
    if (pageSetup_ == nullptr) {
        pageSetup_ = gtk_page_setup_new();
    }

    gtk_page_setup_set_left_margin(pageSetup_, static_cast<double>(pageMargins_.left) / 1000.0, GTK_UNIT_INCH);
    gtk_page_setup_set_top_margin(pageSetup_, static_cast<double>(pageMargins_.top) / 1000.0, GTK_UNIT_INCH);
    gtk_page_setup_set_right_margin(pageSetup_, static_cast<double>(pageMargins_.right) / 1000.0, GTK_UNIT_INCH);
    gtk_page_setup_set_bottom_margin(pageSetup_, static_cast<double>(pageMargins_.bottom) / 1000.0, GTK_UNIT_INCH);
    return pageSetup_;
}

GtkPrintSettings* GtkNotepadApp::EnsurePrintSettings()
{
    if (printSettings_ == nullptr) {
        printSettings_ = gtk_print_settings_new();
    }

    return printSettings_;
}

void GtkNotepadApp::StorePageSetup(GtkPageSetup* pageSetup)
{
    if (pageSetup == nullptr) {
        return;
    }

    pageMargins_.left = static_cast<int>(std::lround(gtk_page_setup_get_left_margin(pageSetup, GTK_UNIT_INCH) * 1000.0));
    pageMargins_.top = static_cast<int>(std::lround(gtk_page_setup_get_top_margin(pageSetup, GTK_UNIT_INCH) * 1000.0));
    pageMargins_.right = static_cast<int>(std::lround(gtk_page_setup_get_right_margin(pageSetup, GTK_UNIT_INCH) * 1000.0));
    pageMargins_.bottom = static_cast<int>(std::lround(gtk_page_setup_get_bottom_margin(pageSetup, GTK_UNIT_INCH) * 1000.0));
}

void GtkNotepadApp::ApplyFont()
{
    if (textView_ == nullptr) {
        return;
    }

    const std::string utf8Description = Utf8FromWide(fontDescription_);
    PangoFontDescription* description = pango_font_description_from_string(utf8Description.c_str());
    if (description == nullptr) {
        return;
    }

    const char* family = pango_font_description_get_family(description);
    if (family == nullptr || family[0] == '\0') {
        pango_font_description_free(description);
        return;
    }

    std::string css = ".classic-notepad-editor { font-family: \"";
    css += EscapeCssString(family);
    css += "\"; font-size: ";
    css += CssSizeFromPangoDescription(description);
    css += "; }";
    pango_font_description_free(description);

    if (fontProvider_ == nullptr) {
        fontProvider_ = gtk_css_provider_new();
        gtk_style_context_add_provider_for_display(
            gtk_widget_get_display(textView_),
            GTK_STYLE_PROVIDER(fontProvider_),
            GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    }

#if GTK_CHECK_VERSION(4, 12, 0)
    gtk_css_provider_load_from_string(fontProvider_, css.c_str());
#else
    gtk_css_provider_load_from_data(fontProvider_, css.c_str(), static_cast<gssize>(css.size()));
#endif
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(textView_), FALSE);
    if (largeFileView_ != nullptr) largeFileView_->SetFont(fontDescription_);
}

void GtkNotepadApp::EnsureThemeProvider()
{
    if (themeProvider_ != nullptr || window_ == nullptr) {
        return;
    }

    static constexpr const char* kThemeCss = R"css(
.classic-notepad-root.classic-light {
    background-color: #f5f5f5;
    color: #000000;
}

.classic-notepad-root.classic-dark {
    background-color: #262626;
    color: #f2f2f2;
}

.classic-notepad-root.classic-light .classic-notepad-menu {
    background-color: #f5f5f5;
    color: #000000;
}

.classic-notepad-root.classic-dark .classic-notepad-menu {
    background-color: #262626;
    color: #f2f2f2;
}

.classic-notepad-root.classic-light textview.classic-notepad-editor,
.classic-notepad-root.classic-light textview.classic-notepad-editor text {
    background-color: #ffffff;
    color: #000000;
    caret-color: #000000;
}

.classic-notepad-root.classic-dark textview.classic-notepad-editor,
.classic-notepad-root.classic-dark textview.classic-notepad-editor text {
    background-color: #202020;
    color: #f2f2f2;
    caret-color: #f2f2f2;
}

.classic-notepad-root.classic-light .classic-notepad-status {
    background-color: #f0f0f0;
    color: #000000;
    border-top: 1px solid #d0d0d0;
}

.classic-notepad-root.classic-dark .classic-notepad-status {
    background-color: #2b2b2b;
    color: #d8d8d8;
    border-top: 1px solid #444444;
}

)css";

    themeProvider_ = gtk_css_provider_new();
    gtk_style_context_add_provider_for_display(
        gtk_widget_get_display(window_),
        GTK_STYLE_PROVIDER(themeProvider_),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

#if GTK_CHECK_VERSION(4, 12, 0)
    gtk_css_provider_load_from_string(themeProvider_, kThemeCss);
#else
    gtk_css_provider_load_from_data(themeProvider_, kThemeCss, static_cast<gssize>(std::strlen(kThemeCss)));
#endif
}

bool GtkNotepadApp::SystemPrefersDark() const
{
    GtkSettings* settings = gtk_settings_get_default();
    constexpr int gtkInterfaceColorSchemeDark = 2;
    constexpr int gtkInterfaceColorSchemeLight = 3;

    const int colorScheme = ReadSettingsEnum(settings, "gtk-interface-color-scheme", 0);
    if (colorScheme == gtkInterfaceColorSchemeDark) {
        return true;
    }

    if (colorScheme == gtkInterfaceColorSchemeLight) {
        return false;
    }

    if (ReadSettingsBoolean(settings, "gtk-application-prefer-dark-theme", false)) {
        return true;
    }

    const std::string themeName = ReadSettingsString(settings, "gtk-theme-name");
    return !DetectHighContrastTheme() && ContainsAsciiCaseInsensitive(themeName, "dark");
}

bool GtkNotepadApp::DetectHighContrastTheme() const
{
    GtkSettings* settings = gtk_settings_get_default();
    const std::string themeName = ReadSettingsString(settings, "gtk-theme-name");
    return ContainsAsciiCaseInsensitive(themeName, "highcontrast") ||
        ContainsAsciiCaseInsensitive(themeName, "high-contrast") ||
        ContainsAsciiCaseInsensitive(themeName, "high contrast");
}

void GtkNotepadApp::ApplyAppearance()
{
    if (root_ == nullptr) {
        return;
    }

    EnsureThemeProvider();

    highContrastThemeActive_ = DetectHighContrastTheme();
    darkModeEnabled_ = classic_notepad::ResolveDarkMode(
        appearanceTheme_,
        SystemPrefersDark(),
        highContrastThemeActive_);
    ApplyGtkApplicationColorScheme(darkModeEnabled_);

    gtk_widget_remove_css_class(root_, "classic-system");
    gtk_widget_remove_css_class(root_, "classic-light");
    gtk_widget_remove_css_class(root_, "classic-dark");
    gtk_widget_remove_css_class(root_, "classic-high-contrast");

    if (highContrastThemeActive_) {
        gtk_widget_add_css_class(root_, "classic-high-contrast");
        gtk_widget_add_css_class(root_, "classic-system");
    } else if (darkModeEnabled_) {
        gtk_widget_add_css_class(root_, "classic-dark");
    } else {
        gtk_widget_add_css_class(root_, "classic-light");
    }

    SetCssProviderColorScheme(themeProvider_, appearanceTheme_, darkModeEnabled_);
    if (largeFileView_ != nullptr) largeFileView_->SetDarkMode(darkModeEnabled_);
}

void GtkNotepadApp::ClearSpellingContext()
{
    contextSpellingWord_.clear();
    contextSpellingStart_ = 0;
    contextSpellingLength_ = 0;
    contextSpellingSuggestions_.clear();
}

bool GtkNotepadApp::PrepareSpellingContextAtCursor()
{
    ClearSpellingContext();
#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
    if (buffer_ == nullptr || spelling_ == nullptr || !SpellCheckAvailable()) {
        return false;
    }

    const AutomationSelection selection = GetSelection();
    const std::wstring text = GetText();
    classic_notepad::TextRange range {};
    if (!ExpandWordRangeNear(text, selection.end, range)) {
        return false;
    }

    const std::wstring word = text.substr(range.start, range.length);
    if (spelling_->CheckText(word).empty()) {
        return false;
    }

    contextSpellingWord_ = word;
    contextSpellingStart_ = range.start;
    contextSpellingLength_ = range.length;
    return true;
#else
    return false;
#endif
}

bool GtkNotepadApp::PrepareSpellingContextAtPosition(std::uint64_t position)
{
    ClearSpellingContext();
#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
    if (largeFileView_ == nullptr || spelling_ == nullptr || !SpellCheckAvailable()) return false;
    const GtkLargeFileView::State state = largeFileView_->GetState();
    position = std::min(position, state.characterCount);
    std::uint64_t contextStart = position > 128U ? position - 128U : 0U;
    std::uint64_t contextEnd = std::min(state.characterCount, position + 128U);
    std::wstring context;
    std::wstring error;
    bool read = false;
    for (int attempt = 0; attempt < 6 && contextEnd >= contextStart; ++attempt) {
        error.clear();
        if (largeFileView_->ReadRange(contextStart, contextEnd - contextStart, context, error)) {
            read = true;
            break;
        }
        if ((attempt % 2) == 0 && contextStart > 0U) --contextStart;
        else if (contextEnd > position) --contextEnd;
    }
    if (!read) return false;
    const std::uint64_t localPosition = position - contextStart;
    for (const SpellIssue& issue : spelling_->CheckText(context)) {
        const std::uint64_t issueEnd = issue.startUtf16 + issue.lengthUtf16;
        if (localPosition < issue.startUtf16 || localPosition > issueEnd) continue;
        std::wstring word;
        if (!largeFileView_->ReadRange(contextStart + issue.startUtf16, issue.lengthUtf16, word, error)) return false;
        contextSpellingWord_ = std::move(word);
        contextSpellingStart_ = static_cast<std::size_t>(contextStart + issue.startUtf16);
        contextSpellingLength_ = issue.lengthUtf16;
        return true;
    }
#else
    (void)position;
#endif
    return false;
}

bool GtkNotepadApp::ReplaceSpellingWord(std::size_t start, std::size_t length, const std::wstring& replacement)
{
    if (replacement.empty() || length == 0U) {
        return false;
    }

    if (largeFileView_ != nullptr) {
        std::wstring error;
        if (!largeFileView_->SetSelection(start, start + length, error) ||
            !largeFileView_->ReplaceSelection(replacement, error)) {
            if (!error.empty()) ShowError(error);
            return false;
        }
        ClearSpellingContext();
        UpdateTitle();
        UpdateStatus();
        return true;
    }
    if (buffer_ == nullptr) return false;

    const std::wstring rawText = GetRawText();
    const std::size_t bufferStart = BufferOffsetFromEditorOffset(rawText, start);
    const std::size_t bufferEnd = BufferOffsetFromEditorOffset(rawText, start + length);
    GtkTextIter replaceStart;
    GtkTextIter replaceEnd;
    gtk_text_buffer_get_iter_at_offset(buffer_, &replaceStart, static_cast<int>(ClampOffset(bufferStart)));
    gtk_text_buffer_get_iter_at_offset(buffer_, &replaceEnd, static_cast<int>(ClampOffset(bufferEnd)));

    gtk_text_buffer_begin_user_action(buffer_);
    gtk_text_buffer_delete(buffer_, &replaceStart, &replaceEnd);
    const std::string utf8Replacement = Utf8FromWide(replacement);
    gtk_text_buffer_insert(buffer_, &replaceStart, utf8Replacement.c_str(), static_cast<int>(utf8Replacement.size()));
    gtk_text_buffer_end_user_action(buffer_);
    document_.SetModified(true);
#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
    if (spelling_ != nullptr) {
        spelling_->RefreshUnderlines();
    }
#endif
    UpdateTitle();
    UpdateStatus();
    ClearSpellingContext();
    return true;
}

void GtkNotepadApp::HandleReplaceSpellingSuggestion(std::size_t suggestionIndex)
{
    if (suggestionIndex < contextSpellingSuggestions_.size()) {
        ReplaceSpellingWord(contextSpellingStart_, contextSpellingLength_, contextSpellingSuggestions_[suggestionIndex]);
    }
    DismissOpenMenusAndResetModels();
}

void GtkNotepadApp::HandleIgnoreContextSpelling()
{
    if (!contextSpellingWord_.empty()) {
        std::wstring errorMessage;
        IgnoreSpelling(contextSpellingWord_, errorMessage);
    }
    ClearSpellingContext();
    DismissOpenMenusAndResetModels();
}

void GtkNotepadApp::HandleAddContextSpelling()
{
    if (!contextSpellingWord_.empty()) {
        std::wstring errorMessage;
        AddSpelling(contextSpellingWord_, false, errorMessage);
    }
    ClearSpellingContext();
    DismissOpenMenusAndResetModels();
}

void GtkNotepadApp::ShowEditorContextMenuAt(const GdkRectangle& point)
{
    GtkWidget* parent = largeFileView_ != nullptr ? largeFileView_->DrawingArea() : textView_;
    if (parent == nullptr) {
        return;
    }

    contextPopover_ = gtk_popover_new();
    gtk_popover_set_autohide(GTK_POPOVER(contextPopover_), TRUE);
    gtk_popover_set_has_arrow(GTK_POPOVER(contextPopover_), FALSE);
    gtk_widget_set_parent(contextPopover_, parent);
    GtkWidget* content = CreateEditorContextMenuContent();
    gtk_popover_set_child(GTK_POPOVER(contextPopover_), content);
    GdkRectangle adjustedPoint = point;
    constexpr int kContextMenuHalfWidth = 120;
    const int parentWidth = gtk_widget_get_width(parent);
    if (parentWidth > kContextMenuHalfWidth * 2) {
        adjustedPoint.x = std::clamp(adjustedPoint.x, kContextMenuHalfWidth, parentWidth - kContextMenuHalfWidth);
    }
    gtk_popover_set_pointing_to(GTK_POPOVER(contextPopover_), &adjustedPoint);
    g_signal_connect(contextPopover_, "closed", G_CALLBACK(OnContextPopoverClosedSignal), this);
    gtk_popover_popup(GTK_POPOVER(contextPopover_));
}

void GtkNotepadApp::InstallContextMenu()
{
    RebuildContextMenu();
}

GtkWidget* GtkNotepadApp::CreateEditorContextMenuContent()
{
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_margin_top(box, 4);
    gtk_widget_set_margin_bottom(box, 4);

    auto addButton = [this, box](const char* label, GCallback callback) -> GtkWidget* {
        GtkWidget* button = gtk_button_new();
        GtkWidget* buttonLabel = gtk_label_new(label);
        gtk_label_set_xalign(GTK_LABEL(buttonLabel), 0.0F);
        gtk_widget_set_halign(buttonLabel, GTK_ALIGN_FILL);
        gtk_widget_set_hexpand(buttonLabel, TRUE);
        gtk_widget_set_margin_start(buttonLabel, 10);
        gtk_widget_set_margin_end(buttonLabel, 18);
        gtk_button_set_child(GTK_BUTTON(button), buttonLabel);
        gtk_widget_set_halign(button, GTK_ALIGN_FILL);
        gtk_widget_set_hexpand(button, TRUE);
        gtk_widget_add_css_class(button, "flat");
        gtk_box_append(GTK_BOX(box), button);
        g_signal_connect(button, "clicked", callback, this);
        return button;
    };

    auto addSeparator = [box]() {
        GtkWidget* separator = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
        gtk_widget_set_margin_top(separator, 3);
        gtk_widget_set_margin_bottom(separator, 3);
        gtk_box_append(GTK_BOX(box), separator);
    };

#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
    if (!contextSpellingWord_.empty()) {
        contextSpellingSuggestions_ = SuggestSpelling(contextSpellingWord_, 5);
        if (contextSpellingSuggestions_.empty()) {
            GtkWidget* item = gtk_button_new();
            GtkWidget* itemLabel = gtk_label_new("No spelling suggestions");
            gtk_label_set_xalign(GTK_LABEL(itemLabel), 0.0F);
            gtk_widget_set_halign(itemLabel, GTK_ALIGN_FILL);
            gtk_widget_set_hexpand(itemLabel, TRUE);
            gtk_widget_set_margin_start(itemLabel, 10);
            gtk_widget_set_margin_end(itemLabel, 18);
            gtk_button_set_child(GTK_BUTTON(item), itemLabel);
            gtk_widget_set_sensitive(item, FALSE);
            gtk_widget_set_halign(item, GTK_ALIGN_FILL);
            gtk_widget_set_hexpand(item, TRUE);
            gtk_widget_add_css_class(item, "flat");
            gtk_box_append(GTK_BOX(box), item);
        } else {
            for (std::size_t index = 0; index < contextSpellingSuggestions_.size(); ++index) {
                const std::string label = Utf8FromWide(contextSpellingSuggestions_[index]);
                GtkWidget* button = addButton(label.c_str(), G_CALLBACK(OnContextSpellingSuggestionClicked));
                g_object_set_data(G_OBJECT(button), "classic-notepad-spelling-index", GUINT_TO_POINTER(static_cast<guint>(index)));
            }
        }

        addSeparator();
        addButton("Ignore Once", G_CALLBACK(OnContextSpellingIgnoreClicked));
        addButton("Add to Dictionary", G_CALLBACK(OnContextSpellingAddClicked));
        addSeparator();
    }
#endif

    GtkWidget* undo = addButton("Undo", G_CALLBACK(OnContextEditCommandClicked));
    g_object_set_data(G_OBJECT(undo), "classic-notepad-context-command", GINT_TO_POINTER(static_cast<int>(EditorContextCommand::Undo)));
    addSeparator();

    GtkWidget* cut = addButton("Cut", G_CALLBACK(OnContextEditCommandClicked));
    g_object_set_data(G_OBJECT(cut), "classic-notepad-context-command", GINT_TO_POINTER(static_cast<int>(EditorContextCommand::Cut)));
    GtkWidget* copy = addButton("Copy", G_CALLBACK(OnContextEditCommandClicked));
    g_object_set_data(G_OBJECT(copy), "classic-notepad-context-command", GINT_TO_POINTER(static_cast<int>(EditorContextCommand::Copy)));
    GtkWidget* paste = addButton("Paste", G_CALLBACK(OnContextEditCommandClicked));
    g_object_set_data(G_OBJECT(paste), "classic-notepad-context-command", GINT_TO_POINTER(static_cast<int>(EditorContextCommand::Paste)));
    GtkWidget* deleteItem = addButton("Delete", G_CALLBACK(OnContextEditCommandClicked));
    g_object_set_data(G_OBJECT(deleteItem), "classic-notepad-context-command", GINT_TO_POINTER(static_cast<int>(EditorContextCommand::Delete)));
    addSeparator();

    GtkWidget* selectAll = addButton("Select All", G_CALLBACK(OnContextEditCommandClicked));
    g_object_set_data(G_OBJECT(selectAll), "classic-notepad-context-command", GINT_TO_POINTER(static_cast<int>(EditorContextCommand::SelectAll)));
    return box;
}

void GtkNotepadApp::RebuildContextMenu()
{
    if (textView_ == nullptr) {
        return;
    }

    if (contextMenuModel_ != nullptr) {
        g_object_unref(contextMenuModel_);
        contextMenuModel_ = nullptr;
    }

    GMenu* menu = g_menu_new();
#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
    contextSpellingSuggestions_.clear();
    if (!contextSpellingWord_.empty()) {
        GMenu* spellingSection = g_menu_new();
        contextSpellingSuggestions_ = SuggestSpelling(contextSpellingWord_, 5);
        if (contextSpellingSuggestions_.empty()) {
            g_menu_append(spellingSection, "No spelling suggestions", nullptr);
        } else {
            for (std::size_t index = 0; index < contextSpellingSuggestions_.size(); ++index) {
                const std::wstring& suggestion = contextSpellingSuggestions_[index];
                const std::string utf8Suggestion = Utf8FromWide(suggestion);
                std::string action = "win.spelling-replace-";
                action.push_back(static_cast<char>('0' + index));
                g_menu_append(spellingSection, utf8Suggestion.c_str(), action.c_str());
            }
        }
        g_menu_append(spellingSection, "Ignore Once", "win.spelling-ignore");
        g_menu_append(spellingSection, "Add to Dictionary", "win.spelling-add");
        g_menu_append_section(menu, nullptr, G_MENU_MODEL(spellingSection));
        g_object_unref(spellingSection);
    }
#endif

    GMenu* undoSection = g_menu_new();
    GMenu* clipboardSection = g_menu_new();
    GMenu* selectSection = g_menu_new();

    g_menu_append(undoSection, "Undo", "win.undo");
    g_menu_append_section(menu, nullptr, G_MENU_MODEL(undoSection));

    g_menu_append(clipboardSection, "Cut", "win.cut");
    g_menu_append(clipboardSection, "Copy", "win.copy");
    g_menu_append(clipboardSection, "Paste", "win.paste");
    g_menu_append(clipboardSection, "Delete", "win.delete");
    g_menu_append_section(menu, nullptr, G_MENU_MODEL(clipboardSection));

    g_menu_append(selectSection, "Select All", "win.select-all");
    g_menu_append_section(menu, nullptr, G_MENU_MODEL(selectSection));

    contextMenuModel_ = G_MENU_MODEL(g_object_ref(menu));
    gtk_text_view_set_extra_menu(GTK_TEXT_VIEW(textView_), nullptr);
    g_object_unref(selectSection);
    g_object_unref(clipboardSection);
    g_object_unref(undoSection);
    g_object_unref(menu);
}

void GtkNotepadApp::BuildWindow(GtkApplication* application)
{
    window_ = gtk_application_window_new(application);
    gtk_window_set_default_size(GTK_WINDOW(window_), 800, 500);
    gtk_window_set_decorated(GTK_WINDOW(window_), TRUE);
    gtk_window_set_resizable(GTK_WINDOW(window_), TRUE);

    GtkWidget* titleBar = gtk_header_bar_new();
    gtk_header_bar_set_show_title_buttons(GTK_HEADER_BAR(titleBar), FALSE);

    GtkWidget* titleControls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_box_append(
        GTK_BOX(titleControls),
        CreateTitleIconButton(
            "window-minimize-symbolic",
            "Minimize",
            "minimize",
            G_CALLBACK(OnTitleMinimizeClicked),
            this));
    gtk_box_append(
        GTK_BOX(titleControls),
        CreateTitleIconButton(
            "window-maximize-symbolic",
            "Maximize",
            "maximize",
            G_CALLBACK(OnTitleMaximizeClicked),
            this));
    gtk_box_append(
        GTK_BOX(titleControls),
        CreateTitleIconButton(
            "window-close-symbolic",
            "Close",
            "close",
            G_CALLBACK(OnTitleCloseClicked),
            this));
    gtk_header_bar_pack_end(GTK_HEADER_BAR(titleBar), titleControls);
    gtk_window_set_titlebar(GTK_WINDOW(window_), titleBar);

    g_signal_connect(window_, "close-request", G_CALLBACK(OnCloseRequest), this);
    g_signal_connect(window_, "destroy", G_CALLBACK(OnWindowDestroy), this);

    GtkGesture* windowClick = gtk_gesture_click_new();
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(windowClick), GTK_PHASE_CAPTURE);
    g_signal_connect(windowClick, "pressed", G_CALLBACK(OnWindowPressed), this);
    gtk_widget_add_controller(window_, GTK_EVENT_CONTROLLER(windowClick));

    InstallAppActions(*this);

    root_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(root_, "classic-notepad-root");
    gtk_window_set_child(GTK_WINDOW(window_), root_);

    menuBar_ = CreateMenuBar();
    gtk_widget_add_css_class(menuBar_, "classic-notepad-menu");
    gtk_box_append(GTK_BOX(root_), menuBar_);

    GtkWidget* scrolledWindow = gtk_scrolled_window_new();
    editorContainer_ = scrolledWindow;
    gtk_widget_set_vexpand(scrolledWindow, TRUE);
    gtk_widget_set_hexpand(scrolledWindow, TRUE);
    gtk_box_append(GTK_BOX(root_), scrolledWindow);

#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
    spelling_ = std::make_unique<GtkSpellingService>();
    textView_ = spelling_->CreatePlainTextView();
#else
    textView_ = gtk_text_view_new();
#endif
    gtk_widget_add_css_class(textView_, "classic-notepad-editor");
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(textView_), TRUE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(textView_), wordWrap_ ? GTK_WRAP_WORD_CHAR : GTK_WRAP_NONE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scrolledWindow), textView_);

    GtkEventController* editorKey = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(editorKey), GTK_PHASE_CAPTURE);
    g_signal_connect(editorKey, "key-pressed", G_CALLBACK(OnEditorKeyPressed), this);
    gtk_widget_add_controller(textView_, editorKey);

    GtkGesture* editorClick = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(editorClick), 0);
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(editorClick), GTK_PHASE_CAPTURE);
    g_signal_connect(editorClick, "pressed", G_CALLBACK(OnEditorPressed), this);
    gtk_widget_add_controller(textView_, GTK_EVENT_CONTROLLER(editorClick));

    buffer_ = gtk_text_view_get_buffer(GTK_TEXT_VIEW(textView_));
    gtk_text_buffer_set_enable_undo(buffer_, TRUE);
    gtk_text_buffer_set_max_undo_levels(buffer_, 100);
    g_signal_connect(buffer_, "insert-text", G_CALLBACK(NormalizeBufferInsert), nullptr);
    g_signal_connect(buffer_, "changed", G_CALLBACK(OnBufferChangedSignal), this);
    g_signal_connect(buffer_, "notify::cursor-position", G_CALLBACK(OnCursorMovedSignal), this);
#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
    if (spelling_ != nullptr) {
        spelling_->Attach(buffer_, textView_);
    }
#endif
    InstallContextMenu();
    ApplyFont();

    statusBar_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_visible(statusBar_, statusBarVisible_);
    gtk_widget_add_css_class(statusBar_, "classic-notepad-status");
    gtk_box_append(GTK_BOX(root_), statusBar_);

    statusLabel_ = gtk_label_new("");
    gtk_widget_add_css_class(statusLabel_, "classic-notepad-status-label");
    gtk_widget_set_halign(statusLabel_, GTK_ALIGN_START);
    gtk_widget_set_margin_start(statusLabel_, 8);
    gtk_widget_set_margin_end(statusLabel_, 8);
    gtk_widget_set_margin_top(statusLabel_, 4);
    gtk_widget_set_margin_bottom(statusLabel_, 4);
    gtk_box_append(GTK_BOX(statusBar_), statusLabel_);

    GtkSettings* settings = gtk_settings_get_default();
    if (settings != nullptr) {
        g_signal_connect(settings, "notify::gtk-application-prefer-dark-theme", G_CALLBACK(OnGtkSettingsAppearanceChanged), this);
        g_signal_connect(settings, "notify::gtk-theme-name", G_CALLBACK(OnGtkSettingsAppearanceChanged), this);
        if (SettingsHasProperty(settings, "gtk-interface-color-scheme")) {
            g_signal_connect(settings, "notify::gtk-interface-color-scheme", G_CALLBACK(OnGtkSettingsAppearanceChanged), this);
        }
    }

    ApplyAppearance();
}

void GtkNotepadApp::SetBufferText(const std::wstring& text, bool markModified)
{
    if (buffer_ == nullptr) {
        return;
    }

    const std::string utf8Text = Utf8FromWide(text);
    suppressChange_ = true;
    gtk_text_buffer_begin_irreversible_action(buffer_);
    gtk_text_buffer_set_text(buffer_, utf8Text.c_str(), static_cast<int>(utf8Text.size()));
    gtk_text_buffer_end_irreversible_action(buffer_);
    GtkTextIter start;
    gtk_text_buffer_get_start_iter(buffer_, &start);
    gtk_text_buffer_place_cursor(buffer_, &start);
    suppressChange_ = false;

    document_.SetModified(markModified);
#if CLASSIC_NOTEPAD_HAS_LIBSPELLING
    if (spelling_ != nullptr) {
        spelling_->InvalidateAll();
    }
#endif
}

void GtkNotepadApp::SetInitialTitleAndStatus()
{
    document_.ResetUntitled();
    SetBufferText(L"", false);
    UpdateTitle();
    UpdateStatus();
}

bool GtkNotepadApp::MissingFilePath(const std::wstring& path) const
{
    const std::string utf8Path = Utf8FromWide(path);
    return !utf8Path.empty() && !g_file_test(utf8Path.c_str(), G_FILE_TEST_EXISTS);
}

std::wstring GtkNotepadApp::SuggestedSaveName() const
{
    return document_.HasPath() ? document_.DisplayName() : L"Untitled.txt";
}

} // namespace classic_notepad::linux_ui
