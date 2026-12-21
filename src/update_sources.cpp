/**
 * @file src/update_sources.cpp
 * @brief Compare published package versions with installed and upstream Sunshine releases.
 */

// standard includes
#include <algorithm>
#include <charconv>
#include <filesystem>
#include <format>

// lib includes
#include <nlohmann/json.hpp>

#ifdef _WIN32
  // platform includes
  #include <Windows.h>

  // local includes
  #include "platform/windows/utf_utils.h"
#endif

// local includes
#include "updates.h"

namespace updates {
  namespace {
#ifdef _WIN32
    /**
     * @brief Pin the packaged updater and PowerShell to their absolute paths, independent of the launch directory.
     * Request RemoteSigned for this process so the local script can run on Windows clients with default settings.
     * @param tag Validated release tag.
     * @return Command for the local update script, or empty if either path is unavailable.
     */
    std::string windows_update_command(std::string_view tag) {
      std::array<wchar_t, MAX_PATH> system_dir;
      if (const auto system_length = GetSystemDirectoryW(system_dir.data(), system_dir.size()); !system_length || system_length >= system_dir.size()) {
        return {};
      }
      std::array<wchar_t, MAX_PATH> executable;
      if (const auto exe_length = GetModuleFileNameW(nullptr, executable.data(), executable.size()); !exe_length || exe_length >= executable.size()) {
        return {};
      }
      const auto directory = std::filesystem::path {executable.data()}.parent_path();
      return utf_utils::to_utf8(std::format(LR"("{}\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy RemoteSigned -File "{}\scripts\sunshine-update.ps1" -Tag {})", system_dir.data(), directory.native(), std::wstring {tag.begin(), tag.end()}));
    }
#endif

    using version_t = std::array<unsigned, 3>;  ///< Numeric components of a Sunshine release.

    /**
     * @brief Accept only three numeric version components and an optional v prefix.
     * @param text Local build version or remote release tag.
     * @return Parsed version or no value for development builds and invalid tags.
     */
    std::optional<version_t> parse_version(std::string_view text) {
      if (text.starts_with('v')) {
        text.remove_prefix(1);
      }
      if (text.empty()) {
        return std::nullopt;
      }
      version_t version {};
      for (size_t i = 0; i < version.size(); ++i) {
        const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), version[i]);
        if (ec != std::errc {}) {
          return std::nullopt;
        }
        text.remove_prefix(end - text.data());
        if (i + 1 < version.size()) {
          if (!text.starts_with('.')) {
            return std::nullopt;
          }
          text.remove_prefix(1);
        }
      }
      return text.empty() ? std::optional {version} : std::nullopt;
    }

    /**
     * @brief Read a published release tag from the requested channel.
     * @param entry GitHub release object.
     * @param preview Whether the entry must be a pre-release.
     * @return Tag string, or an empty string for an unrelated or malformed entry.
     */
    std::string release_tag(const nlohmann::json &entry, bool preview) {
      const auto tag = entry.find("tag_name");
      if (tag == entry.end() || !tag->is_string() || entry.value("draft", nlohmann::json(false)) != false || entry.value("prerelease", nlohmann::json(false)) != preview) {
        return {};
      }
      return tag->get<std::string>();
    }

    /**
     * @brief Read a string from untrusted metadata without coercing other JSON types.
     * @param item Package entry.
     * @param key Property to read.
     * @return Text owned by the entry or an empty view.
     */
    std::string_view field(const nlohmann::json &item, const char *key) {
      const auto it = item.find(key);
      return it != item.end() && it->is_string() ? it->get_ref<const std::string &>() : std::string_view {};
    }

    /**
     * @brief Extract the source tag from a Sunshine formula in the LizardByte tap.
     * @param formula Formula text. Never evaluated as Ruby.
     * @return Quoted tag without the surrounding Ruby syntax.
     */
    std::string_view formula_tag(std::string_view formula) {
      const auto pos = formula.find("tag:");
      if (pos == std::string_view::npos) {
        return {};
      }
      formula.remove_prefix(pos + 4);
      const auto quote = formula.find_first_not_of(" \t");
      if (quote == std::string_view::npos || formula[quote] != '"') {
        return {};
      }
      formula.remove_prefix(quote + 1);
      const auto end = formula.find('"');
      return end == std::string_view::npos ? std::string_view {} : formula.substr(0, end);
    }

