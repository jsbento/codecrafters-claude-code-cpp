#include <cstdlib>
#include <exception>
#include <filesystem>
#include <functional>
#include <future>
#include <iostream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "agents.hpp"
#include "utils/str.hpp"
#include "utils/fs.hpp"
#include "utils/os.hpp"
#include "parser.hpp"

namespace {
  using tool_handler = std::function<std::string(const json&, agent::ai_client&)>;
  constexpr size_t default_max_turns = 50;

  // Held by Write and Bash, the tools that change files, so concurrent agents
  // (parallel subagents) never interleave their edits. Each tool call holds
  // it whole, including its LSP sync, so diagnostics match the change made.
  std::mutex file_mutation_mutex;
  std::string run_agent_loop(agent::ai_client&, std::vector<agent::message>&, size_t max_turns = default_max_turns);

  // Formats a file URI for the model: relative to the working directory when
  // possible, absolute otherwise.
  std::string display_path(const std::string& uri) {
    const std::string path = utils::to_path(uri);
    std::error_code ec;
    const std::filesystem::path rel = std::filesystem::relative(path, std::filesystem::current_path(), ec);
    return (!ec && !rel.empty()) ? rel.string() : path;
  }

  // Each handler takes the tool call's parsed arguments and returns the text
  // sent back to the model. Errors are reported in that text so the model can
  // react to them.
  const std::unordered_map<std::string, tool_handler> tool_handlers = {
    {"Read", [](const json& args, agent::ai_client&) -> std::string {
      const auto path = args.at("file_path").get<std::string>();
      auto content = utils::read_file(path);
      if (!content) return "Error: could not read file: " + path;
      return *std::move(content);
    }},
    {"Write", [](const json& args, agent::ai_client& client) -> std::string {
      const auto path = args.at("file_path").get<std::string>();
      const auto content = args.at("content").get<std::string>();
      std::lock_guard l{ file_mutation_mutex };
      if (!utils::write_file(path, content)) return "Error: could not write file: " + path;
      std::string resp = "Wrote " + std::to_string(content.size()) + " bytes to " + path;
      if (lsp::client* lsp = client.lsp_client()) {
        const std::string uri = utils::to_uri(path);
        if (!lsp->update_uri(uri)) {
          std::cerr << "Failed updating LSP document for: " << path << '\n';
        } else {
          // Diagnostics arrive asynchronously. Wait for this edit's report so
          // the read before the next model request finds it; the result text
          // itself stays as is (append_new_diagnostics adds the feedback).
          lsp->wait_for_diagnostics(uri);
        }
      }
      return resp;
    }},
    {"Bash", [](const json& args, agent::ai_client& client) -> std::string {
      std::lock_guard l{ file_mutation_mutex };
      auto result = utils::exec_cmd(args.at("command").get<std::string>());
      std::string resp = result.exit_code == 0
        ? std::move(result.output)
        : "Exit code" + std::to_string(result.exit_code) + "\n" + result.output;
      // The command may have edited files the LSP has open.
      if (lsp::client* lsp = client.lsp_client()) lsp->update_open_uris();
      return resp;
    }},
    {"Skill", [](const json& args, agent::ai_client& client) -> std::string {
      const auto skill_name = args.at("name").get<std::string>();
      const auto skill_args = args.value("args", std::string{}); // optional in the tool schema

      const skills::skill* skill = client.find_skill(skill_name);
      if (skill == nullptr) return "No skill matching " + skill_name;

      std::string content = skill->get_content({.args = utils::split(skill_args, ' ')});
      if (skill->context() != "fork") return content;

      // Forked skills run in a fresh conversation; only the final reply comes back.
      std::vector<agent::message> messages{{.role = "user", .content = std::move(content)}};
      std::string result;
      try {
        result = run_agent_loop(client, messages);
      } catch (const std::runtime_error& e) {
        // Report to the parent model instead of aborting the whole run.
        return "Error: skill " + skill->name() + " failed: " + e.what();
      }
      return "Skill " + skill->name() + " ran in a separate context and returned: " + result;
    }},
    {"LSP", [](const json& args, agent::ai_client& client) -> std::string {
      lsp::client* lsp = client.lsp_client();
      if (lsp == nullptr) return "LSP not enabled";

      const auto op = args.at("operation").get<std::string>();
      const lsp::operation operation = lsp::get_lsp_op_from_cmd(op);
      if (operation == lsp::operation::UNKNOWN) return "Error: unsupported LSP operation: " + op;

      const auto file_path = args.at("filePath").get<std::string>();
      const int line = args.at("line").get<int>();
      const int character = args.at("character").get<int>();
      if (line < 1 || character < 1) return "Error: line and character are 1-based and must be >= 1";

      const std::string uri = utils::to_uri(file_path);
      if (!lsp->add_uri(uri)) return "Error: could not open " + file_path + " with the LSP server";

      json params = {
        {"textDocument", {{"uri", uri}}},
        {"position", {
          {"line", line - 1},
          {"character", character - 1}
        }}
      };

      try {
        switch (operation) {
          case lsp::operation::GO_TO_DEFINITION: {
            const json resp = lsp->call("request", {
              {"method", "textDocument/definition"},
              {"params", std::move(params)}
            });

            const json loc = resp.is_array()
                ? (resp.empty() ? json() : resp.front())
                : resp;
            if (loc.is_null()) return "No definition found";

            const auto& start = loc.at("range").at("start");
            return display_path(loc.at("uri").get<std::string>())
              + ":" + std::to_string(start.at("line").get<int>() + 1)
              + ":" + std::to_string(start.at("character").get<int>() + 1);
          }
          case lsp::operation::FIND_REFERENCES: {
            params["context"] = {{"includeDeclaration", true}};
            const json resp = lsp->call("request", {
              {"method", "textDocument/references"},
              {"params", std::move(params)}
            });
            if (!resp.is_array() || resp.empty()) return "No references found";

            // Group by file, keeping files in the order the server listed them.
            std::vector<std::string> files;
            std::unordered_map<std::string, std::vector<std::pair<int, int>>> file_refs;
            for (const json& entry : resp) {
              const auto& start = entry.at("range").at("start");
              auto [it, inserted] = file_refs.try_emplace(display_path(entry.at("uri").get<std::string>()));
              if (inserted) files.push_back(it->first);
              it->second.emplace_back(start.at("line").get<int>() + 1, start.at("character").get<int>() + 1);
            }

            std::string message = "Found " + std::to_string(resp.size()) + " references across " + std::to_string(files.size()) + " files:\n";
            for (const std::string& path : files) {
              message += "\n" + path + "\n";
              for (const auto& [ref_line, ref_char] : file_refs.at(path)) {
                message += "  Line " + std::to_string(ref_line) + ":" + std::to_string(ref_char) + "\n";
              }
            }
            return message;
          }
          case lsp::operation::UNKNOWN:
            break;
        }
      } catch (const std::exception& e) {
        return std::string("LSP error: ") + e.what();
      }
      return "Error: unsupported LSP operation: " + op;
    }}
  };

