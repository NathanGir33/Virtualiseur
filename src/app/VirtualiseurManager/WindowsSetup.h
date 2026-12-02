#pragma once

// Windows guests (phase D): the virtio-win driver ISO, downloaded from the
// Fedora archive and checked against a pinned SHA-256, and the optional setup
// CD made for one machine: autounattend.xml (unattended install, local
// account), the drivers Setup needs (viostor in $WinPEDriver$) and a script
// run at the first logon (pnputil for the five drivers, qemu-guest-agent).
// That CD replaces virtio-win in the second drive (primary master): the IDE
// controller has one drive per channel.

#include "VmLibrary.h"

#include <cstdint>
#include <string>

namespace manager::windows {

// The pinned virtio-win release (stable, signed drivers for Windows 10).
inline constexpr wchar_t kVirtioWinVersion[] = L"0.1.302";
inline constexpr wchar_t kVirtioWinFileName[] = L"virtio-win-0.1.302.iso";
inline constexpr wchar_t kVirtioWinHost[] = L"fedorapeople.org";
inline constexpr wchar_t kVirtioWinPath[] =
    L"/groups/virt/virtio-win/direct-downloads/archive-virtio/virtio-win-0.1.302-1/virtio-win-0.1.302.iso";
inline constexpr std::uint64_t kVirtioWinBytes = 877373440;
inline constexpr char kVirtioWinSha256[] = "303f7ae40dad495d6ae474fdc571df58958a4dbc5c37a522d80f9a203867949d";

// Guest system names given by DetectOsFromIso ("Windows 10", "Windows 11", "Windows").
bool IsWindows(const std::wstring& os);

// Where the manager keeps its copy: <library>\virtio-win-0.1.302.iso.
fs::path DefaultVirtioWinPath(const fs::path& library);

// Downloads the pinned ISO to `target` (through target.part, renamed once its
// size and SHA-256 match). `progress` returns false to cancel (`cancelled`).
bool DownloadVirtioWin(const fs::path& target, const Progress& progress, bool& cancelled, std::wstring& message);

// SHA-256 of a file, lower-case hex; empty if it cannot be read or `progress` cancels.
std::string Sha256File(const fs::path& file, const Progress& progress);

enum class Edition { Pro, Home };

struct UnattendOptions {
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
// (w10\amd64 of viostor, NetKVM, vioserial, vioinput, viogpudo), the Red Hat
// certificate, qemu-ga-x86_64.msi and virtualiseur-setup.cmd, copied from the
// virtio-win ISO. False with `message` on error.
bool BuildSetupIso(const fs::path& virtioWin, const UnattendOptions& options, const fs::path& target, std::wstring& message);

} // namespace manager::windows
