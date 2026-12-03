#include "Vm.h"

#include "boot/BootSources.h"
#include "core/Log.h"
#include "core/Vram.h"
#include "devices/AcpiPm.h"
#include "devices/BochsDisplay.h"
#include "devices/Hpet.h"
#include "devices/IdeController.h"
#include "devices/IoApic.h"
#include "devices/LegacyDevices.h"
#include "devices/Pci.h"
#include "devices/Ps2Controller.h"
#include "devices/VirtioBlk.h"
#include "devices/VirtioRng.h"
#include "devices/VirtioNet.h"
#include "devices/VirtioSound.h"
#include "devices/Virtio9p.h"
#include "core/Thumbnail.h"
#include "DiskSnapshots.h"
#include "VmSettingsFile.h"
#include "firmware/AcpiTables.h"
#include "firmware/FwCfg.h"
#include "firmware/Pflash.h"
#include "firmware/UefiBoot.h"
#include "net/BridgeNetworkBackend.h"
#include "net/InternalNetworkBackend.h"
#include "net/SlirpNetworkBackend.h"

#include <WinHvEmulation.h>
#include <powrprof.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <stdexcept>

namespace vmm {
namespace {

std::vector<std::uint8_t> ReadHostFile(const std::filesystem::path& path)
{
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) throw std::runtime_error("Impossible d'ouvrir " + path.string());
    const auto size = static_cast<std::size_t>(input.tellg());
    std::vector<std::uint8_t> data(size);
    input.seekg(0);
    input.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(size));
    if (!input) throw std::runtime_error("Lecture incomplète de " + path.string());
    return data;
}

bool HasArgument(const std::string& commandLine, const std::string& name)
{
    std::istringstream words(commandLine);
    std::string word;
    while (words >> word) {
        if (word == name || word.rfind(name + "=", 0) == 0) return true;
    }
    return false;
}

void AppendArgument(std::string& commandLine, const std::string& argument)
{
    if (!commandLine.empty()) commandLine.push_back(' ');
    commandLine += argument;
}

// virtio PCI functions: slot, INTx line (GSI) used only without MSI-X.
// Each slot gets I/O BAR0 at 0xC000 + slot * 0x100 and MMIO BAR1 at
// kVirtioMmioBase + slot * 64 KiB, inside the PCI root window (_CRS).
constexpr std::uint8_t kVirtioNetSlot = 3;
constexpr std::uint8_t kVirtioBlkSlot = 4;
// The CD-ROM: IDE secondary channel, master (also its bootorder path).
constexpr std::uint32_t kCdromChannel = 1;
constexpr std::uint32_t kCdromUnit = 0;
constexpr std::uint8_t kVirtioGpuSlot = 5;
constexpr std::uint8_t kVirtioTabletSlot = 6;
constexpr std::uint8_t kVirtioSerialSlot = 7;
constexpr std::uint8_t kVirtioSoundSlot = 8;
constexpr std::uint8_t kQemuAgentSlot = 9;
constexpr std::uint8_t kShareSlot = 10;     // 10, 11, 12: one virtio-9p card per shared folder.
constexpr std::uint8_t kVirtioRngSlot = 13;
constexpr std::uint32_t kVirtioNetGsi = 11;
constexpr std::uint32_t kVirtioBlkGsi = 10;
constexpr std::uint32_t kVirtioGpuGsi = 16;
constexpr std::uint32_t kVirtioTabletGsi = 17;
constexpr std::uint32_t kVirtioSerialGsi = 18;
constexpr std::uint32_t kVirtioSoundGsi = 19;
constexpr std::uint32_t kQemuAgentGsi = 20;
constexpr std::uint32_t kShareGsi = 21;      // 21, 22, 23.
constexpr std::uint32_t kVirtioRngGsi = 5;   // Free ISA line; the guest driver uses MSI-X anyway.
constexpr std::uint32_t kVirtioMmioBase = 0xFE000000;

std::string PathUtf8(const std::filesystem::path& path)
{
    const auto text = path.u8string();
    return std::string(text.begin(), text.end());
}

std::wstring WidenUtf8(const std::string& text)
{
    if (text.empty()) return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), length);
    return result;
}

// PCI host bridge and ISA bridge identities (i440FX / PIIX3).
class SimplePciFunction final : public PciFunction {
public:
    using PciFunction::PciFunction;
};

} // namespace

Vm::Vm(const VmConfig& config, SerialOutput serialOutput)
    : config_(config), serialOutput_(std::move(serialOutput))
{
    if (config_.cpus == 0 || config_.cpus > 64) throw std::invalid_argument("Nombre de vCPU invalide (1-64).");

    const auto capabilities = virtualiseur::whp::QueryHostCapabilities();
    if (FAILED(capabilities.status) || !capabilities.hypervisorPresent) {
        throw std::runtime_error("Windows Hypervisor Platform n'est pas disponible. Active la fonctionnalité "
                                 "« Plateforme de l'hyperviseur Windows » puis redémarre Windows.");
    }

    const bool uefi = config_.firmware == Firmware::Uefi;
    partition_ = std::make_unique<virtualiseur::whp::Partition>(config_.cpus, true, config_.hyperv, uefi);
    if (uefi && !partition_->MsrExitsEnabled()) {
        VMM_WARN("Firmware UEFI : sorties sur MSR inconnus indisponibles (les accès donneront #GP dans l'invité).");
    }
    if (config_.hyperv) {
        const auto features = partition_->SyntheticFeatures();
        if (features.AsUINT64 == 0) {
            VMM_WARN("Enlightenments Hyper-V indisponibles sur cet hôte : l'invité étalonnera ses horloges.");
        } else {
            VMM_INFO("Enlightenments Hyper-V : page TSC %s, fréquences %s, timers synthétiques %s.",
                     features.AccessPartitionReferenceTsc ? "oui" : "non",
                     features.AccessFrequencyRegs ? "oui" : "non",
                     features.DirectSyntheticTimers && features.AccessSyntheticTimerRegs ? "directs" : "non");
        }
    }

    // Doorbells: try one on an unused address of the PCI hole.
    if (HANDLE probe = CreateEventW(nullptr, FALSE, FALSE, nullptr)) {
        if (void* doorbell = partition_->CreateDoorbell(kVirtioMmioBase - 0x1000, probe)) {
            partition_->DeleteDoorbell(doorbell);
            doorbells_ = true;
        }
        CloseHandle(probe);
    }
    if (doorbells_) {
        VMM_INFO("Notifications virtio : doorbells WHP (sans sortie VM).");
    } else {
        VMM_INFO("Notifications virtio : sorties d'E/S (doorbells WHP indisponibles, 0x%08lx).",
                 static_cast<unsigned long>(partition_->LastDoorbellError()));
    }

    std::uint64_t framebufferBytes = 0;
    if (config_.display == DisplayMode::Graphics) {
        config_.width = std::clamp<std::uint32_t>(config_.width, 640, 3840) & ~7u;
        config_.height = std::clamp<std::uint32_t>(config_.height, 480, 2160);
    }
    // UEFI: no boot framebuffer (the screen is virtio-gpu, through OVMF's
    // GOP driver), so the PCI window OVMF assigns BARs in stays free.
    if (config_.display == DisplayMode::Graphics && !uefi) {
        FramebufferInfo info;
        info.base = layout::kFramebufferBase;
        info.width = config_.width;
        info.height = config_.height;
        info.stride = config_.width * 4;
        framebufferBytes = static_cast<std::uint64_t>(info.stride) * info.height;
        framebuffer_ = info;
    }
    memory_ = std::make_unique<GuestMemory>(*partition_, config_.memoryMiB * 1024 * 1024, framebufferBytes);

    if (!config_.disk.empty()) {
        if (std::filesystem::exists(config_.disk)) {
            // With snapshots, the VM writes to the current layer over the base image.
            const auto current = virtualiseur::whp::SnapshotStore::CurrentDisk(config_.disk);
            disk_.emplace(virtualiseur::whp::VirtualDisk::Open(current));
            if (disk_->LayerCount() != 0) {
                // Chain length counts the layers down to the raw image (a linked
                // clone's chain continues into its source's folder).
                VMM_INFO("Disque en couches : couche active %s, %zu couche(s) au-dessus de l'image brute.",
                         PathUtf8(current.filename()).c_str(), disk_->LayerCount());
            }
        } else {
            if (config_.diskSizeMiB == 0) throw std::runtime_error("Le disque n'existe pas et aucune taille n'est indiquée.");
            disk_.emplace(virtualiseur::whp::VirtualDisk::CreateSparse(config_.disk, config_.diskSizeMiB * 1024 * 1024));
            VMM_INFO("Disque sparse créé: %s (%llu MiB).", config_.disk.string().c_str(),
                     static_cast<unsigned long long>(config_.diskSizeMiB));
        }
    }
    if (!config_.iso.empty()) {
        std::error_code error;
        if (std::filesystem::exists(config_.iso, error)) {
            iso_ = std::make_unique<virtualiseur::whp::Iso9660Image>(config_.iso);
        } else {
            // Moved, deleted, on a drive that is not plugged in: the machine
            // starts with an empty drive rather than not at all.
            VMM_WARN("CD-ROM : image %s introuvable, lecteur vide. Insère une image depuis Périphériques → Lecteur optique.",
                     PathUtf8(config_.iso).c_str());
            config_.iso.clear();
            SaveHotSettings();
        }
    }

    if (!config_.iso2.empty()) {
        std::error_code error;
        if (std::filesystem::exists(config_.iso2, error)) {
            iso2_ = std::make_unique<virtualiseur::whp::Iso9660Image>(config_.iso2);
        } else {
            VMM_WARN("Second lecteur CD : image %s introuvable, lecteur absent.", PathUtf8(config_.iso2).c_str());
        }
    }

    BuildDevices();
    LoadBootImage();
}

Vm::~Vm()
{
    if (powerNotify_ != nullptr) PowerUnregisterSuspendResumeNotification(powerNotify_);
    RequestStop(exitReason_.load());
    {
        const std::lock_guard lock(pauseMutex_);
        paused_ = false;
    }
    pauseCondition_.notify_all();
    for (auto& thread : vcpus_) {
        if (thread.joinable()) thread.join();
    }
    // Stop device threads before the partition and guest memory go away;
    // notification threads first, they reach the network backend. Their
    // doorbells go with the partition.
    if (partition_) partition_->BeginTeardown();
    for (auto& function : pciFunctions_) function->Shutdown();
    agent_.reset();
    qemuAgent_.reset();
    network_.reset();
    pciFunctions_.clear();
    pit_.reset();
    // Delete the partition now, while the guest memory it maps still exists.
    if (partition_) {
        const HRESULT deleted = partition_->Destroy();
        if (FAILED(deleted)) VMM_WARN("Suppression de la partition WHP : HRESULT 0x%08lx.", static_cast<unsigned long>(deleted));
    }
}

