// adapted from codecrafters provided lsp_client.hpp
#pragma once

#include <cstddef>
#include <cstdlib>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include <cpr/cpr.h>
#include <nlohmann/json.hpp>

namespace lsp {
  enum class operation {
    GO_TO_DEFINITION,
    FIND_REFERENCES,
    UNKNOWN
  };

  // Maps the LSP tool's `operation` argument to an operation, or UNKNOWN.
  operation get_lsp_op_from_cmd(const std::string& cmd);

  class client {
  public:
    client() {
      const char* value = std::getenv("CODECRAFTERS_LSP_URL");
      if (!value) throw std::runtime_error("Run with the course LSP transport");
      _url = value;
      _extension_language_map = call("configuration", nlohmann::json::object())
        .at("extensionToLanguage");
    }

    static std::optional<client> from_environment() {
      if (!std::getenv("CODECRAFTERS_LSP_URL")) return std::nullopt;
      return client{};
    }

    nlohmann::json call(const std::string& action, const nlohmann::json& payload) const {
      auto response = cpr::Post(cpr::Url{_url + "/" + action},
        cpr::Header{{"Content-Type", "application/json"}}, cpr::Body{payload.dump()},
        cpr::Timeout{10000});
      if (response.status_code != 200) throw std::runtime_error(response.text);
      return nlohmann::json::parse(response.text);
    }

    std::string get_language_id(const std::string& path) const;

    bool has_uri(const std::string& uri) const {
      return _open_docs.contains(uri);
    }

    // Opens the document with the server (didOpen) if it isn't open yet.
    // Returns whether the document is open afterwards.
    bool add_uri(const std::string& uri);

    // Sends the file's current content (didChange) if the document is open
    // and its content changed. Documents that aren't open are left alone:
    // they get fresh content when first opened. Returns false on failure.
    bool update_uri(const std::string& uri);

    // Runs update_uri on every open document, e.g. after a shell command
    // that may have changed files.
    void update_open_uris();

    void remove_uri(const std::string& uri) {
      _open_docs.erase(uri);
    }

    // The open document's version (starting at 1), or 0 if it isn't open.
    int get_uri_version(const std::string& uri) const {
      auto it = _open_docs.find(uri);
      return it == _open_docs.end() ? 0 : it->second.version;
    }
  private:
    struct doc_state {
      int version;
      size_t content_hash; // skips didChange when a file was rewritten unchanged
    };

    // Sends a notification; logs and returns false on failure.
    bool notify(const std::string& method, const nlohmann::json& params) const;

    std::string _url;
    nlohmann::json _extension_language_map;
    std::unordered_map<std::string, doc_state> _open_docs; // keyed by URI
  };
}
