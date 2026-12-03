#include "WindowsSetup.h"

#include "IsoBuilder.h"
#include "Iso9660Image.h"

#include <Windows.h>
#include <bcrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <vector>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "winhttp.lib")

namespace manager::windows {
namespace {

std::string Utf8(const std::wstring& text)
{
    if (text.empty()) return {};
    std::string result(static_cast<std::size_t>(WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), static_cast<int>(result.size()), nullptr, nullptr);
    return result;
}

std::wstring Wide(const std::string& text)
{
    if (text.empty()) return {};
    std::wstring result(static_cast<std::size_t>(MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), static_cast<int>(result.size()));
    return result;
}

// Incremental SHA-256 (CNG).
class Sha256 {
public:
    Sha256()
    {
        if (BCryptOpenAlgorithmProvider(&algorithm_, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0 ||
            BCryptCreateHash(algorithm_, &hash_, nullptr, 0, nullptr, 0, 0) != 0) {
            throw std::runtime_error("SHA-256 indisponible");
        }
    }
    ~Sha256()
    {
        if (hash_ != nullptr) BCryptDestroyHash(hash_);
        if (algorithm_ != nullptr) BCryptCloseAlgorithmProvider(algorithm_, 0);
    }
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;

    void Update(const void* data, std::size_t size)
    {
        if (BCryptHashData(hash_, static_cast<PUCHAR>(const_cast<void*>(data)), static_cast<ULONG>(size), 0) != 0) {
            throw std::runtime_error("SHA-256 : erreur");
        }
    }
    std::string Hex()
    {
        unsigned char digest[32]{};
        if (BCryptFinishHash(hash_, digest, sizeof(digest), 0) != 0) throw std::runtime_error("SHA-256 : erreur");
        static constexpr char kDigits[] = "0123456789abcdef";
        std::string text;
        for (const auto byte : digest) {
            text.push_back(kDigits[byte >> 4]);
            text.push_back(kDigits[byte & 15]);
        }
        return text;
    }

private:
    BCRYPT_ALG_HANDLE algorithm_ = nullptr;
    BCRYPT_HASH_HANDLE hash_ = nullptr;
};

std::wstring XmlEscape(const std::wstring& text)
{
    std::wstring result;
    for (const wchar_t c : text) {
        switch (c) {
        case L'&': result += L"&amp;"; break;
        case L'<': result += L"&lt;"; break;
        case L'>': result += L"&gt;"; break;
        case L'"': result += L"&quot;"; break;
        case L'\'': result += L"&apos;"; break;
        default: result.push_back(c); break;
        }
    }
    return result;
}

// Passwords as Windows System Image Manager stores them: base64 of the
// UTF-16LE text followed by "Password". An encoding, not a protection.
std::wstring EncodedPassword(const std::wstring& password)
{
    const std::wstring text = password + L"Password";
    std::vector<std::uint8_t> bytes;
    for (const wchar_t c : text) {
        bytes.push_back(static_cast<std::uint8_t>(c & 0xFF));
        bytes.push_back(static_cast<std::uint8_t>(c >> 8));
    }
    static constexpr wchar_t kTable[] = L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::wstring result;
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const std::uint32_t chunk = (static_cast<std::uint32_t>(bytes[i]) << 16) |
                                    (i + 1 < bytes.size() ? static_cast<std::uint32_t>(bytes[i + 1]) << 8 : 0) |
                                    (i + 2 < bytes.size() ? bytes[i + 2] : 0);
        result.push_back(kTable[(chunk >> 18) & 63]);
        result.push_back(kTable[(chunk >> 12) & 63]);
        result.push_back(i + 1 < bytes.size() ? kTable[(chunk >> 6) & 63] : L'=');
        result.push_back(i + 2 < bytes.size() ? kTable[chunk & 63] : L'=');
    }
    return result;
}

// Microsoft's generic installation keys: they choose the edition, they do not activate it.
const wchar_t* GenericKey(Edition edition)
{
    return edition == Edition::Home ? L"YTMG3-N6DKC-DKB77-7M9GH-8HVX7" : L"VK7JG-NPHTM-C97JM-9MPGT-3V66T";
}

// "fr-FR" from "CCCOMA_X64FRE_FR-FR_DV9" (Microsoft's volume labels).
std::wstring LanguageFromLabel(const std::string& label)
{
    for (std::size_t at = 0; at + 7 <= label.size(); ++at) {
        const auto letter = [&](std::size_t i) { return std::isalpha(static_cast<unsigned char>(label[at + i])) != 0; };
        if (letter(0) && letter(1) && label[at + 2] == '-' && letter(3) && letter(4) &&
            (at == 0 || label[at - 1] == '_') && (at + 5 == label.size() || label[at + 5] == '_')) {
            std::wstring language;
            language.push_back(static_cast<wchar_t>(std::tolower(static_cast<unsigned char>(label[at]))));
            language.push_back(static_cast<wchar_t>(std::tolower(static_cast<unsigned char>(label[at + 1]))));
            language.push_back(L'-');
            language.push_back(static_cast<wchar_t>(std::toupper(static_cast<unsigned char>(label[at + 3]))));
            language.push_back(static_cast<wchar_t>(std::toupper(static_cast<unsigned char>(label[at + 4]))));
            return language;
        }
    }
    return {};
}

// Script on the setup CD, run once at the first logon (FirstLogonCommands:
// elevated, the account is an administrator). Its own folder is the CD.
constexpr char kSetupScript[] =
    "@echo off\r\n"
    "rem Virtualiseur : pilotes virtio-win et agents invites, au premier demarrage.\r\n"
    "set LOG=%SystemRoot%\\Temp\\virtualiseur-setup.log\r\n"
    "set SRC=%~dp0\r\n"
    "echo Virtualiseur : installation des pilotes virtio-win... \r\n"
    "certutil -f -addstore TrustedPublisher \"%SRC%cert\\Virtio_Win_Red_Hat_CA.cer\" >> \"%LOG%\" 2>&1\r\n"
    "for %%d in (viostor NetKVM vioserial vioinput viogpudo) do pnputil /add-driver \"%SRC%drivers\\%%d\\*.inf\" /install >> \"%LOG%\" 2>&1\r\n"
    "echo Virtualiseur : installation de l'agent invite QEMU... \r\n"
    "msiexec /i \"%SRC%qemu-ga-x86_64.msi\" /qn /norestart /l*v \"%SystemRoot%\\Temp\\virtualiseur-qemu-ga.log\"\r\n"
    // viogpudo lists the size the host asks for; its service switches to it
    // in the user's session: the desktop follows the VM window.
    "echo Virtualiseur : suivi de la taille de la fenetre (VioGpu Resolution Service)... \r\n"
    "if not exist \"%ProgramFiles%\\VioGpu\" mkdir \"%ProgramFiles%\\VioGpu\"\r\n"
    "copy /y \"%SRC%drivers\\viogpudo\\vgpusrv.exe\" \"%ProgramFiles%\\VioGpu\\\" >> \"%LOG%\" 2>&1\r\n"
    "copy /y \"%SRC%drivers\\viogpudo\\viogpuap.exe\" \"%ProgramFiles%\\VioGpu\\\" >> \"%LOG%\" 2>&1\r\n"
    "\"%ProgramFiles%\\VioGpu\\vgpusrv.exe\" -i >> \"%LOG%\" 2>&1\r\n"
    "if exist \"%SRC%spice-vdagent-x64.msi\" (\r\n"
    "  echo Virtualiseur : agent SPICE, presse-papiers et depot de fichiers... \r\n"
    "  msiexec /i \"%SRC%spice-vdagent-x64.msi\" /qn /norestart /l*v \"%SystemRoot%\\Temp\\virtualiseur-spice-vdagent.log\"\r\n"
    ")\r\n"
    "echo termine >> \"%LOG%\"\r\n";

constexpr const char* kDrivers[] = {"viostor", "NetKVM", "vioserial", "vioinput", "viogpudo"};

} // namespace

bool IsWindows(const std::wstring& os)
{
    return os.rfind(L"Windows", 0) == 0;
}

fs::path PinnedPath(const fs::path& library, const PinnedFile& file)
{
    return library / file.name;
}

bool PinnedPresent(const fs::path& library, const PinnedFile& file)
{
    std::error_code error;
    return fs::file_size(PinnedPath(library, file), error) == file.bytes && !error;
}

std::string Sha256File(const fs::path& file, const Progress& progress)
{
    try {
        std::ifstream input(file, std::ios::binary);
        if (!input) return {};
        std::error_code error;
        const auto total = fs::file_size(file, error);
        Sha256 hash;
        std::vector<char> buffer(4 << 20);
        std::uint64_t done = 0;
        while (input) {
            input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            const auto read = static_cast<std::size_t>(input.gcount());
            if (read == 0) break;
            hash.Update(buffer.data(), read);
            done += read;
            if (progress && !progress(done, total)) return {};
        }
        if (input.bad()) return {};
        return hash.Hex();
    } catch (const std::exception&) {
        return {};
    }
}

bool DownloadPinned(const PinnedFile& file, const fs::path& target, const Progress& progress, bool& cancelled,
                    std::wstring& message)
{
    cancelled = false;
    struct Handle {
        HINTERNET value = nullptr;
        ~Handle()
        {
            if (value != nullptr) WinHttpCloseHandle(value);
        }
    };
    const fs::path part = target.wstring() + L".part";
    std::error_code error;
    fs::create_directories(target.parent_path(), error);
    if (FreeSpace(target.parent_path()) < file.bytes + (64ull << 20)) {
        message = L"Pas assez d'espace libre dans " + target.parent_path().wstring() + L" (il faut " + FormatBytes(file.bytes) + L").";
        return false;
    }
    const auto fail = [&](const std::wstring& what) {
        fs::remove(part, error);
        message = what;
        return false;
    };

    Handle session{WinHttpOpen(L"Virtualiseur (pilotes pour Windows)", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                               WINHTTP_NO_PROXY_BYPASS, 0)};
    if (session.value == nullptr) return fail(L"WinHTTP indisponible.");
    WinHttpSetTimeouts(session.value, 15000, 15000, 30000, 60000); // Resolve, connect, send, receive (each read).
    Handle connection{WinHttpConnect(session.value, file.host, INTERNET_DEFAULT_HTTPS_PORT, 0)};
    if (connection.value == nullptr) return fail(L"Connexion impossible.");
    Handle request{WinHttpOpenRequest(connection.value, L"GET", file.path, nullptr, WINHTTP_NO_REFERER,
                                      WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)};
    if (request.value == nullptr) return fail(L"Requête impossible.");
    if (!WinHttpSendRequest(request.value, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.value, nullptr)) {
        return fail(std::wstring(file.host) + L" injoignable (hors ligne ?), erreur " + std::to_wstring(GetLastError()) + L".");
    }
    DWORD status = 0;
    DWORD size = sizeof(status);
    WinHttpQueryHeaders(request.value, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status,
                        &size, WINHTTP_NO_HEADER_INDEX);
    if (status != 200) return fail(std::wstring(file.host) + L" a répondu " + std::to_wstring(status) + L".");

    try {
        Sha256 hash;
        std::uint64_t done = 0;
        {
            std::ofstream output(part, std::ios::binary | std::ios::trunc);
            if (!output) return fail(L"Impossible de créer " + part.wstring() + L".");
            std::vector<char> buffer(1 << 20);
            for (;;) {
                if (progress && !progress(done, file.bytes)) {
                    cancelled = true;
                    output.close();
                    return fail(L"Téléchargement annulé.");
                }
                DWORD read = 0;
                if (!WinHttpReadData(request.value, buffer.data(), static_cast<DWORD>(buffer.size()), &read)) {
                    output.close();
                    return fail(L"Téléchargement interrompu (erreur " + std::to_wstring(GetLastError()) + L").");
                }
                if (read == 0) break;
                done += read;
                if (done > file.bytes) {
                    output.close();
                    return fail(L"Le fichier reçu est plus grand que prévu : abandon.");
                }
                hash.Update(buffer.data(), read);
                output.write(buffer.data(), read);
                if (!output) {
                    output.close();
                    return fail(L"Erreur d'écriture dans " + part.wstring() + L".");
                }
            }
        }
        if (done != file.bytes) return fail(std::wstring(file.label) + L" : téléchargement incomplet (" + FormatBytes(done) + L").");
        const auto digest = hash.Hex();
        if (digest != file.sha256) {
            return fail(std::wstring(file.label) + L" : empreinte SHA-256 inattendue (" + Wide(digest) + L"), fichier rejeté.");
        }
    } catch (const std::exception& exception) {
        return fail(Wide(exception.what()));
    }
    if (!MoveFileExW(part.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return fail(L"Impossible de renommer " + part.wstring() + L" (erreur " + std::to_wstring(GetLastError()) + L").");
    }
    if (progress) progress(file.bytes, file.bytes);
    message = std::wstring(file.label) + L" téléchargé, empreinte SHA-256 vérifiée.";
    return true;
}

UnattendOptions DefaultUnattendOptions(const fs::path& windowsIso, const std::wstring& machineName)
{
    UnattendOptions options;
    wchar_t locale[LOCALE_NAME_MAX_LENGTH]{};
    options.locale = GetUserDefaultLocaleName(locale, LOCALE_NAME_MAX_LENGTH) > 0 ? locale : L"en-US";
    // The keyboard: "0000040C" -> "040c:0000040c".
    wchar_t layout[KL_NAMELENGTH]{};
    if (GetKeyboardLayoutNameW(layout) && std::wcslen(layout) == 8) {
        std::wstring klid = layout;
        std::transform(klid.begin(), klid.end(), klid.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
        options.inputLocale = klid.substr(4) + L":" + klid;
    } else {
        options.inputLocale = L"0409:00000409";
    }
    DYNAMIC_TIME_ZONE_INFORMATION zone{};
    options.timeZone = GetDynamicTimeZoneInformation(&zone) != TIME_ZONE_ID_INVALID && zone.TimeZoneKeyName[0] != 0
                           ? zone.TimeZoneKeyName
                           : L"UTC";
    try {
        const virtualiseur::whp::Iso9660Image iso(windowsIso);
        options.uiLanguage = LanguageFromLabel(iso.VolumeLabel());
    } catch (const std::exception&) {
    }
    if (options.uiLanguage.empty()) options.uiLanguage = options.locale;
    // Computer name: letters, digits and '-', 15 at most, not only digits.
    for (const wchar_t c : machineName) {
        if (options.computerName.size() == 15) break;
        if ((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9')) options.computerName.push_back(std::towupper(c));
        else if (!options.computerName.empty() && options.computerName.back() != L'-') options.computerName.push_back(L'-');
    }
    while (!options.computerName.empty() && options.computerName.back() == L'-') options.computerName.pop_back();
    if (options.computerName.empty() ||
        std::all_of(options.computerName.begin(), options.computerName.end(), [](wchar_t c) { return std::iswdigit(c) != 0; })) {
        options.computerName = L"WINDOWS-VM";
    }
    options.user = L"Utilisateur";
    return options;
}

bool ValidUserName(const std::wstring& user)
{
    if (user.empty() || user.size() > 20 || user.back() == L'.' || user.front() == L' ' || user.back() == L' ') return false;
    for (const wchar_t c : user) {
        if (c < 32 || std::wcschr(L"\"/\\[]:;|=,+*?<>@", c) != nullptr) return false;
    }
    return true;
}

std::string BuildAutounattend(const UnattendOptions& o)
{
    const std::wstring component =
        L" processorArchitecture=\"amd64\" publicKeyToken=\"31bf3856ad364e35\" language=\"neutral\" versionScope=\"nonSxS\"";
    const auto international = [&](const wchar_t* name, bool setupLanguage) {
        std::wstring xml = L"    <component name=\"" + std::wstring(name) + L"\"" + component + L">\r\n";
        if (setupLanguage) xml += L"      <SetupUILanguage><UILanguage>" + o.uiLanguage + L"</UILanguage></SetupUILanguage>\r\n";
        xml += L"      <InputLocale>" + o.inputLocale + L"</InputLocale>\r\n"
               L"      <SystemLocale>" + o.locale + L"</SystemLocale>\r\n"
               L"      <UILanguage>" + o.uiLanguage + L"</UILanguage>\r\n"
               L"      <UserLocale>" + o.locale + L"</UserLocale>\r\n"
               L"    </component>\r\n";
        return xml;
    };
    const std::wstring firstLogon =
        L"      <FirstLogonCommands>\r\n"
        L"        <SynchronousCommand wcm:action=\"add\">\r\n"
        L"          <Order>1</Order>\r\n"
        L"          <CommandLine>cmd /c for %d in (D E F G H I J K L M N O P Q R S T U V W X Y Z) do @if exist %d:\\virtualiseur-setup.cmd call %d:\\virtualiseur-setup.cmd</CommandLine>\r\n"
        L"          <Description>Virtualiseur : pilotes virtio-win et agents invites</Description>\r\n"
        L"          <RequiresUserInput>false</RequiresUserInput>\r\n"
        L"        </SynchronousCommand>\r\n"
        L"      </FirstLogonCommands>\r\n";
    if (!o.unattended) {
        // Setup asks its questions; the first logon (the account made in
        // OOBE, an administrator) installs the drivers and agents. Setup
        // keeps an answer file found on a disc only if it has settings for
        // its own pass (windowsPE: "does not meet criteria to be used for
        // this unattend pass" otherwise, and the oobeSystem part is lost):
        // one that asks nothing, no diagnostics sent by Setup. Such a file
        // must have a ProductKey too ("cannot read the <ProductKey> setting"
        // with the multi-edition ISO): an empty one whose page is always shown.
        return Utf8(
            L"<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
            L"<!-- Généré par Virtualiseur : installation de Windows avec ses questions ; pilotes et agents installés à la première ouverture de session. -->\r\n"
            L"<unattend xmlns=\"urn:schemas-microsoft-com:unattend\" xmlns:wcm=\"http://schemas.microsoft.com/WMIConfig/2002/State\">\r\n"
            L"  <settings pass=\"windowsPE\">\r\n"
            L"    <component name=\"Microsoft-Windows-Setup\"" + component + L">\r\n"
            L"      <Diagnostics><OptIn>false</OptIn></Diagnostics>\r\n"
            L"      <UserData><ProductKey><Key></Key><WillShowUI>Always</WillShowUI></ProductKey></UserData>\r\n"
            L"    </component>\r\n"
            L"  </settings>\r\n"
            L"  <settings pass=\"oobeSystem\">\r\n"
            L"    <component name=\"Microsoft-Windows-Shell-Setup\"" + component + L">\r\n" + firstLogon +
            L"    </component>\r\n"
            L"  </settings>\r\n"
            L"</unattend>\r\n");
    }
    const std::wstring user = XmlEscape(o.user);
    const std::wstring password = L"<Password><Value>" + EncodedPassword(o.password) + L"</Value><PlainText>false</PlainText></Password>";
    std::wstring xml =
        L"<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
        L"<!-- Généré par Virtualiseur : installation sans question de Windows 10 (UEFI, disque virtio). -->\r\n"
        L"<unattend xmlns=\"urn:schemas-microsoft-com:unattend\" xmlns:wcm=\"http://schemas.microsoft.com/WMIConfig/2002/State\">\r\n"
        L"  <settings pass=\"windowsPE\">\r\n" +
        international(L"Microsoft-Windows-International-Core-WinPE", true) +
        L"    <component name=\"Microsoft-Windows-Setup\"" + component + L">\r\n"
        L"      <DiskConfiguration>\r\n"
        L"        <Disk wcm:action=\"add\">\r\n"
        L"          <DiskID>0</DiskID>\r\n"
        L"          <WillWipeDisk>true</WillWipeDisk>\r\n"
        L"          <CreatePartitions>\r\n"
        L"            <CreatePartition wcm:action=\"add\"><Order>1</Order><Type>EFI</Type><Size>100</Size></CreatePartition>\r\n"
        L"            <CreatePartition wcm:action=\"add\"><Order>2</Order><Type>MSR</Type><Size>16</Size></CreatePartition>\r\n"
        L"            <CreatePartition wcm:action=\"add\"><Order>3</Order><Type>Primary</Type><Extend>true</Extend></CreatePartition>\r\n"
        L"          </CreatePartitions>\r\n"
        L"          <ModifyPartitions>\r\n"
        L"            <ModifyPartition wcm:action=\"add\"><Order>1</Order><PartitionID>1</PartitionID><Format>FAT32</Format><Label>System</Label></ModifyPartition>\r\n"
        L"            <ModifyPartition wcm:action=\"add\"><Order>2</Order><PartitionID>2</PartitionID></ModifyPartition>\r\n"
        L"            <ModifyPartition wcm:action=\"add\"><Order>3</Order><PartitionID>3</PartitionID><Format>NTFS</Format><Label>Windows</Label><Letter>C</Letter></ModifyPartition>\r\n"
        L"          </ModifyPartitions>\r\n"
        L"        </Disk>\r\n"
        L"      </DiskConfiguration>\r\n"
        L"      <ImageInstall><OSImage><InstallTo><DiskID>0</DiskID><PartitionID>3</PartitionID></InstallTo></OSImage></ImageInstall>\r\n"
        L"      <UserData>\r\n"
        L"        <ProductKey><Key>" + std::wstring(GenericKey(o.edition)) + L"</Key><WillShowUI>OnError</WillShowUI></ProductKey>\r\n"
        L"        <AcceptEula>true</AcceptEula>\r\n"
        L"      </UserData>\r\n"
        L"    </component>\r\n"
        L"  </settings>\r\n"
        L"  <settings pass=\"specialize\">\r\n"
        L"    <component name=\"Microsoft-Windows-Shell-Setup\"" + component + L">\r\n"
        L"      <ComputerName>" + XmlEscape(o.computerName) + L"</ComputerName>\r\n"
        L"      <TimeZone>" + XmlEscape(o.timeZone) + L"</TimeZone>\r\n"
        L"    </component>\r\n"
        L"  </settings>\r\n"
        L"  <settings pass=\"oobeSystem\">\r\n" +
        international(L"Microsoft-Windows-International-Core", false) +
        L"    <component name=\"Microsoft-Windows-Shell-Setup\"" + component + L">\r\n"
        L"      <OOBE>\r\n"
        L"        <HideEULAPage>true</HideEULAPage>\r\n"
        L"        <HideOEMRegistrationScreen>true</HideOEMRegistrationScreen>\r\n"
        L"        <HideOnlineAccountScreens>true</HideOnlineAccountScreens>\r\n"
        L"        <HideLocalAccountScreen>true</HideLocalAccountScreen>\r\n"
        L"        <HideWirelessSetupInOOBE>true</HideWirelessSetupInOOBE>\r\n"
        L"        <ProtectYourPC>3</ProtectYourPC>\r\n"
        L"      </OOBE>\r\n"
        L"      <UserAccounts>\r\n"
        L"        <LocalAccounts>\r\n"
        L"          <LocalAccount wcm:action=\"add\">\r\n"
        L"            <Name>" + user + L"</Name>\r\n"
        L"            <DisplayName>" + user + L"</DisplayName>\r\n"
        L"            <Group>Administrators</Group>\r\n"
        L"            " + password + L"\r\n"
        L"          </LocalAccount>\r\n"
        L"        </LocalAccounts>\r\n"
        L"      </UserAccounts>\r\n"
        // One automatic logon: it runs the first-logon script.
        L"      <AutoLogon>\r\n"
        L"        <Enabled>true</Enabled>\r\n"
        L"        <LogonCount>1</LogonCount>\r\n"
        L"        <Username>" + user + L"</Username>\r\n"
        L"        " + password + L"\r\n"
        L"      </AutoLogon>\r\n"
        + firstLogon +
        L"    </component>\r\n"
        L"  </settings>\r\n"
        L"</unattend>\r\n";
    return Utf8(xml);
}

bool BuildSetupIso(const fs::path& virtioWin, const fs::path& vdagentMsi, const UnattendOptions& options, const fs::path& target,
                   std::wstring& message)
{
    try {
        const virtualiseur::whp::Iso9660Image source(virtioWin);
        virtualiseur::whp::IsoBuilder iso("VIRTUALISEUR_WIN");
        const auto script = std::string(kSetupScript);
        const auto xml = BuildAutounattend(options);
        iso.AddFile("autounattend.xml", std::vector<std::uint8_t>(xml.begin(), xml.end()));
        iso.AddFile("virtualiseur-setup.cmd", std::vector<std::uint8_t>(script.begin(), script.end()));
        for (const char* driver : kDrivers) {
            const std::string folder = std::string(driver) + "/w10/amd64";
            const auto items = source.ListDirectory(folder);
            std::size_t files = 0;
            for (const auto& item : items) {
                // Debug symbols: 15 Mo nobody needs in the guest.
                if (item.directory || (item.name.size() > 4 && _stricmp(item.name.c_str() + item.name.size() - 4, ".pdb") == 0)) continue;
                auto data = source.ReadWholeFile(folder + "/" + item.name);
                // Setup loads the storage driver from $WinPEDriver$ (any drive): the disk appears.
                if (std::string(driver) == "viostor") iso.AddFile("$WinPEDriver$/viostor/" + item.name, data);
                iso.AddFile("drivers/" + std::string(driver) + "/" + item.name, std::move(data));
                ++files;
            }
            if (files == 0) throw std::runtime_error("pilote " + std::string(driver) + " (w10\\amd64) absent");
        }
        iso.AddFile("cert/Virtio_Win_Red_Hat_CA.cer", source.ReadWholeFile("cert/Virtio_Win_Red_Hat_CA.cer"));
        iso.AddFile("qemu-ga-x86_64.msi", source.ReadWholeFile("guest-agent/qemu-ga-x86_64.msi"));
        if (!vdagentMsi.empty()) {
            std::ifstream input(vdagentMsi, std::ios::binary);
            std::vector<std::uint8_t> msi((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
            if (msi.empty()) throw std::runtime_error("spice-vdagent illisible");
            iso.AddFile("spice-vdagent-x64.msi", std::move(msi));
        }
        std::error_code error;
        fs::create_directories(target.parent_path(), error);
        iso.Write(target);
        message = L"CD d'installation créé : " + target.filename().wstring() + L" (" + FormatBytes(iso.DataBytes()) + L").";
        return true;
    } catch (const std::exception& exception) {
        message = L"CD d'installation impossible : " + Wide(exception.what()) + L" (" + virtioWin.filename().wstring() + L").";
        return false;
    }
}

} // namespace manager::windows