void Vm::BuildDevices()
{
    InterruptSink* sink = nullptr;
    ioApic_ = std::make_unique<IoApic>(*partition_, (std::min<std::uint32_t>)(config_.cpus, 15));
    sink = ioApic_.get();
    mmioBus_.Register(layout::kIoApicBase, 0x1000, ioApic_.get());

    pic_ = std::make_unique<Pic8259Pair>();
    for (const std::uint16_t port : std::array<std::uint16_t, 6>{0x20, 0x21, 0xA0, 0xA1, 0x4D0, 0x4D1}) {
        ioBus_.Register(port, 1, pic_.get());
    }

    pit_ = std::make_unique<Pit8254>(deviceLock_, *sink);
    ioBus_.Register(0x40, 4, pit_.get());
    ioBus_.Register(0x61, 1, pit_.get());
    if (config_.hpet.value_or(!config_.hyperv)) {
        hpet_ = std::make_unique<Hpet>(*sink);
        mmioBus_.Register(kHpetBase, Hpet::kSize, hpet_.get(), &hpet_->Lock());
        VMM_INFO("HPET : compteur à 100 MHz, 3 comparateurs, en 0x%llx.", static_cast<unsigned long long>(kHpetBase));
    }

    rtc_ = std::make_unique<CmosRtc>(config_.memoryMiB * 1024 * 1024, config_.rtcLocalTime, deviceLock_, *sink);
    ioBus_.Register(0x70, 2, rtc_.get());

    uart_ = std::make_unique<Uart16550>(*sink, 4, [this](std::uint8_t value) {
        if (serialOutput_) serialOutput_(value);
        if (!config_.cdBootKey) return;
        // OVMF announces each boot option on the serial port:
        // BdsDxe: starting Boot0001 "UEFI ... DVD-ROM ..." from ...
        if (value != '\n') {
            if (firmwareLine_.size() < 512) firmwareLine_.push_back(static_cast<char>(value));
            return;
        }
        const bool cdBoot = firmwareLine_.find("BdsDxe: starting") != std::string::npos &&
                            firmwareLine_.find("DVD-ROM") != std::string::npos;
        firmwareLine_.clear();
        if (!cdBoot) return;
        config_.cdBootKey = false; // Once: the reboots that follow (CurrentConfig) start from the disk.
        VMM_INFO("Démarrage sur le CD : Espace pressée toutes les 500 ms pendant 5 s (« Press any key to boot from CD »).");
        cdBootKeys_ = std::jthread([this](std::stop_token stop) {
            for (int press = 0; press < 10 && !stop.stop_requested(); ++press) {
                for (int step = 0; step < 10 && !stop.stop_requested(); ++step) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
                KeyboardScanCode(0x39);
                KeyboardScanCode(0xB9);
            }
        });
    });
    ioBus_.Register(0x3F8, 8, uart_.get());

    ps2_ = std::make_unique<Ps2Controller>(*sink, [this] { Reset(); });
    ioBus_.Register(0x60, 1, ps2_.get());
    ioBus_.Register(0x64, 1, ps2_.get());

    acpi_ = std::make_unique<AcpiPm>(*sink, [this] {
        VMM_INFO("Le système invité s'est éteint (ACPI S5).");
        RequestStop(VmExit::PowerOff);
    });
    ioBus_.Register(AcpiPm::kBase, 12, acpi_.get());

    vga_ = std::make_unique<VgaRegisters>();
    ioBus_.Register(0x3B0, 0x30, vga_.get());

    post_ = std::make_unique<PostPort>();
    ioBus_.Register(0x80, 1, post_.get());
    ioBus_.Register(0xE9, 1, post_.get());

    pciBus_ = std::make_unique<PciBus>([this] { Reset(); });
    ioBus_.Register(0xCF8, 8, pciBus_.get());

    auto host = std::make_unique<SimplePciFunction>(std::uint16_t{0x8086}, std::uint16_t{0x1237}, std::uint8_t{0x06},
                                                    std::uint8_t{0x00}, std::uint8_t{0x00}, std::uint8_t{0x02});
    pciBus_->Add(0, 0, host.get());
    pciFunctions_.push_back(std::move(host));

    auto isa = std::make_unique<SimplePciFunction>(std::uint16_t{0x8086}, std::uint16_t{0x7000}, std::uint8_t{0x06},
                                                   std::uint8_t{0x01}, std::uint8_t{0x00}, std::uint8_t{0x00});
    isa->SetMultiFunction();
    pciBus_->Add(1, 0, isa.get());
    pciFunctions_.push_back(std::move(isa));

    auto ide = std::make_unique<IdeController>(*memory_, *sink, ioBus_);
    ide_ = ide.get();
    ide_->SetLock(deviceLock_); // Its ports use the VM-wide lock.
    pciBus_->Add(1, 1, ide.get());
    pciFunctions_.push_back(std::move(ide));
    if (disk_ && config_.diskBus == DiskBus::Ide) ide_->AttachDisk(0, &*disk_);
    // The CD-ROM drive is always there, empty or not, so a disc can be
    // inserted while the VM runs.
    ide_->AttachCdrom(kCdromChannel, iso_.get());
    if (iso2_) {
        if (disk_ && config_.diskBus == DiskBus::Ide) {
            VMM_WARN("Second lecteur CD ignoré : le disque IDE occupe le canal primaire.");
        } else {
            ide_->AttachCdrom(0, iso2_.get(), false); // Primary master; the host changes discs in the other.
            VMM_INFO("Second lecteur CD (maître primaire) : %s.", PathUtf8(config_.iso2.filename()).c_str());
        }
    }
    if (config_.firmware == Firmware::Uefi) ide_->SetEmptyChannelReadsZero(true);

    if (config_.firmware == Firmware::Uefi) {
        // OVMF reaches the ACPI PM timer through the PIIX4 PM function.
        auto pm = std::make_unique<Piix4PowerManagement>();
        pciBus_->Add(1, 3, pm.get());
        pciFunctions_.push_back(std::move(pm));
    }

    const auto placement = [this, sink](std::uint8_t slot, std::uint32_t gsi) {
        return VirtioPlacement{ioBus_, mmioBus_, *sink, static_cast<std::uint16_t>(0xC000 + slot * 0x100),
                               kVirtioMmioBase + slot * 0x10000u, gsi, doorbells_ ? partition_.get() : nullptr};
    };

    if (config_.network != NetworkMode::None) {
        auto net = std::make_unique<VirtioNet>(*memory_, placement(kVirtioNetSlot, kVirtioNetGsi),
            [this](std::span<const std::uint8_t> frame) { return network_ && network_->Send(frame); }, config_.mac);
        virtioNet_ = net.get();
        pciBus_->Add(kVirtioNetSlot, 0, net.get());
        pciFunctions_.push_back(std::move(net));
        GuestPort receive{
            [this](std::span<const std::uint8_t> frame) {
                const DeviceGuard guard(virtioNet_->Lock());
                virtioNet_->Receive(frame);
            },
            [this] {
                const DeviceGuard guard(virtioNet_->Lock());
                virtioNet_->FlushReceived();
            }};
        // A backend that cannot start leaves the card in place, cable unplugged.
        try {
            switch (config_.network) {
            case NetworkMode::Nat:
            case NetworkMode::HostOnly:
#ifdef VIRTUALISEUR_NO_SLIRP
                VMM_WARN("Réseau NAT indisponible : ce binaire a été compilé sans libslirp.");
#else
                network_ = std::make_unique<SlirpNetworkBackend>(receive, config_.network == NetworkMode::HostOnly,
                                                                 config_.portForwards);
#endif
                break;
            case NetworkMode::Bridged:
                network_ = std::make_unique<BridgeNetworkBackend>(receive, config_.bridgeAdapter, config_.mac);
                break;
            case NetworkMode::Internal:
                network_ = std::make_unique<InternalNetworkBackend>(receive, config_.internalNetwork, config_.mac);
                break;
            default:
                VMM_INFO("Carte réseau %s : câble débranché.", FormatMac(config_.mac).c_str());
                break;
            }
        } catch (const std::exception& error) {
            VMM_WARN("Réseau indisponible (%s) : la carte réseau reste débranchée.", error.what());
            network_.reset();
        }
        virtioNet_->SetLinkUp(network_ != nullptr && config_.cableConnected);
        if (network_ && !config_.cableConnected) VMM_INFO("Carte réseau : câble débranché.");
    }
    if (disk_ && config_.diskBus == DiskBus::Virtio) {
        auto blk = std::make_unique<VirtioBlk>(*memory_, placement(kVirtioBlkSlot, kVirtioBlkGsi), *disk_);
        virtioBlk_ = blk.get();
        pciBus_->Add(kVirtioBlkSlot, 0, blk.get());
        pciFunctions_.push_back(std::move(blk));
    }

    // UEFI: no boot framebuffer behind BAR 2; OVMF's VirtioGpuDxe (GOP) and
    // then Linux drive the card from the first frame.
    const bool uefi = config_.firmware == Firmware::Uefi;
    if (config_.display == DisplayMode::Graphics && config_.virtioGpu && (framebuffer_ || uefi)) {
        if (uefi) {
            // virtio-vga: the firmware, GRUB and Linux efifb/simpledrm draw
            // in a linear framebuffer (video RAM, BAR 0) until virtio_gpu.
            // At least 16 MiB (QEMU's default), more for a large screen.
            std::uint32_t vramBytes = 16u << 20;
            while (vramBytes < static_cast<std::uint64_t>(config_.width) * config_.height * 4 && vramBytes < (256u << 20)) {
                vramBytes <<= 1;
            }
            vram_ = std::make_unique<Vram>(*partition_, vramBytes);
            bochs_ = std::make_unique<BochsDisplay>(vramBytes, config_.width, config_.height, *vga_, deviceLock_);
            ioBus_.Register(0x1CE, 3, bochs_.get(), &deviceLock_); // Index/data ports (0x1D0: older alias).
        }
        auto gpu = std::make_unique<VirtioGpu>(*memory_, placement(kVirtioGpuSlot, kVirtioGpuGsi), config_.width,
                                               config_.height, framebuffer_ ? framebuffer_->base : 0,
                                               framebuffer_ ? memory_->FramebufferBytes() : 0, config_.gpu3d,
                                               vram_.get(), bochs_.get());
        virtioGpu_ = gpu.get();
        virtioGpu_->SetShareAllowed(config_.gpuShare);
        pciBus_->Add(kVirtioGpuSlot, 0, gpu.get());
        pciFunctions_.push_back(std::move(gpu));
    }
    if (config_.display == DisplayMode::Graphics && config_.tablet) {
        auto tablet = std::make_unique<VirtioTablet>(*memory_, placement(kVirtioTabletSlot, kVirtioTabletGsi));
        tablet_ = tablet.get();
        pciBus_->Add(kVirtioTabletSlot, 0, tablet.get());
        pciFunctions_.push_back(std::move(tablet));
    }

    if (config_.display != DisplayMode::None) {
        // spice-vdagent port: clipboard sharing and file transfer.
        agent_ = std::make_unique<GuestAgent>();
        auto* agent = agent_.get();
        auto serial = std::make_unique<VirtioSerial>(
            *memory_, placement(kVirtioSerialSlot, kVirtioSerialGsi), GuestAgent::kPortName,
            [agent](std::span<const std::uint8_t> data) { agent->OnBytes(data); },
            [agent](bool open) { agent->OnOpen(open); });
        agent->Attach(serial.get());
        pciBus_->Add(kVirtioSerialSlot, 0, serial.get());
        pciFunctions_.push_back(std::move(serial));
    }

    {
        // qemu-guest-agent port: keeps the guest clock on the host's.
        qemuAgent_ = std::make_unique<QemuGuestAgent>();
        auto* agent = qemuAgent_.get();
        auto serial = std::make_unique<VirtioSerial>(
            *memory_, placement(kQemuAgentSlot, kQemuAgentGsi), QemuGuestAgent::kPortName,
            [agent](std::span<const std::uint8_t> data) { agent->OnBytes(data); },
            [agent](bool open) { agent->OnOpen(open); });
        agent->Attach(serial.get());
        pciBus_->Add(kQemuAgentSlot, 0, serial.get());
        pciFunctions_.push_back(std::move(serial));
    }

    if (config_.audio) {
        try {
            auto sound = std::make_unique<VirtioSound>(*memory_, placement(kVirtioSoundSlot, kVirtioSoundGsi),
                                                       L"Virtualiseur — " + WidenUtf8(config_.name), config_.microphone);
            sound_ = sound.get();
            pciBus_->Add(kVirtioSoundSlot, 0, sound.get());
            pciFunctions_.push_back(std::move(sound));
        } catch (const std::exception& error) {
            VMM_WARN("Carte son désactivée : %s", error.what());
        }
    }

    {
        // Entropy for the guest from its first boot (Windows system RNG).
        auto rng = std::make_unique<VirtioRng>(*memory_, placement(kVirtioRngSlot, kVirtioRngGsi));
        virtioRng_ = rng.get();
        pciBus_->Add(kVirtioRngSlot, 0, rng.get());
        pciFunctions_.push_back(std::move(rng));
    }

    std::vector<PciInterruptRoute> shareRoutes;
    std::vector<std::string> shareTags;
    for (std::size_t index = 0; index < config_.shares.size(); ++index) {
        const auto& share = config_.shares[index];
        if (index >= kMaxShares) {
            VMM_WARN("Dossier partagé « %s » ignoré : %zu au plus.", share.tag.c_str(), kMaxShares);
            continue;
        }
        const auto slot = static_cast<std::uint8_t>(kShareSlot + index);
        const auto gsi = static_cast<std::uint32_t>(kShareGsi + index);
        try {
            auto device = std::make_unique<Virtio9p>(*memory_, placement(slot, gsi), share.tag, share.path, share.readOnly);
            VMM_INFO("Dossier partagé « %s »%s : %s. Monté sur /mnt/%s par les outils invité ou qemu-guest-agent, ou à la main : mount -t 9p -o trans=virtio,version=9p2000.L,msize=524288 %s <dossier>",
                     share.tag.c_str(), share.readOnly ? " (lecture seule)" : "", PathUtf8(share.path).c_str(), share.tag.c_str(), share.tag.c_str());
            shares_.push_back(device.get());
            pciBus_->Add(slot, 0, device.get());
            pciFunctions_.push_back(std::move(device));
            shareRoutes.push_back({slot, static_cast<std::uint8_t>(gsi)});
            shareTags.push_back(share.tag);
        } catch (const std::exception& error) {
            VMM_WARN("Dossier partagé « %s » (%s) indisponible : %s.", share.tag.c_str(), PathUtf8(share.path).c_str(), error.what());
        }
    }

    AcpiConfig acpi;
    acpi.cpuCount = config_.cpus;
    acpi.pciMmioStart = static_cast<std::uint32_t>(memory_->LowRamEnd());
    if (config_.firmware == Firmware::Uefi) {
        // Exactly the 32-bit aperture OVMF assigns BARs from on a PIIX
        // machine (PlatformMemMapInitialization): from the end of low RAM,
        // 2 GiB at least, up to 0xFC000000 (excluded). Nothing outside it
        // for Windows to rebalance into: RAM below, firmware and APICs above.
        acpi.pciMmioStart = (std::max)(acpi.pciMmioStart, 0x80000000u);
        acpi.pciMmioEnd = 0xFBFFFFFF;
    }
    acpi.hpet = hpet_ != nullptr;
    acpi.bochsPorts = bochs_ != nullptr;
    acpi.debugPort = config_.firmware == Firmware::Uefi && config_.uefiDebug;
    acpi.pciRoutes = {{kVirtioNetSlot, static_cast<std::uint8_t>(kVirtioNetGsi)},
                      {kVirtioBlkSlot, static_cast<std::uint8_t>(kVirtioBlkGsi)},
                      {kVirtioGpuSlot, static_cast<std::uint8_t>(kVirtioGpuGsi)},
                      {kVirtioTabletSlot, static_cast<std::uint8_t>(kVirtioTabletGsi)},
                      {kVirtioSerialSlot, static_cast<std::uint8_t>(kVirtioSerialGsi)},
                      {kVirtioSoundSlot, static_cast<std::uint8_t>(kVirtioSoundGsi)},
                      {kQemuAgentSlot, static_cast<std::uint8_t>(kQemuAgentGsi)},
                      {kVirtioRngSlot, static_cast<std::uint8_t>(kVirtioRngGsi)}};
    acpi.pciRoutes.insert(acpi.pciRoutes.end(), shareRoutes.begin(), shareRoutes.end());
    // qemu-guest-agent mounts them in the guest on /mnt/<tag> when it connects.
    if (qemuAgent_) qemuAgent_->SetShares(std::move(shareTags));
    if (config_.firmware == Firmware::Uefi) {
        // ACPI tables reach OVMF through fw_cfg "etc/table-loader" (B2);
        // until then OVMF installs its own built-in tables.
        SetupFirmware(acpi);
        return;
    }
    const auto rsdp = BuildAcpiTables(*memory_, acpi);
    (void)rsdp;
}