    /**
     * @brief Match a published pacman archive for the running architecture and channel.
     * @param name Release asset filename.
     * @param preview Select sunshine-git instead of sunshine.
     * @return Upstream version, excluding the package revision.
     */
    std::string_view archive_version(std::string_view name, bool preview) {
      using namespace std::string_view_literals;
      const auto prefix = preview ? "sunshine-git-"sv : "sunshine-"sv;
#if defined(__aarch64__) || defined(_M_ARM64)
      constexpr auto suffix = "-aarch64.pkg.tar.zst"sv;
#else
      constexpr auto suffix = "-x86_64.pkg.tar.zst"sv;
#endif
      if (!name.starts_with(prefix) || !name.ends_with(suffix)) {
        return {};
      }
      name.remove_prefix(prefix.size());
      name.remove_suffix(suffix.size());
      const auto revision = name.find('-');
      if (revision == std::string_view::npos || revision + 1 == name.size()) {
        return {};
      }
      return name.substr(0, revision);
    }

    /**
     * @brief Ignore incomplete uploads and packages for other distributions or architectures.
     * @param entry One result from the Cloudsmith package API.
     * @param target Distribution, release and architecture selected by the package builder.
     * @return Upstream version without the distribution revision, or an empty view.
     */
    std::string_view cloudsmith_version(const nlohmann::json &entry, std::string_view target) {
      const auto name = field(entry, "name");
      if ((name != "sunshine" && name != "Sunshine") || entry.value("is_sync_completed", nlohmann::json(false)) != true || entry.value("is_downloadable", nlohmann::json(false)) != true) {
        return {};
      }
      const auto distro = entry.find("distro");
      const auto release = entry.find("distro_version");
      const auto architectures = entry.find("architectures");
      if (distro == entry.end() || release == entry.end() || architectures == entry.end() || !architectures->is_array()) {
        return {};
      }
      const auto matches = [&](const auto &arch) {
        return std::format("{}/{}/{}", field(*distro, "slug"), field(*release, "slug"), field(arch, "name")) == target;
      };
      if (std::ranges::none_of(*architectures, matches)) {
        return {};
      }
      const auto version = field(entry, "version");
      return version.substr(0, version.find('-'));
    }

    /**
     * @brief Read the version from one package listing entry.
     * @param source Selected feed.
     * @param entry Listing entry.
     * @param preview Whether to include pre-releases.
     * @return Version string or an empty view for an unrelated entry.
     */
    std::string_view entry_version(std::string_view source, const nlohmann::json &entry, bool preview) {
      if (source == "winget" && field(entry, "type") == "dir") {
        return field(entry, "name");
      }
      if (source == "pacman" && field(entry, "state") == "uploaded") {
        return archive_version(field(entry, "name"), preview);
      }
      if (source == "flathub" && field(entry, "type") == "stable") {
        return field(entry, "version");
      }
      if (source == "aur" && field(entry, "Name") == "sunshine") {
        const auto version = field(entry, "Version");
        return version.substr(0, version.find('-'));
      }
      if (source == "copr" && field(entry, "state") == "succeeded") {
        const auto package = entry.find("source_package");
        if (package != entry.end() && field(*package, "name") == "Sunshine") {
          const auto version = field(*package, "version");
          return version.substr(0, version.find('-'));
        }
      }
      return {};
    }

