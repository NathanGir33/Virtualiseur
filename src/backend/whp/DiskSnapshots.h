#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace virtualiseur::whp {

// Disk snapshots of one VM, without RAM: each snapshot names a frozen layer
// (LayerFile) or the raw base image; the VM writes to a "current" layer on
// top. The metadata lives next to the base image, in <stem>.snapshots.ini
// (UTF-8, rewritten atomically): the snapshots and the current layer. The
// base path stays the VM's disk; CurrentDisk() resolves what to open.
//
// Rules:
//  - Taking or restoring a snapshot always creates a new, empty current
//    layer; existing layers are never written. Restoring drops the old
//    current layer (the changes made since the snapshot it came from).
//  - Deleting a snapshot merges its layer with its child so that every
//    remaining layer keeps exactly the same view of the disk, and only then
//    updates the references: a crash in between loses nothing.
//  - The VM must be stopped while snapshots are taken, restored or deleted.
//
// UEFI variables: given the VM's variable store (vars.fd), each snapshot
// also keeps a copy of it (<stem>-snapshot<id>.vars.fd, next to the layers),
// so that the boot entries come back with the disk they point to. Restoring
// replaces vars.fd atomically (a staged copy, then MoveFileExW); a snapshot
// taken before this existed has no copy and leaves vars.fd as it is.
class SnapshotStore final {
public:
    struct Snapshot {
        std::uint32_t id = 0;
        std::wstring name;
        std::wstring description;
        std::wstring date;   // "YYYY-MM-DD HH:MM:SS", local time.
        std::wstring layer;  // File name (same folder): frozen layer or the base image.
        std::uint32_t parent = 0; // Snapshot this one derives from (0: none).
        // How it was taken: "off" (VM stopped), "frozen" (running, guest file
        // systems frozen by qemu-guest-agent) or "crash" (running without the
        // freeze: consistent as after a power cut).
        std::wstring state = L"off";
        // Copy of the UEFI variable store taken with it (file name, same
        // folder); empty: none (no vars.fd then, or an older snapshot).
        std::wstring vars;
    };

    // Writes the VM's variable store to `target` (a running VM: its firmware
    // flash, pending writes flushed first); false on failure.
    using VarsCopier = std::function<bool(const std::filesystem::path& target)>;

    // What Restore did with the VM's vars.fd.
    enum class VarsRestore { Restored, NotInSnapshot, NotUsed };

    // Loads the store of `baseDisk` (empty when no snapshot was ever taken).
    // `uefiVars`: the VM's variable store, copied with each snapshot taken
    // and put back on restore (empty: the disk only).
    explicit SnapshotStore(std::filesystem::path baseDisk, std::filesystem::path uefiVars = {});

    // What the VM opens: the current layer, or the base image itself.
    static std::filesystem::path CurrentDisk(const std::filesystem::path& baseDisk);

    const std::vector<Snapshot>& Snapshots() const noexcept { return snapshots_; }
    const Snapshot* Find(std::uint32_t id) const noexcept;
    std::filesystem::path CurrentLayer() const;
    // Snapshot the current state derives from (0: none).
    std::uint32_t CurrentParent() const;
    // Bytes taken on the host by the layer files (not the base image).
    std::uint64_t LayerBytes() const;

    std::uint32_t Take(const std::wstring& name, const std::wstring& description);

    // Running VM (the caller owns the open disk and switches it with
    // VirtualDisk::PushLayer): creates the new current layer over the current
    // one and records the snapshot. AbortLive undoes it if the switch fails.
    struct LiveTake {
        std::uint32_t id = 0;
        std::filesystem::path layer; // The new current layer.
        std::wstring previous;       // The previous current layer (empty: base).
    };
    // `copyVars` writes the variable store (the VM's flash, not the file).
    LiveTake BeginLive(const std::wstring& name, const std::wstring& description, const std::wstring& state,
                       const VarsCopier& copyVars = {});
    void AbortLive(const LiveTake& take);

    // Linked clones: VMs whose disk is a layer over one of this store's
    // frozen layers. That layer and its ancestors must never change: deleting
    // a snapshot on that path, or the VM itself, is refused while they exist.
    struct LinkedClone {
        std::wstring id;    // Clone VM's unique id.
        std::wstring name;
        std::wstring disk;  // Clone's disk layer, relative to this folder.
        std::wstring layer; // This store's frozen layer it is built on.
    };
    // Only the clones whose disk still exists: a clone folder deleted by hand
    // never keeps blocking the source.
    std::vector<LinkedClone> LinkedClones() const;
    void RegisterClone(const LinkedClone& clone);
    void UnregisterClone(const std::wstring& id);
    VarsRestore Restore(std::uint32_t id);
    void Remove(std::uint32_t id);

private:
    // Copy of the variable store for snapshot `id` (file name; empty when
    // there is no store). Throws if it cannot be written.
    std::wstring CopyVars(std::uint32_t id, const VarsCopier& copier) const;
    void RemoveFile(const std::wstring& file) const;
    std::filesystem::path PathOf(const std::wstring& file) const { return directory_ / file; }
    std::filesystem::path MetadataPath() const;
    std::wstring NewLayerName();
    // Snapshot whose layer is the nearest ancestor of `layer` (0: none).
    // Parent of `layer` if it is in this folder, else empty.
    std::wstring OwnParent(const std::wstring& layer) const;
    std::uint32_t SnapshotAbove(const std::wstring& layer) const;
    // Layers in use: the current one, the snapshots' and all their ancestors.
    std::vector<std::wstring> LiveLayers() const;
    std::vector<std::wstring> ChildrenOf(const std::wstring& layer) const;
    void Load();
    void Save() const;
    void ComputeParents();
    // Throws if a VM has the current disk open.
    void RequireStopped() const;

    std::filesystem::path base_;
    std::filesystem::path vars_; // The VM's vars.fd (empty: not handled).
    std::filesystem::path directory_;
    std::wstring baseName_;
    std::wstring current_; // Empty: the base image.
    std::uint32_t next_ = 1;
    std::uint32_t nextLayer_ = 1;
    std::vector<Snapshot> snapshots_;
    std::vector<LinkedClone> clones_;
};

} // namespace virtualiseur::whp
