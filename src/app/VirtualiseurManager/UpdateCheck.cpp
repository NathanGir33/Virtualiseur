#include "UpdateCheck.h"

#include <winhttp.h>

#include <cstdint>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "version.lib")

namespace manager::update {
namespace {

constexpr std::wstring_view kReleases = L"https://github.com/NathanGir33/Virtualiseur/releases/";
constexpr std::wstring_view kInstallerName = L"Virtualiseur-Setup.exe";
constexpr std::size_t kMaxResponse = 2u << 20; // The answer is a few KiB; never read more than this.

std::wstring FromUtf8(std::string_view text)
{
    if (text.empty()) return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), length);
    return result;
}

// Minimal JSON reading: the string values of the keys, with their depth
// (1: top-level object). Strings are parsed properly, so a key name inside
// a value (release notes...) is never mistaken for a key.
struct Field {
    int depth = 0;
    std::string key;
    std::string value; // String values only (UTF-8, escapes decoded); else empty.
    bool isString = false;
};

bool ReadString(const std::string& json, std::size_t& at, std::string& out)
{
    // json[at] == '"'.
    out.clear();
    for (++at; at < json.size(); ++at) {
        const char c = json[at];
        if (c == '"') {
            ++at;
            return true;
        }
        if (c != '\\') {
            out.push_back(c);
            continue;
        }
        if (++at >= json.size()) return false;
        switch (json[at]) {
        case '"': out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/': out.push_back('/'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'u': {
            if (at + 4 >= json.size()) return false;
            unsigned code = 0;
            for (int digit = 1; digit <= 4; ++digit) {
                const char h = json[at + digit];
                code <<= 4;
                if (h >= '0' && h <= '9') code |= static_cast<unsigned>(h - '0');
                else if (h >= 'a' && h <= 'f') code |= static_cast<unsigned>(h - 'a' + 10);
                else if (h >= 'A' && h <= 'F') code |= static_cast<unsigned>(h - 'A' + 10);
                else return false;
            }
            at += 4;
            // What matters here is ASCII (tags, URLs); anything else becomes '?'.
            out.push_back(code < 0x80 ? static_cast<char>(code) : '?');
            break;
        }
        default: return false;
        }
    }
    return false;
}

bool ReadFields(const std::string& json, std::vector<Field>& fields)
{
    int depth = 0;
    std::size_t at = 0;
    std::string text;
    while (at < json.size()) {
        const char c = json[at];
        if (c == '{' || c == '[') {
            ++depth;
            ++at;
        } else if (c == '}' || c == ']') {
            if (--depth < 0) return false;
            ++at;
        } else if (c == '"') {
            if (!ReadString(json, at, text)) return false;
            auto next = at;
            while (next < json.size() && (json[next] == ' ' || json[next] == '\t' || json[next] == '\r' || json[next] == '\n')) ++next;
            if (next >= json.size() || json[next] != ':') continue; // A value, not a key.
            Field field;
            field.depth = depth;
            field.key = text;
            at = next + 1;
            while (at < json.size() && (json[at] == ' ' || json[at] == '\t' || json[at] == '\r' || json[at] == '\n')) ++at;
            if (at < json.size() && json[at] == '"') {
                if (!ReadString(json, at, field.value)) return false;
                field.isString = true;
            }
            fields.push_back(std::move(field));
        } else {
            ++at;
        }
    }
    return depth == 0;
}

} // namespace

std::optional<Version> ParseVersion(std::wstring_view text)
{
    if (!text.empty() && (text.front() == L'v' || text.front() == L'V')) text.remove_prefix(1);
    unsigned parts[3] = {};
    int count = 0;
    std::size_t at = 0;
    while (count < 3) {
        if (at >= text.size() || text[at] < L'0' || text[at] > L'9') return std::nullopt;
        std::uint64_t value = 0;
        while (at < text.size() && text[at] >= L'0' && text[at] <= L'9') {
            value = value * 10 + static_cast<unsigned>(text[at] - L'0');
            if (value > 65535) return std::nullopt;
            ++at;
        }
        parts[count++] = static_cast<unsigned>(value);
        if (at == text.size()) break;
        if (text[at] != L'.') return std::nullopt;
        ++at;
    }
    if (at != text.size() || count < 2) return std::nullopt;
    return Version{parts[0], parts[1], parts[2]};
}

int Compare(const Version& a, const Version& b)
{
    if (a.major != b.major) return a.major < b.major ? -1 : 1;
    if (a.minor != b.minor) return a.minor < b.minor ? -1 : 1;
    if (a.patch != b.patch) return a.patch < b.patch ? -1 : 1;
    return 0;
}

std::wstring ToString(const Version& version)
{
    return std::to_wstring(version.major) + L"." + std::to_wstring(version.minor) + L"." + std::to_wstring(version.patch);
}

