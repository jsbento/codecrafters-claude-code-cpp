#include <filesystem>
#include <functional>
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
    if (has_uri(uri)) return true;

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

    _open_docs[uri] = {.version = 1, .content_hash = hash};
    return true;
  }

  bool client::update_uri(const std::string& uri) {
    auto it = _open_docs.find(uri);
    if (it == _open_docs.end()) return true;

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

    it->second = {.version = version, .content_hash = hash};
    return true;
  }

  void client::update_open_uris() {
    // update_uri only modifies existing entries, so iterating is safe.
    for (const auto& [uri, state] : _open_docs) {
      if (!update_uri(uri)) std::cerr << "Failed updating LSP document: " << uri << '\n';
    }
  }
}
