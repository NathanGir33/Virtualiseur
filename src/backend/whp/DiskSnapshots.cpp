#include "DiskSnapshots.h"

#include "DiskLayer.h"

#include <Windows.h>

#include <algorithm>
#include <ctime>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <system_error>

namespace virtualiseur::whp {
namespace {

std::string ToUtf8(const std::wstring& text)
{
    if (text.empty()) return {};
    const int length = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), length, nullptr, nullptr);
    return result;
}

std::wstring FromUtf8(const std::string& text)
{
    if (text.empty()) return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), length);
    return result;
}

// One line per value in the metadata file.
std::wstring SingleLine(std::wstring text)
{
    for (auto& c : text) {
        if (c == L'\r' || c == L'\n') c = L' ';
    }
    return text;
}

std::wstring Now()
{
    const auto now = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &now);
    wchar_t text[32] = {};
    wcsftime(text, 32, L"%Y-%m-%d %H:%M:%S", &local);
    return text;
}

std::uint64_t AllocatedBytes(const std::filesystem::path& path)
{
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return 0;
    DWORD high = 0;
    const DWORD low = GetCompressedFileSizeW(path.c_str(), &high); // Sparse files: what is really used.
    if (low == INVALID_FILE_SIZE && GetLastError() != NO_ERROR) {
        return (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    }
    return (static_cast<std::uint64_t>(high) << 32) | low;
}

[[noreturn]] void ThrowWindows(const char* what)
{
    throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), what);
}

// A UEFI variable store: a few hundred KiB (16 MiB at most).
std::vector<std::uint8_t> ReadVarsFile(const std::filesystem::path& path)
{
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) ThrowWindows("Lecture des variables UEFI");
    std::vector<std::uint8_t> data;
    LARGE_INTEGER size{};
    DWORD read = 0;
    const bool sized = GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart <= (16 << 20);
    if (sized) data.resize(static_cast<std::size_t>(size.QuadPart));
    const bool ok = sized && ReadFile(file, data.data(), static_cast<DWORD>(data.size()), &read, nullptr) && read == data.size();
    CloseHandle(file);
    if (!ok) throw std::runtime_error("Variables UEFI illisibles : " + path.string());
    return data;
}

// `data` on disk under `staging`, flushed: then a rename puts it in place.
void WriteStaged(const std::filesystem::path& staging, const std::vector<std::uint8_t>& data)
{
    const HANDLE file = CreateFileW(staging.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) ThrowWindows("Écriture des variables UEFI");
    DWORD written = 0;
    const bool ok = WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) && written == data.size() &&
                    FlushFileBuffers(file);
    const DWORD error = GetLastError();
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(staging.c_str());
        SetLastError(error);
        ThrowWindows("Écriture des variables UEFI");
    }
}

void ReplaceWithStaged(const std::filesystem::path& staging, const std::filesystem::path& target)
{
    if (!MoveFileExW(staging.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD error = GetLastError();
        DeleteFileW(staging.c_str());
        SetLastError(error);
        ThrowWindows("MoveFileExW(variables UEFI)");
    }
}

// A running VM holds "<vars>.lock" open, unshared, for its whole life.
bool VarsInUse(const std::filesystem::path& vars)
{
    auto lock = vars;
    lock += L".lock";
    const HANDLE file = CreateFileW(lock.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        CloseHandle(file);
        return false;
    }
    return GetLastError() == ERROR_SHARING_VIOLATION;
}

} // namespace

SnapshotStore::SnapshotStore(std::filesystem::path baseDisk, std::filesystem::path uefiVars)
    : base_(std::move(baseDisk)), vars_(std::move(uefiVars)), directory_(base_.parent_path()), baseName_(base_.filename().wstring())
{
    Load();
    ComputeParents();
}

std::filesystem::path SnapshotStore::MetadataPath() const
{
    return directory_ / (base_.stem().wstring() + L".snapshots.ini");
}

std::filesystem::path SnapshotStore::CurrentDisk(const std::filesystem::path& baseDisk)
{
    const SnapshotStore store(baseDisk);
    return store.CurrentLayer();
}

