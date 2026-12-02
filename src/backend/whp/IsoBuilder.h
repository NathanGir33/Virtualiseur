#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace virtualiseur::whp {

// Writes a small ISO 9660 image from files held in memory: plain ISO 9660
// names (level 1, 8.3, upper case) for any reader, and a Joliet tree with the
// real names ("$WinPEDriver$", "qemu-ga-x86_64.msi"), which Windows reads.
// Made for generated CDs of a few tens of megabytes (Windows setup kit).
class IsoBuilder final {
public:
    // `label`: volume identifier, ISO 9660 d-characters (A-Z, 0-9, _), at
    // most 32 (16 for Joliet, where it is cut).
    explicit IsoBuilder(std::string label);

    // `path` uses '/' between components; directories are created as needed.
    // A second file with the same path (compared without case) replaces it.
    void AddFile(const std::string& path, std::vector<std::uint8_t> data);
    // An empty directory (a file's directories need not be added).
    void AddDirectory(const std::string& path);

    std::uint64_t DataBytes() const noexcept;

    // Writes the image through `target`.tmp renamed at the end. Throws on error.
    void Write(const std::filesystem::path& target) const;

private:
    struct Node {
        std::string name; // Real name (Joliet).
        bool directory = false;
        std::vector<std::uint8_t> data;
        std::map<std::string, Node> children; // Key: upper-case name.
    };

    Node& Directory(const std::string& path);

    std::string label_;
    Node root_{"", true, {}, {}};
};

} // namespace virtualiseur::whp
