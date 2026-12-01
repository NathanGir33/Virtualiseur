#include "VmSettingsFile.h"

#include <cstdint>
#include <cwctype>

namespace virtualiseur::whp {
namespace {

// Same name in every process for the same file: FNV-1a of its full path,
// lower case (NTFS names are case-insensitive).
std::wstring MutexName(const std::filesystem::path& file)
{
    std::error_code error;
    auto full = std::filesystem::absolute(file, error).lexically_normal().wstring();
    if (error) full = file.lexically_normal().wstring();
    std::uint64_t hash = 0xCBF29CE484222325ull;
    for (const wchar_t c : full) {
        hash ^= static_cast<std::uint64_t>(std::towlower(c));
        hash *= 0x100000001B3ull;
    }
    wchar_t text[17] = {};
    swprintf_s(text, L"%016llx", static_cast<unsigned long long>(hash));
    return std::wstring(L"Local\\Virtualiseur-vm.ini-") + text;
}

} // namespace

VmSettingsLock::VmSettingsLock(const std::filesystem::path& file)
{
    mutex_ = CreateMutexW(nullptr, FALSE, MutexName(file).c_str());
    if (mutex_ == nullptr) return; // Unlocked write rather than none at all.
    // A holder that died mid-write (WAIT_ABANDONED) still hands the lock over.
    const DWORD wait = WaitForSingleObject(mutex_, 5000);
    owned_ = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
}

VmSettingsLock::~VmSettingsLock()
{
    if (owned_) ReleaseMutex(mutex_);
    if (mutex_ != nullptr) CloseHandle(mutex_);
}

void PrepareVmSettingsFile(const std::filesystem::path& file)
{
    std::error_code error;
    if (std::filesystem::exists(file, error)) return;
    std::filesystem::create_directories(file.parent_path(), error);
    const HANDLE handle = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return;
    const wchar_t bom = 0xFEFF;
    DWORD written = 0;
    WriteFile(handle, &bom, sizeof(bom), &written, nullptr);
    CloseHandle(handle);
}

bool WriteVmSettings(const std::filesystem::path& file, const std::vector<std::pair<std::wstring, std::wstring>>& values)
{
    const VmSettingsLock lock(file);
    PrepareVmSettingsFile(file);
    bool ok = true;
    for (const auto& [key, value] : values) {
        ok = WritePrivateProfileStringW(L"vm", key.c_str(), value.c_str(), file.c_str()) && ok;
    }
    return ok;
}

} // namespace virtualiseur::whp