std::filesystem::path SnapshotStore::CurrentLayer() const
{
    return current_.empty() ? base_ : PathOf(current_);
}

const SnapshotStore::Snapshot* SnapshotStore::Find(std::uint32_t id) const noexcept
{
    for (const auto& snapshot : snapshots_) {
        if (snapshot.id == id) return &snapshot;
    }
    return nullptr;
}

void SnapshotStore::Load()
{
    std::ifstream file(MetadataPath(), std::ios::binary);
    if (!file) return;
    std::string line;
    Snapshot* section = nullptr;
    LinkedClone* clone = nullptr;
    bool store = false;
    while (std::getline(file, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
            const auto name = line.substr(1, line.size() - 2);
            store = name == "store";
            section = nullptr;
            clone = nullptr;
            if (name.rfind("clone.", 0) == 0 && name.size() > 6) {
                clones_.push_back(LinkedClone{FromUtf8(name.substr(6))});
                clone = &clones_.back();
            }
            if (name.rfind("snapshot.", 0) == 0) {
                Snapshot snapshot;
                snapshot.id = static_cast<std::uint32_t>(std::strtoul(name.c_str() + 9, nullptr, 10));
                if (snapshot.id != 0) {
                    snapshots_.push_back(snapshot);
                    section = &snapshots_.back();
                }
            }
            continue;
        }
        const auto equals = line.find('=');
        if (equals == std::string::npos) continue;
        const auto key = line.substr(0, equals);
        const auto value = FromUtf8(line.substr(equals + 1));
        if (store) {
            if (key == "current") current_ = value;
            else if (key == "next") next_ = (std::max<std::uint32_t>)(1, static_cast<std::uint32_t>(std::wcstoul(value.c_str(), nullptr, 10)));
        } else if (section != nullptr) {
            if (key == "name") section->name = value;
            else if (key == "description") section->description = value;
            else if (key == "date") section->date = value;
            else if (key == "layer") section->layer = value;
            else if (key == "state") section->state = value;
            else if (key == "vars") section->vars = value;
        } else if (clone != nullptr) {
            if (key == "name") clone->name = value;
            else if (key == "disk") clone->disk = value;
            else if (key == "layer") clone->layer = value;
        }
    }
    // A snapshot without a usable layer cannot be restored: drop it.
    std::erase_if(snapshots_, [this](const Snapshot& snapshot) {
        return snapshot.layer.empty() || !std::filesystem::exists(PathOf(snapshot.layer));
    });
    // A variable copy deleted by hand: the snapshot restores the disk only.
    for (auto& snapshot : snapshots_) {
        std::error_code error;
        if (!snapshot.vars.empty() && !std::filesystem::exists(PathOf(snapshot.vars), error)) snapshot.vars.clear();
    }
    if (!current_.empty() && !std::filesystem::exists(PathOf(current_))) {
        throw std::runtime_error("Couche active du disque introuvable : " + PathOf(current_).string());
    }
    for (const auto& snapshot : snapshots_) next_ = (std::max)(next_, snapshot.id + 1);
}

void SnapshotStore::Save() const
{
    std::ostringstream text;
    text << "# Instantanés du disque " << ToUtf8(baseName_) << " (Virtualiseur). Ne pas modifier à la main.\n";
    text << "[store]\ncurrent=" << ToUtf8(current_) << "\nnext=" << next_ << "\n";
    for (const auto& snapshot : snapshots_) {
        text << "\n[snapshot." << snapshot.id << "]\n"
             << "name=" << ToUtf8(SingleLine(snapshot.name)) << "\n"
             << "description=" << ToUtf8(SingleLine(snapshot.description)) << "\n"
             << "date=" << ToUtf8(snapshot.date) << "\n"
             << "layer=" << ToUtf8(snapshot.layer) << "\n"
             << "state=" << ToUtf8(snapshot.state) << "\n";
        if (!snapshot.vars.empty()) text << "vars=" << ToUtf8(snapshot.vars) << "\n";
    }
    for (const auto& clone : LinkedClones()) { // Registrations of clones deleted by hand are dropped.
        text << "\n[clone." << ToUtf8(clone.id) << "]\n"
             << "name=" << ToUtf8(SingleLine(clone.name)) << "\n"
             << "disk=" << ToUtf8(clone.disk) << "\n"
             << "layer=" << ToUtf8(clone.layer) << "\n";
    }
    // Write a temporary file, then replace: the metadata is never half-written.
    const auto target = MetadataPath();
    auto temporary = target;
    temporary += L".tmp";
    {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        const auto data = text.str();
        file.write(data.data(), static_cast<std::streamsize>(data.size()));
        file.flush();
        if (!file) throw std::runtime_error("Écriture des métadonnées d'instantanés impossible.");
    }
    if (!MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "MoveFileExW(instantanés)");
    }
}