void Vm::SetupFirmware(const AcpiConfig& acpi)
{
    if (config_.uefiCode.empty()) config_.uefiCode = ShippedFile(std::filesystem::path(L"firmware") / L"OVMF_CODE_4M.fd");
    if (!std::filesystem::exists(config_.uefiCode)) {
        throw std::runtime_error("Firmware UEFI introuvable : " + PathUtf8(config_.uefiCode) +
                                 ". Il est livré avec Virtualiseur (dossier firmware) ; depuis les sources, lance build.ps1 "
                                 "(tools\\fetch-ovmf.ps1 le télécharge dans dist\\firmware).");
    }
    if (config_.uefiVars.empty()) {
        const auto folder = config_.disk.empty() ? std::filesystem::current_path() : config_.disk.parent_path();
        config_.uefiVars = folder / L"vars.fd";
    }
    if (!std::filesystem::exists(config_.uefiVars)) {
        // First UEFI start: a fresh variable store from the template.
        const auto model = config_.uefiCode.parent_path() / L"OVMF_VARS_4M.fd";
        std::error_code error;
        if (!std::filesystem::copy_file(model, config_.uefiVars, error)) {
            throw std::runtime_error("Firmware UEFI : création de " + PathUtf8(config_.uefiVars) + " depuis " + PathUtf8(model) +
                                     " impossible (" + error.message() + ").");
        }
        VMM_INFO("Firmware UEFI : magasin de variables neuf %s.", PathUtf8(config_.uefiVars).c_str());
    }

    flash_ = std::make_unique<FirmwareFlash>(*partition_, config_.uefiCode, config_.uefiVars);
    mmioBus_.Register(flash_->Base(), flash_->Size(), flash_.get(), &flash_->Lock());

    auto uuid = config_.uuid;
    if (std::all_of(uuid.begin(), uuid.end(), [](std::uint8_t value) { return value == 0; })) {
        // Stable per VM name (FNV-1a), version 4 / variant 1 bits set.
        std::uint64_t hash = 0xcbf29ce484222325ull;
        for (int round = 0; round < 2; ++round) {
            for (const char character : config_.name) hash = (hash ^ static_cast<std::uint8_t>(character)) * 0x100000001b3ull;
            for (int byte = 0; byte < 8; ++byte) uuid[static_cast<std::size_t>(round * 8 + byte)] = static_cast<std::uint8_t>(hash >> (byte * 8));
        }
        uuid[6] = static_cast<std::uint8_t>((uuid[6] & 0x0F) | 0x40);
        uuid[8] = static_cast<std::uint8_t>((uuid[8] & 0x3F) | 0x80);
    }
    fwCfg_ = std::make_unique<FwCfg>(*memory_);
    // Boot order for OVMF (QemuBootOrderLib): the disk (virtio-blk or IDE
    // primary master), the CD-ROM (the channel it is really attached to);
    // CD first when asked, or when there is no disk.
    std::vector<std::string> bootOrder;
    std::string diskPath;
    if (disk_) diskPath = config_.diskBus == DiskBus::Virtio ? OfwVirtioBlkPath(kVirtioBlkSlot) : OfwIdePath(0, 0);
    const auto cdromPath = OfwIdePath(kCdromChannel, kCdromUnit);
    // An empty drive goes last: after the installer's ISO is ejected, the
    // disk (and its NVRAM boot entries) comes first at the next start.
    if ((config_.boot == BootDevice::Cdrom && iso_) || diskPath.empty()) {
        bootOrder = {cdromPath};
        if (!diskPath.empty()) bootOrder.push_back(diskPath);
    } else {
        bootOrder = {diskPath, cdromPath};
    }
    std::string orderText;
    for (const auto& path : bootOrder) orderText += (orderText.empty() ? "" : ", ") + path;
    VMM_INFO("Firmware UEFI : ordre de démarrage %s.", orderText.c_str());
    ConfigureFwCfg(*fwCfg_, *memory_, config_.cpus, uuid, BuildAcpiTableSet(acpi), bootOrder);
    ioBus_.Register(FwCfg::kSelectorPort, 2, fwCfg_.get());
    ioBus_.Register(FwCfg::kDmaPort, 8, fwCfg_.get());
    if (config_.uefiDebug) {
        debugPort_ = std::make_unique<FirmwareDebugPort>();
        ioBus_.Register(FirmwareDebugPort::kPort, 1, debugPort_.get());
        VMM_INFO("Firmware UEFI : journal de débogage d'OVMF activé (port 0x402).");
    }
}

