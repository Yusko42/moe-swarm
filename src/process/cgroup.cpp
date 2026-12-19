#include "cgroup.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <set>
#include <sstream>
#include <string_view>
#include <utility>

namespace swarm::process {
namespace {

namespace fs = std::filesystem;

std::ifstream open_file(const fs::path& path) {
    std::ifstream input(path);
    if (!input) {
        throw CgroupUnavailable("Не удалось открыть " + path.string());
    }
    return input;
}

[[noreturn]] void invalid_file(const fs::path& path) {
    throw CgroupUnavailable("Некорректные данные в " + path.string());
}

std::uint64_t number(const std::string& value, const fs::path& path) {
    std::uint64_t result{};
    const auto* end = value.data() + value.size();
    const auto [next, error] = std::from_chars(value.data(), end, result);
    if (error != std::errc{} || next != end) {
        invalid_file(path);
    }
    return result;
}

std::string read_value(const fs::path& path) {
    auto input = open_file(path);
    std::string value;
    std::string extra;
    if (!(input >> value) || (input >> extra) || !input.eof()) {
        invalid_file(path);
    }
    return value;
}

std::string read_descriptor_value(int fd, const fs::path& path) {
    if (::lseek(fd, 0, SEEK_SET) < 0) {
        throw CgroupUnavailable("Не удалось переместить позицию в " + path.string() + ": " + std::strerror(errno));
    }
    std::array<char, 64> buffer{};
    ssize_t size = 0;
    do {
        size = ::read(fd, buffer.data(), buffer.size());
    } while (size < 0 && errno == EINTR);
    if (size < 0) {
        throw CgroupUnavailable("Не удалось прочитать " + path.string() + ": " + std::strerror(errno));
    }
    if (size == 0) {
        invalid_file(path);
    }
    std::string value(buffer.data(), static_cast<std::size_t>(size));
    while (!value.empty() &&
           (value.back() == '\n' || value.back() == '\r' || value.back() == ' ' || value.back() == '\t')) {
        value.pop_back();
    }
    return value;
}

std::optional<std::uint64_t> read_limit(const fs::path& path) {
    const auto value = read_value(path);
    if (value == "max") {
        return std::nullopt;
    }
    return number(value, path);
}

CgroupCounters read_counters(const fs::path& path, std::initializer_list<const char*> required) {
    auto input = open_file(path);
    CgroupCounters counters;
    std::string name;
    std::string value;
    while (input >> name) {
        if (!(input >> value) || !counters.emplace(name, number(value, path)).second) {
            invalid_file(path);
        }
    }
    if (!input.eof() || !std::ranges::all_of(required, [&](const char* key) { return counters.contains(key); })) {
        invalid_file(path);
    }
    return counters;
}

std::string read_pressure(const fs::path& path) {
    auto input = open_file(path);
    std::string result;
    std::string line;
    bool some = false;
    bool full = false;
    while (std::getline(input, line)) {
        some = some || line.starts_with("some ");
        full = full || line.starts_with("full ");
        result += line + '\n';
    }
    if (!input.eof() || !some || !full) {
        invalid_file(path);
    }
    return result;
}

fs::path membership() {
    auto input = open_file("/proc/self/cgroup");
    std::string line;
    while (std::getline(input, line)) {
        constexpr std::string_view prefix = "0::";
        if (line.starts_with(prefix)) {
            fs::path group(line.substr(prefix.size()));
            if (group.is_absolute() && std::ranges::find(group, "..") == group.end()) {
                return group;
            }
        }
    }
    throw CgroupUnavailable("Не найдена текущая группа в /proc/self/cgroup");
}

// mountinfo escapes whitespace and backslashes as three octal digits.
fs::path mount_path(const std::string& field) {
    std::string decoded;
    for (std::size_t pos = 0; pos < field.size(); ++pos) {
        if (field[pos] == '\\' && field.size() - pos >= 4) {
            unsigned int code{};
            const auto* end = field.data() + pos + 4;
            const auto [next, error] = std::from_chars(field.data() + pos + 1, end, code, 8);
            if (error == std::errc{} && next == end) {
                decoded += static_cast<char>(code);
                pos += 3;
                continue;
            }
        }
        decoded += field[pos];
    }
    return decoded;
}

bool contains_self(const fs::path& directory) {
    std::ifstream procs(directory / "cgroup.procs");
    const auto self = getpid();
    pid_t pid{};
    while (procs >> pid) {
        if (pid == self) {
            return true;
        }
    }
    return false;
}

pid_t parent_pid(pid_t pid) {
    const auto path = fs::path("/proc") / std::to_string(pid) / "status";
    auto input = open_file(path);
    std::string line;
    while (std::getline(input, line)) {
        if (line.starts_with("PPid:")) {
            std::istringstream field(line.substr(5));
            pid_t parent{};
            if (field >> parent) {
                return parent;
            }
            break;
        }
    }
    invalid_file(path);
}

bool has_file(const fs::path& path) {
    std::error_code error;
    const bool present = fs::exists(path, error);
    if (error) {
        throw CgroupUnavailable(path.string() + ": " + error.message());
    }
    return present;
}

bool has_memory_controller(const fs::path& directory) {
    auto controllers = open_file(directory / "cgroup.controllers");
    std::string name;
    while (controllers >> name) {
        if (name == "memory") {
            return true;
        }
    }
    if (!controllers.eof()) {
        invalid_file(directory / "cgroup.controllers");
    }
    return false;
}

std::uint64_t mount_id(const fs::path& directory) {
    struct statx info {};
    if (statx(AT_FDCWD, directory.c_str(), 0, STATX_MNT_ID, &info) < 0 || (info.stx_mask & STATX_MNT_ID) == 0) {
        throw CgroupUnavailable("Не удалось определить точку монтирования для " + directory.string());
    }
    return info.stx_mnt_id;
}

std::optional<std::uint64_t> tighter(std::optional<std::uint64_t> first, std::optional<std::uint64_t> second) {
    if (!first) {
        return second;
    }
    return second ? std::min(*first, *second) : *first;
}

}  // namespace

CgroupUnavailable::CgroupUnavailable(const std::string& reason)
    : std::runtime_error("cgroup_unavailable: " + reason +
                         ". Проверьте cgroup v2, контроллер memory и доступ к пользовательскому systemd "
                         "(systemctl --user status, XDG_RUNTIME_DIR, DBUS_SESSION_BUS_ADDRESS).") {}

Cgroup::Cgroup(const std::filesystem::path& directory) : directory_(fs::absolute(directory).lexically_normal()) {
    if (directory_.has_relative_path() && !directory_.has_filename()) {
        directory_ = directory_.parent_path();
    }
}

Cgroup::~Cgroup() {
    if (memory_peak_fd_ >= 0) {
        ::close(memory_peak_fd_);
    }
}

Cgroup::Cgroup(Cgroup&& other) noexcept
    : directory_(std::move(other.directory_)), memory_peak_fd_(std::exchange(other.memory_peak_fd_, -1)) {}

Cgroup& Cgroup::operator=(Cgroup&& other) noexcept {
    if (this != &other) {
        if (memory_peak_fd_ >= 0) {
            ::close(memory_peak_fd_);
        }
        directory_ = std::move(other.directory_);
        memory_peak_fd_ = std::exchange(other.memory_peak_fd_, -1);
    }
    return *this;
}

Cgroup Cgroup::current() {
    const auto group = membership();
    auto mounts = open_file("/proc/self/mountinfo");
    std::string line;
    while (std::getline(mounts, line)) {
        const auto separator = line.find(" - ");
        if (separator == std::string::npos || !std::string_view{line}.substr(separator + 3).starts_with("cgroup2 ")) {
            continue;
        }
        std::istringstream fields(line);
        std::string skip;
        std::string root;
        std::string point;
        if (!(fields >> skip >> skip >> skip >> root >> point)) {
            invalid_file("/proc/self/mountinfo");
        }
        const auto mount = mount_path(point);
        const auto relative = group.lexically_relative(mount_path(root));
        if (!relative.empty() && *relative.begin() != ".." && contains_self(mount / relative)) {
            return Cgroup(mount / relative);
        }
        // A cgroup namespace can report membership relative to its own root.
        const auto namespaced = mount / group.relative_path();
        if (namespaced != mount / relative && contains_self(namespaced)) {
            return Cgroup(namespaced);
        }
    }
    throw CgroupUnavailable("Не найдена точка монтирования текущей группы cgroup v2");
}

bool Cgroup::is_root() const {
    return has_file(directory_ / "cgroup.controllers") && !has_file(directory_ / "cgroup.type");
}

bool Cgroup::contains_only_current_process_tree() const {
    if (read_counters(directory_ / "cgroup.stat", {"nr_descendants"}).at("nr_descendants") != 0) {
        return false;
    }
    const auto path = directory_ / "cgroup.procs";
    auto input = open_file(path);
    std::set<pid_t> members;
    pid_t pid{};
    while (input >> pid) {
        members.insert(pid);
    }
    if (!input.eof()) {
        invalid_file(path);
    }
    const auto self = getpid();
    return members.contains(self) && std::ranges::all_of(members, [&](pid_t member) {
               return member == self || (member > 0 && members.contains(parent_pid(member)));
           });
}

CgroupLimits Cgroup::read_limits() const {
    if (is_root()) {
        return {};
    }
    if (!has_file(directory_ / "memory.max") && !has_file(directory_ / "memory.swap.max") &&
        !has_file(directory_ / "memory.oom.group") && !has_memory_controller(directory_)) {
        return {};
    }
    const auto oom_group_path = directory_ / "memory.oom.group";
    const auto oom_group = read_value(oom_group_path);
    if (oom_group != "0" && oom_group != "1") {
        invalid_file(oom_group_path);
    }
    return {read_limit(directory_ / "memory.max"), read_limit(directory_ / "memory.swap.max"), oom_group == "1"};
}

CgroupAncestorLimits Cgroup::ancestor_limits() const {
    CgroupAncestorLimits result;
    const auto mount = mount_id(directory_);
    auto cursor = directory_;
    bool group_kill_below = false;
    while (cursor.has_relative_path()) {
        cursor = cursor.parent_path();
        if (cursor.empty() || mount_id(cursor) != mount || !has_file(cursor / "cgroup.controllers")) {
            break;
        }
        const auto parent = Cgroup(cursor).read_limits();
        group_kill_below = group_kill_below || parent.oom_group;
        if (parent.memory_max) {
            if (result.memory_boundary.empty()) {
                result.memory_boundary = cursor;
            }
            // A memcg OOM only honors group-kill flags up to the cgroup whose limit was hit.
            result.limits.oom_group = result.limits.oom_group || group_kill_below;
        }
        result.limits.memory_max = tighter(result.limits.memory_max, parent.memory_max);
        result.limits.swap_max = tighter(result.limits.swap_max, parent.swap_max);
    }
    return result;
}

void Cgroup::reset_memory_peak() const {
    const auto peak = directory_ / "memory.peak";
    const int fd = ::open(peak.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        throw CgroupUnavailable("Не удалось открыть " + peak.string() + ": " + std::strerror(errno));
    }

    if (::lseek(fd, 0, SEEK_SET) < 0 || ::write(fd, "0", 1) != 1 || ::lseek(fd, 0, SEEK_SET) < 0) {
        const int error = errno;
        ::close(fd);
        throw CgroupUnavailable("Не удалось сбросить " + peak.string() + ": " + std::strerror(error));
    }

    if (memory_peak_fd_ >= 0) {
        ::close(memory_peak_fd_);
    }
    memory_peak_fd_ = fd;
}

CgroupMetrics Cgroup::read_metrics() const {
    const auto current = directory_ / "memory.current";
    const auto peak = directory_ / "memory.peak";
    const auto limits = read_limits();
    const auto current_bytes = number(read_value(current), current);
    const auto peak_value = memory_peak_fd_ >= 0 ? read_descriptor_value(memory_peak_fd_, peak) : read_value(peak);
    return {limits,
            current_bytes,
            number(peak_value, peak),
            read_counters(directory_ / "memory.events", {"oom", "oom_kill"}),
            read_counters(directory_ / "memory.stat", {"anon", "file", "slab", "sock"}),
            read_pressure(directory_ / "memory.pressure"),
            read_counters(directory_ / "cpu.stat", {"usage_usec", "user_usec", "system_usec"}),
            read_limit(directory_ / "pids.max")};
}

}  // namespace swarm::process