std::wstring SnapshotStore::NewLayerName()
{
    for (;;) {
        // Layer files have their own numbering (snapshot ids are next_).
        auto name = base_.stem().wstring() + L"-" + std::to_wstring(nextLayer_++) + L".layer";
        if (!std::filesystem::exists(PathOf(name))) return name;
    }
}

std::wstring SnapshotStore::OwnParent(const std::wstring& layer) const
{
    // Walks stay in this VM's folder: a linked clone's source layers belong
    // to the source's store and are never touched from here.
    auto parent = LayerFile::ParentOf(PathOf(layer));
    return LayerFile::IsExternal(parent) ? std::wstring() : parent;
}

std::uint32_t SnapshotStore::SnapshotAbove(const std::wstring& layer) const
{
    // Walk down from `layer`'s parent until a layer named by a snapshot.
    auto current = OwnParent(layer);
    for (int depth = 0; !current.empty() && depth < 4096; ++depth) {
        for (const auto& snapshot : snapshots_) {
            if (_wcsicmp(snapshot.layer.c_str(), current.c_str()) == 0) return snapshot.id;
        }
        current = OwnParent(current);
    }
    return 0;
}

void SnapshotStore::ComputeParents()
{
    for (auto& snapshot : snapshots_) snapshot.parent = SnapshotAbove(snapshot.layer);
}

std::uint32_t SnapshotStore::CurrentParent() const
{
    if (current_.empty()) return 0;
    // The current layer's parent is a snapshot layer itself (taken or restored).
    const auto parent = LayerFile::ParentOf(PathOf(current_));
    for (const auto& snapshot : snapshots_) {
        if (_wcsicmp(snapshot.layer.c_str(), parent.c_str()) == 0) return snapshot.id;
    }
    return SnapshotAbove(current_);
}

std::vector<std::wstring> SnapshotStore::LiveLayers() const
{
    std::vector<std::wstring> live;
    const auto add = [&](std::wstring layer) {
        for (int depth = 0; !layer.empty() && depth < 4096; ++depth) {
            if (std::any_of(live.begin(), live.end(), [&](const std::wstring& known) { return _wcsicmp(known.c_str(), layer.c_str()) == 0; })) return;
            live.push_back(layer);
            layer = OwnParent(layer);
        }
    };
    add(current_.empty() ? baseName_ : current_);
    for (const auto& snapshot : snapshots_) add(snapshot.layer);
    return live;
}

std::vector<std::wstring> SnapshotStore::ChildrenOf(const std::wstring& layer) const
{
    std::vector<std::wstring> children;
    for (const auto& candidate : LiveLayers()) {
        if (_wcsicmp(LayerFile::ParentOf(PathOf(candidate)).c_str(), layer.c_str()) == 0) children.push_back(candidate);
    }
    return children;
}

std::uint64_t SnapshotStore::LayerBytes() const
{
    std::uint64_t total = 0;
    for (const auto& layer : LiveLayers()) {
        if (_wcsicmp(layer.c_str(), baseName_.c_str()) != 0) total += AllocatedBytes(PathOf(layer));
    }
    for (const auto& snapshot : snapshots_) {
        if (!snapshot.vars.empty()) total += AllocatedBytes(PathOf(snapshot.vars));
    }
    return total;
}

