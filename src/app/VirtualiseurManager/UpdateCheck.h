#pragma once

// Update check: the latest release of Virtualiseur on GitHub, through the
// REST API (GET /repos/NathanGir33/Virtualiseur/releases/latest: neither
// drafts nor pre-releases). No UI here: the manager runs Check on a
// background thread and shows the result.

#include <Windows.h>

#include <optional>
#include <string>
#include <string_view>

namespace manager::update {

struct Version {
    unsigned major = 0;
    unsigned minor = 0;
    unsigned patch = 0;
};

// "v0.4.2", "0.4.2" or "0.4" (patch 0); nothing else (no suffix).
std::optional<Version> ParseVersion(std::wstring_view text);
// Negative, zero or positive, as a - b.
int Compare(const Version& a, const Version& b);
std::wstring ToString(const Version& version);

// This program's version, from its VERSIONINFO resource.
Version CurrentVersion();

// Only the project's own releases: https://github.com/NathanGir33/Virtualiseur/releases/...
// (exact prefix, plain path characters, no "..").
bool IsTrustedReleaseUrl(std::wstring_view url);

struct Release {
    Version version;
    std::wstring tag;          // "v0.4.3".
    std::wstring page;         // Release page (built from the tag).
    std::wstring installerUrl; // Virtualiseur-Setup.exe; empty if the release has none.
};

// The "latest release" JSON; nothing if malformed, or if its tag or its
// installer URL is not trusted.
std::optional<Release> ParseLatestRelease(const std::string& json);

enum class Status { UpToDate, Available, Failed };

struct Result {
    Status status = Status::Failed;
    Version current;
    Release release;   // Available, UpToDate: what GitHub has.
    std::wstring error; // Failed: why (offline, HTTP status...).
};

// Blocking (seconds at most: every WinHTTP step has a timeout): call it on a
// background thread. `host` and `path` can be changed for tests.
Result Check(const Version& current, DWORD timeoutMs = 4000, const wchar_t* host = L"api.github.com",
             const wchar_t* path = L"/repos/NathanGir33/Virtualiseur/releases/latest");

} // namespace manager::update
