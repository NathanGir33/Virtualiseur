#include "IsoBuilder.h"

#include <Windows.h>

#include <algorithm>
#include <cctype>
#include <ctime>
#include <fstream>
#include <functional>
#include <stdexcept>

namespace virtualiseur::whp {
namespace {

constexpr std::uint32_t kSector = 2048;

std::string Upper(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return text;
}

std::vector<std::string> Split(const std::string& path)
{
    std::vector<std::string> parts;
    std::size_t begin = 0;
    while (begin <= path.size()) {
        const auto end = path.find_first_of("/\\", begin);
        const auto part = path.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
        if (part == "." || part == "..") throw std::invalid_argument("Chemin ISO invalide : " + path);
        if (!part.empty()) parts.push_back(part);
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    if (parts.empty()) throw std::invalid_argument("Chemin ISO vide.");
    return parts;
}

// UTF-8 to UCS-2 big endian (Joliet).
std::vector<std::uint8_t> Ucs2(const std::string& text)
{
    std::wstring wide(static_cast<std::size_t>(MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0)), L'\0');
    if (!wide.empty()) MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), static_cast<int>(wide.size()));
    std::vector<std::uint8_t> bytes;
    for (const wchar_t c : wide) {
        bytes.push_back(static_cast<std::uint8_t>(c >> 8));
        bytes.push_back(static_cast<std::uint8_t>(c & 0xFF));
    }
    return bytes;
}

bool DCharacter(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

std::string DCharacters(const std::string& text, std::size_t limit)
{
    std::string result;
    for (const char c : Upper(text)) {
        if (result.size() == limit) break;
        result.push_back(DCharacter(c) ? c : '_');
    }
    return result;
}

void Put16Both(std::uint8_t* p, std::uint16_t v)
{
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
    p[2] = static_cast<std::uint8_t>(v >> 8);
    p[3] = static_cast<std::uint8_t>(v);
}

void Put32Le(std::uint8_t* p, std::uint32_t v)
{
    for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}

void Put32Be(std::uint8_t* p, std::uint32_t v)
{
    for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>(v >> (8 * (3 - i)));
}

void Put32Both(std::uint8_t* p, std::uint32_t v)
{
    Put32Le(p, v);
    Put32Be(p + 4, v);
}

struct Clock {
    std::tm utc{};
    Clock()
    {
        const std::time_t now = std::time(nullptr);
        gmtime_s(&utc, &now);
    }
    // Directory record date (7 bytes, UTC).
    void Record(std::uint8_t* p) const
    {
        p[0] = static_cast<std::uint8_t>(utc.tm_year);
        p[1] = static_cast<std::uint8_t>(utc.tm_mon + 1);
        p[2] = static_cast<std::uint8_t>(utc.tm_mday);
        p[3] = static_cast<std::uint8_t>(utc.tm_hour);
        p[4] = static_cast<std::uint8_t>(utc.tm_min);
        p[5] = static_cast<std::uint8_t>(utc.tm_sec);
        p[6] = 0;
    }
    // Volume descriptor date (17 bytes).
    void Volume(std::uint8_t* p) const
    {
        char text[17]{};
        std::snprintf(text, sizeof(text), "%04d%02d%02d%02d%02d%02d00", utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                      utc.tm_hour, utc.tm_min, utc.tm_sec);
        std::copy_n(text, 16, p);
        p[16] = 0;
    }
};

} // namespace

IsoBuilder::IsoBuilder(std::string label) : label_(DCharacters(label, 32))
{
}

IsoBuilder::Node& IsoBuilder::Directory(const std::string& path)
{
    Node* node = &root_;
    if (path.empty()) return *node;
    for (const auto& part : Split(path)) {
        auto [it, added] = node->children.try_emplace(Upper(part));
        if (added) {
            it->second.name = part;
            it->second.directory = true;
        } else if (!it->second.directory) {
            throw std::invalid_argument("Un fichier porte déjà le nom du répertoire ISO " + part);
        }
        node = &it->second;
    }
    return *node;
}