std::wstring SnapshotStore::CopyVars(std::uint32_t id, const VarsCopier& copier) const
{
    if (vars_.empty()) return {};
    const auto name = base_.stem().wstring() + L"-snapshot" + std::to_wstring(id) + L".vars.fd";
    const auto target = PathOf(name);
    if (copier) {
        if (!copier(target)) throw std::runtime_error("Copie des variables UEFI impossible : instantané annulé.");
        return name;
    }
    std::error_code error;
    if (!std::filesystem::exists(vars_, error)) return {}; // Never started in UEFI.
    auto staging = target;
    staging += L".tmp";
    WriteStaged(staging, ReadVarsFile(vars_));
    ReplaceWithStaged(staging, target);
    return name;
}

void SnapshotStore::RemoveFile(const std::wstring& file) const
{
    if (file.empty()) return;
    std::error_code ignored;
    std::filesystem::remove(PathOf(file), ignored);
}

void SnapshotStore::RequireStopped() const
{
    // A running VM keeps its current layer open for writing: an exclusive
    // open fails with a sharing violation.
    const auto path = CurrentLayer();
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_SHARING_VIOLATION) {
            throw std::runtime_error("La machine utilise ce disque : éteins-la d'abord.");
        }
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "Disque de la machine");
    }
    CloseHandle(file);
}

std::uint32_t SnapshotStore::Take(const std::wstring& name, const std::wstring& description)
{
    RequireStopped();
    const auto top = current_.empty() ? baseName_ : current_;
    const auto size = LayerFile::SizeOf(PathOf(top));
    if (size == 0) throw std::runtime_error("Disque de la machine illisible : " + PathOf(top).string());
    // The current layer freezes as the snapshot; writes go to a new layer.
    const auto layer = NewLayerName();
    LayerFile::Create(PathOf(layer), top, size);
    Snapshot snapshot;
    snapshot.id = next_++;
    snapshot.name = name;
    snapshot.description = description;
    snapshot.date = Now();
    snapshot.layer = top;
    try {
        snapshot.vars = CopyVars(snapshot.id, {}); // VM stopped: vars.fd was flushed when it stopped.
    } catch (...) {
        std::filesystem::remove(PathOf(layer));
        throw;
    }
    snapshots_.push_back(snapshot);
    current_ = layer;
    try {
        Save();
    } catch (...) {
        std::filesystem::remove(PathOf(layer));
        RemoveFile(snapshot.vars);
        throw;
    }
    ComputeParents();
    return snapshot.id;
}

SnapshotStore::LiveTake SnapshotStore::BeginLive(const std::wstring& name, const std::wstring& description,
                                                 const std::wstring& state, const VarsCopier& copyVars)
{
    // No RequireStopped: the caller is the VM that has the disk open.
    const auto top = current_.empty() ? baseName_ : current_;
    const auto size = LayerFile::SizeOf(PathOf(top));
    if (size == 0) throw std::runtime_error("Disque de la machine illisible : " + PathOf(top).string());
    LiveTake take;
    take.previous = current_;
    const auto layer = NewLayerName();
    LayerFile::Create(PathOf(layer), top, size);
    take.layer = PathOf(layer);
    Snapshot snapshot;
    snapshot.id = next_++;
    snapshot.name = name;
    snapshot.description = description;
    snapshot.date = Now();
    snapshot.layer = top;
    snapshot.state = state;
    try {
        snapshot.vars = CopyVars(snapshot.id, copyVars);
    } catch (...) {
        std::filesystem::remove(take.layer);
        throw;
    }
    snapshots_.push_back(snapshot);
    current_ = layer;
    // Recorded before the switch: if the VM stopped right after, the new
    // (empty) current layer over the old top still shows every write.
    try {
        Save();
    } catch (...) {
        snapshots_.pop_back();
        current_ = take.previous;
        std::filesystem::remove(take.layer);
        RemoveFile(snapshot.vars);
        throw;
    }
    take.id = snapshot.id;
    ComputeParents();
    return take;
}

void SnapshotStore::AbortLive(const LiveTake& take)
{
    std::wstring vars;
    if (const auto* snapshot = Find(take.id)) vars = snapshot->vars;
    std::erase_if(snapshots_, [&](const Snapshot& snapshot) { return snapshot.id == take.id; });
    current_ = take.previous;
    Save();
    RemoveFile(vars);
    std::error_code ignored;
    std::filesystem::remove(take.layer, ignored);
    ComputeParents();
}

