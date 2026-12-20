#pragma once  // NOLINT(llvm-header-guard)

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace swarm::initiator::http {

inline constexpr std::uint64_t kMaxStaticFileBytes = 16ULL * 1024ULL * 1024ULL;

struct StaticOptions {
    std::filesystem::path root;
    bool enabled = true;
};

// Finds a built web client under a project or installation directory.
[[nodiscard]] std::optional<std::filesystem::path> find_ui_root(const std::filesystem::path& base);

// Checks SWARM_UI_DIR, then the executable directory, its parent, the working
// directory and finally the build-time Vite output path.
[[nodiscard]] StaticOptions default_ui_options();

// Resolves URL paths under a fixed UI root and maps extensions to MIME types.
// HTTP serving reads files asynchronously and adds MIME/cache/security headers.
class StaticFiles {
   public:
    explicit StaticFiles(StaticOptions options);

    [[nodiscard]] bool available() const;
    [[nodiscard]] bool has_index() const;
    [[nodiscard]] const std::filesystem::path& root() const { return normalized_root_; }

    // Returns a regular file path inside root or std::nullopt for invalid,
    // escaping, directory, dotfile or missing targets.
    [[nodiscard]] std::optional<std::filesystem::path> resolve(std::string_view url_path) const;

    [[nodiscard]] static std::string_view mime_type(const std::filesystem::path& file_path);

   private:
    StaticOptions options_;
    std::filesystem::path normalized_root_;
    bool available_ = false;
};

}  // namespace swarm::initiator::http