    /**
     * @brief Choose the newest eligible GitHub release independently of package availability.
     * @param stable Latest stable release response.
     * @param releases Optional list of recent releases.
     * @return Selected tag or an empty string for an unsuccessful lookup.
     */
    std::string github_tag(std::string_view stable, std::optional<std::string_view> releases) {
      auto tag = release_tag(nlohmann::json::parse(stable, nullptr, false), false);
      auto version = parse_version(tag);
      if (!version || !releases) {
        return tag;
      }
      const auto entries = nlohmann::json::parse(*releases, nullptr, false);
      if (!entries.is_array()) {
        return {};
      }
      for (const auto &entry : entries) {
        const auto candidate = release_tag(entry, true);
        if (const auto parsed = parse_version(candidate); parsed && *parsed > *version) {
          tag = candidate;
          version = parsed;
        }
      }
      return tag;
    }
  }  // namespace

  std::string monitor_t::take_action(const result_t &result, std::string command, bool streaming) {
    if (streaming || command.empty() || (result.status != status_e::available && result.status != status_e::reported)) {
      return {};
    }
    // A later idle check must still offer the same release or a newer one.
    const auto &tag = result.tag;
    const auto version = parse_version(tag);
    if (!version || *version != announced || *version <= attempted) {
      return {};
    }
    attempted = *version;
#ifdef _WIN32
    if (command == "scripts/sunshine-update.ps1 {tag}") {
      return windows_update_command(tag);
    }
#endif
    // Expand only the numeric release tag. Never substitute a URL supplied by a feed.
    constexpr std::string_view placeholder = "{tag}";
    if (const auto pos = command.find(placeholder); pos != std::string::npos) {
      command.replace(pos, placeholder.size(), tag);
    }
    return command;
  }

  package_feed_t package_feed(std::string_view source, bool preview, std::string_view target) {
    // Only the package builder supplies the target. Filter before pagination, then verify each result.
    if (source == "cloudsmith") {
      const auto separator = target.rfind('/');
      if (separator == std::string_view::npos) {
        return {};
      }
      return {std::format("https://api.cloudsmith.io/v1/packages/lizardbyte/{}/?query=name%3A%5Esunshine%24%20distribution%3A{}%20architecture%3A{}&page_size=10", preview ? "beta" : "stable", target.substr(0, separator), target.substr(separator + 1)), nullptr};
    }

    // Neither config values nor downloaded metadata become request URLs.
    struct feed_t {
      std::string_view name;  ///< Configuration value.
      const char *list;  ///< JSON array key, or nullptr for a top-level array.
      const char *stable;  ///< Stable package metadata.
      const char *beta;  ///< Optional separate pre-release feed.
    };

    static constexpr std::array<feed_t, 6> feeds {{
      {"homebrew", nullptr, "https://raw.githubusercontent.com/LizardByte/homebrew-homebrew/master/Formula/s/sunshine.rb", "https://raw.githubusercontent.com/LizardByte/homebrew-homebrew/master/Formula/s/sunshine-beta.rb"},
      {"winget", nullptr, "https://api.github.com/repos/microsoft/winget-pkgs/contents/manifests/l/LizardByte/Sunshine", nullptr},
      {"pacman", "assets", "https://api.github.com/repos/LizardByte/pacman-repo/releases/tags/stable", "https://api.github.com/repos/LizardByte/pacman-repo/releases/tags/beta"},
      {"aur", "results", "https://aur.archlinux.org/rpc/v5/info?arg%5B%5D=sunshine", nullptr},
      {"flathub", "releases", "https://flathub.org/api/v2/appstream/dev.lizardbyte.app.Sunshine", nullptr},
      {"copr", "items", "https://copr.fedorainfracloud.org/api_3/build/list?ownername=lizardbyte&projectname=stable&packagename=Sunshine&status=succeeded&limit=10", "https://copr.fedorainfracloud.org/api_3/build/list?ownername=lizardbyte&projectname=beta&packagename=Sunshine&status=succeeded&limit=10"},
    }};
    const auto feed = std::ranges::find(feeds, source, &feed_t::name);
    if (feed == feeds.end()) {
      return {};
    }
    return {preview && feed->beta ? feed->beta : feed->stable, feed->list};
  }

  std::string parse_package_version(std::string_view source, bool preview, const char *list, std::string_view body, std::string_view target) {
    if (source == "homebrew") {
      const auto tag = formula_tag(body);
      return parse_version(tag) ? std::string(tag) : std::string {};
    }
    const auto response = nlohmann::json::parse(body, nullptr, false);
    if (list && !response.contains(list)) {
      return {};
    }
    const auto &entries = list ? response.at(list) : response;
    if (!entries.is_array()) {
      return {};
    }
    std::optional<version_t> latest;
    std::string tag;
    for (const auto &entry : entries) {
      const auto candidate = source == "cloudsmith" ? cloudsmith_version(entry, target) : entry_version(source, entry, preview);
      if (const auto version = parse_version(candidate); version > latest) {
        latest = version;
        tag = candidate;
      }
    }
    return tag;
  }

  result_t monitor_t::evaluate(std::string_view installed, std::string_view stable, std::optional<std::string_view> releases, std::optional<std::string_view> package) {
    using enum status_e;
    const auto local = parse_version(installed);
    if (!local) {
      return {failed, {}};
    }
    const auto github = github_tag(stable, releases);
    const auto upstream = parse_version(github);
    const auto candidate = package.value_or(github);
    const auto version = parse_version(candidate);
    result_t result {version ? current : failed, {}};
    if (version && *version > *local) {
      result.tag = candidate.starts_with('v') ? std::string(candidate) : std::format("v{}", candidate);
      result.status = *version > announced ? available : reported;
      announced = std::max(announced, *version);
    }

    // A delayed package must still trigger the action when it eventually arrives.
    if (package && upstream && *upstream > *local && *upstream > announced) {
      if (*upstream > announced_upstream) {
        announced_upstream = *upstream;
        result.upstream = github;
      } else if (result.status == current) {
        result.status = reported;
      }
    }
    return result;
  }
}  // namespace updates
