#include "mac_automation.h"

#include "appearance.h"
#include "mac_text.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstdint>
#include <iostream>
#include <map>
#include <optional>
#include <sstream>
#include <string>

namespace classic_notepad::macos {
namespace {

enum class JsonValueType {
    Null,
    String,
    Number,
    Boolean
};

struct JsonValue {
    JsonValueType type = JsonValueType::Null;
    std::wstring stringValue;
    long long numberValue = 0;
    bool booleanValue = false;
};

using JsonObject = std::map<std::string, JsonValue>;

std::wstring WideFromUtf8(const std::string& text)
{
    std::wstring result;
    result.reserve(text.size());
    for (std::size_t index = 0; index < text.size();) {
        const unsigned char byte = static_cast<unsigned char>(text[index]);
        std::uint32_t codePoint = 0;
        std::size_t length = 0;
        if ((byte & 0x80U) == 0U) {
            codePoint = byte;
            length = 1;
        } else if ((byte & 0xE0U) == 0xC0U && index + 1U < text.size()) {
            codePoint = ((byte & 0x1FU) << 6U) | (static_cast<unsigned char>(text[index + 1U]) & 0x3FU);
            length = 2;
        } else if ((byte & 0xF0U) == 0xE0U && index + 2U < text.size()) {
            codePoint = ((byte & 0x0FU) << 12U) |
                ((static_cast<unsigned char>(text[index + 1U]) & 0x3FU) << 6U) |
                (static_cast<unsigned char>(text[index + 2U]) & 0x3FU);
            length = 3;
        } else if ((byte & 0xF8U) == 0xF0U && index + 3U < text.size()) {
            codePoint = ((byte & 0x07U) << 18U) |
                ((static_cast<unsigned char>(text[index + 1U]) & 0x3FU) << 12U) |
                ((static_cast<unsigned char>(text[index + 2U]) & 0x3FU) << 6U) |
                (static_cast<unsigned char>(text[index + 3U]) & 0x3FU);
            length = 4;
        } else {
            codePoint = L'?';
            length = 1;
        }

        result.push_back(static_cast<wchar_t>(codePoint));
        index += length;
    }
    return result;
}

std::string NarrowAscii(const std::wstring& text)
{
    std::string narrowed;
    narrowed.reserve(text.size());
    for (wchar_t character : text) {
        narrowed.push_back(character >= 0 && character <= 0x7f ? static_cast<char>(character) : '?');
    }
    return narrowed;
}

void AppendUtf8Chunk(std::wstring& target, std::string& chunk)
{
    if (!chunk.empty()) {
        target += WideFromUtf8(chunk);
        chunk.clear();
    }
}

bool IsHexDigit(char character)
{
    return std::isxdigit(static_cast<unsigned char>(character)) != 0;
}

int HexValue(char character)
{
    if (character >= '0' && character <= '9') {
        return character - '0';
    }
    if (character >= 'a' && character <= 'f') {
        return 10 + character - 'a';
    }
    if (character >= 'A' && character <= 'F') {
        return 10 + character - 'A';
    }
    return 0;
}

std::optional<std::uint32_t> ParseHexQuad(const std::string& text, std::size_t position)
{
    if (position + 4U > text.size()) {
        return std::nullopt;
    }

    std::uint32_t value = 0;
    for (std::size_t index = 0; index < 4U; ++index) {
        const char character = text[position + index];
        if (!IsHexDigit(character)) {
            return std::nullopt;
        }
        value = (value << 4U) | static_cast<std::uint32_t>(HexValue(character));
    }
    return value;
}

class JsonParser {
public:
    explicit JsonParser(const std::string& text)
        : text_(text)
    {
    }

    bool ParseObject(JsonObject& object, std::string& error)
    {
        object.clear();
        SkipWhitespace();
        if (!Consume('{')) {
            error = "Expected JSON object.";
            return false;
        }

        SkipWhitespace();
        if (Consume('}')) {
            SkipWhitespace();
            return position_ == text_.size();
        }

        for (;;) {
            std::wstring key;
            if (!ParseString(key)) {
                error = "Expected object key.";
                return false;
            }

            if (!Consume(':')) {
                error = "Expected ':' after object key.";
                return false;
            }

            JsonValue value;
            if (!ParseValue(value)) {
                error = "Expected object value.";
                return false;
            }

            object[NarrowAscii(key)] = std::move(value);
            SkipWhitespace();
            if (Consume('}')) {
                SkipWhitespace();
                return position_ == text_.size();
            }
            if (!Consume(',')) {
                error = "Expected ',' between object members.";
                return false;
            }
        }
    }

private:
    void SkipWhitespace()
    {
        while (position_ < text_.size() && std::isspace(static_cast<unsigned char>(text_[position_])) != 0) {
            ++position_;
        }
    }