std::vector<SnapshotStore::LinkedClone> SnapshotStore::LinkedClones() const
{
    std::vector<LinkedClone> alive;
    for (const auto& clone : clones_) {
        // A clone whose disk is gone (folder deleted by hand) no longer
        // depends on anything here.
        std::error_code error;
        if (!clone.disk.empty() && std::filesystem::exists(PathOf(clone.disk), error)) alive.push_back(clone);
    }
    return alive;
}

void SnapshotStore::RegisterClone(const LinkedClone& clone)
{
    // Allowed while the VM runs: only the metadata changes.
    std::erase_if(clones_, [&](const LinkedClone& known) { return _wcsicmp(known.id.c_str(), clone.id.c_str()) == 0; });
    clones_.push_back(clone);
    Save();
}

void SnapshotStore::UnregisterClone(const std::wstring& id)
{
    const auto before = clones_.size();
    std::erase_if(clones_, [&](const LinkedClone& known) { return _wcsicmp(known.id.c_str(), id.c_str()) == 0; });
    if (clones_.size() != before) Save();
}

SnapshotStore::VarsRestore SnapshotStore::Restore(std::uint32_t id)
{
    RequireStopped();
    const auto* snapshot = Find(id);
    if (snapshot == nullptr) throw std::invalid_argument("Instantané inconnu.");

    // The variables are staged first (written and flushed next to vars.fd),
    // so that once the disk is restored only a rename is left to do.
    auto outcome = VarsRestore::NotUsed;
    std::filesystem::path staging;
    if (!vars_.empty()) {
        if (snapshot->vars.empty()) {
            outcome = VarsRestore::NotInSnapshot; // Older snapshot: vars.fd stays as it is.
        } else {
            if (VarsInUse(vars_)) throw std::runtime_error("La machine utilise ses variables UEFI : éteins-la d'abord.");
            staging = vars_;
            staging += L".restore.tmp";
            WriteStaged(staging, ReadVarsFile(PathOf(snapshot->vars)));
            outcome = VarsRestore::Restored;
        }
    }

    // Always a new current layer over the snapshot: frozen layers stay untouched.
    const auto discardStaging = [&] {
        if (!staging.empty()) DeleteFileW(staging.c_str());
    };
    const auto size = LayerFile::SizeOf(PathOf(snapshot->layer));
    const auto layer = NewLayerName();
    try {
        LayerFile::Create(PathOf(layer), snapshot->layer, size);
    } catch (...) {
        discardStaging();
        throw;
    }
    const auto previous = current_;
    current_ = layer;
    try {
        Save();
    } catch (...) {
        current_ = previous;
        std::filesystem::remove(PathOf(layer));
        discardStaging();
        throw;
    }
    if (!staging.empty()) {
        try {
            ReplaceWithStaged(staging, vars_);
        } catch (const std::exception& error) {
            throw std::runtime_error(std::string("Disque restauré, mais les variables UEFI n'ont pas pu être remplacées (") +
                                     error.what() + ") : relance la restauration.");
        }
    }
    // The previous current layer held the changes made since its snapshot.
    if (!previous.empty()) {
        const auto live = LiveLayers();
        const bool used = std::any_of(live.begin(), live.end(), [&](const std::wstring& known) { return _wcsicmp(known.c_str(), previous.c_str()) == 0; });
        if (!used) {
            std::error_code ignored;
            std::filesystem::remove(PathOf(previous), ignored);
        }
    }
    return outcome;
}

