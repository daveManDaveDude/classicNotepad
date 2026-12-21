#include "gtk_large_file_view.h"

#include "atomic_save.h"
#include "encoding.h"
#include "gtk_app.h"
#include "editor_text_semantics.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <pango/pangocairo.h>

namespace classic_notepad::linux_ui {
namespace {

constexpr std::size_t kInitialScanBytes = 1024U * 1024U;
constexpr std::size_t kIndexChunkBytes = 8U * 1024U * 1024U;
std::uint64_t NowMilliseconds()
{
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

std::uint64_t SaturatingAdd(std::uint64_t left, std::uint64_t right)
{
    const auto maximum = (std::numeric_limits<std::uint64_t>::max)();
    return right > maximum - left ? maximum : left + right;
}

std::wstring NormalizeInsertedText(const std::wstring& text)
{
    const std::wstring normalized = classic_notepad::NormalizeLineEndingsForEditor(text);
    if constexpr (sizeof(wchar_t) == 2U) return normalized;
    std::wstring units;
    units.reserve(normalized.size());
    for (wchar_t character : normalized) {
        const std::uint32_t codePoint = static_cast<std::uint32_t>(character);
        if (codePoint > 0xFFFFU) {
            const std::uint32_t adjusted = codePoint - 0x10000U;
            units.push_back(static_cast<wchar_t>(0xD800U + (adjusted >> 10U)));
            units.push_back(static_cast<wchar_t>(0xDC00U + (adjusted & 0x3FFU)));
        } else {
            units.push_back(character);
        }
    }
    return units;
}

std::wstring PlatformWideFromUtf16Units(std::wstring_view units)
{
    if constexpr (sizeof(wchar_t) == 2U) return std::wstring(units);
    std::wstring text;
    text.reserve(units.size());
    for (std::size_t index = 0; index < units.size(); ++index) {
        const std::uint32_t first = static_cast<std::uint32_t>(units[index]);
        if (first >= 0xD800U && first <= 0xDBFFU && index + 1U < units.size()) {
            const std::uint32_t second = static_cast<std::uint32_t>(units[index + 1U]);
            if (second >= 0xDC00U && second <= 0xDFFFU) {
                text.push_back(static_cast<wchar_t>(0x10000U + ((first - 0xD800U) << 10U) + second - 0xDC00U));
                ++index;
                continue;
            }
        }
        text.push_back(units[index]);
    }
    return text;
}

std::string DisplayText(std::wstring_view units)
{
    return Utf8FromWide(PlatformWideFromUtf16Units(units));
}

// Pango returns byte offsets in UTF-8. The document and spelling ranges use
// UTF-16 units, including two units for a supplementary scalar.
std::size_t Utf16Length(const char* text, int bytes)
{
    std::size_t units = 0;
    for (auto p = text; p < text + bytes; p = g_utf8_next_char(p)) {
        units += static_cast<unsigned char>(*p) >= 0xf0 ? 2 : 1;
    }
    return units;
}

} // namespace

GtkLargeFileView::GtkLargeFileView() = default;

GtkLargeFileView::~GtkLargeFileView()
{
    Close();
}

bool GtkLargeFileView::ShouldUse(const std::wstring& path, std::uint64_t& size, std::wstring& errorMessage)
{
    const std::string utf8Path = Utf8FromWide(path);
    struct stat info {};
    if (utf8Path.empty() || stat(utf8Path.c_str(), &info) != 0 || info.st_size < 0) {
        errorMessage = L"The file size could not be determined.";
        size = 0;
        return false;
    }
    size = static_cast<std::uint64_t>(info.st_size);
    errorMessage.clear();
    return size >= kActivationThresholdBytes;
}

bool GtkLargeFileView::Open(const std::wstring& path, std::wstring& errorMessage)
{
    Close();
    path_ = path;
    const std::string utf8Path = Utf8FromWide(path);
    fileDescriptor_ = open(utf8Path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fileDescriptor_ < 0) {
        errorMessage = L"The large file could not be opened.";
        return false;
    }
    struct stat info {};
    if (fstat(fileDescriptor_, &info) != 0 || info.st_size < 0) {
        errorMessage = L"The large file size could not be determined.";
        Close();
        return false;
    }
    fileSize_ = static_cast<std::uint64_t>(info.st_size);
    if (fileSize_ == 0 || fileSize_ > static_cast<std::uint64_t>((std::numeric_limits<std::size_t>::max)())) {
        errorMessage = L"The large file cannot be mapped in this Linux process.";
        Close();
        return false;
    }
    void* mapped = mmap(nullptr, static_cast<std::size_t>(fileSize_), PROT_READ, MAP_PRIVATE, fileDescriptor_, 0);
    if (mapped == MAP_FAILED) {
        errorMessage = L"The large file could not be memory mapped.";
        mapping_ = nullptr;
        Close();
        return false;
    }
    mapping_ = static_cast<const std::uint8_t*>(mapped);
    madvise(const_cast<std::uint8_t*>(mapping_), static_cast<std::size_t>(fileSize_), MADV_SEQUENTIAL);
    const LargeFileEncodingInfo detected = DetectLargeFileEncoding(mapping_, static_cast<std::size_t>(std::min<std::uint64_t>(fileSize_, 4U)));
    if (detected.encoding == LargeFileEncoding::Unsupported || detected.dataOffset > fileSize_) {
        errorMessage = L"Large-file mode supports UTF-8/ASCII and UTF-16 LE with BOM.";
        Close();
        return false;
    }
    encoding_ = detected.encoding;
    dataOffset_ = detected.dataOffset;
    appendedByte_ = scannedOffset_ = dataOffset_;
    appendedCharacter_ = 0;
    builder_ = std::make_unique<LargeFilePieceBuilder>(encoding_, dataOffset_);
    document_ = std::make_unique<LargeDocument>(encoding_,
        [this](std::uint64_t offset, std::size_t length, std::vector<std::uint8_t>& bytes) {
            return CopyBytes(offset, length, bytes);
        });
    startedMilliseconds_ = NowMilliseconds();
    cancel_.store(false);
    indexingComplete_.store(false);
    encodingValid_.store(true);
    indexedBytes_.store(dataOffset_);

    root_ = gtk_grid_new();
    g_object_ref_sink(root_);
    drawingArea_ = gtk_drawing_area_new();
    gtk_widget_set_focusable(drawingArea_, TRUE);
    gtk_widget_set_focus_on_click(drawingArea_, TRUE);
    gtk_widget_set_hexpand(drawingArea_, TRUE);
    gtk_widget_set_vexpand(drawingArea_, TRUE);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(drawingArea_), Draw, this, nullptr);
    verticalAdjustment_ = GTK_ADJUSTMENT(gtk_adjustment_new(0, 0, 1, 1, 10, 10));
    horizontalAdjustment_ = GTK_ADJUSTMENT(gtk_adjustment_new(0, 0, 1, 16, 200, 200));
    verticalScrollbar_ = gtk_scrollbar_new(GTK_ORIENTATION_VERTICAL, verticalAdjustment_);
    horizontalScrollbar_ = gtk_scrollbar_new(GTK_ORIENTATION_HORIZONTAL, horizontalAdjustment_);
    gtk_grid_attach(GTK_GRID(root_), drawingArea_, 0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(root_), verticalScrollbar_, 1, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(root_), horizontalScrollbar_, 0, 1, 1, 1);
    g_signal_connect(verticalAdjustment_, "value-changed", G_CALLBACK(AdjustmentChanged), this);
    g_signal_connect(horizontalAdjustment_, "value-changed", G_CALLBACK(AdjustmentChanged), this);