void Vm::LoadBootImage()
{
    if (config_.firmware == Firmware::Uefi) {
        // The firmware starts at its reset vector and boots what it finds.
        if (!config_.preseed.empty() || !config_.kernel.empty()) {
            VMM_WARN("Firmware UEFI : preseed et noyau direct ne s'appliquent qu'au démarrage Linux direct (ignorés).");
        }
        SetupFirmwareResetCpu(*partition_, 0);
        for (std::uint32_t index = 1; index < config_.cpus; ++index) ParkApplicationProcessor(*partition_, index);
        bootDescription_ = "firmware UEFI (OVMF)";
        VMM_INFO("Démarrage: %s, vecteur de reset 0xFFFFFFF0.", bootDescription_.c_str());
        return;
    }
    std::optional<BootSelection> selection;
    const bool kernelGiven = !config_.kernel.empty();
    auto boot = config_.boot;
    if (boot == BootDevice::Auto) boot = kernelGiven ? BootDevice::Kernel : BootDevice::Auto;

    if (boot == BootDevice::Kernel) {
        BootSelection direct;
        direct.image.kernel = ReadHostFile(config_.kernel);
        if (!config_.initrd.empty()) direct.image.initrd = ReadHostFile(config_.initrd);
        direct.description = "noyau " + config_.kernel.filename().string();
        selection = std::move(direct);
    }
    if (!selection && (boot == BootDevice::Disk || boot == BootDevice::Auto) && disk_) {
        selection = FindDiskBoot(*disk_);
        if (!selection && boot == BootDevice::Disk) {
            throw std::runtime_error("Aucun système Linux amorçable (ext2/3/4 avec /boot) n'a été trouvé sur le disque.");
        }
    }
    bool fromIso = false;
    bool debianInstaller = false;
    if (!selection && (boot == BootDevice::Cdrom || boot == BootDevice::Auto) && iso_) {
        fromIso = true;
        selection = FindIsoBoot(*iso_, config_.graphicalInstaller);
        if (!selection) {
            throw std::runtime_error("L'ISO ne contient pas de noyau/initrd Linux reconnu (Debian, Ubuntu, Fedora, Arch...).");
        }
        std::vector<std::uint8_t> preseed;
        if (!config_.preseed.empty()) {
            preseed = ReadHostFile(config_.preseed);
            AppendArgument(selection->image.commandLine, "auto=true priority=critical");
            VMM_INFO("Installation automatique: %s injecté comme /preseed.cfg.", config_.preseed.string().c_str());
        }
        debianInstaller = selection->description.rfind("installateur Debian", 0) == 0;
        if (config_.guestTools && debianInstaller) {
            // Guest tools: once the installation is done, the installer runs
            // the very install.sh of the guest tools CD in the new system
            // (in-target, a chroot: services enabled for the first boot) —
            // the same tools as any other distribution. The installer loads
            // /preseed.cfg from its initrd on its own; without "auto=true" it
            // asks the usual questions. Without network the packages are
            // skipped and the installation goes on.
            const std::string existing(preseed.begin(), preseed.end());
            if (existing.find("preseed/late_command") != std::string::npos) {
                VMM_WARN("Le preseed définit déjà preseed/late_command : les outils invité n'y sont pas ajoutés.");
            } else {
                std::vector<std::uint8_t> installer;
                if (const auto tools = GuestToolsImage(); !tools.empty()) {
                    try {
                        installer = virtualiseur::whp::Iso9660Image(tools).ReadWholeFile("install.sh");
                    } catch (const std::exception& error) {
                        VMM_WARN("Outils invité : install.sh illisible dans %s (%s).", PathUtf8(tools).c_str(), error.what());
                    }
                }
                std::string line;
                if (!installer.empty()) {
                    AppendFileToInitrd(selection->image.initrd, "/virtualiseur-install.sh", installer);
                    line = "\n# Virtualiseur : outils invité (install.sh du CD des outils invité).\n"
                           "d-i preseed/late_command string cp /virtualiseur-install.sh /target/tmp/virtualiseur-install.sh; "
                           "in-target sh /tmp/virtualiseur-install.sh || true; rm -f /target/tmp/virtualiseur-install.sh\n";
                    VMM_INFO("Outils invité : install.sh du CD sera lancé à la fin de l'installation.");
                } else {
                    // CD missing next to the VMM: the agents alone.
                    line = "\n# Virtualiseur : agents invité.\n"
                           "d-i preseed/late_command string in-target apt-get install -y qemu-guest-agent || true; "
                           "if [ -d /target/usr/share/xsessions ] || [ -d /target/usr/share/wayland-sessions ]; then "
                           "in-target apt-get install -y spice-vdagent || true; fi\n";
                    VMM_INFO("Outils invité : qemu-guest-agent sera installé, et spice-vdagent avec le bureau.");
                }
                preseed.insert(preseed.end(), line.begin(), line.end());
            }
        }
        if (!preseed.empty()) AppendFileToInitrd(selection->image.initrd, "/preseed.cfg", preseed);
    }
    if (!selection) {
        throw std::runtime_error("Rien à démarrer: indique une ISO, un disque contenant Linux ou un noyau.");
    }

    std::string commandLine = config_.replaceCommandLine ? config_.commandLine : selection->image.commandLine;
    if (!config_.replaceCommandLine && !config_.commandLine.empty()) AppendArgument(commandLine, config_.commandLine);
    if (!HasArgument(commandLine, "console")) {
        if (debianInstaller && config_.display != DisplayMode::None) {
            // The Debian installer runs on the serial port as soon as one is
            // a console (whatever the order), out of the window's sight, and
            // offers there only the languages a serial terminal can show:
            // a preseeded fr_FR is then refused and the language asked. The
            // screen alone.
            AppendArgument(commandLine, "console=tty0");
        } else {
            // The last console= becomes /dev/console: keep the screen primary.
            AppendArgument(commandLine, "console=ttyS0,115200n8");
            if (config_.display != DisplayMode::None) AppendArgument(commandLine, "console=tty0");
        }
    }
    // With the Hyper-V reference TSC page the guest has a stable clock
    // source; otherwise trust the (invariant) TSC rather than let the
    // watchdog demote it to the slow ACPI PM timer.
    if (!partition_->SyntheticFeatures().AccessPartitionReferenceTsc && !HasArgument(commandLine, "tsc")) {
        AppendArgument(commandLine, "tsc=reliable");
    }
    if (fromIso && config_.display == DisplayMode::None && !HasArgument(commandLine, "DEBIAN_FRONTEND")) {
        AppendArgument(commandLine, "DEBIAN_FRONTEND=text");
    }
    selection->image.commandLine = commandLine;
    bootDescription_ = selection->description;
    VMM_INFO("Démarrage: %s", bootDescription_.c_str());
    VMM_INFO("Ligne de commande: %s", commandLine.c_str());

    const auto info = LoadLinux(*memory_, selection->image, 0xE0000, framebuffer_);
    SetupLinuxBootCpu(*partition_, 0, info);
    for (std::uint32_t index = 1; index < config_.cpus; ++index) ParkApplicationProcessor(*partition_, index);
    // Let WHP's local APIC accept interrupts before the guest programs it.
    partition_->SetLocalApicRegister(0, 0x0F0, 0x000001FF);
}

namespace {

// Host sleep: the guest clock is checked when the host wakes up.
ULONG CALLBACK HostPowerCallback(PVOID context, ULONG type, PVOID)
{
    if (type == PBT_APMRESUMEAUTOMATIC) static_cast<Vm*>(context)->SyncGuestTime("réveil de l'hôte");
    return 0;
}

} // namespace

void Vm::Start()
{
    state_ = VmState::Running;
    powerSubscription_ = {&HostPowerCallback, this};
    if (PowerRegisterSuspendResumeNotification(DEVICE_NOTIFY_CALLBACK, &powerSubscription_, &powerNotify_) != ERROR_SUCCESS) {
        powerNotify_ = nullptr;
    }
    for (std::uint32_t index = 0; index < config_.cpus; ++index) {
        vcpus_.emplace_back([this, index] { VcpuThread(index); });
    }
}

VmExit Vm::Wait()
{
    for (auto& thread : vcpus_) {
        if (thread.joinable()) thread.join();
    }
    // UEFI variables (efibootmgr, shim...) on disk before anything else:
    // the vCPUs are stopped, a reset recreates the VM from vars.fd.
    if (flash_ && flash_->Flush()) {
        VMM_INFO("Firmware UEFI : variables écrites dans vars.fd avant %s.",
                 exitReason_.load() == VmExit::Reset ? "le redémarrage" : "l'arrêt");
    }
    state_ = VmState::Stopped;
    return exitReason_.load();
}

void Vm::CancelAll()
{
    for (std::uint32_t index = 0; index < config_.cpus; ++index) (void)partition_->CancelRunVirtualProcessor(index);
}

void Vm::RequestStop(VmExit reason)
{
    if (!stopRequested_.exchange(true)) exitReason_ = reason;
    {
        const std::lock_guard lock(pauseMutex_);
        paused_ = false;
    }
    pauseCondition_.notify_all();
    if (partition_) CancelAll();
}

std::string Vm::DebugState()
{
    const bool wasRunning = state_ == VmState::Running;
    if (wasRunning) Pause();
    std::this_thread::sleep_for(std::chrono::milliseconds(100)); // The vCPUs leave WHvRunVirtualProcessor.
    std::ostringstream out;
    out << std::hex;
    for (std::uint32_t vp = 0; vp < config_.cpus; ++vp) {
        const WHV_REGISTER_NAME names[] = {WHvX64RegisterRip, WHvX64RegisterRflags, WHvX64RegisterCr8,
                                           WHvRegisterInterruptState, WHvX64RegisterCs, WHvRegisterPendingInterruption};
        WHV_REGISTER_VALUE values[6]{};
        if (FAILED(WHvGetVirtualProcessorRegisters(partition_->Handle(), vp, names, 6, values))) {
            out << "vCPU " << vp << " : registres illisibles\n";
            continue;
        }
        const auto rip = values[0].Reg64;
        out << "vCPU " << vp << " : RIP=" << rip << " CS=" << values[4].Segment.Selector << " RFLAGS=" << values[1].Reg64
            << " IF=" << ((values[1].Reg64 >> 9) & 1) << " CR8=" << values[2].Reg64
            << " ombre=" << values[3].InterruptState.InterruptShadow
            << " en_attente=" << values[5].PendingInterruption.InterruptionPending;
        WHV_TRANSLATE_GVA_RESULT translation{};
        WHV_GUEST_PHYSICAL_ADDRESS gpa = 0;
        if (SUCCEEDED(WHvTranslateGva(partition_->Handle(), vp, rip, WHvTranslateGvaFlagValidateRead, &translation, &gpa)) &&
            translation.ResultCode == WHvTranslateGvaResultSuccess) {
            if (const auto* code = static_cast<const std::uint8_t*>(memory_->Pointer(gpa, 16))) {
                out << " code=";
                for (int index = 0; index < 16; ++index) out << (code[index] < 16 ? "0" : "") << static_cast<unsigned>(code[index]);
            }
        }
        // Local APIC page (xAPIC layout).
        std::array<std::uint8_t, 4096> apic{};
        UINT32 written = 0;
        if (SUCCEEDED(WHvGetVirtualProcessorInterruptControllerState2(partition_->Handle(), vp, apic.data(),
                                                                      static_cast<UINT32>(apic.size()), &written))) {
            const auto reg = [&apic](std::size_t offset) {
                std::uint32_t value = 0;
                std::memcpy(&value, apic.data() + offset, 4);
                return value;
            };
            const auto highest = [&](std::size_t base) {
                for (int word = 7; word >= 0; --word) {
                    const auto bits = reg(base + 0x10 * static_cast<std::size_t>(word));
                    for (int bit = 31; bit >= 0; --bit) {
                        if ((bits >> bit) & 1) return word * 32 + bit;
                    }
                }
                return -1;
            };
            out << "\n   APIC : id=" << (reg(0x20) >> 24) << " SVR=" << reg(0xF0) << " TPR=" << reg(0x80)
                << " LVT_timer=" << reg(0x320) << " initial=" << reg(0x380) << " courant=" << reg(0x390)
                << " diviseur=" << reg(0x3E0) << " IRR_max=" << highest(0x200) << " ISR_max=" << highest(0x100)
                << " LINT0=" << reg(0x350) << " ESR=" << reg(0x280);
        }
        out << "\n";
    }
    if (wasRunning) Resume();
    return out.str();
}

void Vm::Pause()
{
    if (state_ != VmState::Running) return;
    if (qemuAgent_) qemuAgent_->SetSuspended(true);
    {
        const std::lock_guard lock(pauseMutex_);
        paused_ = true;
    }
    state_ = VmState::Paused;
    CancelAll();
    VMM_INFO("VM en pause.");
}

void Vm::Resume()
{
    if (state_ != VmState::Paused) return;
    {
        const std::lock_guard lock(pauseMutex_);
        paused_ = false;
    }
    state_ = VmState::Running;
    pauseCondition_.notify_all();
    VMM_INFO("VM reprise.");
    if (qemuAgent_) {
        qemuAgent_->SetSuspended(false);
        qemuAgent_->RequestTimeSync("reprise après une pause");
    }
}

