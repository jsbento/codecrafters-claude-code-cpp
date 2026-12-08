// adapted from codecrafters provided lsp_client.hpp
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <mutex>
#include <vector>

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

  // One issue from a publishDiagnostics report. Positions are zero-based, as
  // the server sends them.
  struct diagnostic {
    std::string uri;
    int line;
    int character;
    std::string message;

    // Same issue: used to tell new issues from ones already shown.
    bool same_issue(const diagnostic& o) const {
      return line == o.line && character == o.character && message == o.message;
    }
  };

  class client {
  public:
    client() {
      const char* value = std::getenv("CODECRAFTERS_LSP_URL");
      if (!value) throw std::runtime_error("Run with the course LSP transport");
      _url = value;
      _extension_language_map = call("configuration", nlohmann::json::object())
        .at("extensionToLanguage");
    }

    // Holds mutexes, and is shared by every agent: never copied or moved.
    client(const client&) = delete;
    client& operator=(const client&) = delete;

    static bool available() { return std::getenv("CODECRAFTERS_LSP_URL") != nullptr; }

    nlohmann::json call(const std::string& action, const nlohmann::json& payload) const {
      auto response = cpr::Post(cpr::Url{_url + "/" + action},
        cpr::Header{{"Content-Type", "application/json"}}, cpr::Body{payload.dump()},
        cpr::Timeout{10000});
      if (response.status_code != 200) throw std::runtime_error(response.text);
      return nlohmann::json::parse(response.text);
    }

    std::string get_language_id(const std::string& path) const;

    // All public methods are safe to call from several threads at once
    // (concurrent tool calls and subagents share one client).

    bool has_uri(const std::string& uri) const {
      std::lock_guard l{ _docs_mutex };
      return _open_docs.contains(uri);
    }

    // Opens the document with the server (didOpen) if it isn't open yet.
    // Returns whether the document is open afterwards.
    bool add_uri(const std::string& uri);

    // Call after the file at `uri` was written. Sends its current content:
    // didChange if the document is open and its content changed, didOpen if
    // it isn't open yet (the server would otherwise keep a stale copy).
    // Files with no configured language are skipped. Returns false on failure.
    bool update_uri(const std::string& uri);

    // Runs update_uri on every open document, e.g. after a shell command
    // that may have changed files.
    void update_open_uris();

    void remove_uri(const std::string& uri) {
      std::scoped_lock l{ _docs_mutex, _mutex };
      _open_docs.erase(uri);
      _reported_versions.erase(uri);
      _current.erase(uri);
      _shown.erase(uri);
    }

    // The open document's version (starting at 1), or 0 if it isn't open.
    int get_uri_version(const std::string& uri) const {
      std::lock_guard l{ _docs_mutex };
      auto it = _open_docs.find(uri);
      return it == _open_docs.end() ? 0 : it->second.version;
    }

    // After a sync (update_uri), polls until the server has reported
    // diagnostics for `uri`'s current version, then until a poll waits
    // `settle` with nothing new (edits often cause diagnostics in other files,
    // published separately). Gives up at `timeout` overall. Returns whether
    // the file's own report arrived. Returns at once for a file that isn't
    // open, or whose current version was already reported. The reports are
    // only stored: take_new_diagnostics hands them to the model.
    bool wait_for_diagnostics(const std::string& uri,
      std::chrono::milliseconds timeout = std::chrono::milliseconds(2000),
      std::chrono::milliseconds settle = std::chrono::milliseconds(150));

    // Reads queued notifications without waiting (timeoutMs 0) and stores
    // their diagnostics reports. Call before each model request.
    void drain_notifications() { poll_notifications(0); }

    // Issues in the current reports that are absent from what was last shown
    // for their file, grouped by file. Marks them shown: an issue is not
    // returned again unless a report clears it and a later one brings it back.
    std::vector<diagnostic> take_new_diagnostics();
  private:
    struct doc_state {
      int version;
      size_t content_hash; // skips didChange when a file was rewritten unchanged
    };

    // Sends a notification; logs and returns false on failure.
    bool notify(const std::string& method, const nlohmann::json& params) const;

    // update_uri's body; the caller holds _docs_mutex.
    bool update_uri_locked(const std::string& uri);

    // Sends didOpen and records the document; the caller holds _docs_mutex
    // and has checked that it isn't open.
    bool open_uri_locked(const std::string& uri);

    // Reads the notification queue after the saved cursor, waiting up to
    // `timeout_ms` for something to arrive, and stores any diagnostics
    // reports. Returns whether any notification came back.
    bool poll_notifications(int timeout_ms);

    // Stores one publishDiagnostics params object. The caller holds _mutex.
    void apply_report_locked(const nlohmann::json& params);

    std::string _url;
    nlohmann::json _extension_language_map;
    std::unordered_map<std::string, doc_state> _open_docs; // keyed by URI
    // Diagnostics state, keyed by URI (std::map: files come out in a stable order).
    std::map<std::string, std::vector<diagnostic>> _current; // latest accepted report
    std::map<std::string, std::vector<diagnostic>> _shown;   // last shown to the model
    // Latest document version the server reported diagnostics for.
    std::unordered_map<std::string, int> _reported_versions;
    // Where the next queue read starts; only touched under _poll_mutex.
    int _cursor = 0;

    // Serializes document syncs (didOpen/didChange stay in version order) and
    // every _open_docs access from the public methods.
    mutable std::mutex _docs_mutex;
    // Serializes queue reads, so each batch is applied once and in order.
    std::mutex _poll_mutex;
    // Guards the diagnostics state above, and writes to _open_docs against
    // report handling, which reads _open_docs holding only this one.
    // Lock order: _docs_mutex or _poll_mutex first, then _mutex.
    std::mutex _mutex;
  };
}