    bool Consume(char expected)
    {
        SkipWhitespace();
        if (position_ >= text_.size() || text_[position_] != expected) {
            return false;
        }
        ++position_;
        return true;
    }

    bool ParseValue(JsonValue& value)
    {
        SkipWhitespace();
        if (position_ >= text_.size()) {
            return false;
        }
        if (text_[position_] == '"') {
            value.type = JsonValueType::String;
            return ParseString(value.stringValue);
        }
        if (Matches("true")) {
            value.type = JsonValueType::Boolean;
            value.booleanValue = true;
            position_ += 4U;
            return true;
        }
        if (Matches("false")) {
            value.type = JsonValueType::Boolean;
            value.booleanValue = false;
            position_ += 5U;
            return true;
        }
        if (Matches("null")) {
            value.type = JsonValueType::Null;
            position_ += 4U;
            return true;
        }
        return ParseNumber(value);
    }

    bool ParseString(std::wstring& value)
    {
        SkipWhitespace();
        if (position_ >= text_.size() || text_[position_] != '"') {
            return false;
        }

        ++position_;
        value.clear();
        std::string utf8Chunk;

        while (position_ < text_.size()) {
            const char character = text_[position_++];
            if (character == '"') {
                AppendUtf8Chunk(value, utf8Chunk);
                return true;
            }
            if (static_cast<unsigned char>(character) < 0x20U) {
                return false;
            }
            if (character != '\\') {
                utf8Chunk.push_back(character);
                continue;
            }
            if (position_ >= text_.size()) {
                return false;
            }

            const char escaped = text_[position_++];
            switch (escaped) {
            case '"':
            case '\\':
            case '/':
                utf8Chunk.push_back(escaped);
                break;
            case 'b':
                utf8Chunk.push_back('\b');
                break;
            case 'f':
                utf8Chunk.push_back('\f');
                break;
            case 'n':
                utf8Chunk.push_back('\n');
                break;
            case 'r':
                utf8Chunk.push_back('\r');
                break;
            case 't':
                utf8Chunk.push_back('\t');
                break;
            case 'u': {
                AppendUtf8Chunk(value, utf8Chunk);
                const std::optional<std::uint32_t> codeUnit = ParseHexQuad(text_, position_);
                if (!codeUnit.has_value()) {
                    return false;
                }
                // JSON escapes are UTF-16. Keep paths and other non-editor
                // strings in the same scalar form as literal UTF-8 input.
                if (*codeUnit >= 0xDC00 && *codeUnit <= 0xDFFF && !value.empty() &&
                    value.back() >= 0xD800 && value.back() <= 0xDBFF) {
                    value.back() = 0x10000 + ((value.back() - 0xD800) << 10) + *codeUnit - 0xDC00;
                } else {
                    value.push_back(static_cast<wchar_t>(*codeUnit));
                }
                position_ += 4U;
                break;
            }
            default:
                return false;
            }
        }

        return false;
    }

    bool ParseNumber(JsonValue& value)
    {
        SkipWhitespace();
        const std::size_t start = position_;
        if (position_ < text_.size() && text_[position_] == '-') {
            ++position_;
        }
        const std::size_t digitStart = position_;
        while (position_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[position_])) != 0) {
            ++position_;
        }
        if (digitStart == position_) {
            return false;
        }

        const std::string numberText = text_.substr(start, position_ - start);
        long long parsed = 0;
        const auto result = std::from_chars(numberText.data(), numberText.data() + numberText.size(), parsed);
        if (result.ec != std::errc()) {
            return false;
        }

        value.type = JsonValueType::Number;
        value.numberValue = parsed;
        return true;
    }

    bool Matches(const char* literal) const
    {
        const std::size_t length = std::char_traits<char>::length(literal);
        return position_ + length <= text_.size() && text_.compare(position_, length, literal) == 0;
    }

    const std::string& text_;
    std::size_t position_ = 0;
};