Version CurrentVersion()
{
    wchar_t path[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, path, MAX_PATH) == 0) return {};
    DWORD ignored = 0;
    const DWORD size = GetFileVersionInfoSizeW(path, &ignored);
    if (size == 0) return {};
    std::vector<std::uint8_t> data(size);
    VS_FIXEDFILEINFO* info = nullptr;
    UINT length = 0;
    if (!GetFileVersionInfoW(path, 0, size, data.data()) ||
        !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &length) || info == nullptr) {
        return {};
    }
    return Version{HIWORD(info->dwProductVersionMS), LOWORD(info->dwProductVersionMS), HIWORD(info->dwProductVersionLS)};
}

bool IsTrustedReleaseUrl(std::wstring_view url)
{
    if (url.size() <= kReleases.size() || url.substr(0, kReleases.size()) != kReleases) return false;
    const auto rest = url.substr(kReleases.size());
    if (rest.find(L"..") != std::wstring_view::npos || rest.find(L"//") != std::wstring_view::npos) return false;
    for (const wchar_t c : rest) {
        const bool plain = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') || c == L'.' ||
                           c == L'-' || c == L'_' || c == L'/';
        if (!plain) return false; // No query, fragment, escapes, user info or backslashes.
    }
    return true;
}

std::optional<Release> ParseLatestRelease(const std::string& json)
{
    std::vector<Field> fields;
    if (!ReadFields(json, fields)) return std::nullopt;
    Release release;
    for (const auto& field : fields) {
        if (field.depth == 1 && field.key == "tag_name" && field.isString) release.tag = FromUtf8(field.value);
    }
    const auto version = ParseVersion(release.tag);
    if (!version) return std::nullopt;
    release.version = *version;
    release.page = std::wstring(kReleases) + L"tag/" + release.tag;
    if (!IsTrustedReleaseUrl(release.page)) return std::nullopt;
    // Assets: [{ "name": ..., "browser_download_url": ... }, ...] (depth 3).
    for (const auto& field : fields) {
        if (field.depth != 3 || field.key != "browser_download_url" || !field.isString) continue;
        const auto url = FromUtf8(field.value);
        const bool installer = url.size() > kInstallerName.size() &&
                               url.compare(url.size() - kInstallerName.size(), kInstallerName.size(), kInstallerName) == 0 &&
                               url[url.size() - kInstallerName.size() - 1] == L'/';
        if (!installer) continue;
        if (!IsTrustedReleaseUrl(url)) return std::nullopt; // An installer from anywhere else: ignore the whole answer.
        release.installerUrl = url;
    }
    return release;
}

Result Check(const Version& current, DWORD timeoutMs, const wchar_t* host, const wchar_t* path)
{
    Result result;
    result.current = current;
    struct Handle {
        HINTERNET value = nullptr;
        ~Handle()
        {
            if (value != nullptr) WinHttpCloseHandle(value);
        }
    };
    const auto fail = [&](const wchar_t* what) {
        result.status = Status::Failed;
        result.error = std::wstring(what) + L" (erreur " + std::to_wstring(GetLastError()) + L")";
        return result;
    };

    // GitHub's REST API refuses requests without a User-Agent.
    const std::wstring agent = L"Virtualiseur/" + ToString(current) + L" (verification des mises a jour)";
    Handle session{WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
    if (session.value == nullptr) return fail(L"WinHTTP indisponible");
    const int timeout = static_cast<int>(timeoutMs);
    WinHttpSetTimeouts(session.value, timeout, timeout, timeout, timeout); // Resolve, connect, send, receive.
    Handle connection{WinHttpConnect(session.value, host, INTERNET_DEFAULT_HTTPS_PORT, 0)};
    if (connection.value == nullptr) return fail(L"Connexion impossible");
    Handle request{WinHttpOpenRequest(connection.value, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                      WINHTTP_FLAG_SECURE)};
    if (request.value == nullptr) return fail(L"Requête impossible");
    const wchar_t* headers = L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
    if (!WinHttpSendRequest(request.value, headers, static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.value, nullptr)) {
        return fail(L"GitHub injoignable (hors ligne ?)");
    }
    DWORD status = 0;
    DWORD size = sizeof(status);
    if (!WinHttpQueryHeaders(request.value, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                             &status, &size, WINHTTP_NO_HEADER_INDEX)) {
        return fail(L"Réponse illisible");
    }
    if (status != 200) {
        result.status = Status::Failed;
        result.error = L"GitHub a répondu " + std::to_wstring(status);
        return result;
    }
    std::string body;
    for (;;) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request.value, &available)) return fail(L"Réponse interrompue");
        if (available == 0) break;
        if (body.size() + available > kMaxResponse) {
            result.status = Status::Failed;
            result.error = L"Réponse trop grande";
            return result;
        }
        const auto offset = body.size();
        body.resize(offset + available);
        DWORD read = 0;
        if (!WinHttpReadData(request.value, body.data() + offset, available, &read)) return fail(L"Réponse interrompue");
        body.resize(offset + read);
    }
    const auto release = ParseLatestRelease(body);
    if (!release) {
        result.status = Status::Failed;
        result.error = L"Réponse de GitHub inattendue";
        return result;
    }
    result.release = *release;
    result.status = Compare(release->version, current) > 0 ? Status::Available : Status::UpToDate;
    return result;
}

} // namespace manager::update