void IsoBuilder::AddFile(const std::string& path, std::vector<std::uint8_t> data)
{
    auto parts = Split(path);
    const auto name = parts.back();
    parts.pop_back();
    std::string parent;
    for (const auto& part : parts) parent += part + "/";
    Node& directory = Directory(parent);
    auto& node = directory.children[Upper(name)];
    if (node.directory && !node.children.empty()) throw std::invalid_argument("Un répertoire ISO porte déjà ce nom : " + name);
    if (data.size() > 0xFFFFFFFFull) throw std::invalid_argument("Fichier trop grand pour l'ISO : " + name);
    node.name = name;
    node.directory = false;
    node.data = std::move(data);
}

void IsoBuilder::AddDirectory(const std::string& path)
{
    Directory(path);
}

std::uint64_t IsoBuilder::DataBytes() const noexcept
{
    std::uint64_t total = 0;
    const std::function<void(const Node&)> walk = [&](const Node& node) {
        total += node.data.size();
        for (const auto& [key, child] : node.children) walk(child);
    };
    walk(root_);
    return total;
}

void IsoBuilder::Write(const std::filesystem::path& target) const
{
    // One directory of one tree (primary or Joliet): its entries sorted by
    // their identifier in that tree, its place on the disc.
    struct Entry {
        const Node* node;
        std::vector<std::uint8_t> identifier;
        std::size_t directory = 0; // Index in `dirs` when node->directory.
    };
    struct Dir {
        const Node* node;
        std::vector<std::uint8_t> identifier; // Path table identifier ({0} for the root).
        std::size_t parent = 0;               // Index in `dirs`.
        std::vector<Entry> entries;
        std::uint32_t lba = 0;
        std::uint32_t bytes = 0;
    };
    struct Tree {
        bool joliet = false;
        std::vector<Dir> dirs; // Breadth-first: the path table order.
        std::vector<std::uint8_t> pathL, pathM;
        std::uint32_t pathLLba = 0, pathMLba = 0;
    };

    // Identifier of a node in a tree.
    const auto primaryNames = [](const Node& directory) {
        // 8.3 upper case; collisions get a numeric tail ("DRIVER~1").
        std::map<const Node*, std::string> names;
        std::vector<std::string> taken;
        for (const auto& [key, child] : directory.children) {
            std::string base = child.name;
            std::string extension;
            if (!child.directory) {
                if (const auto dot = base.rfind('.'); dot != std::string::npos && dot != 0) {
                    extension = DCharacters(base.substr(dot + 1), 3);
                    base = base.substr(0, dot);
                }
            }
            base = DCharacters(base, 8);
            if (base.empty()) base = "_";
            std::string name = extension.empty() ? base : base + "." + extension;
            for (int index = 1; std::find(taken.begin(), taken.end(), name) != taken.end(); ++index) {
                const auto tail = "~" + std::to_string(index);
                const auto stem = base.substr(0, 8 - tail.size()) + tail;
                name = extension.empty() ? stem : stem + "." + extension;
            }
            taken.push_back(name);
            names[&child] = name;
        }
        return names;
    };

    const auto build = [&](bool joliet) {
        Tree tree;
        tree.joliet = joliet;
        tree.dirs.push_back(Dir{&root_, {0}, 0, {}, 0, 0});
        for (std::size_t index = 0; index < tree.dirs.size(); ++index) {
            const Node& node = *tree.dirs[index].node;
            const auto names = primaryNames(node);
            std::vector<Entry> entries;
            for (const auto& [key, child] : node.children) {
                std::vector<std::uint8_t> identifier;
                if (joliet) {
                    identifier = Ucs2(child.name.substr(0, 64));
                    if (!child.directory) {
                        const auto version = Ucs2(";1");
                        identifier.insert(identifier.end(), version.begin(), version.end());
                    }
                } else {
                    const auto& name = names.at(&child);
                    identifier.assign(name.begin(), name.end());
                    if (!child.directory) {
                        if (name.find('.') == std::string::npos) identifier.push_back('.');
                        identifier.push_back(';');
                        identifier.push_back('1');
                    }
                }
                entries.push_back(Entry{&child, std::move(identifier), 0});
            }
            std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.identifier < b.identifier; });
            for (auto& entry : entries) {
                if (!entry.node->directory) continue;
                entry.directory = tree.dirs.size();
                auto identifier = entry.identifier;
                tree.dirs.push_back(Dir{entry.node, std::move(identifier), index, {}, 0, 0});
            }
            tree.dirs[index].entries = std::move(entries);
        }
        if (tree.dirs.size() > 0xFFFF) throw std::runtime_error("Trop de répertoires pour l'ISO.");
        // Directory sizes: records never cross a sector.
        for (auto& dir : tree.dirs) {
            std::uint32_t used = 34 * 2; // "." and "..".
            std::uint32_t sectors = 1;
            for (const auto& entry : dir.entries) {
                const auto length = static_cast<std::uint32_t>(33 + entry.identifier.size() + (entry.identifier.size() % 2 == 0 ? 1 : 0));
                if (used + length > kSector) {
                    ++sectors;
                    used = 0;
                }
                used += length;
            }
            dir.bytes = sectors * kSector;
        }
        // Path tables (little and big endian).
        for (std::size_t index = 0; index < tree.dirs.size(); ++index) {
            const auto& dir = tree.dirs[index];
            for (int big = 0; big < 2; ++big) {
                auto& table = big ? tree.pathM : tree.pathL;
                table.push_back(static_cast<std::uint8_t>(dir.identifier.size()));
                table.push_back(0);
                table.resize(table.size() + 6); // Extent and parent, filled once placed.
                table.insert(table.end(), dir.identifier.begin(), dir.identifier.end());
                if (dir.identifier.size() % 2 != 0) table.push_back(0);
            }
        }
        return tree;
    };

    Tree primary = build(false);
    Tree joliet = build(true);

    // Layout: system area, descriptors (16 primary, 17 Joliet, 18 end),
    // path tables, directories, then the file data shared by both trees.
    const auto sectors = [](std::uint64_t bytes) { return static_cast<std::uint32_t>((bytes + kSector - 1) / kSector); };
    std::uint32_t next = 19;
    for (Tree* tree : {&primary, &joliet}) {
        tree->pathLLba = next;
        next += sectors(tree->pathL.size());
        tree->pathMLba = next;
        next += sectors(tree->pathM.size());
    }
    for (Tree* tree : {&primary, &joliet}) {
        for (auto& dir : tree->dirs) {
            dir.lba = next;
            next += dir.bytes / kSector;
        }
    }
    std::map<const Node*, std::uint32_t> fileLba;
    const std::function<void(const Node&)> place = [&](const Node& node) {
        for (const auto& [key, child] : node.children) {
            if (child.directory) {
                place(child);
            } else {
                fileLba[&child] = child.data.empty() ? 0 : next;
                next += sectors(child.data.size());
            }
        }
    };
    place(root_);
    const std::uint32_t total = next;

    // Path table extents and parents.
    for (Tree* tree : {&primary, &joliet}) {
        std::size_t offsetL = 0;
        std::size_t offsetM = 0;
        for (const auto& dir : tree->dirs) {
            const auto parent = static_cast<std::uint16_t>(dir.parent + 1);
            Put32Le(&tree->pathL[offsetL + 2], dir.lba);
            tree->pathL[offsetL + 6] = static_cast<std::uint8_t>(parent);
            tree->pathL[offsetL + 7] = static_cast<std::uint8_t>(parent >> 8);
            Put32Be(&tree->pathM[offsetM + 2], dir.lba);
            tree->pathM[offsetM + 6] = static_cast<std::uint8_t>(parent >> 8);
            tree->pathM[offsetM + 7] = static_cast<std::uint8_t>(parent);
            const auto length = 8 + dir.identifier.size() + (dir.identifier.size() % 2);
            offsetL += length;
            offsetM += length;
        }
    }

    const Clock clock;
    const auto record = [&](std::vector<std::uint8_t>& out, std::uint32_t lba, std::uint32_t bytes, bool directory,
                            const std::vector<std::uint8_t>& identifier) {
        const auto length = 33 + identifier.size() + (identifier.size() % 2 == 0 ? 1 : 0);
        const auto at = out.size();
        out.resize(at + length);
        auto* p = &out[at];
        p[0] = static_cast<std::uint8_t>(length);
        Put32Both(p + 2, lba);
        Put32Both(p + 10, bytes);
        clock.Record(p + 18);
        p[25] = directory ? 2 : 0;
        Put16Both(p + 28, 1);
        p[32] = static_cast<std::uint8_t>(identifier.size());
        std::copy(identifier.begin(), identifier.end(), p + 33);
    };

    const std::filesystem::path temporary = target.wstring() + L".tmp";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out) throw std::runtime_error("Impossible de créer l'image " + temporary.string());
        const auto write = [&](const std::vector<std::uint8_t>& bytes) {
            out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            const auto pad = (kSector - bytes.size() % kSector) % kSector;
            static const std::vector<char> zeros(kSector, 0);
            out.write(zeros.data(), static_cast<std::streamsize>(pad));
        };

        write(std::vector<std::uint8_t>(16 * kSector, 0));
        for (Tree* tree : {&primary, &joliet}) {
            std::vector<std::uint8_t> d(kSector, 0);
            d[0] = tree->joliet ? 2 : 1;
            std::copy_n("CD001", 5, &d[1]);
            d[6] = 1;
            const auto text = [&](std::size_t offset, std::size_t size, const std::string& value) {
                if (tree->joliet) {
                    for (std::size_t i = 0; i + 1 < size; i += 2) {
                        d[offset + i] = 0;
                        d[offset + i + 1] = ' ';
                    }
                    const auto ucs = Ucs2(value.substr(0, size / 2));
                    std::copy(ucs.begin(), ucs.end(), &d[offset]);
                } else {
                    std::fill_n(&d[offset], size, ' ');
                    std::copy_n(value.begin(), (std::min)(value.size(), size), &d[offset]);
                }
            };
            text(8, 32, "");
            text(40, 32, label_);
            Put32Both(&d[80], total);
            if (tree->joliet) {
                d[88] = '%';
                d[89] = '/';
                d[90] = 'E'; // UCS-2 level 3.
            }
            Put16Both(&d[120], 1);
            Put16Both(&d[124], 1);
            Put16Both(&d[128], static_cast<std::uint16_t>(kSector));
            Put32Both(&d[132], static_cast<std::uint32_t>(tree->pathL.size()));
            Put32Le(&d[140], tree->pathLLba);
            Put32Be(&d[148], tree->pathMLba);
            std::vector<std::uint8_t> root;
            record(root, tree->dirs[0].lba, tree->dirs[0].bytes, true, {0});
            std::copy(root.begin(), root.end(), &d[156]);
            text(190, 128, "");
            text(318, 128, "");
            text(446, 128, "");
            text(574, 128, "VIRTUALISEUR");
            text(702, 37, "");
            text(739, 37, "");
            text(776, 37, "");
            clock.Volume(&d[813]);
            clock.Volume(&d[830]);
            std::fill_n(&d[847], 16, '0');
            std::fill_n(&d[864], 16, '0');
            d[881] = 1;
            write(d);
        }
        {
            std::vector<std::uint8_t> d(kSector, 0);
            d[0] = 255;
            std::copy_n("CD001", 5, &d[1]);
            d[6] = 1;
            write(d);
        }
        for (Tree* tree : {&primary, &joliet}) {
            write(tree->pathL);
            write(tree->pathM);
        }
        for (Tree* tree : {&primary, &joliet}) {
            for (const auto& dir : tree->dirs) {
                std::vector<std::uint8_t> data;
                record(data, dir.lba, dir.bytes, true, {0});
                const auto& parent = tree->dirs[dir.parent];
                record(data, parent.lba, parent.bytes, true, {1});
                for (const auto& entry : dir.entries) {
                    std::vector<std::uint8_t> one;
                    if (entry.node->directory) {
                        const auto& child = tree->dirs[entry.directory];
                        record(one, child.lba, child.bytes, true, entry.identifier);
                    } else {
                        record(one, fileLba.at(entry.node), static_cast<std::uint32_t>(entry.node->data.size()), false, entry.identifier);
                    }
                    if (data.size() % kSector + one.size() > kSector) data.resize((data.size() / kSector + 1) * kSector, 0);
                    data.insert(data.end(), one.begin(), one.end());
                }
                data.resize(dir.bytes, 0);
                write(data);
            }
        }
        const std::function<void(const Node&)> files = [&](const Node& node) {
            for (const auto& [key, child] : node.children) {
                if (child.directory) files(child);
                else if (!child.data.empty()) write(child.data);
            }
        };
        files(root_);
        out.flush();
        if (!out) throw std::runtime_error("Erreur d'écriture de l'image " + temporary.string());
    }
    if (!MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        throw std::runtime_error("Impossible de remplacer l'image " + target.string());
    }
}

} // namespace virtualiseur::whp
