#pragma once

#include <Windows.h>

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace virtualiseur::whp {

// A VM's vm.ini ([vm] section, written with the profile API) has two
// writers: the manager (every setting, machine stopped) and the VM process
// (what changes while it runs: the ISO in the drive, the network cable).
// Each write takes a named mutex derived from the file's full path, so that
// two processes never interleave their read-modify-write of the file.
class VmSettingsLock final {
public:
    explicit VmSettingsLock(const std::filesystem::path& file);
    ~VmSettingsLock();
    VmSettingsLock(const VmSettingsLock&) = delete;
    VmSettingsLock& operator=(const VmSettingsLock&) = delete;

private:
    HANDLE mutex_ = nullptr;
    bool owned_ = false;
};

// Creates the file with a UTF-16 byte order mark when it does not exist: the
// profile API then stores Unicode names and paths. Call under the lock.
void PrepareVmSettingsFile(const std::filesystem::path& file);

// Writes [vm] keys (lock taken here). False if the file cannot be written.
bool WriteVmSettings(const std::filesystem::path& file, const std::vector<std::pair<std::wstring, std::wstring>>& values);

} // namespace virtualiseur::whp