void AppendEscapedCodePoint(std::ostringstream& output, std::uint32_t codePoint)
{
    constexpr char digits[] = "0123456789abcdef";
    auto appendQuad = [&](std::uint32_t value) {
        output << "\\u"
               << digits[(value >> 12U) & 0xfU]
               << digits[(value >> 8U) & 0xfU]
               << digits[(value >> 4U) & 0xfU]
               << digits[value & 0xfU];
    };

    if (codePoint <= 0xffffU) {
        appendQuad(codePoint);
        return;
    }

    const std::uint32_t adjusted = codePoint - 0x10000U;
    appendQuad(0xd800U + (adjusted >> 10U));
    appendQuad(0xdc00U + (adjusted & 0x3ffU));
}

std::string EscapeJsonString(const std::wstring& text)
{
    std::ostringstream output;
    output << '"';
    for (wchar_t character : text) {
        switch (character) {
        case L'"':
            output << "\\\"";
            break;
        case L'\\':
            output << "\\\\";
            break;
        case L'\b':
            output << "\\b";
            break;
        case L'\f':
            output << "\\f";
            break;
        case L'\n':
            output << "\\n";
            break;
        case L'\r':
            output << "\\r";
            break;
        case L'\t':
            output << "\\t";
            break;
        default: {
            const auto codePoint = static_cast<std::uint32_t>(character);
            if (codePoint >= 0x20U && codePoint <= 0x7eU) {
                output << static_cast<char>(codePoint);
            } else {
                AppendEscapedCodePoint(output, codePoint);
            }
            break;
        }
        }
    }
    output << '"';
    return output.str();
}

std::optional<long long> GetNumber(const JsonObject& object, const std::string& key)
{
    const auto it = object.find(key);
    if (it == object.end() || it->second.type != JsonValueType::Number) {
        return std::nullopt;
    }
    return it->second.numberValue;
}

std::optional<std::wstring> GetString(const JsonObject& object, const std::string& key)
{
    const auto it = object.find(key);
    if (it == object.end() || it->second.type != JsonValueType::String) {
        return std::nullopt;
    }
    return it->second.stringValue;
}

bool GetBool(const JsonObject& object, const std::string& key, bool defaultValue)
{
    const auto it = object.find(key);
    if (it == object.end() || it->second.type != JsonValueType::Boolean) {
        return defaultValue;
    }
    return it->second.booleanValue;
}

bool RequireString(const JsonObject& object, const std::string& key, std::wstring& value, std::wstring& error)
{
    const std::optional<std::wstring> stringValue = GetString(object, key);
    if (!stringValue.has_value()) {
        error = L"Missing string field: " + WideFromUtf8(key);
        return false;
    }
    if (!ValidEditorText(*stringValue)) {
        error = L"Invalid Unicode or embedded NUL in " + WideFromUtf8(key);
        return false;
    }
    value = *stringValue;
    return true;
}

bool RequireNumber(const JsonObject& object, const std::string& key, long long& value, std::wstring& error)
{
    const std::optional<long long> numberValue = GetNumber(object, key);
    if (!numberValue.has_value()) {
        error = L"Missing numeric field: " + WideFromUtf8(key);
        return false;
    }
    value = *numberValue;
    return true;
}

class ResponseWriter {
public:
    ResponseWriter(long long id, bool ok)
    {
        stream_ << "{\"id\":" << id << ",\"ok\":" << (ok ? "true" : "false");
    }

    void AddString(const char* key, const std::wstring& value)
    {
        stream_ << ",\"" << key << "\":" << EscapeJsonString(value);
    }

    void AddBool(const char* key, bool value)
    {
        stream_ << ",\"" << key << "\":" << (value ? "true" : "false");
    }

    void AddNumber(const char* key, long long value)
    {
        stream_ << ",\"" << key << "\":" << value;
    }

    void AddRaw(const char* key, const std::string& value)
    {
        stream_ << ",\"" << key << "\":" << value;
    }

    std::string Finish()
    {
        stream_ << "}";
        return stream_.str();
    }

private:
    std::ostringstream stream_;
};

std::string BuildErrorResponse(long long id, const std::wstring& message)
{
    ResponseWriter response(id, false);
    response.AddString("error", message);
    return response.Finish();
}

std::wstring JsonAppearanceThemeName(classic_notepad::AppearanceTheme theme)
{
    return WideFromUtf8(classic_notepad::AppearanceThemeName(theme));
}

std::string BuildAppearanceObject(const MacAutomationHost& host)
{
    const MacAutomationAppearance appearance = host.GetAppearance();
    std::ostringstream output;
    output << "{"
           << "\"theme\":" << EscapeJsonString(JsonAppearanceThemeName(appearance.theme))
           << ",\"effectiveAppearance\":" << EscapeJsonString(appearance.effectiveAppearance)
           << ",\"darkMode\":" << (appearance.darkMode ? "true" : "false")
           << ",\"highContrast\":" << (appearance.highContrast ? "true" : "false")
           << "}";
    return output.str();
}

