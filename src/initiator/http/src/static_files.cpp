#include "http/static_files.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace swarm::initiator::http {
namespace {

[[nodiscard]] std::string to_lower(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
[[nodiscard]] bool has_path_prefix(const std::filesystem::path& path, const std::filesystem::path& root) {
    const auto root_text = root.generic_string();
    const auto path_text = path.generic_string();
    if (path_text.size() < root_text.size()) {
        return false;
    }
    if (path_text.compare(0, root_text.size(), root_text) != 0) {
        return false;
    }
    return path_text.size() == root_text.size() || root_text.back() == '/' || path_text[root_text.size()] == '/';
}

[[nodiscard]] bool is_safe_segment(std::string_view segment) {
    if (segment.empty() || segment == "." || segment == "..") {
        return false;
    }
    if (segment.front() == '.') {
        return false;
    }
    return segment.find('\\') == std::string_view::npos && segment.find('\0') == std::string_view::npos;
}

[[nodiscard]] bool existing_directory(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::is_directory(path, ec) && !ec;
}

[[nodiscard]] std::filesystem::path executable_path() {
#ifdef _WIN32
    std::vector<wchar_t> buffer(32768);
    const auto size = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (size == 0 || size >= buffer.size()) {
        return {};
    }
    return std::filesystem::path{std::wstring{buffer.data(), size}};
#else
    std::error_code ec;
    auto path = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (ec) {
        return {};
    }
    return path;
#endif
}

[[nodiscard]] std::optional<std::filesystem::path> find_existing_ui(const std::filesystem::path& base) {
    for (const auto& candidate : {base / "ui", base / "ui" / "dist"}) {
        if (existing_directory(candidate)) {
            return candidate;
        }
    }
    return std::nullopt;
}

}  // namespace

StaticOptions default_ui_options() {
    if (const char* override_path = std::getenv("SWARM_UI_DIR"); override_path != nullptr && override_path[0] != '\0') {
        return StaticOptions{.root = std::filesystem::path{override_path}, .enabled = true};
    }
    std::error_code ec;
    const auto exe = executable_path();
    if (!exe.empty()) {
        const auto exe_dir = exe.parent_path();
        if (const auto found = find_existing_ui(exe_dir); found.has_value()) {
            return StaticOptions{.root = *found, .enabled = true};
        }
        if (const auto parent = exe_dir.parent_path(); !parent.empty()) {
            if (const auto found = find_existing_ui(parent); found.has_value()) {
                return StaticOptions{.root = *found, .enabled = true};
            }
        }
    }
    const auto cwd = std::filesystem::current_path(ec);
    if (!ec) {
        const auto dist = cwd / "ui" / "dist";
        if (existing_directory(dist)) {
            return StaticOptions{.root = dist, .enabled = true};
        }
    }
#ifdef SWARM_UI_DIST_DIR
    const auto compile_time = std::filesystem::path{SWARM_UI_DIST_DIR};
    if (existing_directory(compile_time)) {
        return StaticOptions{.root = compile_time, .enabled = true};
    }
#endif
    return StaticOptions{.root = exe.empty() ? (cwd / "ui" / "dist") : (exe.parent_path() / "ui"), .enabled = true};
}

StaticFiles::StaticFiles(StaticOptions options) : options_(std::move(options)) {
    if (!options_.enabled || options_.root.empty()) {
        return;
    }
    std::error_code ec;
    auto root = std::filesystem::weakly_canonical(options_.root, ec);
    if (ec || !std::filesystem::is_directory(root, ec) || ec) {
        return;
    }
    normalized_root_ = std::move(root);
    available_ = true;
}

bool StaticFiles::available() const { return available_; }

bool StaticFiles::has_index() const {
    if (!available_) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_regular_file(normalized_root_ / "index.html", ec) && !ec;
}

std::optional<std::filesystem::path> StaticFiles::resolve(std::string_view url_path) const {
    if (!available_ || url_path.empty() || url_path.front() != '/') {
        return std::nullopt;
    }
    if (url_path.find('\0') != std::string_view::npos || url_path.find('\\') != std::string_view::npos) {
        return std::nullopt;
    }

    std::string_view relative = url_path.substr(1);
    if (relative.empty()) {
        relative = "index.html";
    }

    std::filesystem::path candidate = normalized_root_;
    std::size_t start = 0;
    while (start <= relative.size()) {
        const auto slash = relative.find('/', start);
        const auto segment =
            slash == std::string_view::npos ? relative.substr(start) : relative.substr(start, slash - start);
        if (!is_safe_segment(segment)) {
            return std::nullopt;
        }
        candidate /= std::string{segment};
        if (slash == std::string_view::npos) {
            break;
        }
        start = slash + 1;
        if (start == relative.size()) {
            return std::nullopt;  // trailing slash / empty segment
        }
    }

    std::error_code ec;
    const auto canonical = std::filesystem::weakly_canonical(candidate, ec);
    if (ec || !has_path_prefix(canonical, normalized_root_)) {
        return std::nullopt;
    }
    if (!std::filesystem::is_regular_file(canonical, ec) || ec) {
        return std::nullopt;
    }
    return canonical;
}

std::string_view StaticFiles::mime_type(const std::filesystem::path& file_path) {
    const auto extension = to_lower(file_path.extension().string());
    if (extension == ".html") {
        return "text/html; charset=utf-8";
    }
    if (extension == ".js" || extension == ".mjs") {
        return "text/javascript; charset=utf-8";
    }
    if (extension == ".css") {
        return "text/css; charset=utf-8";
    }
    if (extension == ".json") {
        return "application/json";
    }
    if (extension == ".svg") {
        return "image/svg+xml";
    }
    if (extension == ".png") {
        return "image/png";
    }
    if (extension == ".jpg" || extension == ".jpeg") {
        return "image/jpeg";
    }
    if (extension == ".gif") {
        return "image/gif";
    }
    if (extension == ".webp") {
        return "image/webp";
    }
    if (extension == ".ico") {
        return "image/x-icon";
    }
    if (extension == ".woff") {
        return "font/woff";
    }
    if (extension == ".woff2") {
        return "font/woff2";
    }
    if (extension == ".wasm") {
        return "application/wasm";
    }
    return "application/octet-stream";
}

}  // namespace swarm::initiator::http
