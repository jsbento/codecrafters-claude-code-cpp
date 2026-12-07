// adapted from codecrafters provided lsp_client.hpp
#pragma once

#include <cstdlib>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>

#include <cpr/cpr.h>
#include <nlohmann/json.hpp>

namespace lsp {
  enum class operation {
    GoToDefinition,
    FindReferences,
    Unknown
  };

  namespace {
    static const std::unordered_map<std::string, operation> _cmd_map = {
      {"goToDefinition", operation::GoToDefinition},
      {"findReferences", operation::FindReferences}
    };
  }

  static operation get_lsp_op_from_cmd(const std::string& cmd) {
    auto it = _cmd_map.find(cmd);
    return (it != _cmd_map.end()) ? it->second : operation::Unknown;
  }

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
      return _open_uris.contains(uri);
    }

    void add_uri(const std::string& uri) {
      _open_uris.insert(uri);
    }

    void remove_uri(const std::string& uri) {
      _open_uris.erase(uri);
    }
  private:
    std::string _url;
    nlohmann::json _extension_language_map;

    std::set<std::string> _open_uris;
  };
}