std::string BuildCapabilitiesObject(const MacAutomationHost& host)
{
    const MacAutomationAppearance appearance = host.GetAppearance();
    const classic_notepad::SpellCapability capability = host.SpellCheckCapability();
    std::ostringstream output;
    output << "{"
           << "\"platform\":\"macos\""
           << ",\"nativeUi\":\"appkit\""
           << ",\"printing\":true"
           << ",\"pageSetup\":true"
           << ",\"fontChooser\":true"
           << ",\"spellCheck\":" << (capability == classic_notepad::SpellCapability::Available ? "true" : "false")
           << ",\"spellCapability\":" << EscapeJsonString(classic_notepad::SpellCapabilityLabel(capability))
           << ",\"spellLanguage\":" << EscapeJsonString(host.SpellCheckLanguage())
           << ",\"darkMode\":" << (appearance.darkMode ? "true" : "false")
           << ",\"appearanceTheme\":" << EscapeJsonString(JsonAppearanceThemeName(appearance.theme))
           << ",\"effectiveAppearance\":" << EscapeJsonString(appearance.effectiveAppearance)
           << ",\"highContrast\":" << (appearance.highContrast ? "true" : "false")
           << "}";
    return output.str();
}

std::string BuildMetadataObject(const MacAutomationDocumentMetadata& metadata)
{
    std::ostringstream output;
    output << "{"
           << "\"path\":" << EscapeJsonString(metadata.path)
           << ",\"displayName\":" << EscapeJsonString(metadata.displayName)
           << ",\"hasPath\":" << (metadata.hasPath ? "true" : "false")
           << ",\"encoding\":" << EscapeJsonString(metadata.encoding)
           << ",\"lineEnding\":" << EscapeJsonString(metadata.lineEnding)
           << ",\"saveLineEnding\":" << EscapeJsonString(metadata.saveLineEnding)
           << "}";
    return output.str();
}

std::string BuildSelectionObject(const MacAutomationSelection& selection)
{
    std::ostringstream output;
    output << "{\"start\":" << selection.start << ",\"end\":" << selection.end << "}";
    return output.str();
}

std::string BuildLargeFileObject(const MacAutomationLargeFileState& state)
{
    std::ostringstream output;
    output << "{"
           << "\"active\":" << (state.active ? "true" : "false")
           << ",\"editable\":" << (state.editable ? "true" : "false")
           << ",\"readOnly\":" << (state.active && !state.editable ? "true" : "false")
           << ",\"indexingComplete\":" << (state.indexingComplete ? "true" : "false")
           << ",\"encodingValid\":" << (state.encodingValid ? "true" : "false")
           << ",\"modified\":" << (state.modified ? "true" : "false")
           << ",\"fileSize\":" << state.fileSize
           << ",\"indexedBytes\":" << state.indexedBytes
           << ",\"characterCount\":" << state.characterCount
           << ",\"totalLines\":" << state.lineCount
           << ",\"lineCount\":" << state.lineCount
           << ",\"maximumLineColumns\":" << state.maximumLineColumns
           << ",\"caret\":" << state.caret
           << ",\"selectionStart\":" << state.selectionStart
           << ",\"selectionEnd\":" << state.selectionEnd
           << ",\"topLine\":" << state.topLine
           << ",\"wordWrap\":" << (state.wordWrap ? "true" : "false")
           << ",\"viewportLastSegmentStart\":" << state.viewportStart
           << ",\"viewportEnd\":" << state.viewportEnd
           << ",\"layoutDecodedUnits\":" << state.decodedUnits
           << ",\"layoutMeasuredUnits\":" << state.measuredUnits
           << ",\"verticalScrollRangeMaximum\":" << state.verticalRangeMaximum
           << ",\"verticalScrollPage\":" << state.verticalPage
           << ",\"verticalScrollPosition\":" << state.verticalPosition
           << ",\"pieceCount\":" << state.pieceCount
           << ",\"insertedBufferBytes\":" << state.insertedBufferBytes
           << ",\"firstUsableMilliseconds\":" << state.firstUsableMilliseconds
           << ",\"firstViewportPaintMilliseconds\":" << state.firstViewportPaintMilliseconds
           << ",\"fullIndexMilliseconds\":" << state.fullIndexMilliseconds
           << "}";
    return output.str();
}