void Vm::PowerOff()
{
    VMM_INFO("Arrêt forcé de la VM demandé.");
    RequestStop(VmExit::PowerOff);
}

void Vm::Reset()
{
    VMM_INFO("Redémarrage de la VM demandé.");
    RequestStop(VmExit::Reset);
}

std::string Vm::AgentCommand(const std::string& json)
{
    if (!qemuAgent_) return "error: pas de port pour l'agent invité";
    const auto reply = qemuAgent_->RawCommand(json, std::chrono::seconds(10));
    return reply ? *reply : "error: l'agent invité ne répond pas";
}

bool Vm::AcpiShutdown()
{
    if (state_ == VmState::Paused) Resume();
    // Not under the device lock: the agent answers through virtio-serial.
    if (qemuAgent_ && qemuAgent_->RequestShutdown()) {
        VMM_INFO("Arrêt demandé à qemu-guest-agent (guest-shutdown) : le système invité s'éteint proprement.");
        return true;
    }
    const DeviceGuard guard(deviceLock_);
    const bool pressed = acpi_->PressPowerButton();
    if (pressed) VMM_INFO("Arrêt : bouton d'alimentation ACPI pressé (pas de qemu-guest-agent).");
    return pressed;
}

bool Vm::CdromEjected() const
{
    const DeviceGuard guard(deviceLock_);
    return ide_ == nullptr || ide_->CdromEjected();
}

bool Vm::CdromLocked() const
{
    const DeviceGuard guard(deviceLock_);
    return ide_ != nullptr && ide_->CdromLocked();
}

bool Vm::HasCdrom() const
{
    const DeviceGuard guard(deviceLock_);
    return ide_ != nullptr && ide_->HasCdrom();
}

void Vm::ChangeCdrom(const std::filesystem::path& iso)
{
    // Open the new image before touching the drive: a bad file leaves the
    // current disc in place.
    auto image = iso.empty() ? nullptr : std::make_unique<virtualiseur::whp::Iso9660Image>(iso);
    std::unique_ptr<virtualiseur::whp::Iso9660Image> previous;
    {
        const DeviceGuard guard(deviceLock_);
        if (ide_ == nullptr || !ide_->HasCdrom()) throw std::runtime_error("Cette VM n'a pas de lecteur CD-ROM.");
        ide_->ChangeCdromMedia(image.get());
        previous = std::move(iso_);
        iso_ = std::move(image);
        config_.iso = iso;
    }
    if (iso.empty()) VMM_INFO("CD-ROM : disque éjecté depuis l'hôte.");
    else VMM_INFO("CD-ROM : image %s insérée.", PathUtf8(iso).c_str());
    SaveHotSettings();
}

void Vm::SaveHotSettings()
{
    if (config_.settingsFile.empty()) return;
    // Values read under settingsMutex_: two changes in a row from two threads
    // (window, control pipe) can never leave the older one in the file.
    const std::lock_guard writing(settingsMutex_);
    std::wstring iso;
    bool cable = true;
    {
        const DeviceGuard guard(deviceLock_);
        iso = config_.iso.wstring();
        cable = config_.cableConnected;
    }
    if (!virtualiseur::whp::WriteVmSettings(config_.settingsFile, {{L"iso", iso}, {L"cable", cable ? L"on" : L"off"}})) {
        VMM_WARN("Configuration : écriture de %s impossible (erreur %lu) ; le changement vaut pour cette session.",
                 PathUtf8(config_.settingsFile).c_str(), GetLastError());
    }
}

std::filesystem::path Vm::CdromImage() const
{
    const DeviceGuard guard(deviceLock_);
    return iso_ ? config_.iso : std::filesystem::path{};
}

bool Vm::CanConnectCable() const
{
    return virtioNet_ != nullptr && network_ != nullptr;
}

void Vm::SetCableConnected(bool connected)
{
    if (virtioNet_ == nullptr) return;
    {
        const DeviceGuard guard(deviceLock_);
        if (config_.cableConnected == connected) return;
        config_.cableConnected = connected;
    }
    {
        const DeviceGuard guard(virtioNet_->Lock());
        virtioNet_->ChangeLink(connected && network_ != nullptr);
    }
    VMM_INFO("Carte réseau : câble %s.", connected ? "branché" : "débranché");
    SaveHotSettings();
}

bool Vm::CableConnected() const
{
    const DeviceGuard guard(deviceLock_);
    return config_.cableConnected;
}

VmConfig Vm::CurrentConfig() const
{
    const DeviceGuard guard(deviceLock_);
    return config_;
}

std::uint32_t Vm::TakeLiveSnapshot(const std::wstring& name, std::string& state, std::string& detail)
{
    if (!disk_) throw std::runtime_error("Cette machine n'a pas de disque.");

    // 1. Freeze, with no disk lock held: the guest syncs its dirty data to
    //    the disk while freezing, so its I/O must keep flowing meanwhile.
    QemuGuestAgent::FreezeResult freeze;
    // 12 s: Windows (VSS) takes 3 to 5 s to freeze, more the first time;
    // Linux answers at once. The guest keeps running meanwhile.
    if (qemuAgent_) freeze = qemuAgent_->Freeze(std::chrono::seconds(12));
    else freeze.reason = "pas de canal qemu-guest-agent";

    // 2. Thaw owed as soon as the freeze was sent, whatever happens below.
    struct ThawGuard {
        QemuGuestAgent* agent;
        bool owed;
        ~ThawGuard()
        {
            if (owed && agent != nullptr) agent->Thaw();
        }
    } thaw{qemuAgent_.get(), freeze.sent};

    const bool frozen = freeze.frozen > 0;
    state = frozen ? "frozen" : "crash";
    std::wstring description;
    if (frozen) {
        detail = std::to_string(freeze.frozen) + " système(s) de fichiers gelé(s)";
        description = L"Machine allumée, " + WidenUtf8(detail) + L".";
    } else {
        detail = "sans gel (" + freeze.reason + ") : cohérent comme après une coupure de courant";
        description = L"Machine allumée, " + WidenUtf8(detail) + L".";
    }

    // 3. New current layer (recorded first), then the switch under the
    //    disk's exclusive lock: flush, reopen read-only, new top.
    //    UEFI: the variables come from the flash itself (pending writes to
    //    vars.fd flushed first), not from a file the firmware may be replacing.
    virtualiseur::whp::SnapshotStore store(config_.disk, flash_ ? config_.uefiVars : std::filesystem::path{});
    virtualiseur::whp::SnapshotStore::VarsCopier copyVars;
    if (flash_) copyVars = [this](const std::filesystem::path& target) { return flash_->CopyStore(target); };
    const auto take = store.BeginLive(name, description, frozen ? L"frozen" : L"crash", copyVars);
    try {
        disk_->PushLayer(take.layer);
    } catch (...) {
        store.AbortLive(take);
        throw;
    }
    VMM_INFO("Instantané %u pris, machine allumée : %s. Couche active : %s.", take.id, detail.c_str(),
             PathUtf8(take.layer.filename()).c_str());
    return take.id;
}

bool Vm::WriteThumbnail(const std::filesystem::path& path, std::uint32_t maxWidth)
{
    // A private copy of the screen first (under the display locks), then the
    // scaling and PNG encoding without holding anything.
    std::vector<std::uint8_t> pixels;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    if (virtioGpu_ == nullptr || !virtioGpu_->SnapshotScanout(pixels, width, height)) {
        // Boot framebuffer (Linux direct: vesafb/simpledrm in guest memory;
        // UEFI: VGA mode in the video RAM), XRGB8888.
        const auto boot = Display();
        if (boot.mode != DisplayMode::Graphics || boot.framebuffer == nullptr || boot.width == 0 || boot.height == 0) return false;
        width = boot.width;
        height = boot.height;
        pixels.resize(static_cast<std::size_t>(width) * height * 4);
        for (std::uint32_t row = 0; row < height; ++row) {
            std::memcpy(pixels.data() + static_cast<std::size_t>(row) * width * 4,
                        boot.framebuffer + static_cast<std::size_t>(row) * boot.stride, static_cast<std::size_t>(width) * 4);
        }
    }
    return WritePngThumbnail(pixels.data(), width, height, static_cast<std::size_t>(width) * 4, path, maxWidth);
}

void Vm::SyncGuestTime(const char* reason)
{
    if (qemuAgent_) qemuAgent_->RequestTimeSync(reason);
}

Vm::GuestAgentsState Vm::GuestAgents() const noexcept
{
    GuestAgentsState state;
    state.qemu = qemuAgent_ && qemuAgent_->Answering();
    state.spicePort = agent_ != nullptr;
    state.spice = agent_ && agent_->Ready();
    return state;
}

std::filesystem::path Vm::ShippedFile(const std::filesystem::path& relative)
{
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    const auto directory = std::filesystem::path(path).parent_path();
    std::error_code error;
    if (std::filesystem::is_regular_file(directory / relative, error)) return directory / relative;
    // Build output (src\vmm\out\x64\Release): the repository's dist\ is a few levels up.
    auto ancestor = directory;
    for (int level = 0; level < 6 && ancestor.has_parent_path() && ancestor.parent_path() != ancestor; ++level) {
        ancestor = ancestor.parent_path();
        const auto candidate = ancestor / L"dist" / relative;
        if (std::filesystem::is_regular_file(candidate, error)) return candidate;
    }
    return directory / relative;
}

std::filesystem::path Vm::GuestToolsImage()
{
    const auto image = ShippedFile(L"VirtualiseurGuestTools.iso");
    std::error_code error;
    return std::filesystem::is_regular_file(image, error) ? image : std::filesystem::path{};
}

DisplaySnapshot Vm::Display() const
{
    DisplaySnapshot snapshot;
    snapshot.mode = config_.display;
    if (config_.display == DisplayMode::Graphics && framebuffer_) {
        snapshot.framebuffer = memory_->Framebuffer();
        snapshot.width = framebuffer_->width;
        snapshot.height = framebuffer_->height;
        snapshot.stride = framebuffer_->stride;
    } else if (config_.display == DisplayMode::Graphics && bochs_ && vram_ &&
               !(virtioGpu_ != nullptr && virtioGpu_->DriverScanoutSeen())) {
        // UEFI: the VGA mode set by the firmware (stride and offset as programmed).
        const auto mode = bochs_->CurrentMode();
        if (mode.active) {
            snapshot.framebuffer = vram_->Data() + mode.offset;
            snapshot.width = mode.width;
            snapshot.height = mode.height;
            snapshot.stride = mode.stride;
        }
    } else if (config_.display == DisplayMode::Text) {
        const DeviceGuard guard(deviceLock_);
        const auto start = vga_->StartOffset();
        snapshot.text = reinterpret_cast<const volatile std::uint16_t*>(
            memory_->Pointer(layout::kVgaTextBase, 0x8000)) + (start < 0x3000 ? start : 0);
        snapshot.width = 80;
        snapshot.height = 25;
        snapshot.cursor = static_cast<std::uint16_t>(vga_->CursorOffset() - start);
        snapshot.cursorVisible = vga_->CursorVisible();
    }
    return snapshot;
}

void Vm::FramebufferDirtyRows(DirtyRows& rows) const
{
    if (framebuffer_) {
        memory_->FramebufferDirtyRows(framebuffer_->stride, framebuffer_->height, rows);
        return;
    }
    // UEFI: once Linux's virtio-gpu driver has the screen, no more queries.
    if (!bochs_ || !vram_ || (virtioGpu_ != nullptr && virtioGpu_->DriverScanoutSeen())) return;
    const auto mode = bochs_->CurrentMode();
    if (!mode.active) return;
    if (mode.serial != vgaModeShown_) {
        vgaModeShown_ = mode.serial; // New mode (size, stride, offset): all of it.
        rows.Add(0, mode.height);
    }
    vram_->DirtyRows(mode.offset, mode.stride, mode.height, rows); // Only pitch x height.
}