    g_signal_connect(drawingArea_, "resize", G_CALLBACK(Resize), this);
    GtkEventController* scroll = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
    g_signal_connect(scroll, "scroll", G_CALLBACK(Scroll), this);
    gtk_widget_add_controller(drawingArea_, scroll);
    gtk_widget_set_visible(horizontalScrollbar_, !wordWrap_);

    GtkEventController* key = gtk_event_controller_key_new();
    g_signal_connect(key, "key-pressed", G_CALLBACK(KeyPressed), this);
    g_signal_connect(key, "key-released", G_CALLBACK(KeyReleased), this);
    gtk_widget_add_controller(drawingArea_, key);
    GtkGesture* click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_PRIMARY);
    g_signal_connect(click, "pressed", G_CALLBACK(ClickPressed), this);
    gtk_widget_add_controller(drawingArea_, GTK_EVENT_CONTROLLER(click));
    GtkGesture* contextClick = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(contextClick), GDK_BUTTON_SECONDARY);
    g_signal_connect(contextClick, "released", G_CALLBACK(ContextPressed), this);
    gtk_widget_add_controller(drawingArea_, GTK_EVENT_CONTROLLER(contextClick));
    GtkGesture* drag = gtk_gesture_drag_new();
    g_signal_connect(drag, "drag-begin", G_CALLBACK(DragBegin), this);
    g_signal_connect(drag, "drag-update", G_CALLBACK(DragUpdate), this);
    gtk_widget_add_controller(drawingArea_, GTK_EVENT_CONTROLLER(drag));

    const std::size_t initial = static_cast<std::size_t>(std::min<std::uint64_t>(kInitialScanBytes, fileSize_ - dataOffset_));
    if (!ConsumeChunk(dataOffset_, initial, errorMessage)) {
        Close();
        return false;
    }
    if (appendedByte_ == dataOffset_) {
        errorMessage = L"The first large-file viewport could not be indexed.";
        Close();
        return false;
    }
    firstUsableMilliseconds_.store(NowMilliseconds() - startedMilliseconds_);
    RefreshMetrics();
    RefreshAdjustments();
    progressSource_ = g_timeout_add(33, ProgressTick, this);
    try {
        indexThread_ = std::thread(&GtkLargeFileView::IndexWorker, this);
    } catch (const std::system_error&) {
        IndexWorker();
    }
    return true;
}

void GtkLargeFileView::Close()
{
    cancel_.store(true);
    if (indexThread_.joinable()) indexThread_.join();
    if (progressSource_ != 0) {
        g_source_remove(progressSource_);
        progressSource_ = 0;
    }
    {
        std::lock_guard<std::mutex> lock(documentMutex_);
        document_.reset();
    }
    builder_.reset();
    wrapped_.Reset();
    rows_.clear();
    topPosition_ = topLine_ = 0;
    selectionStart_ = selectionEnd_ = selectionAnchor_ = caretPosition_ = 0;
    g_clear_object(&layout_);
    g_clear_object(&root_);
    if (mapping_ != nullptr) {
        munmap(const_cast<std::uint8_t*>(mapping_), static_cast<std::size_t>(fileSize_));
        mapping_ = nullptr;
    }
    if (fileDescriptor_ >= 0) {
        close(fileDescriptor_);
        fileDescriptor_ = -1;
    }
    root_ = drawingArea_ = verticalScrollbar_ = horizontalScrollbar_ = nullptr;
    verticalAdjustment_ = horizontalAdjustment_ = nullptr;
    fileSize_ = 0;
}

GtkWidget* GtkLargeFileView::Widget() const { return root_; }
GtkWidget* GtkLargeFileView::DrawingArea() const { return drawingArea_; }
const std::wstring& GtkLargeFileView::Path() const { return path_; }
TextEncoding GtkLargeFileView::Encoding() const
{
    if (encoding_ == LargeFileEncoding::Utf16Le) return TextEncoding::Utf16LeBom;
    return dataOffset_ == 3 ? TextEncoding::Utf8Bom : TextEncoding::Utf8NoBom;
}

GtkLargeFileView::State GtkLargeFileView::GetState() const
{
    State state;
    state.active = mapping_ != nullptr;
    state.indexingComplete = indexingComplete_.load();
    state.encodingValid = encodingValid_.load();
    state.fileSize = fileSize_;
    state.indexedBytes = indexedBytes_.load();
    state.characterCount = characterCount_.load();
    state.lineCount = lineCount_.load();
    state.maximumLineColumns = maximumLineColumns_.load();
    state.selectionStart = selectionStart_;
    state.selectionEnd = selectionEnd_;
    state.caretPosition = caretPosition_;
    state.topLine = topLine_;
    state.wordWrap = wordWrap_;
    state.visibleRows = PageRows();
    if (!rows_.empty()) {
        state.viewportStart = rows_.front().start;
        const auto& last = rows_[std::min<std::size_t>(rows_.size(), state.visibleRows) - 1];
        state.viewportEnd = last.start + last.text.size();
    }
    if (verticalAdjustment_) {
        state.scrollPosition = static_cast<int>(gtk_adjustment_get_value(verticalAdjustment_));
        state.scrollMaximum = static_cast<int>(gtk_adjustment_get_upper(verticalAdjustment_) - 1);
        state.scrollPage = static_cast<int>(gtk_adjustment_get_page_size(verticalAdjustment_));
    }
    if (state.indexingComplete) state.lineEndings = lineEndings_;
    state.firstUsableMilliseconds = firstUsableMilliseconds_.load();
    state.fullIndexMilliseconds = fullIndexMilliseconds_.load();
    std::unique_lock<std::mutex> lock(documentMutex_);
    if (document_ != nullptr) {
        state.editable = state.encodingValid;
        state.displayedCharacters = document_->DisplayedCharacterCount();
        state.modified = document_->IsModified();
        state.characterCount = document_->CharacterCount();
        state.lineCount = document_->LineCount();
        state.pieceCount = document_->PieceCount();
        state.insertedBufferBytes = document_->InsertedBufferBytes();
        LargeDocumentLineColumn coordinate;
        std::wstring ignored;
        if (document_->PositionToLineColumn(caretPosition_, coordinate, ignored)) {
            state.caretLine = coordinate.line;
            state.caretColumn = coordinate.column;
        }
    }
    return state;
}

