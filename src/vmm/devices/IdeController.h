#pragma once

#include "../core/Bus.h"
#include "../core/GuestMemory.h"
#include "Pci.h"

#include "Iso9660Image.h"
#include "VirtualDisk.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace vmm {

// PIIX3 IDE function (8086:7010) in legacy mode: primary channel at
// 0x1F0/0x3F6 (IRQ 14), secondary at 0x170/0x376 (IRQ 15), and a bus-master
// DMA engine in BAR4. Each channel hosts one master device: an ATA disk
// (LBA28/LBA48, PIO and multiword DMA) or an ATAPI CD-ROM (PIO and DMA).
class IdeController final : public PciFunction, public IoDevice {
public:
    static constexpr std::uint16_t kBusMasterBase = 0xC000;

    IdeController(const GuestMemory& memory, InterruptSink& sink, IoBus& ioBus);
    ~IdeController() override;
    IdeController(const IdeController&) = delete;
    IdeController& operator=(const IdeController&) = delete;

    // The lock that guards this controller (the VM-wide lock). Once set,
    // CD-ROM reads in DMA mode run on a read thread, which takes it to finish
    // the transfer (bus master, IRQ): the vCPU does not wait for the host
    // file. PIO reads (firmware, boot loaders) stay synchronous.
    void SetLock(DeviceLock& lock) noexcept { lock_ = &lock; }

    void AttachDisk(std::uint32_t channel, virtualiseur::whp::VirtualDisk* disk);
    // `main`: the drive the host changes discs in (eject, insert, lock state
    // below). A second drive (virtio-win drivers on the primary channel)
    // keeps its disc for the whole session.
    void AttachCdrom(std::uint32_t channel, virtualiseur::whp::Iso9660Image* image, bool main = true);
    bool CdromEjected() const noexcept;
    bool HasCdrom() const noexcept;
    // The guest has locked the disc in the drive (Linux does it while the
    // disc is mounted): replacing it from the host leaves a stale mount.
    bool CdromLocked() const noexcept;
    // A channel without any drive reads as a floating bus (0xFF, the
    // default, which Linux expects), or as 0x00 like QEMU's IDE (UEFI: the
    // EDK2 ATA driver otherwise waits 35 s per empty channel for BSY to clear).
    void SetEmptyChannelReadsZero(bool zero) noexcept { emptyChannelZero_ = zero; }
    // Host-side media change (VM-wide lock held): inserts `image`, or ejects
    // the disc when it is nullptr. The guest is told through a unit attention
    // and a media event, as with a real drive.
    void ChangeCdromMedia(virtualiseur::whp::Iso9660Image* image);

    std::uint32_t IoRead(std::uint16_t port, std::uint8_t size) override;
    void IoWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;

private:
    std::uint32_t EmptyChannelValue(std::uint8_t size) const noexcept
    {
        if (emptyChannelZero_) return 0;
        return size == 4 ? 0xFFFFFFFFu : (size == 2 ? 0xFFFFu : 0xFFu);
    }
    bool emptyChannelZero_ = false;

    enum class Kind : std::uint8_t { None, Disk, Cdrom };
    enum class Transfer : std::uint8_t { None, PioIn, PioOut, DmaIn, DmaOut, Packet, AtapiPioIn, AtapiDmaIn };

    struct Channel {
        Kind kind = Kind::None;
        virtualiseur::whp::VirtualDisk* disk = nullptr;
        virtualiseur::whp::Iso9660Image* iso = nullptr;
        std::uint8_t irq = 14;

        // Task file (current and "previous" values for LBA48).
        std::uint8_t feature = 0, nsector = 0, lbaLow = 0, lbaMid = 0, lbaHigh = 0;
        std::uint8_t hobFeature = 0, hobNsector = 0, hobLbaLow = 0, hobLbaMid = 0, hobLbaHigh = 0;
        std::uint8_t select = 0xA0;
        std::uint8_t status = 0;
        std::uint8_t error = 0;
        std::uint8_t control = 0;

        Transfer transfer = Transfer::None;
        std::vector<std::uint8_t> buffer;
        std::size_t position = 0;
        std::size_t end = 0;
        std::uint64_t lba = 0;
        std::uint32_t sectorsRemaining = 0;
        bool lba48 = false;