std::string BuildMarginsObject(const MacAutomationPageMargins& margins)
{
    std::ostringstream output;
    output << "{"
           << "\"left\":" << margins.left
           << ",\"top\":" << margins.top
           << ",\"right\":" << margins.right
           << ",\"bottom\":" << margins.bottom
           << "}";
    return output.str();
}

std::string BuildStringArray(const std::vector<std::wstring>& values)
{
    std::ostringstream output;
    output << "[";
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (index > 0U) {
            output << ",";
        }
        output << EscapeJsonString(values[index]);
    }
    output << "]";
    return output.str();
}

std::string BuildSpellingErrorsArray(const std::vector<MacAutomationSpellingIssue>& errors, const std::wstring& text)
{
    std::ostringstream output;
    output << "[";
    for (std::size_t index = 0; index < errors.size(); ++index) {
        const MacAutomationSpellingIssue& error = errors[index];
        if (index > 0U) {
            output << ",";
        }
        const std::size_t start = std::min(error.start, text.size());
        const std::size_t end = std::min(error.start + error.length, text.size());
        const std::wstring misspelling = start < end ? text.substr(start, end - start) : std::wstring();
        output << "{"
               << "\"start\":" << error.start
               << ",\"length\":" << error.length
               << ",\"text\":" << EscapeJsonString(misspelling)
               << ",\"replacement\":" << EscapeJsonString(error.replacement)
               << ",\"action\":" << EscapeJsonString(error.action)
               << "}";
    }
    output << "]";
    return output.str();
}