void GtkLargeFileView::SetChangedCallback(std::function<void()> callback) { changedCallback_ = std::move(callback); }
void GtkLargeFileView::SetContextMenuCallback(std::function<void(double, double, std::uint64_t)> callback)
{
    contextMenuCallback_ = std::move(callback);
}

void GtkLargeFileView::SetSpellCheckCallback(
    std::function<std::vector<classic_notepad::SpellIssue>(const std::wstring&)> callback)
{
    spellCheckCallback_ = std::move(callback);
    QueueDraw();
}

void GtkLargeFileView::InvalidateSpelling()
{
    spellCache_.clear();
    QueueDraw();
}
void GtkLargeFileView::SetDarkMode(bool darkMode) { darkMode_ = darkMode; QueueDraw(); }
void GtkLargeFileView::Focus() { if (drawingArea_ != nullptr) gtk_widget_grab_focus(drawingArea_); }
void GtkLargeFileView::QueueDraw() { if (drawingArea_ != nullptr) gtk_widget_queue_draw(drawingArea_); }

void GtkLargeFileView::SetFont(const std::wstring& description)
{
    const bool keepCaret = wordWrap_ && wrapped_.Visible(caretPosition_);
    if (wordWrap_ && topPosition_ && wrapped_.AtBottom()) topPosition_ = wrapped_.ScrollOffset();
    fontDescription_ = description;
    wrapped_.Reset();
    RefreshMetrics();
    RefreshAdjustments();
    if (keepCaret) EnsureCaretVisible();
    QueueDraw();
}

bool GtkLargeFileView::CopyBytes(std::uint64_t offset, std::size_t length, std::vector<std::uint8_t>& bytes) const
{
    bytes.clear();
    if (mapping_ == nullptr || offset > fileSize_ || static_cast<std::uint64_t>(length) > fileSize_ - offset) return false;
    bytes.assign(mapping_ + static_cast<std::size_t>(offset), mapping_ + static_cast<std::size_t>(offset) + length);
    return true;
}

bool GtkLargeFileView::AppendIndexedPieces(
    const std::vector<LargeFilePieceSummary>& pieces, std::wstring& errorMessage)
{
    std::lock_guard<std::mutex> lock(documentMutex_);
    if (!document_->AppendIndexedPieces(pieces, fileSize_, appendedByte_, appendedCharacter_, errorMessage)) return false;
    characterCount_.store(document_->CharacterCount());
    lineCount_.store(document_->LineCount());
    maximumLineColumns_.store(document_->MaximumLineColumns());
    return true;
}

bool GtkLargeFileView::ConsumeChunk(std::uint64_t offset, std::size_t length, std::wstring& errorMessage)
{
    std::vector<LargeFilePieceSummary> pieces;
    if (!builder_->Consume(mapping_ + offset, length, offset, pieces)) {
        errorMessage = L"The large file contains invalid text encoding.";
        return false;
    }
    scannedOffset_ = offset + length;
    indexedBytes_.store(scannedOffset_);
    return AppendIndexedPieces(pieces, errorMessage);
}

void GtkLargeFileView::IndexWorker() try
{
    std::wstring error;
    while (!cancel_.load() && scannedOffset_ < fileSize_) {
        const std::uint64_t offset = scannedOffset_;
        const auto length = static_cast<std::size_t>(std::min<std::uint64_t>(kIndexChunkBytes, fileSize_ - offset));
        if (!ConsumeChunk(offset, length, error)) {
            encodingValid_.store(false);
            return;
        }
        const long pageSize = std::max<long>(1, sysconf(_SC_PAGESIZE));
        const auto aligned = offset - offset % static_cast<std::uint64_t>(pageSize);
        madvise(const_cast<std::uint8_t*>(mapping_) + aligned, scannedOffset_ - aligned, MADV_DONTNEED);
    }
    if (cancel_.load()) return;
    std::vector<LargeFilePieceSummary> pieces;
    if (!builder_->Finish(pieces) || !AppendIndexedPieces(pieces, error) ||
        appendedByte_ != fileSize_ || appendedCharacter_ != builder_->CharacterCount()) {
        encodingValid_.store(false);
        return;
    }
    lineEndings_ = AnalyzeLineEndingCounts(builder_->CrlfCount(), builder_->LfCount(), builder_->CrCount());
    fullIndexMilliseconds_.store(NowMilliseconds() - startedMilliseconds_);
    indexingComplete_.store(true);
} catch (...) {
    // WaitForIndex rejects the candidate and leaves the open note intact.
    encodingValid_.store(false);
}

bool GtkLargeFileView::WaitForIndex(std::wstring& errorMessage)
{
    if (indexThread_.joinable()) indexThread_.join();
    if (indexingComplete_.load()) return true;
    errorMessage = L"The entire file could not be indexed. Check the text encoding and available memory.";
    return false;
}

void GtkLargeFileView::RefreshMetrics()
{
    if (!drawingArea_) return;
    g_clear_object(&layout_);
    layout_ = gtk_widget_create_pango_layout(drawingArea_, "M");
    pango_layout_set_single_paragraph_mode(layout_, TRUE);
    const std::string font = Utf8FromWide(fontDescription_);
    PangoFontDescription* description = pango_font_description_from_string(font.c_str());
    pango_layout_set_font_description(layout_, description);
    pango_font_description_free(description);
    int width = 0, height = 0;
    pango_layout_get_pixel_size(layout_, &width, &height);
    characterWidth_ = std::max(1, width);
    lineHeight_ = std::max(1, height + 2);
}

int GtkLargeFileView::ViewWidth() const
{
    const int width = drawingArea_ ? gtk_widget_get_width(drawingArea_) : 0;
    return width > 0 ? width : 800;
}

int GtkLargeFileView::PageRows() const
{
    const int height = drawingArea_ ? gtk_widget_get_height(drawingArea_) : 0;
    return std::max(1, (height > 0 ? height : 500) / lineHeight_);
}

void GtkLargeFileView::SetWordWrap(bool enabled)
{
    if (wordWrap_ == enabled) return;
    const int row = CaretRow();
    const int x = row >= 0 && row < PageRows() ? PositionX(rows_[row], caretPosition_) : -1;
    const auto reveal = x >= 0 && x < ViewWidth() ? caretPosition_ : topPosition_;
    wordWrap_ = enabled;
    preferredX_ = -1;
    trailingCaret_ = false;
    wheelRemainder_ = 0;
    wrapped_.Reset();
    if (!drawingArea_) return;
    gtk_widget_set_visible(horizontalScrollbar_, !enabled);
    RefreshAdjustments();
    EnsurePositionVisible(reveal);
    QueueDraw();
}