std::string Vm::PressKeys(const std::string& sequence)
{
    // Scan code set 1: make code (break = make | 0x80), 0x100 = E0 prefix.
    static const std::unordered_map<std::string, int> keys = {
        {"esc", 0x01}, {"1", 0x02}, {"2", 0x03}, {"3", 0x04}, {"4", 0x05}, {"5", 0x06}, {"6", 0x07}, {"7", 0x08},
        {"8", 0x09}, {"9", 0x0A}, {"0", 0x0B}, {"minus", 0x0C}, {"equal", 0x0D}, {"backspace", 0x0E}, {"tab", 0x0F},
        {"q", 0x10}, {"w", 0x11}, {"e", 0x12}, {"r", 0x13}, {"t", 0x14}, {"y", 0x15}, {"u", 0x16}, {"i", 0x17},
        {"o", 0x18}, {"p", 0x19}, {"enter", 0x1C}, {"ctrl", 0x1D}, {"a", 0x1E}, {"s", 0x1F}, {"d", 0x20}, {"f", 0x21},
        {"g", 0x22}, {"h", 0x23}, {"j", 0x24}, {"k", 0x25}, {"l", 0x26}, {"semicolon", 0x27}, {"quote", 0x28},
        {"shift", 0x2A}, {"z", 0x2C}, {"x", 0x2D}, {"c", 0x2E}, {"v", 0x2F}, {"b", 0x30}, {"n", 0x31}, {"m", 0x32},
        {"comma", 0x33}, {"period", 0x34}, {"slash", 0x35}, {"alt", 0x38}, {"space", 0x39}, {"f1", 0x3B},
        {"f2", 0x3C}, {"f3", 0x3D}, {"f4", 0x3E}, {"f5", 0x3F}, {"f6", 0x40}, {"f7", 0x41}, {"f8", 0x42}, {"f9", 0x43},
        {"f10", 0x44}, {"f11", 0x57}, {"f12", 0x58}, {"home", 0x147}, {"up", 0x148}, {"pgup", 0x149}, {"left", 0x14B},
        {"right", 0x14D}, {"end", 0x14F}, {"down", 0x150}, {"pgdn", 0x151}, {"insert", 0x152}, {"delete", 0x153},
        {"win", 0x15B}, {"menu", 0x15D}};
    const auto send = [this](std::uint16_t key, bool release) {
        if ((key & 0x100) != 0) KeyboardScanCode(0xE0);
        KeyboardScanCode(static_cast<std::uint8_t>((key & 0xFF) | (release ? 0x80 : 0)));
    };
    std::istringstream input(sequence);
    std::string token;
    while (input >> token) {
        if (token.rfind("wait", 0) == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(std::strtoul(token.c_str() + 4, nullptr, 10)));
            continue;
        }
        // "alt+n", "shift+tab", "ctrl+alt+delete": modifiers held, key pressed.
        std::vector<std::uint16_t> chord;
        std::size_t start = 0;
        while (start <= token.size()) {
            const auto end = token.find('+', start);
            const auto name = token.substr(start, end == std::string::npos ? std::string::npos : end - start);
            const auto found = keys.find(name);
            if (found == keys.end()) return token;
            chord.push_back(static_cast<std::uint16_t>(found->second));
            if (end == std::string::npos) break;
            start = end + 1;
        }
        for (const auto key : chord) send(key, false);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        for (auto key = chord.rbegin(); key != chord.rend(); ++key) send(*key, true);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
    }
    return {};
}

void Vm::KeyboardScanCode(std::uint8_t code)
{
    const DeviceGuard guard(deviceLock_);
    ps2_->KeyboardScanCode(code);
}

int Vm::KeyboardLeds() const
{
    const DeviceGuard guard(deviceLock_);
    return ps2_->KeyboardLeds();
}

void Vm::MouseMotion(int dx, int dy, int wheel, std::uint8_t buttons)
{
    const DeviceGuard guard(deviceLock_);
    ps2_->MouseMotion(dx, dy, wheel, buttons);
}

bool Vm::CopyGpuScanout(ScanoutCopy& copy, DirtyRows& rows)
{
    return virtioGpu_ != nullptr && virtioGpu_->CopyScanout(copy, rows);
}

void Vm::SetGpuTextureDisplay(bool enabled)
{
    if (virtioGpu_ != nullptr) virtioGpu_->SetTextureDisplay(enabled);
}

void Vm::SetGpuShareAllowed(bool allowed)
{
    if (virtioGpu_ != nullptr) virtioGpu_->SetShareAllowed(allowed);
}

bool Vm::GpuCursorSnapshot(GpuCursor& cursor)
{
    return virtioGpu_ != nullptr && virtioGpu_->CursorSnapshot(cursor);
}

void Vm::RequestDisplaySize(std::uint32_t width, std::uint32_t height)
{
    if (virtioGpu_ == nullptr) return;
    {
        const DeviceGuard guard(virtioGpu_->Lock());
        virtioGpu_->RequestDisplaySize(width, height);
    }
    if (agent_ == nullptr) return;
    {
        const std::lock_guard lock(resizeMutex_);
        resizePending_ = (static_cast<std::uint64_t>(width) << 32) | height;
        resizeDeadline_ = std::chrono::steady_clock::now() + kResizeFallback;
        if (!resizeFallback_.joinable()) resizeFallback_ = std::jthread([this](std::stop_token stop) { ResizeFallbackLoop(stop); });
    }
    resizeWake_.notify_all();
}

void Vm::ResizeFallbackLoop(std::stop_token stop)
{
    SetThreadDescription(GetCurrentThread(), L"Taille d'écran (agent)");
    std::unique_lock lock(resizeMutex_);
    while (!stop.stop_requested()) {
        if (resizePending_ == 0) {
            resizeWake_.wait(lock, stop, [this] { return resizePending_ != 0; });
            continue;
        }
        // Each new request moves the deadline: only the final size is sent.
        const auto deadline = resizeDeadline_;
        if (resizeWake_.wait_until(lock, stop, deadline, [this, deadline] { return resizeDeadline_ != deadline; })) continue;
        if (stop.stop_requested()) return;
        const auto wanted = resizePending_;
        resizePending_ = 0;
        const auto width = static_cast<std::uint32_t>(wanted >> 32);
        const auto height = static_cast<std::uint32_t>(wanted);
        const auto [scanoutWidth, scanoutHeight] = virtioGpu_->ScanoutSize();
        if (scanoutWidth == 0 || (scanoutWidth == width && scanoutHeight == height)) continue; // Followed (or no driver yet).
        if (!agent_->Ready() || !agent_->GuestHasCapability(GuestAgent::kCapMonitorsConfig)) continue;
        if (!resizeLogged_) {
            resizeLogged_ = true;
            VMM_INFO("Taille d'écran : le pilote d'affichage ne suit pas la fenêtre (%ux%u), elle passe par spice-vdagent.", width, height);
        }
        VMM_DEBUG("spice-vdagent : écran %ux%u demandé (pilote à %ux%u).", width, height, scanoutWidth, scanoutHeight);
        lock.unlock();
        agent_->SendMonitorsConfig(width, height);
        lock.lock();
    }
}

bool Vm::TabletReady() const
{
    if (tablet_ == nullptr) return false;
    const DeviceGuard guard(tablet_->Lock());
    return tablet_->Ready();
}

void Vm::TabletMove(std::int32_t x, std::int32_t y)
{
    if (tablet_ == nullptr) return;
    const DeviceGuard guard(tablet_->Lock());
    tablet_->Move(x, y);
}

void Vm::TabletButton(VirtioTablet::Button button, bool pressed)
{
    if (tablet_ == nullptr) return;
    const DeviceGuard guard(tablet_->Lock());
    tablet_->SetButton(button, pressed);
}

void Vm::TabletWheel(std::int32_t steps, bool horizontal)
{
    if (tablet_ == nullptr) return;
    const DeviceGuard guard(tablet_->Lock());
    tablet_->Wheel(steps, horizontal);
}

void Vm::SetAudioMuted(bool muted)
{
    if (sound_ != nullptr) sound_->SetMuted(muted);
}

void Vm::SetMicrophoneEnabled(bool enabled)
{
    {
        const DeviceGuard guard(deviceLock_);
        config_.microphone = enabled;
    }
    if (sound_ != nullptr) sound_->SetMicrophoneEnabled(enabled);
}

bool Vm::MicrophoneEnabled() const
{
    return sound_ != nullptr && sound_->MicrophoneEnabled();
}

bool Vm::SerialInput(std::uint8_t value)
{
    const DeviceGuard guard(deviceLock_);
    if (uart_->ReceiveFifoFull()) return false;
    uart_->ReceiveByte(value);
    return true;
}

std::string Vm::Statistics() const
{
    std::ostringstream text;
    text << "sorties=" << exits_.load() << " io=" << ioExits_.load() << " mmio=" << mmioExits_.load()
         << " annulees=" << canceledExits_.load() << " eoi=" << eoiExits_.load() << " hlt=" << haltExits_.load()
         << " msr=" << msrExits_.load() << " cpuid=" << cpuidExits_.load()
         << " irq_ioapic=" << ioApic_->DeliveredCount() << " irq_msi=" << ioApic_->MsiCount()
         << " ticks_pit=" << pit_->TimerInterrupts() << " irq_rtc=" << rtc_->Interrupts();
    if (virtioBlk_ != nullptr) text << " virtio_blk=" << virtioBlk_->CompletedRequests();
    if (virtioRng_ != nullptr) text << " rng_octets=" << virtioRng_->BytesProvided();
    if (virtioGpu_ != nullptr) {
        text << " gpu_flush=" << virtioGpu_->Flushes();
        if (virtioGpu_->Accelerated()) text << " gpu_submit_3d=" << virtioGpu_->Submits();
    }
    if (sound_ != nullptr) text << " audio_octets=" << sound_->PlayedBytes() << " micro_octets=" << sound_->CapturedBytes();
    if (qemuAgent_) {
        if (const auto offset = qemuAgent_->LastOffsetMs()) text << " ecart_horloge_ms=" << *offset;
        else text << " agent_qemu=" << (qemuAgent_->Connected() ? "connecte" : "absent");
    }
    for (const auto* share : shares_) text << " 9p_" << share->Tag() << "=" << share->Requests();
    // The five busiest I/O ports since the start (diagnostic of polling loops).
    std::vector<std::pair<std::uint32_t, std::uint16_t>> ports;
    for (std::uint32_t port = 0; port < 65536; ++port) {
        if (const auto count = portCounts_[port].load(std::memory_order_relaxed); count != 0) {
            ports.emplace_back(count, static_cast<std::uint16_t>(port));
        }
    }
    std::sort(ports.begin(), ports.end(), std::greater<>());
    if (!ports.empty()) text << " ports=";
    for (std::size_t index = 0; index < ports.size() && index < 5; ++index) {
        text << (index == 0 ? "" : ",") << std::hex << "0x" << ports[index].second << std::dec << ":" << ports[index].first;
    }
    return text.str();
}

// --- Port and memory dispatch ----------------------------------------------------------