void SnapshotStore::Remove(std::uint32_t id)
{
    RequireStopped();
    const auto found = std::find_if(snapshots_.begin(), snapshots_.end(), [id](const Snapshot& snapshot) { return snapshot.id == id; });
    if (found == snapshots_.end()) throw std::invalid_argument("Instantané inconnu.");
    const auto layer = found->layer;
    const auto varsCopy = found->vars; // Deleted once the snapshot is gone from the metadata.
    const bool isBase = _wcsicmp(layer.c_str(), baseName_.c_str()) == 0;
    // A linked clone reads this layer, or a layer built on it: deleting the
    // snapshot would change or remove it.
    for (const auto& clone : LinkedClones()) {
        auto current = clone.layer;
        for (int depth = 0; !current.empty() && depth < 4096; ++depth, current = OwnParent(current)) {
            if (_wcsicmp(current.c_str(), layer.c_str()) == 0) {
                throw std::runtime_error("Le clone lié « " + ToUtf8(clone.name) +
                                         " » repose sur cet instantané : supprime d'abord ce clone.");
            }
        }
    }
    const auto children = ChildrenOf(layer);
    const auto rename = [&](const std::wstring& from, const std::wstring& to) {
        for (auto& snapshot : snapshots_) {
            if (_wcsicmp(snapshot.layer.c_str(), from.c_str()) == 0) snapshot.layer = to;
        }
        if (_wcsicmp(current_.c_str(), from.c_str()) == 0) current_ = to;
    };
    std::vector<std::byte> block(LayerFile::kBlockSize);

    if (children.size() == 1) {
        // Merge the child into this layer: the child overrides every block it
        // has, so its view does not change while its blocks are copied down.
        const auto child = children.front();
        auto source = LayerFile::Open(PathOf(child), false);
        if (!LayerFile::IsLayer(PathOf(layer))) { // Raw base image: blocks written in place.
            const HANDLE base = CreateFileW(PathOf(layer).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                            FILE_ATTRIBUTE_NORMAL, nullptr);
            if (base == INVALID_HANDLE_VALUE) {
                throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "CreateFileW(base)");
            }
            try {
                const auto size = source.VirtualSize();
                for (const auto index : source.AllocatedBlocks()) {
                    source.Read(index, 0, block);
                    const auto offset = index * LayerFile::kBlockSize;
                    const auto length = (std::min<std::uint64_t>)(LayerFile::kBlockSize, size - offset);
                    WriteAt(base, offset, block.data(), static_cast<std::size_t>(length));
                }
                if (!FlushFileBuffers(base)) throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "FlushFileBuffers");
            } catch (...) {
                CloseHandle(base);
                throw;
            }
            CloseHandle(base);
        } else {
            auto target = LayerFile::Open(PathOf(layer), true);
            for (const auto index : source.AllocatedBlocks()) {
                source.Read(index, 0, block);
                if (target.Has(index)) target.Write(index, 0, block);
                else target.Append(index, block);
            }
            target.Flush();
        }
        // This layer now shows exactly what the child showed: it takes its place.
        for (const auto& grandchild : ChildrenOf(child)) LayerFile::Open(PathOf(grandchild), true).SetParent(layer);
        snapshots_.erase(std::find_if(snapshots_.begin(), snapshots_.end(), [id](const Snapshot& snapshot) { return snapshot.id == id; }));
        rename(child, layer);
        Save();
        source = LayerFile{};
        std::error_code ignored;
        std::filesystem::remove(PathOf(child), ignored);
    } else if (children.empty()) {
        // Nothing builds on it any more (its branch was restored away).
        snapshots_.erase(found);
        Save();
        if (!isBase) {
            std::error_code ignored;
            std::filesystem::remove(PathOf(layer), ignored);
        }
    } else {
        if (isBase) {
            throw std::runtime_error("Plusieurs branches partent de cet instantané, qui est le disque de base : "
                                     "supprime d'abord les instantanés des autres branches.");
        }
        // Copy this layer's blocks into each child where absent (their views
        // do not change), then hang the children on this layer's parent.
        const auto source = LayerFile::Open(PathOf(layer), false);
        for (const auto& child : children) {
            auto target = LayerFile::Open(PathOf(child), true);
            for (const auto index : source.AllocatedBlocks()) {
                if (target.Has(index)) continue;
                source.Read(index, 0, block);
                target.Append(index, block);
            }
            target.Flush();
        }
        for (const auto& child : children) LayerFile::Open(PathOf(child), true).SetParent(source.ParentName());
        snapshots_.erase(found);
        Save();
    }
    ComputeParents();
    if (children.size() > 1) {
        std::error_code ignored;
        std::filesystem::remove(PathOf(layer), ignored);
    }
    RemoveFile(varsCopy);
}

} // namespace virtualiseur::whp