int GtkLargeFileView::PositionX(const DisplayRow& row, std::uint64_t position) const
{
    const auto offset = position <= row.start ? 0 : std::min<std::uint64_t>(position - row.start, row.text.size());
    const auto utf8 = DisplayText(row.text);
    const auto index = DisplayText(std::wstring_view(row.text).substr(0, offset)).size();
    pango_layout_set_text(layout_, utf8.data(), static_cast<int>(utf8.size()));
    PangoRectangle cursor{};
    pango_layout_get_cursor_pos(layout_, static_cast<int>(index), &cursor, nullptr);
    return row.x + PANGO_PIXELS(cursor.x);
}

std::uint64_t GtkLargeFileView::PositionAtX(const DisplayRow& row, double x) const
{
    if (row.text.empty()) return row.start;
    const auto utf8 = DisplayText(row.text);
    pango_layout_set_text(layout_, utf8.data(), static_cast<int>(utf8.size()));
    int index = 0, trailing = 0;
    pango_layout_xy_to_index(layout_, static_cast<int>((x - row.x) * PANGO_SCALE), 0, &index, &trailing);
    const auto end = g_utf8_offset_to_pointer(utf8.data() + index, trailing);
    return row.start + Utf16Length(utf8.data(), static_cast<int>(end - utf8.data()));
}

void GtkLargeFileView::LayoutRows(int move)
{
    rows_.clear();
    if (!layout_) return;
    const int width = std::max(1, ViewWidth() - 8);
    const int page = PageRows();
    std::wstring error;
    std::lock_guard<std::mutex> lock(documentMutex_);
    if (!document_) return;
    if (wordWrap_) {
        const auto measure = [&](std::wstring_view text) {
            const auto utf8 = DisplayText(text);
            pango_layout_set_text(layout_, utf8.data(), static_cast<int>(utf8.size()));
            const auto* first = pango_layout_get_line_readonly(layout_, 0);
            return first ? Utf16Length(utf8.data(), first->length) : text.size();
        };
        pango_layout_set_width(layout_, width * PANGO_SCALE);
        pango_layout_set_wrap(layout_, PANGO_WRAP_CHAR);
        const bool success = wrapped_.Layout(*document_, topPosition_, move, width,
            width / characterWidth_, page, measure, error);
        pango_layout_set_width(layout_, -1);
        if (!success) return;
        topPosition_ = wrapped_[0].start;
        topLine_ = wrapped_[0].line;
        for (std::size_t i = 0; i < wrapped_.Size(); ++i) {
            const auto& row = wrapped_[i];
            rows_.push_back({row.start, row.text, 4, row.continues});
        }
        return;
    }

    const auto vertical = LargeFileScrollMapping::Create(document_->LineCount(), page);
    topLine_ = std::min(topLine_, vertical.MaximumTop());
    const double extent = gtk_adjustment_get_upper(horizontalAdjustment_) - ViewWidth();
    const double fraction = extent > 0 ? gtk_adjustment_get_value(horizontalAdjustment_) / extent : 0;
    // Read context on both sides of the horizontal anchor. Never send an
    // entire multi-megabyte line to Pango or the spelling provider.
    const auto context = static_cast<std::uint64_t>(std::min(8192, width + 32));
    for (auto line = topLine_; line < document_->LineCount() && rows_.size() < static_cast<std::size_t>(page + 2); ++line) {
        std::uint64_t start = 0, end = 0, next = 0;
        if (!document_->LineRange(line, start, end, next, error)) break;
        const auto column = static_cast<std::uint64_t>((end - start) * fraction);
        const auto left = column > context ? column - context : 0;
        const auto right = std::min(end - start, column + context);
        DisplayRow row{start + left, {}, 4, false};
        if (!document_->ReadRange(row.start, right - left, row.text, error)) break;
        if (!row.text.empty() && IsLowSurrogateUnit(row.text.front())) {
            row.text.erase(0, 1);
            ++row.start;
        }
        if (!row.text.empty() && IsHighSurrogateUnit(row.text.back())) row.text.pop_back();
        auto anchor = start + column;
        if (anchor < row.start + row.text.size() && IsLowSurrogateUnit(row.text[anchor - row.start])) --anchor;
        if (rows_.empty()) topPosition_ = anchor;
        row.x += static_cast<int>(std::round(width * fraction)) - (PositionX(row, anchor) - 4);
        rows_.push_back(std::move(row));
    }
}

void GtkLargeFileView::RefreshAdjustments(int move)
{
    if (!drawingArea_ || !layout_ || updatingScrollbars_) return;
    updatingScrollbars_ = true;
    const auto width = ViewWidth();
    const double extent = wordWrap_ ? width :
        std::max<double>(width, static_cast<double>(maximumLineColumns_.load()) * characterWidth_ + 8);
    gtk_adjustment_configure(horizontalAdjustment_,
        std::min(gtk_adjustment_get_value(horizontalAdjustment_), extent - width),
        0, extent, characterWidth_, std::max(1, width - characterWidth_), width);
    LayoutRows(move);
    const auto mapping = wordWrap_ ? wrapped_.ScrollMapping() :
        LargeFileScrollMapping::Create(lineCount_.load(), PageRows());
    const int position = mapping.TopToPosition(wordWrap_ ? wrapped_.ScrollOffset() : topLine_);
    const int step = std::max(1, static_cast<int>(mapping.Page() / PageRows()));
    gtk_adjustment_configure(verticalAdjustment_, position, 0, mapping.RangeMaximum() + 1.0,
        step, std::max<double>(step, mapping.Page() - step), mapping.Page());
    updatingScrollbars_ = false;
}

void GtkLargeFileView::Resize(GtkDrawingArea*, int, int, gpointer userData)
{
    auto& view = *static_cast<GtkLargeFileView*>(userData);
    const bool visible = view.wordWrap_ ? view.wrapped_.Visible(view.caretPosition_) : view.CaretRow() >= 0;
    if (view.wordWrap_ && view.topPosition_ && view.wrapped_.AtBottom()) {
        view.topPosition_ = view.wrapped_.ScrollOffset();
    }
    view.RefreshAdjustments();
    if (visible) view.EnsureCaretVisible();
}

void GtkLargeFileView::ScrollRows(int rows)
{
    if (!wordWrap_) {
        if (rows < 0) topLine_ -= std::min<std::uint64_t>(topLine_, -rows);
        else topLine_ = SaturatingAdd(topLine_, rows);
    }
    RefreshAdjustments(rows);
    QueueDraw();
}