// Each access takes only the lock of the device it reaches: a vCPU kicking
// the disk does not wait for another one talking to the network card.
std::uint32_t Vm::PortRead(std::uint16_t port, std::uint8_t size)
{
    portCounts_[port].fetch_add(1, std::memory_order_relaxed);
    if (const auto* route = ioBus_.Find(port)) {
        const DeviceGuard guard(route->lock != nullptr ? *route->lock : deviceLock_);
        return route->device->IoRead(port, size);
    }
    if (unhandledPorts_.fetch_add(1) < 32) VMM_DEBUG("Lecture du port non émulé 0x%04x (%u octets).", port, size);
    return 0xFFFFFFFFu;
}

void Vm::PortWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value)
{
    portCounts_[port].fetch_add(1, std::memory_order_relaxed);
    if (const auto* route = ioBus_.Find(port)) {
        const DeviceGuard guard(route->lock != nullptr ? *route->lock : deviceLock_);
        route->device->IoWrite(port, size, value);
        return;
    }
    if (unhandledPorts_.fetch_add(1) < 32) {
        VMM_DEBUG("Écriture sur le port non émulé 0x%04x = 0x%x (%u octets).", port, value, size);
    }
}

void Vm::MemoryAccess(std::uint64_t gpa, std::uint8_t* data, std::uint8_t size, bool write)
{
    MmioRoute route{};
    if (mmioBus_.Find(gpa, route)) {
        const DeviceGuard guard(route.lock != nullptr ? *route.lock : deviceLock_);
        if (write) {
            std::uint64_t value = 0;
            std::memcpy(&value, data, (std::min<std::size_t>)(size, 8));
            route.device->MmioWrite(gpa, size, value);
        } else {
            const auto value = route.device->MmioRead(gpa, size);
            std::memcpy(data, &value, (std::min<std::size_t>)(size, 8));
        }
        return;
    }
    if (auto* host = memory_->Pointer(gpa, size)) {
        if (write) std::memcpy(host, data, size);
        else std::memcpy(data, host, size);
        return;
    }
    // Unbacked physical address: reads float high, writes are discarded.
    if (!write) std::memset(data, 0xFF, size);
}

HRESULT CALLBACK Vm::EmulatorIo(void* context, WHV_EMULATOR_IO_ACCESS_INFO* access)
{
    auto& vcpu = *static_cast<VcpuContext*>(context);
    const auto size = static_cast<std::uint8_t>(access->AccessSize);
    if (access->Direction == 0) {
        access->Data = vcpu.vm->PortRead(access->Port, size);
    } else {
        vcpu.vm->PortWrite(access->Port, size, access->Data);
    }
    return S_OK;
}

HRESULT CALLBACK Vm::EmulatorMemory(void* context, WHV_EMULATOR_MEMORY_ACCESS_INFO* access)
{
    auto& vcpu = *static_cast<VcpuContext*>(context);
    vcpu.vm->MemoryAccess(access->GpaAddress, access->Data, access->AccessSize, access->Direction != 0);
    return S_OK;
}

HRESULT CALLBACK Vm::EmulatorGetRegisters(void* context, const WHV_REGISTER_NAME* names,
                                          UINT32 count, WHV_REGISTER_VALUE* values)
{
    auto& vcpu = *static_cast<VcpuContext*>(context);
    return WHvGetVirtualProcessorRegisters(vcpu.vm->partition_->Handle(), vcpu.index, names, count, values);
}

HRESULT CALLBACK Vm::EmulatorSetRegisters(void* context, const WHV_REGISTER_NAME* names,
                                          UINT32 count, const WHV_REGISTER_VALUE* values)
{
    auto& vcpu = *static_cast<VcpuContext*>(context);
    return WHvSetVirtualProcessorRegisters(vcpu.vm->partition_->Handle(), vcpu.index, names, count, values);
}

HRESULT CALLBACK Vm::EmulatorTranslate(void* context, WHV_GUEST_VIRTUAL_ADDRESS gva,
                                       WHV_TRANSLATE_GVA_FLAGS flags,
                                       WHV_TRANSLATE_GVA_RESULT_CODE* result,
                                       WHV_GUEST_PHYSICAL_ADDRESS* gpa)
{
    auto& vcpu = *static_cast<VcpuContext*>(context);
    WHV_TRANSLATE_GVA_RESULT translation{};
    const auto status = WHvTranslateGva(vcpu.vm->partition_->Handle(), vcpu.index, gva, flags, &translation, gpa);
    *result = translation.ResultCode;
    return status;
}

// --- vCPU loop -----------------------------------------------------------------------------------

void Vm::VcpuThread(std::uint32_t index)
{
    SetThreadDescription(GetCurrentThread(), (L"vCPU " + std::to_wstring(index)).c_str());
    VcpuContext context{this, index, nullptr};
    WHV_EMULATOR_CALLBACKS callbacks{};
    callbacks.Size = sizeof(callbacks);
    callbacks.WHvEmulatorIoPortCallback = &Vm::EmulatorIo;
    callbacks.WHvEmulatorMemoryCallback = &Vm::EmulatorMemory;
    callbacks.WHvEmulatorGetVirtualProcessorRegisters = &Vm::EmulatorGetRegisters;
    callbacks.WHvEmulatorSetVirtualProcessorRegisters = &Vm::EmulatorSetRegisters;
    callbacks.WHvEmulatorTranslateGvaPage = &Vm::EmulatorTranslate;
    if (FAILED(WHvEmulatorCreateEmulator(&callbacks, &context.emulator))) {
        VMM_ERROR("vCPU %u: création de l'émulateur d'instructions impossible.", index);
        RequestStop(VmExit::Error);
        return;
    }

    try {
        while (!stopRequested_.load()) {
            {
                std::unique_lock lock(pauseMutex_);
                pauseCondition_.wait(lock, [this] { return !paused_ || stopRequested_.load(); });
            }
            if (stopRequested_.load()) break;

            const auto exit = partition_->RunVirtualProcessor(index);
            ++exits_;
            switch (exit.ExitReason) {
            case WHvRunVpExitReasonCanceled:
                ++canceledExits_;
                break;
            case WHvRunVpExitReasonX64IoPortAccess:
                ++ioExits_;
                HandleIoExit(context, exit);
                break;
            case WHvRunVpExitReasonMemoryAccess:
                ++mmioExits_;
                HandleMmioExit(context, exit);
                break;
            case WHvRunVpExitReasonX64ApicEoi:
                ++eoiExits_;
                ioApic_->EndOfInterrupt(exit.ApicEoi.InterruptVector); // Internally locked.
                break;
            case WHvRunVpExitReasonX64Halt:
                ++haltExits_;
                HandleHaltExit(index);
                break;
            case WHvRunVpExitReasonX64MsrAccess:
                ++msrExits_;
                HandleMsrExit(index, exit);
                break;
            case WHvRunVpExitReasonX64Cpuid:
                ++cpuidExits_;
                HandleCpuidExit(index, exit);
                break;
            case WHvRunVpExitReasonUnrecoverableException:
                VMM_WARN("vCPU %u: triple faute à RIP=0x%llx, redémarrage de la VM.", index,
                         static_cast<unsigned long long>(exit.VpContext.Rip));
                RequestStop(VmExit::Reset);
                break;
            default:
                VMM_ERROR("vCPU %u: sortie WHP non gérée 0x%x à RIP=0x%llx.", index,
                          static_cast<unsigned>(exit.ExitReason), static_cast<unsigned long long>(exit.VpContext.Rip));
                RequestStop(VmExit::Error);
                break;
            }
        }
    } catch (const std::exception& error) {
        VMM_ERROR("vCPU %u: %s", index, error.what());
        RequestStop(VmExit::Error);
    }
    WHvEmulatorDestroyEmulator(context.emulator);
}

void Vm::HandleIoExit(VcpuContext& context, const WHV_RUN_VP_EXIT_CONTEXT& exit)
{
    const auto& io = exit.IoPortAccess;
    if (io.AccessInfo.StringOp || io.AccessInfo.RepPrefix) {
        if (FastRepIn(context, exit)) return;
        WHV_EMULATOR_STATUS status{};
        const auto result = WHvEmulatorTryIoEmulation(context.emulator, &context, &exit.VpContext, &io, &status);
        if (FAILED(result) || !status.EmulationSuccessful) {
            VMM_ERROR("Émulation d'E/S chaîne impossible sur le port 0x%x (statut 0x%x).",
                      io.PortNumber, status.AsUINT32);
            RequestStop(VmExit::Error);
        }
        return;
    }

    const auto size = static_cast<std::uint8_t>(io.AccessInfo.AccessSize);
    std::array<WHV_REGISTER_NAME, 2> names{WHvX64RegisterRip, WHvX64RegisterRax};
    std::array<WHV_REGISTER_VALUE, 2> values{};
    values[0].Reg64 = exit.VpContext.Rip + exit.VpContext.InstructionLength;
    UINT32 count = 1;
    if (io.AccessInfo.IsWrite) {
        PortWrite(io.PortNumber, size, static_cast<std::uint32_t>(io.Rax));
    } else {
        const auto data = PortRead(io.PortNumber, size);
        if (size == 4) {
            values[1].Reg64 = data; // 32-bit results zero-extend into RAX.
        } else {
            const std::uint64_t mask = size == 1 ? 0xFF : 0xFFFF;
            values[1].Reg64 = (io.Rax & ~mask) | (data & mask);
        }
        count = 2;
    }
    const auto result = WHvSetVirtualProcessorRegisters(partition_->Handle(), context.index, names.data(), count, values.data());
    if (FAILED(result)) throw std::runtime_error("WHvSetVirtualProcessorRegisters a échoué après une E/S.");
}

bool Vm::FastRepIn(VcpuContext& context, const WHV_RUN_VP_EXIT_CONTEXT& exit)
{
    // UEFI firmware and boot loaders read the CD (IDE data port, PIO) with
    // "rep insw": through the emulator that is one callback per word, about
    // 60 million for a distribution's kernel and initrd (half a minute with
    // GRUB frozen on screen). Here: the whole count, page by page.
    const auto& io = exit.IoPortAccess;
    const auto& state = exit.VpContext;
    if (io.AccessInfo.IsWrite || !io.AccessInfo.StringOp || !io.AccessInfo.RepPrefix) return false;
    // 64-bit code (flat ES), addresses going up, no address-size prefix (0x67).
    if (!state.ExecutionState.EferLma || !state.Cs.Long || (state.Rflags & 0x400) != 0) return false;
    for (std::uint8_t index = 0; index < io.InstructionByteCount && index < sizeof(io.InstructionBytes); ++index) {
        const auto byte = io.InstructionBytes[index];
        if (byte == 0x67) return false;
        if (byte == 0x6C || byte == 0x6D) break; // The opcode: prefixes end.
    }
    const auto size = static_cast<std::uint8_t>(io.AccessInfo.AccessSize);
    if (size != 1 && size != 2 && size != 4) return false;

    std::uint64_t count = io.Rcx;
    std::uint64_t address = io.Rdi;
    // At most 64 KiB per exit: the vCPU goes back to the guest (interrupts).
    std::uint64_t budget = (64 * 1024) / size;
    bool progressed = false;
    while (count != 0 && budget != 0) {
        if (address % size != 0) break; // An element across two pages: the emulator.
        WHV_TRANSLATE_GVA_RESULT translation{};
        WHV_GUEST_PHYSICAL_ADDRESS gpa = 0;
        if (FAILED(WHvTranslateGva(partition_->Handle(), context.index, address, WHvTranslateGvaFlagValidateWrite,
                                   &translation, &gpa)) ||
            translation.ResultCode != WHvTranslateGvaResultSuccess) {
            break; // Page fault and the like: the emulator raises it.
        }
        const auto inPage = (4096 - (address & 0xFFF)) / size;
        const auto elements = (std::min)({count, budget, static_cast<std::uint64_t>(inPage)});
        auto* host = memory_->Pointer(gpa, static_cast<std::size_t>(elements * size));
        if (host == nullptr) break; // Not RAM (MMIO...): the emulator.
        for (std::uint64_t element = 0; element < elements; ++element) {
            const auto value = PortRead(io.PortNumber, size);
            std::memcpy(host + element * size, &value, size);
        }
        count -= elements;
        budget -= elements;
        address += elements * size;
        progressed = true;
    }
    if (!progressed) return false;
    std::array<WHV_REGISTER_NAME, 3> names{WHvX64RegisterRcx, WHvX64RegisterRdi, WHvX64RegisterRip};
    std::array<WHV_REGISTER_VALUE, 3> values{};
    values[0].Reg64 = count;
    values[1].Reg64 = address;
    // Done: past the instruction. Otherwise it runs again for the rest.
    values[2].Reg64 = count == 0 ? state.Rip + state.InstructionLength : state.Rip;
    if (FAILED(WHvSetVirtualProcessorRegisters(partition_->Handle(), context.index, names.data(), 3, values.data()))) {
        throw std::runtime_error("WHvSetVirtualProcessorRegisters a échoué après rep ins.");
    }
    return true;
}

