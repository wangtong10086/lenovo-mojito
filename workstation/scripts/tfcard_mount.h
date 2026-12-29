// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <charconv>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mojito::tf {

constexpr char kRoot[] = "/mnt/deb_root";
constexpr char kTarget[] = "/mnt/deb_root/media/TF";
constexpr char kPublic[] = "/mnt/media_rw/";
constexpr char kUser[] = "/mnt/user/0/";

struct Mount {
    unsigned id = 0, major = 0, minor = 0;
    std::string path;
    bool readOnly = false;

    bool sameDevice(const Mount& other) const {
        return major == other.major && minor == other.minor;
    }
    bool sameMount(const Mount& other) const {
        return id == other.id && path == other.path && sameDevice(other);
    }
};

inline bool number(std::string_view s, unsigned& out) {
    if (s.empty()) return false;
    const auto result = std::from_chars(s.data(), s.data() + s.size(), out);
    return result.ec == std::errc{} && result.ptr == s.data() + s.size();
}

inline bool fatId(std::string_view name) {
    if (name.size() != 9 || name[4] != '-') return false;
    for (size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        if (i != 4 && !(c >= '0' && c <= '9') && !(c >= 'A' && c <= 'F') &&
            !(c >= 'a' && c <= 'f')) return false;
    }
    return true;
}

inline std::string_view token(std::string_view& s, char separator = ' ') {
    auto n = s.find(separator);
    const auto result = s.substr(0, n);
    s.remove_prefix(n == s.npos ? s.size() : n + 1);
    return result;
}

inline bool option(std::string_view s, std::string_view key) {
    while (!s.empty()) if (token(s, ',') == key) return true;
    return false;
}

// The MMC device and UUID are paired using the kernel's mount table. Never
// enumerate a card's contents, mount its block device or expose /mnt/media_rw.
struct Table {
    bool valid = true;
    bool root = false;
    bool occupied = false;
    std::optional<Mount> target;
    std::vector<Mount> cards, views;

    void add(std::string_view line) {
        Mount m;
        auto id = token(line);
        token(line);  // parent ID
        auto dev = token(line);
        auto subdir = token(line);
        auto path = token(line);
        if (path != kTarget && path != kRoot && path != "/mnt/deb_root/media" &&
            path.find(kPublic) != 0 && path.find(kUser) != 0) return;
        auto options = token(line);
        const auto dash = line.find("- ");
        if (dash == line.npos || !number(id, m.id) || !m.id ||
            !number(token(dev, ':'), m.major) || !number(dev, m.minor)) {
            valid = false;
            return;
        }
        line.remove_prefix(dash + 2);
        auto fs = token(line);
        auto src = token(line);
        if (path == kRoot) {
            constexpr std::string_view prefix = "/dev/block/loop";
            unsigned loop;
            if (root || m.major != 7 || fs != "ext4" || subdir != "/" ||
                src.find(prefix) != 0 || !number(src.substr(prefix.size()), loop) ||
                !option(options, "rw")) {
                valid = false;
            }
            root = true;
            return;
        }
        if (path == "/mnt/deb_root/media") {
            valid = false;  // Never traverse an unrelated filesystem.
            return;
        }
        if (path == kTarget) {
            if (occupied) valid = false;
            occupied = true;
        }
        if (subdir != "/" || !option(options, "noexec") || !option(options, "nosuid") ||
            !option(options, "nodev")) return;
        m.path = path;
        m.readOnly = option(options, "ro");
        if (m.readOnly == option(options, "rw")) return;
        if (path.find(kPublic) == 0 && m.major == 179 && (fs == "vfat" || fs == "exfat") &&
            src == "/dev/block/vold/public:179," + std::to_string(m.minor) &&
            fatId(path.substr(sizeof(kPublic) - 1))) {
            cards.push_back(m);
        } else if (fs == "fuse" && src == "/dev/fuse" && m.major == 0 &&
                   option(token(line), "allow_other")) {
            if (path == kTarget) target = m;
            else if (path.find(kUser) == 0 && fatId(path.substr(sizeof(kUser) - 1))) {
                views.push_back(m);
            }
        }
    }

    std::optional<Mount> source() const {
        if (!valid || !root || cards.size() != 1) return {};
        auto name = cards.front().path.substr(sizeof(kPublic) - 1);
        std::optional<Mount> result;
        for (const auto& v : views) {
            if (v.path != kUser + name) continue;
            if (result) return {};  // Ambiguous stacked mounts.
            result = v;
        }
        return result;
    }
};

enum class Action { Ignore, Attach, Keep, Detach };

inline Action decide(const Table& t, const std::optional<Mount>& owned) {
    if (!t.valid || !t.root) return Action::Ignore;
    auto s = t.source();
    if (!t.occupied) return s ? Action::Attach : Action::Ignore;
    if (!t.target) return Action::Ignore;
    if (s && t.target->sameDevice(*s) && t.target->readOnly == s->readOnly) return Action::Keep;
    if (owned && owned->sameMount(*t.target)) return Action::Detach;
    return Action::Ignore;
}

}  // namespace mojito::tf