  // Tools that may run at the same time as each other. Write and Bash change
  // files, so each runs alone, in the order the model requested. Forked
  // skills count as concurrent: running subagents in parallel is the point;
  // file_mutation_mutex keeps their Writes and Bash commands from overlapping.
  bool runs_concurrently(const agent::tool_call& call) {
    const std::string& name = call.function.name;
    return name == "Read" || name == "LSP" || name == "Skill";
  }

  std::string run_tool(const agent::tool_call& call, agent::ai_client& client) {
    auto it = tool_handlers.find(call.function.name);
    if (it == tool_handlers.end()) return "Error: unknown tool: " + call.function.name;

    try {
      return it->second(json::parse(call.function.arguments), client);
    } catch (const json::exception& e) {
      return std::string("Error: invalid arguments: ") + e.what();
    }
  }

  // Reads queued LSP notifications and appends the diagnostics the model
  // hasn't seen to the latest tool result. Called before each model request.
  void append_new_diagnostics(agent::ai_client& client, std::vector<agent::message>& messages) {
    lsp::client* lsp = client.lsp_client();
    if (lsp == nullptr) return;
    lsp->drain_notifications();
    // Issues stay pending until there is a tool result to carry them.
    if (messages.empty() || messages.back().role != "tool") return;

    const std::vector<lsp::diagnostic> fresh = lsp->take_new_diagnostics();
    if (fresh.empty()) return;

    // Grouped by file (they arrive sorted by URI), relative path, 1-based positions.
    std::string text = "\n\n<new-diagnostics>The following new diagnostic issues were detected:\n";
    std::string last_uri;
    for (const lsp::diagnostic& d : fresh) {
      if (d.uri != last_uri) {
        text += display_path(d.uri) + ":\n";
        last_uri = d.uri;
      }
      text += "  [Line " + std::to_string(d.line + 1) + ":" + std::to_string(d.character + 1) + "] " + d.message + "\n";
    }
    text += "</new-diagnostics>";

    std::optional<std::string>& content = messages.back().content;
    if (!content) content.emplace();
    *content += text;
  }