        // ATAPI.
        std::array<std::uint8_t, 12> packet{};
        std::uint16_t byteCountLimit = 0;
        std::uint8_t senseKey = 0;
        std::uint8_t asc = 0;
        bool ejected = false;
        std::uint8_t mediaEvent = 0;  // Pending GET EVENT STATUS media event (2 new, 3 removed).
        bool unitAttention = false;   // Next command fails with "medium may have changed".
        bool locked = false;          // PREVENT ALLOW MEDIUM REMOVAL: the guest uses the disc (mounted).

        // Bus master registers.
        std::uint8_t bmCommand = 0;
        std::uint8_t bmStatus = 0;
        std::uint32_t bmPrd = 0;

        bool irqLine = false;
    };

    std::uint32_t ChannelRead(Channel& channel, std::uint32_t reg, std::uint8_t size);
    void ChannelWrite(Channel& channel, std::uint32_t reg, std::uint8_t size, std::uint32_t value);
    void ControlWrite(Channel& channel, std::uint8_t value);
    void BusMasterWrite(std::uint32_t offset, std::uint8_t value);
    std::uint8_t BusMasterRead(std::uint32_t offset) const;

    void SetSignature(Channel& channel);
    void RaiseIrq(Channel& channel);
    void LowerIrq(Channel& channel);
    void Abort(Channel& channel, std::uint8_t error = 0x04);
    void Complete(Channel& channel);

    void ExecuteAta(Channel& channel, std::uint8_t command);
    void ExecuteAtapiCommand(Channel& channel, std::uint8_t command);
    void BuildIdentify(Channel& channel);
    void BuildIdentifyPacket(Channel& channel);
    std::uint64_t TaskFileLba(const Channel& channel, bool lba48) const;
    std::uint32_t TaskFileCount(const Channel& channel, bool lba48) const;
    void SetTaskFileLba(Channel& channel, std::uint64_t lba);
    void LoadNextReadSector(Channel& channel);
    void FinishPioSector(Channel& channel);
    void TryStartDma(Channel& channel);

    void ExecutePacket(Channel& channel);
    void AtapiCheckCondition(Channel& channel, std::uint8_t key, std::uint8_t asc);
    // A DMA packet command that ends in error: the bus master stops with its
    // error and interrupt bits (Linux's ata_bmdma ignores an IRQ without the
    // latter: "lost interrupt", then a 30 s timeout), then CHECK CONDITION.
    void AtapiDmaCheckCondition(Channel& channel, std::uint8_t key, std::uint8_t asc);
    void AtapiStartPioPhase(Channel& channel);
    void AtapiReply(Channel& channel, std::vector<std::uint8_t> data, std::size_t allocationLength);

    bool DmaTransfer(Channel& channel, std::uint8_t* data, std::size_t length, bool toGuest);

    // Asynchronous CD-ROM reads (DMA). One read at a time: one drive.
    struct ReadJob {
        std::size_t channel = 0;
        virtualiseur::whp::Iso9660Image* iso = nullptr;
        std::uint32_t lba = 0;
        std::uint32_t count = 0;
        std::uint64_t generation = 0;
    };
    void ReadThread(std::stop_token stop);
    // A media change or a channel reset: a read in progress is dropped, and
    // (media change) its image is no longer read once this returns. True if
    // the channel had one (its command then still needs an answer).
    bool CancelRead(std::size_t channel);
    DeviceLock* lock_ = nullptr;
    std::mutex readMutex_;
    std::condition_variable readWake_;
    std::condition_variable readIdle_;
    std::optional<ReadJob> job_;
    std::atomic_bool jobPosted_ = false; // A job waits (cheap check for the active wait).

    bool reading_ = false;
    std::size_t readingChannel_ = 0;
    bool stopping_ = false;
    std::array<std::uint64_t, 2> generation_{};
    std::jthread reader_;

    const GuestMemory& memory_;
    InterruptSink& sink_;
    std::array<Channel, 2> channels_{};
    std::size_t mainCdrom_ = 1; // AttachCdrom(..., main = true).
};

} // namespace vmm
