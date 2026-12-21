#pragma once

#include "file_io.h"

namespace classic_notepad {

// Ordinary and streamed saves both publish a complete sibling file with
// rename(2). A failed write or an exception leaves the destination alone.
class LinuxAtomicSave {
public:
    explicit LinuxAtomicSave(std::wstring& error, SaveDiagnostics* diagnostics = nullptr);
    ~LinuxAtomicSave();
    LinuxAtomicSave(const LinuxAtomicSave&) = delete;
    LinuxAtomicSave& operator=(const LinuxAtomicSave&) = delete;

    bool Open(const std::wstring& path);
    bool Write(const std::uint8_t* data, std::size_t size);
    bool Commit();

private:
    bool Fail(SaveFailureStage stage, const wchar_t* message);
    std::wstring& error_;
    SaveDiagnostics* diagnostics_;
    std::string destination_;
    std::string temporary_;
    int file_ = -1;
    int permissions_ = -1;
};

} // namespace classic_notepad