void GtkLargeFileView::ScrollTo(int position)
{
    const auto mapping = wordWrap_ ? wrapped_.ScrollMapping() :
        LargeFileScrollMapping::Create(lineCount_.load(), PageRows());
    const auto anchor = mapping.PositionToTop(std::max(0, position));
    if (wordWrap_) topPosition_ = anchor;
    else topLine_ = anchor;
    RefreshAdjustments();
    QueueDraw();
}

gboolean GtkLargeFileView::Scroll(GtkEventControllerScroll* controller, double dx, double dy, gpointer userData)
{
    auto& view = *static_cast<GtkLargeFileView*>(userData);
    const auto state = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(controller));
    if (!view.wordWrap_ && ((state & GDK_SHIFT_MASK) || std::abs(dx) > std::abs(dy))) {
        auto* adjustment = view.horizontalAdjustment_;
        const double step = std::abs(dx) > std::abs(dy) ? dx : dy;
        gtk_adjustment_set_value(adjustment, gtk_adjustment_get_value(adjustment) + step * 3 * view.characterWidth_);
    } else {
        view.wheelRemainder_ += dy * 3;
        const int rows = static_cast<int>(std::clamp(view.wheelRemainder_, -4096.0, 4096.0));
        view.wheelRemainder_ -= rows;
        if (rows) view.ScrollRows(rows);
    }
    return TRUE;
}

void GtkLargeFileView::NotifyChanged()
{
    RefreshAdjustments();
    QueueDraw();
    if (changedCallback_) changedCallback_();
}

