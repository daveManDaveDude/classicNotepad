#include "mac_file_io.h"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <filesystem>
#include <sys/clonefile.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace classic_notepad {
namespace {

struct FileDescriptor {
    int fd = -1;
    ~FileDescriptor() { if (fd >= 0) close(fd); }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    explicit FileDescriptor(int value) : fd(value) {}
};

bool WriteAll(int fd, const std::uint8_t* bytes, std::size_t length)
{
    while (length) {
        const ssize_t count = write(fd, bytes, length);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        bytes += count;
        length -= count;
    }
    return true;
}

// MAP_PRIVATE alone cannot protect the editor from another process truncating
// the underlying file. Map an unlinked snapshot instead. APFS clones share
// unchanged blocks, and other volumes fall back to a bounded file copy.
struct Mapping {
    const std::uint8_t* bytes = nullptr;
    std::size_t size = 0;
    ~Mapping() { if (bytes) munmap(const_cast<std::uint8_t*>(bytes), size); }

    bool Open(const std::filesystem::path& path, const std::function<bool()>& shouldCancel)
    {
        FileDescriptor source(open(path.c_str(), O_RDONLY | O_CLOEXEC));
        struct stat info{};
        if (source.fd < 0 || fstat(source.fd, &info) || !S_ISREG(info.st_mode) || info.st_size <= 0) return false;
        size = static_cast<std::size_t>(info.st_size);

        std::error_code ec;
        auto folder = std::filesystem::temp_directory_path(ec);
        if (ec) return false;
        std::string pattern = (folder / "classic-notepad-XXXXXX").string();
        if (!mkdtemp(pattern.data())) return false;
        const std::string snapshot = pattern + "/source";
        const bool cloned = fclonefileat(source.fd, AT_FDCWD, snapshot.c_str(), 0) == 0;
        FileDescriptor copy(cloned ? open(snapshot.c_str(), O_RDONLY | O_CLOEXEC)
                                   : open(snapshot.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600));
        const bool removed = unlink(snapshot.c_str()) == 0;
        rmdir(pattern.c_str());
        if (!removed || copy.fd < 0) return false;
        if (!cloned) {
            std::vector<std::uint8_t> buffer(1024 * 1024);
            for (auto remaining = size; remaining;) {
                if (shouldCancel && shouldCancel()) return false;
                const ssize_t count = read(source.fd, buffer.data(), std::min(buffer.size(), remaining));
                if (count < 0 && errno == EINTR) continue;
                if (count <= 0 || !WriteAll(copy.fd, buffer.data(), count)) return false;
                remaining -= count;
            }
        }
        struct stat copied{};
        if (fstat(copy.fd, &copied) || copied.st_size != info.st_size) return false;

        void* data = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, copy.fd, 0);
        if (data == MAP_FAILED) return false;
        bytes = static_cast<const std::uint8_t*>(data);
        return true;
    }
};

struct TemporaryFile {
    std::string path;
    FileDescriptor output;
    explicit TemporaryFile(const std::filesystem::path& directory)
        : path((directory / ".classic-notepad-save-XXXXXX").string()), output(mkstemp(path.data())) {}
    ~TemporaryFile() { if (!path.empty() && output.fd >= 0) unlink(path.c_str()); }
};

// Ordinary and mapped saves must use the same commit point. Never unlink the
// user's destination to retry a failed rename.
template <typename Producer>
bool WriteAtomically(const std::wstring& path, Producer produce, std::wstring& error,
    SaveDiagnostics& diagnostics, const std::function<bool()>& shouldCancel = {})
{
    diagnostics = {};
    error.clear();
    const std::filesystem::path destination(path);
    struct stat original{};
    const bool exists = lstat(destination.c_str(), &original) == 0;
    if (path.empty() || (exists && (!S_ISREG(original.st_mode) || access(destination.c_str(), W_OK)))) {
        diagnostics.failureStage = SaveFailureStage::Prepare;
        error = L"Choose a writable file as the destination.";
        return false;
    }

    TemporaryFile temporary(destination.parent_path());
    const int fd = temporary.output.fd;
    if (fd < 0) {
        diagnostics.failureStage = SaveFailureStage::Create;
        error = L"A temporary file could not be created in the selected directory.";
        return false;
    }
    const auto writeBytes = [fd](const std::vector<std::uint8_t>& bytes) {
        return WriteAll(fd, bytes.data(), bytes.size());
    };
    if (!produce(writeBytes)) {
        diagnostics.failureStage = SaveFailureStage::Write;
        if (error.empty()) error = L"The complete document could not be written.";
        return false;
    }
    if ((exists && fchmod(fd, original.st_mode & 0777)) || fsync(fd)) {
        diagnostics.failureStage = SaveFailureStage::Flush;
        error = L"The temporary file could not be flushed to disk.";
        return false;
    }
    // Honour cancellation during the flush. Once we start committing, the
    // rename result must determine whether the editor adopts the new path.
    if (shouldCancel && shouldCancel()) return false;
    temporary.output.fd = -1;
    if (close(fd)) {
        unlink(temporary.path.c_str());
        diagnostics.failureStage = SaveFailureStage::Flush;
        error = L"The temporary file could not be closed.";
        return false;
    }
    diagnostics.outputComplete = true;
    if (rename(temporary.path.c_str(), destination.c_str())) {
        diagnostics.failureStage = SaveFailureStage::Replace;
        diagnostics.recoveryPath = std::filesystem::path(temporary.path).wstring();
        error = L"The destination could not be replaced. The complete copy is at " + diagnostics.recoveryPath;
        return false;
    }
    diagnostics.committed = true;
    return true;
}

} // namespace

