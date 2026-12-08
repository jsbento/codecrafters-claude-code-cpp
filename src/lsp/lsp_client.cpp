#include <filesystem>
#include <functional>
#include <algorithm>
#include <chrono>
#include <iostream>

#include "lsp_client.hpp"
#include "../utils/fs.hpp"

using json = nlohmann::json;

namespace lsp {
  operation get_lsp_op_from_cmd(const std::string& cmd) {
    static const std::unordered_map<std::string, operation> cmd_map = {
      {"goToDefinition", operation::GO_TO_DEFINITION},
      {"findReferences", operation::FIND_REFERENCES}
    };
    auto it = cmd_map.find(cmd);
    return it != cmd_map.end() ? it->second : operation::UNKNOWN;
  }

  std::string client::get_language_id(const std::string& path) const {
    const std::string ext = std::filesystem::path(path).extension().string();
    return _extension_language_map.value(ext, std::string{});
  }

  bool client::notify(const std::string& method, const json& params) const {
    try {
      call("notify", {{"method", method}, {"params", params}});
      return true;
    } catch (const std::exception& e) {
      std::cerr << "LSP error (" << method << "): " << e.what() << '\n';
      return false;
    }
  }

  bool client::add_uri(const std::string& uri) {
    std::lock_guard docs_lock{ _docs_mutex };
    if (_open_docs.contains(uri)) return true;
    return open_uri_locked(uri);
  }

  bool client::open_uri_locked(const std::string& uri) {
    const std::string abs_path = utils::uri_to_absolute_path(uri);
    std::optional<std::string> content = utils::read_file(abs_path);
    if (!content) return false;

    const size_t hash = std::hash<std::string>{}(*content);
    const bool sent = notify("textDocument/didOpen", {
      {"textDocument", {
        {"uri", uri},
        {"languageId", get_language_id(abs_path)},
        {"version", 1},
        {"text", *std::move(content)}
      }}
    });
    if (!sent) return false;

    std::lock_guard l{ _mutex };
    _open_docs[uri] = {.version = 1, .content_hash = hash};
    return true;
  }

  bool client::update_uri(const std::string& uri) {
    std::lock_guard docs_lock{ _docs_mutex };
    return update_uri_locked(uri);
  }

  bool client::update_uri_locked(const std::string& uri) {
    auto it = _open_docs.find(uri);
    if (it == _open_docs.end()) {
      // The server's copy of a closed file is whatever it read from disk
      // earlier, so an edit must be sent or queries (e.g. findReferences)
      // return stale positions. Files the server has no language for are
      // not its concern.
      if (get_language_id(utils::uri_to_absolute_path(uri)).empty()) return true;
      return open_uri_locked(uri);
    }

    std::optional<std::string> content = utils::read_file(utils::uri_to_absolute_path(uri));
    if (!content) return false;

    const size_t hash = std::hash<std::string>{}(*content);
    if (hash == it->second.content_hash) return true;

    const int version = it->second.version + 1;
    const bool sent = notify("textDocument/didChange", {
      {"textDocument", {
        {"uri", uri},
        {"version", version}
      }},
      {"contentChanges", json::array({
        {{"text", *std::move(content)}}
      })}
    });
    if (!sent) return false;

    std::lock_guard l{ _mutex };
    it->second = {.version = version, .content_hash = hash};
    return true;
  }

  void client::update_open_uris() {
    std::lock_guard docs_lock{ _docs_mutex };
    // update_uri_locked only modifies existing entries, so iterating is safe.
    for (const auto& [uri, state] : _open_docs) {
      if (!update_uri_locked(uri)) std::cerr << "Failed updating LSP document: " << uri << '\n';
    }
  }