gboolean GtkLargeFileView::ProgressTick(gpointer userData)
{
    auto* view = static_cast<GtkLargeFileView*>(userData);
    view->NotifyChanged();
    if (view->indexingComplete_.load() || !view->encodingValid_.load() || view->cancel_.load()) {
        view->progressSource_ = 0;
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

void GtkLargeFileView::Draw(GtkDrawingArea*, cairo_t* cr, int width, int height, gpointer userData)
{
    static_cast<GtkLargeFileView*>(userData)->Paint(cr, width, height);
}

void GtkLargeFileView::Paint(cairo_t* cr, int width, int height)
{
    const double background = darkMode_ ? 0.075 : 1;
    cairo_set_source_rgb(cr, background, background, background);
    cairo_paint(cr);
    if (!layout_) return;
    const int caretRow = CaretRow();
    for (std::size_t i = 0; i < rows_.size() && i * lineHeight_ < static_cast<std::size_t>(height); ++i) {
        const auto& row = rows_[i];
        const auto end = row.start + row.text.size();
        const double y = static_cast<double>(i * lineHeight_);
        const auto first = std::max(row.start, std::min(selectionStart_, selectionEnd_));
        const auto last = std::min(end, std::max(selectionStart_, selectionEnd_));
        if (first < last) {
            const double left = PositionX(row, first);
            const double right = PositionX(row, last);
            cairo_set_source_rgb(cr, darkMode_ ? 0.18 : 0.70, darkMode_ ? 0.36 : 0.82, darkMode_ ? 0.62 : 1.0);
            cairo_rectangle(cr, std::min(left, right), y, std::max(1.0, std::abs(right - left)), lineHeight_);
            cairo_fill(cr);
        }
        const auto text = PlatformWideFromUtf16Units(row.text);
        const auto utf8 = Utf8FromWide(text);
        pango_layout_set_text(layout_, utf8.data(), static_cast<int>(utf8.size()));
        const double foreground = darkMode_ ? 0.93 : 0.05;
        cairo_set_source_rgb(cr, foreground, foreground, foreground);
        cairo_move_to(cr, row.x, y + 1.0);
        pango_cairo_show_layout(cr, layout_);
        if (spellCheckCallback_ && !text.empty()) {
            auto cached = std::find_if(spellCache_.begin(), spellCache_.end(), [&](const SpellCacheEntry& entry) {
                return entry.line == row.start && entry.text == text;
            });
            if (cached == spellCache_.end()) {
                if (spellCache_.size() >= 128U) spellCache_.erase(spellCache_.begin());
                spellCache_.push_back({row.start, text, spellCheckCallback_(text)});
                cached = std::prev(spellCache_.end());
            }
            for (const SpellIssue& issue : cached->issues) {
                if (issue.lengthUtf16 == 0U || issue.startUtf16 >= row.text.size()) continue;
                const double left = PositionX(row, row.start + issue.startUtf16);
                const double right = PositionX(row, row.start + issue.startUtf16 + issue.lengthUtf16);
                if (right <= 0.0 || left >= width) continue;
                const double underlineY = y + lineHeight_ - 2.0;
                cairo_set_source_rgb(cr, 0.88, 0.08, 0.08);
                cairo_set_line_width(cr, 1.0);
                cairo_move_to(cr, left, underlineY);
                bool down = true;
                for (double x = left + 2.0; x < right; x += 2.0) {
                    cairo_line_to(cr, x, underlineY + (down ? 1.5 : -1.5));
                    down = !down;
                }
                cairo_line_to(cr, right, underlineY);
                cairo_stroke(cr);
            }
        }
        if (gtk_widget_has_focus(drawingArea_) && static_cast<int>(i) == caretRow) {
            const double x = PositionX(row, caretPosition_) + 0.5;
            cairo_set_source_rgb(cr, foreground, foreground, foreground);
            cairo_set_line_width(cr, 1.0);
            cairo_move_to(cr, x, y + 1.0);
            cairo_line_to(cr, x, y + lineHeight_ - 1.0);
            cairo_stroke(cr);
        }
    }
}

int GtkLargeFileView::RowForPosition(std::uint64_t position) const
{
    for (std::size_t i = 0; i < rows_.size(); ++i) {
        const auto& row = rows_[i];
        const auto end = row.start + row.text.size();
        if (position >= row.start &&
            (position < end || (position == end && (!row.continues || (trailingCaret_ && position == caretPosition_))))) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool GtkLargeFileView::HitTest(double x, double y, std::uint64_t& position, std::wstring&)
{
    if (rows_.empty()) return false;
    const auto i = static_cast<std::size_t>(std::max(0.0, y) / lineHeight_);
    const auto& row = rows_[std::min(i, rows_.size() - 1)];
    position = PositionAtX(row, x);
    trailingCaret_ = row.continues && position == row.start + row.text.size();
    return true;
}

void GtkLargeFileView::ClickPressed(GtkGestureClick*, int, double x, double y, gpointer userData)
{
    auto* view = static_cast<GtkLargeFileView*>(userData);
    view->Focus();
    std::uint64_t position = 0;
    std::wstring error;
    if (view->HitTest(x, y, position, error)) {
        view->selectionStart_ = view->selectionEnd_ = view->selectionAnchor_ = view->caretPosition_ = position;
        view->EnsureCaretVisible();
        view->NotifyChanged();
    }
}

void GtkLargeFileView::ContextPressed(GtkGestureClick* gesture, int, double x, double y, gpointer userData)
{
    auto* view = static_cast<GtkLargeFileView*>(userData);
    view->Focus();
    std::uint64_t position = view->caretPosition_;
    std::wstring error;
    if (view->HitTest(x, y, position, error)) {
        const std::uint64_t selectedStart = std::min(view->selectionStart_, view->selectionEnd_);
        const std::uint64_t selectedEnd = std::max(view->selectionStart_, view->selectionEnd_);
        if (position < selectedStart || position > selectedEnd || selectedStart == selectedEnd) {
            view->selectionStart_ = view->selectionEnd_ = view->selectionAnchor_ = view->caretPosition_ = position;
            view->NotifyChanged();
        }
        view->ShowContextMenu(x, y, position);
        gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    }
}

void GtkLargeFileView::ShowContextMenu(double x, double y, std::uint64_t position)
{
    if (contextMenuCallback_) contextMenuCallback_(x, y, position);
}

void GtkLargeFileView::ShowCaretContextMenu()
{
    EnsureCaretVisible();
    const int row = CaretRow();
    if (row < 0) return;
    ShowContextMenu(PositionX(rows_[row], caretPosition_), (row + 1) * lineHeight_, caretPosition_);
}

void GtkLargeFileView::DragBegin(GtkGestureDrag*, double x, double y, gpointer userData)
{
    auto* view = static_cast<GtkLargeFileView*>(userData);
    view->dragging_ = true;
    view->dragStartX_ = x;
    view->dragStartY_ = y;
    std::uint64_t position = 0;
    std::wstring error;
    if (view->HitTest(x, y, position, error)) view->selectionAnchor_ = position;
}

void GtkLargeFileView::DragUpdate(GtkGestureDrag*, double x, double y, gpointer userData)
{
    auto* view = static_cast<GtkLargeFileView*>(userData);
    std::uint64_t position = 0;
    std::wstring error;
    if (view->HitTest(view->dragStartX_ + x, view->dragStartY_ + y, position, error)) {
        view->selectionStart_ = view->selectionAnchor_;
        view->selectionEnd_ = view->caretPosition_ = position;
        view->EnsureCaretVisible();
        view->NotifyChanged();
    }
}

void GtkLargeFileView::AdjustmentChanged(GtkAdjustment* adjustment, gpointer userData)
{
    auto& view = *static_cast<GtkLargeFileView*>(userData);
    if (view.updatingScrollbars_) return;
    if (adjustment == view.verticalAdjustment_) {
        view.ScrollTo(static_cast<int>(std::round(gtk_adjustment_get_value(adjustment))));
    } else {
        view.LayoutRows();
        view.QueueDraw();
    }
}

void GtkLargeFileView::MoveHorizontal(bool right, bool extend)
{
    auto wanted = caretPosition_;
    if (!extend && selectionStart_ != selectionEnd_) {
        wanted = right ? std::max(selectionStart_, selectionEnd_) : std::min(selectionStart_, selectionEnd_);
    } else {
        std::lock_guard<std::mutex> lock(documentMutex_);
        const auto start = wanted > 2 ? wanted - 2 : 0;
        std::wstring context, error;
        if (!document_ || !document_->ReadRange(start, 4, context, error)) return;
        TextUnitRange range;
        if (!CollapsedDeleteRange(context, wanted - start, !right, range)) return;
        wanted = start + (right ? range.end : range.start);
    }
    std::wstring error;
    SetSelection(extend ? selectionAnchor_ : wanted, wanted, error);
}

void GtkLargeFileView::MoveVertical(int lines, bool extend)
{
    if (CaretRow() < 0 || CaretRow() >= PageRows()) EnsureCaretVisible();
    const int current = CaretRow();
    if (current < 0) return;
    if (preferredX_ < 0) preferredX_ = PositionX(rows_[current], caretPosition_);
    const int target = current + lines;
    const int bounded = std::clamp(target, 0, PageRows() - 1);
    if (target != bounded) ScrollRows(target - bounded);
    if (rows_.empty()) return;
    const auto& row = rows_[std::min<std::size_t>(bounded, rows_.size() - 1)];
    const auto wanted = PositionAtX(row, preferredX_);
    trailingCaret_ = row.continues && wanted == row.start + row.text.size();
    if (!extend) selectionAnchor_ = wanted;
    selectionStart_ = selectionAnchor_;
    selectionEnd_ = caretPosition_ = wanted;
    EnsureCaretVisible(true);
    NotifyChanged();
}

void GtkLargeFileView::MoveLineEdge(bool end, bool document, bool extend)
{
    std::uint64_t wanted = 0;
    std::wstring error;
    bool trailing = false;
    if (document) {
        if (end && !WaitForIndex(error)) return;
        wanted = end ? characterCount_.load() : 0;
    } else if (wordWrap_) {
        if (CaretRow() < 0) EnsureCaretVisible();
        const auto index = CaretRow();
        if (index < 0) return;
        const auto& row = rows_[index];
        wanted = row.start + (end ? row.text.size() : 0);
        trailing = end && row.continues;
    } else {
        std::lock_guard<std::mutex> lock(documentMutex_);
        LargeDocumentLineColumn coordinate;
        std::uint64_t start = 0, lineEnd = 0, next = 0;
        if (!document_ || !document_->PositionToLineColumn(caretPosition_, coordinate, error) ||
            !document_->LineRange(coordinate.line, start, lineEnd, next, error)) return;
        wanted = end ? lineEnd : start;
    }
    trailingCaret_ = trailing;
    if (!extend) selectionAnchor_ = wanted;
    selectionStart_ = selectionAnchor_;
    selectionEnd_ = caretPosition_ = wanted;
    EnsureCaretVisible();
    NotifyChanged();
}

gboolean GtkLargeFileView::KeyPressed(GtkEventControllerKey*, guint keyval, guint, GdkModifierType state, gpointer userData)
{
    auto* view = static_cast<GtkLargeFileView*>(userData);
    const bool shift = (state & GDK_SHIFT_MASK) != 0;
    const bool control = (state & GDK_CONTROL_MASK) != 0;
    if (keyval == GDK_KEY_Menu || (keyval == GDK_KEY_F10 && shift)) return TRUE;
    switch (keyval) {
    case GDK_KEY_Left: view->MoveHorizontal(false, shift); return TRUE;
    case GDK_KEY_Right: view->MoveHorizontal(true, shift); return TRUE;
    case GDK_KEY_Up: view->MoveVertical(-1, shift); return TRUE;
    case GDK_KEY_Down: view->MoveVertical(1, shift); return TRUE;
    case GDK_KEY_Home: view->MoveLineEdge(false, control, shift); return TRUE;
    case GDK_KEY_End: view->MoveLineEdge(true, control, shift); return TRUE;
    case GDK_KEY_Page_Up: view->MoveVertical(-std::max(1, view->PageRows() - 1), shift); return TRUE;
    case GDK_KEY_Page_Down: view->MoveVertical(std::max(1, view->PageRows() - 1), shift); return TRUE;
    case GDK_KEY_BackSpace:
    case GDK_KEY_Delete: {
        std::wstring error;
        view->Delete(keyval == GDK_KEY_BackSpace, error);
        return TRUE;
    }
    case GDK_KEY_Return:
    case GDK_KEY_KP_Enter:
        { std::wstring error; view->ReplaceSelection(L"\r\n", error); }
        return TRUE;
    case GDK_KEY_Tab:
        { std::wstring error; view->ReplaceSelection(L"\t", error); }
        return TRUE;
    default: break;
    }
    if (control && (keyval == GDK_KEY_a || keyval == GDK_KEY_A)) { view->SelectAll(); return TRUE; }
    if (control && (keyval == GDK_KEY_z || keyval == GDK_KEY_Z)) { std::wstring error; view->Undo(error); return TRUE; }
    if (!control && (state & (GDK_ALT_MASK | GDK_SUPER_MASK | GDK_META_MASK)) == 0) {
        const gunichar unicode = gdk_keyval_to_unicode(keyval);
        if (unicode >= 0x20U && g_unichar_isprint(unicode)) {
            char utf8[8]{};
            const int length = g_unichar_to_utf8(unicode, utf8);
            std::wstring error;
            view->ReplaceSelection(WideFromUtf8(std::string(utf8, static_cast<std::size_t>(length))), error);
            return TRUE;
        }
    }
    return FALSE;
}

void GtkLargeFileView::KeyReleased(
    GtkEventControllerKey*, guint keyval, guint, GdkModifierType state, gpointer userData)
{
    auto* view = static_cast<GtkLargeFileView*>(userData);
    if (keyval == GDK_KEY_Menu || (keyval == GDK_KEY_F10 && (state & GDK_SHIFT_MASK) != 0)) {
        view->ShowCaretContextMenu();
    }
}

void GtkLargeFileView::EnsureCaretVisible(bool keepPreferredX)
{
    if (!drawingArea_) return;
    if (!keepPreferredX) preferredX_ = -1;
    EnsurePositionVisible(caretPosition_);
}

void GtkLargeFileView::EnsurePositionVisible(std::uint64_t position)
{
    const int page = PageRows();
    if (wordWrap_) {
        const int row = RowForPosition(position);
        if (row < 0 || row >= page) {
            const bool below = position > topPosition_;
            topPosition_ = position;
            RefreshAdjustments(below ? 1 - page : 0);
        }
        return;
    }
    std::wstring error;
    LargeDocumentLineColumn coordinate;
    std::uint64_t start = 0, end = 0, next = 0;
    {
        std::lock_guard<std::mutex> lock(documentMutex_);
        if (!document_ || !document_->PositionToLineColumn(position, coordinate, error) ||
            !document_->LineRange(coordinate.line, start, end, next, error)) return;
    }
    if (coordinate.line < topLine_) topLine_ = coordinate.line;
    else if (coordinate.line >= topLine_ + page) topLine_ = coordinate.line - page + 1;
    RefreshAdjustments();
    const int row = RowForPosition(position);
    if (row >= 0) {
        const int x = PositionX(rows_[row], position);
        if (x >= 4 && x < ViewWidth() - 1) return;
    }
    const double extent = gtk_adjustment_get_upper(horizontalAdjustment_) - ViewWidth();
    const double fraction = end > start ? static_cast<double>(coordinate.column) / (end - start) : 0;
    gtk_adjustment_set_value(horizontalAdjustment_, extent * fraction);
}

bool GtkLargeFileView::SetSelection(std::uint64_t start, std::uint64_t end, std::wstring& errorMessage)
{
    if (std::max(start, end) > characterCount_.load() && !WaitForIndex(errorMessage)) return false;
    std::unique_lock<std::mutex> lock(documentMutex_);
    if (document_ == nullptr || start > document_->CharacterCount() || end > document_->CharacterCount() ||
        !document_->IsCharacterBoundary(start, errorMessage) || !document_->IsCharacterBoundary(end, errorMessage)) return false;
    trailingCaret_ = false;
    selectionStart_ = selectionAnchor_ = start;
    selectionEnd_ = caretPosition_ = end;
    lock.unlock();
    EnsureCaretVisible(); NotifyChanged();
    return true;
}

bool GtkLargeFileView::GetSelectedText(std::wstring& text, std::wstring& errorMessage) const
{
    const std::uint64_t start = std::min(selectionStart_, selectionEnd_);
    const std::uint64_t end = std::max(selectionStart_, selectionEnd_);
    if (end - start > kClipboardCharacterLimit) {
        errorMessage = L"Large-file clipboard selections are limited to 16 Mi UTF-16 units.";
        return false;
    }
    std::unique_lock<std::mutex> lock(documentMutex_);
    if (document_ == nullptr || !document_->ReadRange(start, end - start, text, errorMessage)) return false;
    text = PlatformWideFromUtf16Units(text);
    return true;
}

bool GtkLargeFileView::ReplaceSelection(const std::wstring& text, std::wstring& errorMessage)
{
    // Never create an undo snapshot of a partial file, or accept an edit
    // that cannot be saved because validation failed later in the source.
    if (!WaitForIndex(errorMessage)) return false;
    const std::wstring normalized = NormalizeInsertedText(text);
    const std::uint64_t start = std::min(selectionStart_, selectionEnd_);
    const std::uint64_t end = std::max(selectionStart_, selectionEnd_);
    std::uint64_t afterStart = 0, afterEnd = 0;
    {
        std::lock_guard<std::mutex> lock(documentMutex_);
        if (document_ == nullptr || !document_->Replace(start, end, normalized, selectionStart_, selectionEnd_, afterStart, afterEnd, errorMessage)) return false;
        characterCount_.store(document_->CharacterCount());
        lineCount_.store(document_->LineCount());
        maximumLineColumns_.store(document_->MaximumLineColumns());
    }
    trailingCaret_ = false;
    RefreshAdjustments();
    selectionStart_ = selectionEnd_ = selectionAnchor_ = caretPosition_ = afterEnd;
    EnsureCaretVisible(); NotifyChanged();
    return true;
}

bool GtkLargeFileView::DeleteSelection(std::wstring& errorMessage)
{
    if (selectionStart_ == selectionEnd_) return true;
    return ReplaceSelection(L"", errorMessage);
}

bool GtkLargeFileView::Delete(bool backspace, std::wstring& errorMessage)
{
    if (!WaitForIndex(errorMessage)) return false;
    if (selectionStart_ != selectionEnd_) return DeleteSelection(errorMessage);
    const auto start = caretPosition_ > 2 ? caretPosition_ - 2 : 0;
    std::wstring context;
    {
        std::lock_guard<std::mutex> lock(documentMutex_);
        if (!document_ || !document_->ReadRange(start, 4, context, errorMessage)) return false;
    }
    TextUnitRange range;
    if (!CollapsedDeleteRange(context, caretPosition_ - start, backspace, range)) return false;
    if (range.start == range.end) return true;
    selectionStart_ = start + range.start;
    selectionEnd_ = start + range.end;
    if (DeleteSelection(errorMessage)) return true;
    selectionStart_ = selectionEnd_ = caretPosition_;
    return false;
}

bool GtkLargeFileView::Undo(std::wstring& errorMessage)
{
    std::uint64_t start = selectionStart_, end = selectionEnd_;
    {
        std::lock_guard<std::mutex> lock(documentMutex_);
        if (document_ == nullptr || !document_->Undo(start, end, errorMessage)) return false;
        characterCount_.store(document_->CharacterCount());
        lineCount_.store(document_->LineCount());
        maximumLineColumns_.store(document_->MaximumLineColumns());
    }
    trailingCaret_ = false;
    RefreshAdjustments();
    selectionStart_ = selectionAnchor_ = start; selectionEnd_ = caretPosition_ = end;
    EnsureCaretVisible(); NotifyChanged(); return true;
}

void GtkLargeFileView::SelectAll()
{
    std::wstring error;
    if (!WaitForIndex(error)) return;
    std::unique_lock<std::mutex> lock(documentMutex_);
    if (document_ == nullptr) return;
    selectionStart_ = selectionAnchor_ = 0; selectionEnd_ = caretPosition_ = document_->CharacterCount();
    lock.unlock(); NotifyChanged();
}

bool GtkLargeFileView::GoToLine(std::uint64_t oneBasedLine, std::wstring& errorMessage)
{
    if (oneBasedLine == 0) { errorMessage = L"Line numbers start at 1."; return false; }
    if (!WaitForIndex(errorMessage)) return false;
    std::uint64_t position = 0;
    {
        std::lock_guard<std::mutex> lock(documentMutex_);
        if (document_ == nullptr || !document_->LineStart(oneBasedLine - 1U, position, errorMessage)) return false;
    }
    return SetSelection(position, position, errorMessage);
}

bool GtkLargeFileView::Find(const std::wstring& text, bool matchCase, bool wholeWord, bool forward, std::wstring& errorMessage)
{
    if (!WaitForIndex(errorMessage)) return false;
    LargeDocumentMatch match;
    const std::wstring needle = NormalizeInsertedText(text);
    {
        std::lock_guard<std::mutex> lock(documentMutex_);
        const auto start = forward ? std::max(selectionStart_, selectionEnd_) : std::min(selectionStart_, selectionEnd_);
        if (!document_ || !document_->Find(needle, start, matchCase, wholeWord, forward, match, errorMessage)) return false;
    }
    return SetSelection(match.start, match.start + match.length, errorMessage);
}

bool GtkLargeFileView::SelectionMatches(
    const std::wstring& text, bool matchCase, bool wholeWord, std::wstring& errorMessage)
{
    if (!WaitForIndex(errorMessage)) return false;
    const auto needle = NormalizeInsertedText(text);
    const auto start = std::min(selectionStart_, selectionEnd_);
    const auto end = std::max(selectionStart_, selectionEnd_);
    std::lock_guard<std::mutex> lock(documentMutex_);
    return document_ && end - start == needle.size() &&
        document_->MatchesAt(start, needle, matchCase, wholeWord, errorMessage);
}

bool GtkLargeFileView::ReadRange(std::uint64_t start, std::uint64_t length, std::wstring& text, std::wstring& errorMessage) const
{
    std::lock_guard<std::mutex> lock(documentMutex_);
    if (document_ == nullptr || !document_->ReadRange(start, length, text, errorMessage)) return false;
    text = PlatformWideFromUtf16Units(text);
    return true;
}

std::uint64_t GtkLargeFileView::ReplaceAll(
    const std::wstring& text, const std::wstring& replacement,
    bool matchCase, bool wholeWord, std::wstring& errorMessage)
{
    if (!WaitForIndex(errorMessage)) return 0;
    bool cancelled = false;
    std::uint64_t count = 0;
    {
        std::lock_guard<std::mutex> lock(documentMutex_);
        if (document_ == nullptr) return 0;
        count = document_->ReplaceAll(NormalizeInsertedText(text), NormalizeInsertedText(replacement), matchCase, wholeWord,
            cancelled, [] { return false; }, errorMessage);
        characterCount_.store(document_->CharacterCount());
        lineCount_.store(document_->LineCount());
        maximumLineColumns_.store(document_->MaximumLineColumns());
    }
    if (count != 0) {
        topLine_ = topPosition_ = 0;
        selectionStart_ = selectionEnd_ = selectionAnchor_ = caretPosition_ = 0;
        NotifyChanged();
    }
    return count;
}

bool GtkLargeFileView::SaveTo(const std::wstring& path, std::wstring& errorMessage)
{
    if (!WaitForIndex(errorMessage)) return false;
    std::unique_ptr<LargeDocument> snapshot;
    std::uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(documentMutex_);
        if (document_ == nullptr) return false;
        snapshot = document_->Clone();
        generation = document_->Generation();
    }
    LinuxAtomicSave output(errorMessage);
    if (!output.Open(path)) return false;
    const auto endingStyle = lineEndings_.dominantStyle;
    const std::wstring ending = endingStyle == LineEndingStyle::Lf ? L"\n" :
        endingStyle == LineEndingStyle::Cr ? L"\r" : L"\r\n";
    const TextEncoding encoding = Encoding();
    std::vector<std::uint8_t> bytes;
    const auto write = [&](const std::wstring& text, bool bom = false) {
        return EncodeTextChunk(text, encoding, bom, bytes, errorMessage) &&
            output.Write(bytes.data(), bytes.size());
    };
    if (!write({}, true)) return false;
    bool pendingCr = false;
    std::wstring normalized;
    const bool complete = snapshot->StreamText([&](const std::wstring& chunk) {
        normalized.clear();
        normalized.reserve(chunk.size() + 32U);
        for (wchar_t character : chunk) {
            if (pendingCr) {
                normalized += ending;
                pendingCr = false;
                if (character == L'\n') continue;
            }
            if (character == L'\r') pendingCr = true;
            else if (character == L'\n') normalized += ending;
            else normalized.push_back(character);
        }
        return write(PlatformWideFromUtf16Units(normalized));
    }, {}, errorMessage);
    if (!complete || (pendingCr && !write(ending)) || !output.Commit()) return false;
    {
        std::lock_guard<std::mutex> lock(documentMutex_);
        if (document_ != nullptr && document_->Generation() == generation) document_->MarkSaved();
    }
    path_ = path;
    NotifyChanged();
    return true;
}

} // namespace classic_notepad::linux_ui
