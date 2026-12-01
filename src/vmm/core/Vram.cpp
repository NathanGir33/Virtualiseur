#include "Vram.h"

#include "Log.h"

#include <algorithm>
#include <stdexcept>

namespace vmm {
namespace {
constexpr std::uint64_t kPage = 4096;
constexpr auto kAccess = static_cast<WHV_MAP_GPA_RANGE_FLAGS>(WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite);
} // namespace

Vram::Vram(virtualiseur::whp::Partition& partition, std::uint32_t bytes) : partition_(partition), size_(bytes)
{
    data_ = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, size_, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (data_ == nullptr) throw std::runtime_error("Mémoire vidéo : allocation impossible.");
}

Vram::~Vram()
{
    Unmap();
    VirtualFree(data_, 0, MEM_RELEASE);
}

void Vram::Map(std::uint64_t base)
{
    const std::lock_guard guard(mutex_);
    if (mapped_) {
        partition_.UnmapDeviceMemory(base_, size_);
        mapped_ = false;
    }
    try {
        partition_.MapDeviceMemory(data_, base, size_,
                                   static_cast<WHV_MAP_GPA_RANGE_FLAGS>(kAccess | WHvMapGpaRangeFlagTrackDirtyPages));
        tracked_ = true;
    } catch (const std::exception&) {
        // Without tracking the screen is redrawn whole at each refresh.
        partition_.MapDeviceMemory(data_, base, size_, kAccess);
        tracked_ = false;
        VMM_WARN("Mémoire vidéo : suivi des pages modifiées indisponible, écran redessiné en entier.");
    }
    base_ = base;
    mapped_ = true;
    fresh_ = true;
    VMM_DEBUG("Mémoire vidéo : %u Mio en 0x%llx.", size_ >> 20, static_cast<unsigned long long>(base));
}

void Vram::Unmap()
{
    const std::lock_guard guard(mutex_);
    if (!mapped_) return;
    try {
        partition_.UnmapDeviceMemory(base_, size_);
    } catch (const std::exception& error) {
        VMM_WARN("Mémoire vidéo : retrait impossible (%s).", error.what());
    }
    mapped_ = false;
}

void Vram::DirtyRows(std::uint64_t offset, std::uint32_t stride, std::uint32_t height, vmm::DirtyRows& rows)
{
    if (stride == 0 || height == 0 || offset >= size_) return;
    const std::lock_guard guard(mutex_);
    if (!mapped_) return; // Nobody can write it.
    const auto end = (std::min<std::uint64_t>)(size_, offset + static_cast<std::uint64_t>(stride) * height);
    // Only the pages of the visible window, whole pages.
    const auto first = offset & ~(kPage - 1);
    const auto last = (end + kPage - 1) & ~(kPage - 1);
    const bool queried = tracked_ && partition_.QueryDirtyPages(base_ + first, static_cast<std::size_t>(last - first), bitmap_);
    if (!queried || fresh_) {
        fresh_ = false;
        rows.Add(0, height);
        return;
    }
    // Byte range of a run of dirty pages -> rows of the window.
    const auto addRun = [&](std::uint64_t runFirst, std::uint64_t runEnd) {
        const auto from = (std::max)(first + runFirst * kPage, offset) - offset;
        const auto to = (std::min)(first + runEnd * kPage, end) - offset;
        if (to <= from) return;
        rows.Add(static_cast<std::uint32_t>(from / stride),
                 static_cast<std::uint32_t>((std::min<std::uint64_t>)(height, (to + stride - 1) / stride)));
    };
    const auto pages = (last - first) / kPage;
    std::uint64_t runStart = 0;
    bool inRun = false;
    for (std::uint64_t page = 0; page < pages; ++page) {
        const auto word = bitmap_[static_cast<std::size_t>(page / 64)];
        if (word == 0 && !inRun && page % 64 == 0) {
            page += 63; // A clean word: 64 clean pages.
            continue;
        }
        const bool dirty = (word >> (page % 64)) & 1;
        if (dirty && !inRun) {
            runStart = page;
            inRun = true;
        } else if (!dirty && inRun) {
            addRun(runStart, page);
            inRun = false;
        }
    }
    if (inRun) addRun(runStart, pages);
}

} // namespace vmm
