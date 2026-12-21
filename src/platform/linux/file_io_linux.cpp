#include "atomic_save.h"
#include "encoding.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>
#include <sys/stat.h>
#include <unistd.h>

namespace classic_notepad {
namespace {

// POSIX file names are bytes. Using filesystem::path(wstring) here depends
// on the process locale and can throw for a valid UTF-8 name.
bool FileName(const std::wstring& path, std::string& result, std::wstring& error)
{
    if (path.empty() || path.find(L'\0') != std::wstring::npos) {
        error = L"Please choose a valid file name.";
        return false;
    }
    std::vector<std::uint8_t> bytes;
    if (!EncodeTextBytes(path, TextEncoding::Utf8NoBom, bytes, error)) return false;
    result.assign(bytes.begin(), bytes.end());
    return true;
}

} // namespace

bool ReadFileBytes(const std::wstring& path, std::vector<std::uint8_t>& bytes, std::wstring& error)
{
    std::string filename;
    if (!FileName(path, filename, error)) return false;
    std::error_code ec;
    const auto size = std::filesystem::file_size(filename, ec);
    if (ec || size > bytes.max_size()) {
        error = L"Could not read the file size.";
        return false;
    }
    std::ifstream input(filename, std::ios::binary);
    if (!input) {
        error = L"Could not open the file.";
        return false;
    }
    bytes.resize(static_cast<std::size_t>(size));
    if (!bytes.empty() && !input.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) {
        error = L"Could not read the complete file.";
        return false;
    }
    return true;
}

LinuxAtomicSave::LinuxAtomicSave(std::wstring& error, SaveDiagnostics* diagnostics)
    : error_(error), diagnostics_(diagnostics)
{
    error_.clear();
    if (diagnostics_) *diagnostics_ = {};
}

LinuxAtomicSave::~LinuxAtomicSave()
{
    if (file_ >= 0) close(file_);
    if (!temporary_.empty()) unlink(temporary_.c_str());
}

bool LinuxAtomicSave::Fail(SaveFailureStage stage, const wchar_t* message)
{
    if (diagnostics_) diagnostics_->failureStage = stage;
    error_ = message;
    return false;
}

bool LinuxAtomicSave::Open(const std::wstring& path)
{
    if (!FileName(path, destination_, error_)) return false;
    struct stat info{};
    if (lstat(destination_.c_str(), &info) == 0) {
        if (S_ISLNK(info.st_mode)) {
            std::error_code ec;
            const auto target = std::filesystem::canonical(destination_, ec);
            if (ec || stat(target.c_str(), &info) != 0) {
                return Fail(SaveFailureStage::Prepare, L"The linked file could not be found.");
            }
            destination_ = target;
        }
        if (!S_ISREG(info.st_mode)) {
            return Fail(SaveFailureStage::Prepare, L"Please choose a regular file as the destination.");
        }
        if (!(info.st_mode & 0222) || access(destination_.c_str(), W_OK) != 0) {
            return Fail(SaveFailureStage::Prepare, L"The destination file is read-only.");
        }
        permissions_ = info.st_mode & 0777;
    } else if (errno != ENOENT) {
        return Fail(SaveFailureStage::Prepare, L"Could not check the destination file.");
    }

    std::string name = std::filesystem::path(destination_).parent_path() / ".classic-notepad-XXXXXX";
    file_ = mkstemp(name.data());
    if (file_ < 0) return Fail(SaveFailureStage::Create, L"Could not create a temporary file in this folder.");
    temporary_ = std::move(name);
    return true;
}

bool LinuxAtomicSave::Write(const std::uint8_t* data, std::size_t size)
{
    while (size > 0) {
        const auto count = write(file_, data, std::min<std::size_t>(size, 1024 * 1024));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return Fail(SaveFailureStage::Write, L"Could not write the complete file.");
        data += count;
        size -= static_cast<std::size_t>(count);
    }
    return true;
}

bool LinuxAtomicSave::Commit()
{
    if (permissions_ >= 0 && fchmod(file_, permissions_) != 0) {
        return Fail(SaveFailureStage::Prepare, L"Could not preserve the file permissions.");
    }
    if (fsync(file_) != 0) return Fail(SaveFailureStage::Flush, L"Could not flush the complete file to disk.");
    const int closed = close(file_);
    file_ = -1;
    if (closed != 0) return Fail(SaveFailureStage::Flush, L"Could not close the temporary file.");
    if (diagnostics_) diagnostics_->outputComplete = true;

    // A Windows process can briefly hold a file open on a WSL mount.
    for (int attempt = 0; rename(temporary_.c_str(), destination_.c_str()) != 0; ++attempt) {
        if (attempt >= 9 || (errno != EBUSY && errno != EACCES && errno != ETXTBSY)) {
            return Fail(SaveFailureStage::Replace, L"Could not replace the destination file. The original was left in place.");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    temporary_.clear();
    if (diagnostics_) diagnostics_->committed = true;
    return true;
}

bool WriteFileBytesAtomically(const std::wstring& path, const std::vector<std::uint8_t>& bytes,
    std::wstring& error, SaveDiagnostics* diagnostics)
{
    LinuxAtomicSave output(error, diagnostics);
    return output.Open(path) && output.Write(bytes.data(), bytes.size()) && output.Commit();
}

} // namespace classic_notepad