  // Sends `messages` and runs requested tools until the model replies without
  // tool calls, then returns that reply's text. Throws std::runtime_error if
  // the model is still calling tools after `max_turns` requests.
  std::string run_agent_loop(agent::ai_client& client, std::vector<agent::message>& messages, size_t max_turns) {
    for (size_t turn = 0; turn < max_turns; turn++) {
      append_new_diagnostics(client, messages);
      client.do_req(messages);

      const size_t assistant_idx = messages.size() - 1;
      if (!messages[assistant_idx].tool_calls) {
        return messages[assistant_idx].content.value_or("");
      }

      // Copied: `messages` grows below, which may move the assistant message.
      const std::vector<agent::tool_call> calls = *messages[assistant_idx].tool_calls;
      std::vector<std::string> results(calls.size());

      // Runs of adjacent concurrent tools go in parallel; any other tool runs
      // alone. Results keep the model's order either way.
      for (size_t i = 0; i < calls.size();) {
        if (!runs_concurrently(calls[i])) {
          results[i] = run_tool(calls[i], client);
          i++;
          continue;
        }
        size_t end = i;
        while (end < calls.size() && runs_concurrently(calls[end])) end++;

        std::vector<std::future<std::string>> batch;
        for (size_t j = i; j < end; j++) {
          batch.push_back(std::async(std::launch::async, run_tool, std::cref(calls[j]), std::ref(client)));
        }
        // get() rethrows a tool's exception here, as a sequential call would.
        // If one throws, the remaining futures' destructors wait for their threads.
        for (size_t j = i; j < end; j++) results[j] = batch[j - i].get();
        i = end;
      }

      for (size_t i = 0; i < calls.size(); i++) {
        messages.push_back({
          .role = "tool",
          .content = std::move(results[i]),
          .tool_call_id = calls[i].id,
        });
      }
    }

    throw std::runtime_error("Agent loop exceeded " + std::to_string(max_turns) + " turns");
  }
}

int main(int argc, char* argv[]) {
  if (argc < 3 || std::string(argv[1]) != "-p") {
    std::cerr << "Expected first argument to be '-p'" << std::endl;
    return 1;
  }

  const std::string prompt = utils::trim(argv[2]);
  if (prompt.empty()) {
    std::cerr << "Prompt must not be empty" << std::endl;
    return 1;
  }

  const char* api_key_env = std::getenv("OPENROUTER_API_KEY");
  const char* base_url_env = std::getenv("OPENROUTER_BASE_URL");

  std::string api_key = api_key_env ? api_key_env : "";
  std::string base_url = base_url_env ? base_url_env : "https://openrouter.ai/api/v1";

  if (api_key.empty()) {
    std::cerr << "OPENROUTER_API_KEY is not set" << std::endl;
    return 1;
  }

  agent::ai_client client(std::move(base_url), std::move(api_key));
  client.set_model("anthropic/claude-haiku-4.5");

  std::vector<parser::input> inputs;
  parser::parse_input(client, prompt, inputs);

  std::vector<agent::message> messages;
  client.add_skill_messages(messages);

  for (const parser::input& input : inputs) {
    if (input.type == parser::input_type::COMMAND) {
      if (const skills::skill* skill = client.find_skill(input.command)) {
        messages.push_back({.role = "user", .content = skill->get_content(input)});
      }
    } else {
      messages.push_back({.role = "user", .content = input.content});
    }
  }

  try {
    std::cout << run_agent_loop(client, messages) << std::endl;
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << std::endl;
    return 1;
  }
}
