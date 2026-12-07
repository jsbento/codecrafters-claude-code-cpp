#include <cstdlib>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "agents.hpp"
#include "utils/str.hpp"
#include "utils/fs.hpp"
#include "utils/os.hpp"
#include "parser.hpp"

namespace {
  using tool_handler = std::function<std::string(const json&, agent::ai_client&)>;
  constexpr size_t default_max_turns = 50;
  std::string run_agent_loop(agent::ai_client&, std::vector<agent::message>&, size_t max_turns = default_max_turns);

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
    {"Write", [](const json& args, agent::ai_client&) -> std::string {
      const auto path = args.at("file_path").get<std::string>();
      const auto content = args.at("content").get<std::string>();
      if (!utils::write_file(path, content)) return "Error: could not write file: " + path;
      return "Wrote " + std::to_string(content.size()) + " bytes to " + path;
    }},
    {"Bash", [](const json& args, agent::ai_client&) -> std::string {
      auto result = utils::exec_cmd(args.at("command").get<std::string>());
      if (result.exit_code == 0) return std::move(result.output);
      return "Exit code " + std::to_string(result.exit_code) + "\n" + result.output;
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

      const std::string op = args["operation"].get<std::string>();
      lsp::operation operation = lsp::get_lsp_op_from_cmd(op);
      if (operation == lsp::operation::Unknown) return "Error: unsupported LSP operation: " + op;

      const auto file_path = args.at("filePath").get<std::string>();
      const int line = args.at("line").get<int>();
      const int character = args.at("character").get<int>();
      if (line < 1 || character < 1) return "Error: line and character are 1-based and must be >= 1";

      const std::string uri = utils::to_uri(file_path);

      try {
        if (!lsp->has_uri(uri)) {
          const std::string abs_path = std::filesystem::absolute(file_path).lexically_normal().string();
          std::optional<std::string> content = utils::read_file(abs_path);
          if (!content) return "Failed reading file: " + abs_path;

          lsp->call("notify", {
            {"method", "textDocument/didOpen"},
            {"params", {
              {"textDocument", {
                {"uri", uri},
                {"languageId", lsp->get_language_id(abs_path)},
                {"version", 1},
                {"text", *std::move(content)}
              }}
            }}
          });
          lsp->add_uri(uri);
        }

        switch (operation) {
          case lsp::operation::GoToDefinition: {
            const json resp = lsp->call("request", {
              {"method", "textDocument/definition"},
              {"params", {
                {"textDocument", {{"uri", uri}}},
                {"position", {
                  {"line", line - 1},
                  {"character", character - 1}
                }}
              }}
            });

            const json loc = resp.is_array()
                ? (resp.empty() ? json() : resp.front())
                : resp;
            if (loc.is_null()) return "No definition found";

            const auto& start = loc.at("range").at("start");
            const std::string def_path = utils::to_path(loc.at("uri").get<std::string>());
            const int start_line = start.at("line").get<int>();
            const int start_char = start.at("character").get<int>();

            std::error_code ec;
            const std::filesystem::path rel = std::filesystem::relative(def_path, std::filesystem::current_path(), ec);
            const std::string path = (!ec && !rel.empty()) ? rel.string() : def_path;

            return path + ":" + std::to_string(start_line + 1) + ":" + std::to_string(start_char + 1);
          }
          case lsp::operation::FindReferences: {
            const json resp = lsp->call("request", {
              {"method", "textDocument/references"},
              {"params", {
                {"textDocument", {{"uri", uri}}},
                {"position", {
                  {"line", line - 1},
                  {"character", character - 1}
                }},
                {"context", {{"includeDeclaration", true}}}
              }}
            });
            if (resp.empty() || !resp.is_array()) return "No references found";

            std::vector<std::string> files;
            std::unordered_map<std::string, std::vector<std::pair<int, int>>> file_refs;
            for (const auto& entry : resp) {
              std::error_code ec;
              std::string path = std::filesystem::relative(utils::to_path(entry["uri"].get<std::string>()), std::filesystem::current_path(), ec);
              if (ec || path.empty()) continue;

              int line = entry["range"]["start"]["line"].get<int>() + 1;
              int character = entry["range"]["start"]["character"].get<int>() + 1;
              if (file_refs.find(path) == file_refs.end()) files.push_back(path);
              file_refs[path].push_back({line, character});
            }

            std::string message = "Found " + std::to_string(resp.size()) + " references across " + std::to_string(files.size()) + " files:\n";
            for (const auto& path : files) {
              message += "\n" + path + "\n";
              for (const auto&[line, character] : file_refs[path]) {
                message += "  Line " + std::to_string(line) + ":" + std::to_string(character) + "\n";
              }
            }
            return message;
          }
          default:
            return "Error: unsupported LSP operation: " + op;
        }
      } catch (const std::exception& e) {
        return std::string("LSP error: ") + e.what();
      }
    }}
  };

  std::string run_tool(const agent::tool_call& call, agent::ai_client& client) {
    auto it = tool_handlers.find(call.function.name);
    if (it == tool_handlers.end()) return "Error: unknown tool: " + call.function.name;

    try {
      return it->second(json::parse(call.function.arguments), client);
    } catch (const json::exception& e) {
      return std::string("Error: invalid arguments: ") + e.what();
    }
  }

  // Sends `messages` and runs requested tools until the model replies without
  // tool calls, then returns that reply's text. Throws std::runtime_error if
  // the model is still calling tools after `max_turns` requests.
  std::string run_agent_loop(agent::ai_client& client, std::vector<agent::message>& messages, size_t max_turns) {
    for (size_t turn = 0; turn < max_turns; turn++) {
      client.do_req(messages);

      const size_t assistant_idx = messages.size() - 1;
      if (!messages[assistant_idx].tool_calls) {
        return messages[assistant_idx].content.value_or("");
      }

      // Reserve up front so the reference below survives the push_backs,
      // avoiding a copy of the tool call list.
      messages.reserve(messages.size() + messages[assistant_idx].tool_calls->size());
      for (const agent::tool_call& call : *messages[assistant_idx].tool_calls) {
        messages.push_back({
          .role = "tool",
          .content = run_tool(call, client),
          .tool_call_id = call.id,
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