  bool client::poll_notifications(int timeout_ms) {
    std::lock_guard poll_lock{ _poll_mutex };
    json resp;
    try {
      resp = call("notifications", {{"after", _cursor}, {"timeoutMs", timeout_ms}});
    } catch (const std::exception& e) {
      std::cerr << "LSP error (notifications): " << e.what() << '\n';
      return false;
    }
    // Every returned cursor applies to the next read, even for an empty batch
    // or one with only unrelated notifications.
    if (resp.contains("cursor") && resp["cursor"].is_number_integer()) _cursor = resp["cursor"].get<int>();

    const json notifications = resp.value("notifications", json::array());
    if (!notifications.is_array() || notifications.empty()) return false;

    std::lock_guard l{ _mutex };
    for (const json& note : notifications) {
      if (note.value("method", std::string{}) != "textDocument/publishDiagnostics") continue;
      if (note.contains("params") && note["params"].is_object()) apply_report_locked(note["params"]);
    }
    return true;
  }

  void client::apply_report_locked(const json& params) {
    if (!params.contains("uri")) return;
    const std::string uri = params["uri"].get<std::string>();

    // A versioned report counts only for the version last sent for its file;
    // others are stale. An unversioned one describes the server's current view.
    auto doc = _open_docs.find(uri);
    const int sent = doc == _open_docs.end() ? 0 : doc->second.version;
    const bool versioned = params.contains("version") && params["version"].is_number_integer();
    const int version = versioned ? params["version"].get<int>() : sent;
    if (versioned && version != sent) return;

    std::vector<diagnostic> report;
    for (const json& d : params.value("diagnostics", json::array())) {
      const json& start = d.at("range").at("start");
      report.push_back({
        .uri = uri,
        .line = start.at("line").get<int>(),
        .character = start.at("character").get<int>(),
        .message = d.value("message", std::string{}),
      });
    }

    // Shown issues this report no longer has are forgotten, so they count as
    // new if a later report brings them back. An empty report clears the file.
    auto& shown = _shown[uri];
    std::erase_if(shown, [&](const diagnostic& old) {
      return std::ranges::none_of(report, [&](const diagnostic& d) { return d.same_issue(old); });
    });
    _current[uri] = std::move(report);

    int& reported = _reported_versions[uri];
    reported = std::max(reported, version);
  }

  bool client::wait_for_diagnostics(const std::string& uri,
      std::chrono::milliseconds timeout, std::chrono::milliseconds settle) {
    const int version = get_uri_version(uri);
    if (version == 0) return false;

    auto reported = [&] {
      std::lock_guard l{ _mutex };
      auto it = _reported_versions.find(uri);
      return it != _reported_versions.end() && it->second >= version;
    };
    if (reported()) return true; // e.g. rewritten with unchanged content

    using namespace std::chrono;
    const auto deadline = steady_clock::now() + timeout;
    auto remaining_ms = [&] {
      return static_cast<int>(std::max<long long>(0, duration_cast<milliseconds>(deadline - steady_clock::now()).count()));
    };

    // The server answers as soon as a notification arrives, so short waits
    // cost nothing; capped so a wait never outlives the deadline by much.
    while (!reported()) {
      const int wait = std::min(remaining_ms(), 500);
      if (wait == 0) return false;
      poll_notifications(wait);
    }

    // Collect follow-on reports (other files affected by this edit) until a
    // poll comes back empty.
    while (true) {
      const int wait = std::min<int>(remaining_ms(), static_cast<int>(settle.count()));
      if (wait == 0 || !poll_notifications(wait)) break;
    }
    return true;
  }

  std::vector<diagnostic> client::take_new_diagnostics() {
    std::vector<diagnostic> fresh;
    std::lock_guard l{ _mutex };
    for (const auto& [uri, report] : _current) {
      auto& shown = _shown[uri];
      for (const diagnostic& d : report) {
        if (std::ranges::any_of(shown, [&](const diagnostic& s) { return s.same_issue(d); })) continue;
        fresh.push_back(d);
        shown.push_back(d);
      }
    }
    return fresh;
  }
}