std::string HandleCommand(MacAutomationHost& host, std::wstring& testClipboard, const JsonObject& request, bool& shouldClose)
{
    const long long id = GetNumber(request, "id").value_or(0);
    const std::optional<std::wstring> command = GetString(request, "command");
    if (!command.has_value()) {
        return BuildErrorResponse(id, L"Missing string field: command");
    }

    const std::wstring& name = *command;
    std::wstring errorMessage;

    if (name == L"getCapabilities") {
        ResponseWriter response(id, true);
        response.AddRaw("capabilities", BuildCapabilitiesObject(host));
        return response.Finish();
    }
    if (name == L"getLargeFileState" || name == L"sendLargeFileVerticalScroll") {
        if (name == L"sendLargeFileVerticalScroll") {
            const auto command = GetNumber(request, "scrollCommand").value_or(-1);
            const auto track = GetNumber(request, "trackPosition").value_or(0);
            if (!host.GetLargeFileState().active || command < 0 || command > 7 || track < 0)
                return BuildErrorResponse(id, L"Invalid large-file scroll request.");
            host.ScrollVertical(static_cast<int>(command), track);
        }
        ResponseWriter response(id, true);
        response.AddRaw("largeFile", BuildLargeFileObject(host.GetLargeFileState()));
        return response.Finish();
    }
    if (name == L"getLargeFileRange" || name == L"getLargeFileTextRange") {
        long long start=0,length=0;
        if(!RequireNumber(request,"start",start,errorMessage)||!RequireNumber(request,"length",length,errorMessage)||start<0||length<0)
            return BuildErrorResponse(id,L"Large-file range values must be non-negative.");
        std::wstring text;
        if(!host.GetLargeFileRange(static_cast<std::uint64_t>(start),static_cast<std::uint64_t>(length),text,errorMessage))
            return BuildErrorResponse(id,errorMessage);
        ResponseWriter response(id,true);response.AddString("text",text);return response.Finish();
    }
    if (name == L"getAppearance") {
        ResponseWriter response(id, true);
        response.AddRaw("appearance", BuildAppearanceObject(host));
        return response.Finish();
    }
    if (name == L"setAppearanceTheme") {
        std::wstring themeText;
        if (!RequireString(request, "theme", themeText, errorMessage)) {
            return BuildErrorResponse(id, errorMessage);
        }
        const std::optional<classic_notepad::AppearanceTheme> theme =
            classic_notepad::TryParseAppearanceTheme(NarrowAscii(themeText));
        if (!theme.has_value()) {
            return BuildErrorResponse(id, L"Appearance theme must be system, light, or dark.");
        }
        host.SetAppearanceTheme(*theme);
        ResponseWriter response(id, true);
        response.AddRaw("appearance", BuildAppearanceObject(host));
        return response.Finish();
    }
    if (name == L"newDocument") {
        host.NewDocument();
        return ResponseWriter(id, true).Finish();
    }
    if (name == L"openFile") {
        std::wstring path;
        if (!RequireString(request, "path", path, errorMessage) || !host.OpenFile(path, errorMessage)) {
            return BuildErrorResponse(id, errorMessage);
        }
        return ResponseWriter(id, true).Finish();
    }
    if (name == L"save") {
        return host.Save(errorMessage) ? ResponseWriter(id, true).Finish() : BuildErrorResponse(id, errorMessage);
    }
    if (name == L"saveAs") {
        std::wstring path;
        if (!RequireString(request, "path", path, errorMessage) || !host.SaveAs(path, errorMessage)) {
            return BuildErrorResponse(id, errorMessage);
        }
        return ResponseWriter(id, true).Finish();
    }
    if (name == L"setText") {
        std::wstring text;
        if (!RequireString(request, "text", text, errorMessage)) {
            return BuildErrorResponse(id, errorMessage);
        }
        if (host.GetLargeFileState().active)
            return BuildErrorResponse(id, L"setText is unavailable in large-file mode.");
        host.SetText(text);
        return ResponseWriter(id, true).Finish();
    }
    if (name == L"getText") {
        if (host.GetLargeFileState().active)
            return BuildErrorResponse(id, L"Use getLargeFileRange for bounded large-file reads.");
        ResponseWriter response(id, true);
        response.AddString("text", host.GetText());
        return response.Finish();
    }
    if (name == L"insertText") {
        std::wstring text;
        if (!RequireString(request, "text", text, errorMessage)) {
            return BuildErrorResponse(id, errorMessage);
        }
        if (!host.InsertText(text)) return BuildErrorResponse(id, L"The text could not be inserted.");
        return ResponseWriter(id, true).Finish();
    }
    if (name == L"getTitle") {
        ResponseWriter response(id, true);
        response.AddString("title", host.GetTitle());
        return response.Finish();
    }
    if (name == L"isModified") {
        ResponseWriter response(id, true);
        response.AddBool("modified", host.IsModified());
        return response.Finish();
    }
    if (name == L"getDocumentMetadata") {
        ResponseWriter response(id, true);
        response.AddRaw("metadata", BuildMetadataObject(host.GetDocumentMetadata()));
        return response.Finish();
    }
    if (name == L"getStatusText") {
        ResponseWriter response(id, true);
        response.AddString("statusText", host.GetStatusText());
        return response.Finish();
    }
    if (name == L"getSelection") {
        ResponseWriter response(id, true);
        response.AddRaw("selection", BuildSelectionObject(host.GetSelection()));
        return response.Finish();
    }
    if (name == L"setSelection") {
        long long start = 0;
        long long end = 0;
        if (!RequireNumber(request, "start", start, errorMessage) || !RequireNumber(request, "end", end, errorMessage)) {
            return BuildErrorResponse(id, errorMessage);
        }
        if (start < 0 || end < 0 || !host.SetSelection(start, end))
            return BuildErrorResponse(id, L"Selection must use valid UTF-16 boundaries.");
        return ResponseWriter(id, true).Finish();
    }
    if (name == L"selectAll") {
        host.SelectAll();
        return ResponseWriter(id, true).Finish();
    }
    if (name == L"undo") {
        host.Undo();
        return ResponseWriter(id, true).Finish();
    }
    if (name == L"redo") {
        if (host.GetLargeFileState().active)
            return BuildErrorResponse(id, L"Redo is available in ordinary notes.");
        host.Redo();
        return ResponseWriter(id, true).Finish();
    }
    if (name == L"copy" || name == L"cut") {
        std::wstring selected;
        if (!host.SelectedText(selected, errorMessage)) return BuildErrorResponse(id, errorMessage);
        if (!selected.empty()) {
            testClipboard = std::move(selected);
            if (name == L"cut") host.DeleteSelection();
        }
        return ResponseWriter(id, true).Finish();
    }
    if (name == L"paste") {
        if (host.GetLargeFileState().active && testClipboard.size() > kMappedClipboardLimit)
            return BuildErrorResponse(id, L"Paste is limited to 16 Mi UTF-16 units in large-file mode.");
        if (!testClipboard.empty() && !host.InsertText(testClipboard))
            return BuildErrorResponse(id, L"The clipboard text could not be inserted.");
        return ResponseWriter(id, true).Finish();
    }
    if (name == L"deleteSelection") {
        host.DeleteSelection();
        return ResponseWriter(id, true).Finish();
    }
    if (name == L"delete" || name == L"backspace") {
        host.Delete(name == L"backspace");
        return ResponseWriter(id, true).Finish();
    }
    if (name == L"find" || name == L"findNext") {
        const bool matchCase = GetBool(request, "matchCase", false);
        const bool wholeWord = GetBool(request, "wholeWord", false);
        const bool searchDown = GetBool(request, "searchDown", true);
        bool found = false;
        if (name == L"find") {
            std::wstring text;
            if (!RequireString(request, "text", text, errorMessage)) {
                return BuildErrorResponse(id, errorMessage);
            }
            found = host.Find(text, matchCase, wholeWord, searchDown);
        } else {
            found = host.FindNext(matchCase, wholeWord, searchDown);
        }
        ResponseWriter response(id, true);
        response.AddBool("found", found);
        response.AddRaw("selection", BuildSelectionObject(host.GetSelection()));
        return response.Finish();
    }
    if (name == L"replace") {
        std::wstring text;
        std::wstring replacement;
        if (!RequireString(request, "text", text, errorMessage) ||
            !RequireString(request, "replacement", replacement, errorMessage)) {
            return BuildErrorResponse(id, errorMessage);
        }
        const bool replaced = host.Replace(text, replacement, GetBool(request, "matchCase", false), GetBool(request, "wholeWord", false), GetBool(request, "searchDown", true));
        ResponseWriter response(id, true);
        response.AddBool("replaced", replaced);
        response.AddRaw("selection", BuildSelectionObject(host.GetSelection()));
        return response.Finish();
    }
    if (name == L"replaceAll") {
        std::wstring text;
        std::wstring replacement;
        if (!RequireString(request, "text", text, errorMessage) ||
            !RequireString(request, "replacement", replacement, errorMessage)) {
            return BuildErrorResponse(id, errorMessage);
        }
        ResponseWriter response(id, true);
        response.AddNumber("count", static_cast<long long>(host.ReplaceAll(text, replacement, GetBool(request, "matchCase", false), GetBool(request, "wholeWord", false))));
        return response.Finish();
    }
    if (name == L"goToLine") {
        long long lineNumber = 0;
        if (!RequireNumber(request, "line", lineNumber, errorMessage) || !host.GoToLine(lineNumber, errorMessage)) {
            return BuildErrorResponse(id, errorMessage);
        }
        ResponseWriter response(id, true);
        response.AddRaw("selection", BuildSelectionObject(host.GetSelection()));
        return response.Finish();
    }
    if (name == L"insertTimeDate") {
        host.InsertTimeDate();
        return ResponseWriter(id, true).Finish();
    }
    if (name == L"setWordWrap") {
        host.SetWordWrap(GetBool(request, "enabled", false));
        return ResponseWriter(id, true).Finish();
    }
    if (name == L"getWordWrap") {
        ResponseWriter response(id, true);
        response.AddBool("enabled", host.GetWordWrap());
        return response.Finish();
    }
    if (name == L"setStatusBarVisible") {
        host.SetStatusBarVisible(GetBool(request, "visible", true));
        return ResponseWriter(id, true).Finish();
    }
    if (name == L"getStatusBarVisible") {
        ResponseWriter response(id, true);
        response.AddBool("visible", host.GetStatusBarVisible());
        return response.Finish();
    }
    if (name == L"activateMenuLabel") {
        ResponseWriter response(id, true);
        response.AddBool("activated", false);
        response.AddNumber("openPopovers", 0);
        response.AddBool("statusBarVisible", host.GetStatusBarVisible());
        response.AddRaw("appearance", BuildAppearanceObject(host));
        return response.Finish();
    }
    if (name == L"getOpenMenuPopoverCount") {
        ResponseWriter response(id, true);
        response.AddNumber("openPopovers", 0);
        return response.Finish();
    }
    if (name == L"setFont") {
        std::wstring font;
        if (!RequireString(request, "font", font, errorMessage) || !host.SetFont(font, errorMessage)) {
            return BuildErrorResponse(id, errorMessage);
        }
        return ResponseWriter(id, true).Finish();
    }
    if (name == L"getFont") {
        ResponseWriter response(id, true);
        response.AddString("font", host.GetFont());
        return response.Finish();
    }
    if (name == L"pageSetup") {
        MacAutomationPageMargins margins = host.GetPageMargins();
        const std::optional<long long> left = GetNumber(request, "left");
        const std::optional<long long> top = GetNumber(request, "top");
        const std::optional<long long> right = GetNumber(request, "right");
        const std::optional<long long> bottom = GetNumber(request, "bottom");
        if (left.has_value() || top.has_value() || right.has_value() || bottom.has_value()) {
            if (!left.has_value() || !top.has_value() || !right.has_value() || !bottom.has_value()) {
                return BuildErrorResponse(id, L"Page setup requires left, top, right, and bottom margins.");
            }
            margins.left = static_cast<int>(*left);
            margins.top = static_cast<int>(*top);
            margins.right = static_cast<int>(*right);
            margins.bottom = static_cast<int>(*bottom);
            if (!host.SetPageMargins(margins, errorMessage)) {
                return BuildErrorResponse(id, errorMessage);
            }
        }
        ResponseWriter response(id, true);
        response.AddRaw("margins", BuildMarginsObject(host.GetPageMargins()));
        return response.Finish();
    }
    if (name == L"printToTestSink") {
        std::wstring path;
        if (!RequireString(request, "path", path, errorMessage) || !host.PrintToTestSink(path, errorMessage)) {
            return BuildErrorResponse(id, errorMessage);
        }
        ResponseWriter response(id, true);
        response.AddString("path", path);
        response.AddNumber("pages", 1);
        response.AddString("font", host.GetFont());
        response.AddRaw("margins", BuildMarginsObject(host.GetPageMargins()));
        return response.Finish();
    }
    if (name == L"checkSpelling") {
        const auto requested = GetString(request, "text");
        const auto text = requested ? EditorUnits(*requested) : host.GetText();
        const bool available = host.SpellCheckCapability() == classic_notepad::SpellCapability::Available;
        ResponseWriter response(id, true);
        response.AddBool("available", available);
        response.AddRaw("errors", available ? BuildSpellingErrorsArray(host.CheckSpelling(text), text) : std::string("[]"));
        return response.Finish();
    }
    if (name == L"suggestSpelling") {
        std::wstring word;
        if (!RequireString(request, "word", word, errorMessage)) {
            return BuildErrorResponse(id, errorMessage);
        }
        const long long requestedLimit = GetNumber(request, "limit").value_or(5);
        const std::size_t limit = requestedLimit <= 0 ? 0U : static_cast<std::size_t>(std::min<long long>(requestedLimit, 20));
        const bool available = host.SpellCheckCapability() == classic_notepad::SpellCapability::Available;
        ResponseWriter response(id, true);
        response.AddBool("available", available);
        response.AddRaw("suggestions", available ? BuildStringArray(host.SuggestSpelling(word, limit)) : std::string("[]"));
        return response.Finish();
    }
    if (name == L"ignoreSpelling") {
        std::wstring word;
        if (!RequireString(request, "word", word, errorMessage)) {
            return BuildErrorResponse(id, errorMessage);
        }
        const bool available = host.SpellCheckCapability() == classic_notepad::SpellCapability::Available;
        if (available && !host.IgnoreSpelling(word, errorMessage)) {
            return BuildErrorResponse(id, errorMessage);
        }
        ResponseWriter response(id, true);
        response.AddBool("available", available);
        return response.Finish();
    }
    if (name == L"addSpelling") {
        std::wstring word;
        if (!RequireString(request, "word", word, errorMessage)) {
            return BuildErrorResponse(id, errorMessage);
        }
        const bool dryRun = GetBool(request, "dryRun", true);
        const bool available = host.SpellCheckCapability() == classic_notepad::SpellCapability::Available;
        if (available && !host.AddSpelling(word, dryRun, errorMessage)) {
            return BuildErrorResponse(id, errorMessage);
        }
        ResponseWriter response(id, true);
        response.AddBool("available", available);
        response.AddBool("persisted", available && !dryRun);
        return response.Finish();
    }
    if (name == L"close") {
        shouldClose = true;
        return ResponseWriter(id, true).Finish();
    }

    return BuildErrorResponse(id, L"Unsupported command: " + name);
}

} // namespace

MacAutomationController::MacAutomationController(MacAutomationHost& host)
    : host_(host)
{
}

int MacAutomationController::Run()
{
    bool shouldClose = false;
    std::string line;

    while (!shouldClose && std::getline(std::cin, line)) {
        @autoreleasepool {
            JsonObject request;
            std::string parseError;
            std::string response;

            JsonParser parser(line);
            if (!parser.ParseObject(request, parseError)) {
                response = BuildErrorResponse(0, WideFromUtf8(parseError));
            } else {
                response = HandleCommand(host_, testClipboard_, request, shouldClose);
            }

            host_.PumpEvents();
            std::cout << response << '\n';
            std::cout.flush();
        }
    }

    return 0;
}

} // namespace classic_notepad::macos