void Vm::HandleMmioExit(VcpuContext& context, const WHV_RUN_VP_EXIT_CONTEXT& exit)
{
    WHV_EMULATOR_STATUS status{};
    const auto result = WHvEmulatorTryMmioEmulation(context.emulator, &context, &exit.VpContext,
                                                    &exit.MemoryAccess, &status);
    if (FAILED(result) || !status.EmulationSuccessful) {
        VMM_ERROR("Émulation MMIO impossible: GPA=0x%llx GVA=0x%llx RIP=0x%llx (statut 0x%x).",
                  static_cast<unsigned long long>(exit.MemoryAccess.Gpa),
                  static_cast<unsigned long long>(exit.MemoryAccess.Gva),
                  static_cast<unsigned long long>(exit.VpContext.Rip), status.AsUINT32);
        RequestStop(VmExit::Error);
    }
}

// UEFI only (unhandled-MSR exits): an MSR that WHP does not implement reads
// as 0 and ignores writes instead of faulting; each one is logged once.
void Vm::HandleMsrExit(std::uint32_t index, const WHV_RUN_VP_EXIT_CONTEXT& exit)
{
    const auto& msr = exit.MsrAccess;
    const bool write = msr.AccessInfo.IsWrite != 0;
    std::uint64_t result = 0;
    const auto value = (msr.Rdx << 32) | (msr.Rax & 0xFFFFFFFF);
    if (HandleCrashMsr(msr.MsrNumber, write, value, result, index)) {
        std::array<WHV_REGISTER_NAME, 3> names{WHvX64RegisterRip, WHvX64RegisterRax, WHvX64RegisterRdx};
        std::array<WHV_REGISTER_VALUE, 3> values{};
        values[0].Reg64 = exit.VpContext.Rip + exit.VpContext.InstructionLength;
        values[1].Reg64 = result & 0xFFFFFFFF;
        values[2].Reg64 = result >> 32;
        if (FAILED(WHvSetVirtualProcessorRegisters(partition_->Handle(), index, names.data(), write ? 1 : 3, values.data()))) {
            throw std::runtime_error("WHvSetVirtualProcessorRegisters a échoué après un accès MSR.");
        }
        return;
    }
    {
        const std::lock_guard guard(msrReportMutex_);
        if (std::find(msrReported_.begin(), msrReported_.end(), msr.MsrNumber) == msrReported_.end()) {
            msrReported_.push_back(msr.MsrNumber);
            // Linux probes them with rdmsr_safe (RAPL energy counters...): debug only.
            VMM_DEBUG("MSR 0x%x non géré par WHP : %s ignorée (vCPU %u).", msr.MsrNumber,
                     write ? "écriture" : "lecture lue 0", index);
        }
    }
    std::array<WHV_REGISTER_NAME, 3> names{WHvX64RegisterRip, WHvX64RegisterRax, WHvX64RegisterRdx};
    std::array<WHV_REGISTER_VALUE, 3> values{};
    values[0].Reg64 = exit.VpContext.Rip + exit.VpContext.InstructionLength;
    const UINT32 count = write ? 1 : 3; // A read returns EDX:EAX = 0.
    if (FAILED(WHvSetVirtualProcessorRegisters(partition_->Handle(), index, names.data(), count, values.data()))) {
        throw std::runtime_error("WHvSetVirtualProcessorRegisters a échoué après un accès MSR.");
    }
}

// Guest crash reporting of the Hyper-V interface (TLFS: HV_X64_MSR_CRASH_P0
// to P4, CRASH_CTL), offered through CPUID 0x40000003 EDX bit 10: Windows
// writes its bug check code and its 4 parameters, then CrashNotify; Linux
// does the same on a kernel panic. Logged at once, in hexadecimal.
bool Vm::HandleCrashMsr(std::uint32_t msr, bool write, std::uint64_t value, std::uint64_t& result, std::uint32_t index)
{
    constexpr std::uint32_t kCrashP0 = 0x40000100;
    constexpr std::uint32_t kCrashCtl = 0x40000105;
    constexpr std::uint64_t kCrashNotify = 1ull << 63;
    if (msr < kCrashP0 || msr > kCrashCtl) return false;
    const std::lock_guard guard(msrReportMutex_);
    if (msr == kCrashCtl) {
        if (!write) {
            result = kCrashNotify; // The only notification supported (no CrashMessage).
        } else if ((value & kCrashNotify) != 0) {
            const auto& p = crashParameters_;
            VMM_ERROR("Plantage signalé par le système invité (vCPU %u) : code 0x%llX, paramètres 0x%llX 0x%llX 0x%llX 0x%llX.",
                      index, static_cast<unsigned long long>(p[0]), static_cast<unsigned long long>(p[1]),
                      static_cast<unsigned long long>(p[2]), static_cast<unsigned long long>(p[3]),
                      static_cast<unsigned long long>(p[4]));
        }
        return true;
    }
    auto& parameter = crashParameters_[msr - kCrashP0];
    if (write) parameter = value;
    else result = parameter;
    return true;
}

void Vm::HandleCpuidExit(std::uint32_t index, const WHV_RUN_VP_EXIT_CONTEXT& exit)
{
    const auto& cpuid = exit.CpuidAccess;
    const auto leaf = static_cast<std::uint32_t>(cpuid.Rax);
    std::uint64_t a = cpuid.DefaultResultRax, b = cpuid.DefaultResultRbx, c = cpuid.DefaultResultRcx, d = cpuid.DefaultResultRdx;
    const auto features = partition_->SyntheticFeatures();
    if (leaf == 0x40000003) {
        // EDX bit 10: guest crash MSRs (handled here, through the MSR exits).
        // EDX bit 5, guest idle state (HV_X64_MSR_GUEST_IDLE, 0x400000F0):
        // with the MSR exits on, WHP leaves that MSR to us and a read returned
        // at once makes Windows spin in its idle loop (115 000 exits/s, both
        // host cores busy). Without it Windows idles with HLT, which WHP
        // sleeps on by itself.
        if (partition_->MsrExitsEnabled()) {
            d |= 1u << 10;
            d &= ~(1u << 5);
        }
    } else if (leaf == 0x40000004) {
        // Recommendations. Bit 5, relaxed timing: no watchdog on time that
        // a vCPU lost to the host (CLOCK_WATCHDOG_TIMEOUT, 0x101).
        a |= 1u << 5;
        // A hypercall is recommended only if WHP serves it (its feature
        // granted to the partition): otherwise HYPERVISOR_ERROR.
        if (!features.TbFlushHypercalls) a &= ~((1u << 1) | (1u << 2)); // Local and remote TLB flush.
        if (!features.SyntheticClusterIpi) a &= ~(1u << 10);
        if (!features.ExtendedProcessorMasks) a &= ~(1u << 11);
        // Spinlock retries before HvCallNotifyLongSpinWait; never without it.
        b = features.NotifyLongSpinWait ? 0x00000FFF : 0xFFFFFFFF;
    }
    {
        const std::lock_guard guard(msrReportMutex_);
        if (std::find(cpuidReported_.begin(), cpuidReported_.end(), leaf) == cpuidReported_.end()) {
            cpuidReported_.push_back(leaf);
            const bool changed = a != cpuid.DefaultResultRax || b != cpuid.DefaultResultRbx || c != cpuid.DefaultResultRcx ||
                                 d != cpuid.DefaultResultRdx;
            VMM_INFO("CPUID 0x%08X (Hyper-V) : WHP %08llX %08llX %08llX %08llX%s", leaf,
                     static_cast<unsigned long long>(cpuid.DefaultResultRax), static_cast<unsigned long long>(cpuid.DefaultResultRbx),
                     static_cast<unsigned long long>(cpuid.DefaultResultRcx), static_cast<unsigned long long>(cpuid.DefaultResultRdx),
                     changed ? " ;" : " (inchangé).");
            if (changed) {
                VMM_INFO("   renvoyé à l'invité : %08llX %08llX %08llX %08llX.", static_cast<unsigned long long>(a),
                         static_cast<unsigned long long>(b), static_cast<unsigned long long>(c), static_cast<unsigned long long>(d));
            }
        }
    }
    std::array<WHV_REGISTER_NAME, 5> names{WHvX64RegisterRip, WHvX64RegisterRax, WHvX64RegisterRbx, WHvX64RegisterRcx,
                                           WHvX64RegisterRdx};
    std::array<WHV_REGISTER_VALUE, 5> values{};
    values[0].Reg64 = exit.VpContext.Rip + exit.VpContext.InstructionLength;
    values[1].Reg64 = a;
    values[2].Reg64 = b;
    values[3].Reg64 = c;
    values[4].Reg64 = d;
    if (FAILED(WHvSetVirtualProcessorRegisters(partition_->Handle(), index, names.data(), static_cast<UINT32>(names.size()),
                                               values.data()))) {
        throw std::runtime_error("WHvSetVirtualProcessorRegisters a échoué après un CPUID.");
    }
}

void Vm::HandleHaltExit(std::uint32_t index)
{
    // With WHP's local APIC, HLT normally waits inside the hypervisor. A HLT
    // exit with interrupts disabled means the guest stopped for good.
    const WHV_REGISTER_NAME name = WHvX64RegisterRflags;
    WHV_REGISTER_VALUE value{};
    if (FAILED(WHvGetVirtualProcessorRegisters(partition_->Handle(), index, &name, 1, &value))) return;
    if ((value.Reg64 & 0x200) != 0) return;
    if (index == 0) {
        const auto now = std::chrono::steady_clock::now();
        if (haltSince_ == std::chrono::steady_clock::time_point{}) haltSince_ = now;
        if (now - haltSince_ > std::chrono::seconds(2)) {
            VMM_INFO("Le système invité est arrêté (HLT avec interruptions masquées).");
            RequestStop(VmExit::PowerOff);
            return;
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
}

} // namespace vmm