bool WriteFileBytesAtomically(const std::wstring& path, const std::vector<std::uint8_t>& bytes,
    std::wstring& error, SaveDiagnostics* diagnostics)
{
    SaveDiagnostics local;
    return WriteAtomically(path, [&](auto writeBytes) { return writeBytes(bytes); },
        error, diagnostics ? *diagnostics : local);
}

namespace macos {

bool LoadMappedFile(const std::wstring& path, MappedFile& file, std::wstring& error,
    const std::function<bool()>& shouldCancel)
{
    auto mapping = std::make_shared<Mapping>();
    if (!mapping->Open(std::filesystem::path(path), shouldCancel)) {
        error = L"A private snapshot of the large file could not be opened.";
        return false;
    }
    const auto detected = DetectLargeFileEncoding(mapping->bytes, mapping->size);
    LargeFilePieceBuilder builder(detected.encoding, detected.dataOffset);
    std::vector<LargeDocumentOriginalPiece> pieces;
    std::vector<LargeFilePieceSummary> batch;
    for (std::size_t offset = detected.dataOffset;;) {
        if (shouldCancel && shouldCancel()) return false;
        const auto length = std::min<std::size_t>(1024 * 1024, mapping->size - offset);
        if (!(length ? builder.Consume(mapping->bytes + offset, length, offset, batch) : builder.Finish(batch))) {
            error = L"Large files must contain valid UTF-8 or UTF-16 LE with BOM and no embedded NUL characters.";
            return false;
        }
        for (const auto& piece : batch) {
            pieces.push_back({piece.byteOffset, piece.byteLength, piece.characterLength, piece.logicalLineBreaks,
                piece.firstCharacter, piece.lastCharacter, true, piece.widthSummary, piece.widthSummaryKnown,
                piece.displayedCharacterCount, true});
        }
        if (!length) break;
        offset += length;
    }

    auto model = std::make_unique<LargeDocument>(detected.encoding,
        [mapping](std::uint64_t offset, std::size_t length, std::vector<std::uint8_t>& bytes) {
            if (offset > mapping->size || length > mapping->size - offset) return false;
            bytes.assign(mapping->bytes + offset, mapping->bytes + offset + length);
            return true;
        });
    if (!model->Initialize(pieces, error) || (shouldCancel && shouldCancel())) return false;
    const auto analysis = builder.LineEndings();
    const auto encoding = detected.encoding == LargeFileEncoding::Utf16Le ? TextEncoding::Utf16LeBom
        : detected.dataOffset == 3 ? TextEncoding::Utf8Bom : TextEncoding::Utf8NoBom;
    file.metadata = {path, encoding, analysis.style, analysis.dominantStyle};
    file.size = mapping->size;
    file.document = std::move(model);
    return true;
}

bool SaveMappedFile(const std::wstring& path, const LargeDocument& document, TextEncoding encoding,
    LineEndingStyle lineEnding, std::uint64_t& size, std::wstring& error,
    const std::function<bool()>& shouldCancel)
{
    SaveDiagnostics diagnostics;
    std::uint64_t written = 0;
    const bool saved = WriteAtomically(path, [&](auto writeBytes) {
        bool includeBom = true;
        bool previousCr = false;
        std::vector<std::uint8_t> bytes;
        const auto emit = [&](const std::wstring& units) {
            // ConvertLineEndingsFromEditor emits a trailing CR immediately.
            // Suppress its LF if the original pair crossed the chunk boundary.
            const bool skipLf = previousCr && !units.empty() && units.front() == L'\n';
            previousCr = !units.empty() && units.back() == L'\r';
            const auto converted = ConvertLineEndingsFromEditor(skipLf ? units.substr(1) : units, lineEnding);
            if (!EncodeTextChunk(converted, encoding, includeBom, bytes, error) || !writeBytes(bytes)) return false;
            written += bytes.size();
            includeBom = false;
            return true;
        };
        return document.StreamText(emit, shouldCancel, error) && (!includeBom || emit(L""));
    }, error, diagnostics, shouldCancel);
    if (saved) size = written;
    return saved;
}

} // namespace macos
} // namespace classic_notepad
