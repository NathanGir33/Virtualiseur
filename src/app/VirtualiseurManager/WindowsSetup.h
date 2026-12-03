#pragma once

// Windows guests: the files the manager downloads (virtio-win drivers,
// spice-vdagent), each checked against a pinned size and SHA-256, and the
// setup CD made for every Windows machine: autounattend.xml, the drivers
// Setup needs (viostor in $WinPEDriver$: the disk appears without "Load
// driver") and a script run at the first logon (pnputil for the five drivers,
// qemu-guest-agent, spice-vdagent, viogpudo's resolution service). With
// questions, autounattend.xml only runs that script; without, it answers
// everything. That CD replaces virtio-win in the second drive (primary
// master): the IDE controller has one drive per channel.

#include "VmLibrary.h"

#include <cstdint>
#include <string>

namespace manager::windows {

// A file the manager downloads, checked against its pinned size and SHA-256.
struct PinnedFile {
    const wchar_t* name;  // File name in the library folder.
    const wchar_t* label; // "virtio-win 0.1.302", for messages.
    const wchar_t* host;  // HTTPS only.
    const wchar_t* path;
    std::uint64_t bytes;
    const char* sha256;   // Lower-case hex.
};

// virtio-win: stable, signed drivers for Windows 10 (Fedora archive).
inline constexpr PinnedFile kVirtioWin{
    L"virtio-win-0.1.302.iso", L"virtio-win 0.1.302", L"fedorapeople.org",
    L"/groups/virt/virtio-win/direct-downloads/archive-virtio/virtio-win-0.1.302-1/virtio-win-0.1.302.iso", 877373440,
    "303f7ae40dad495d6ae474fdc571df58958a4dbc5c37a522d80f9a203867949d"};
// spice-vdagent for Windows: clipboard and file drop (spice-space.org).
inline constexpr PinnedFile kSpiceVdagent{
    L"spice-vdagent-x64-0.10.0.msi", L"spice-vdagent 0.10.0", L"www.spice-space.org",
    L"/download/windows/vdagent/vdagent-win-0.10.0/spice-vdagent-x64-0.10.0.msi", 1988608,
    "77629435705bc27dd7d2525e9d2084f72dbab5fdbf310e812f91332fe18d00eb"};

// Guest system names given by DetectOsFromIso ("Windows 10", "Windows 11", "Windows").
bool IsWindows(const std::wstring& os);

// Where the manager keeps its copy: <library>\<file name>.
fs::path PinnedPath(const fs::path& library, const PinnedFile& file);
// That copy exists with the pinned size (it was renamed there only once checked).
bool PinnedPresent(const fs::path& library, const PinnedFile& file);

// Downloads `file` to `target` (through target.part, renamed once its size and
// SHA-256 match). `progress` returns false to cancel (`cancelled`).
bool DownloadPinned(const PinnedFile& file, const fs::path& target, const Progress& progress, bool& cancelled,
                    std::wstring& message);

// SHA-256 of a file, lower-case hex; empty if it cannot be read or `progress` cancels.
std::string Sha256File(const fs::path& file, const Progress& progress);

enum class Edition { Pro, Home };

struct UnattendOptions {
    // False: Windows Setup asks its usual questions (language, disk, account)
    // and autounattend.xml only installs the drivers and agents at the first logon.
    bool unattended = false;
    Edition edition = Edition::Pro;
    std::wstring user;
    std::wstring password;     // May be empty (no password).
    std::wstring computerName; // NetBIOS: 15 characters at most.
    std::wstring uiLanguage;   // "fr-FR": the language of the ISO.
    std::wstring locale;       // "fr-FR": formats (host's).
    std::wstring inputLocale;  // "040c:0000040c": keyboard (host's).
    std::wstring timeZone;     // "Romance Standard Time" (host's).
};

// Defaults from the host (locale, keyboard, time zone) and the ISO's volume
// label ("CCCOMA_X64FRE_FR-FR_DV9": fr-FR); the computer name from the machine's.
UnattendOptions DefaultUnattendOptions(const fs::path& windowsIso, const std::wstring& machineName);

// Account name Windows accepts (1 to 20 characters, none of "/\[]:;|=,+*?<>@).
bool ValidUserName(const std::wstring& user);

// autounattend.xml, UTF-8.
std::string BuildAutounattend(const UnattendOptions& options);

// Writes the setup CD: autounattend.xml, $WinPEDriver$\viostor, drivers\<name>
// (w10\amd64 of viostor, NetKVM, vioserial, vioinput, viogpudo, without debug
// symbols), the Red Hat certificate, qemu-ga-x86_64.msi and
// virtualiseur-setup.cmd, copied from the virtio-win ISO, plus spice-vdagent's
// MSI when `vdagentMsi` is not empty. False with `message` on error.
bool BuildSetupIso(const fs::path& virtioWin, const fs::path& vdagentMsi, const UnattendOptions& options, const fs::path& target,
                   std::wstring& message);

} // namespace manager::windows
