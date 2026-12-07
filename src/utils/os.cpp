#include <array>
#include <cstdio>

#include <sys/wait.h>

#include "os.hpp"

namespace utils {
  cmd_result exec_cmd(const std::string& cmd) {
    // Group the command so stderr is captured for every part of a compound
    // command (`a; b`), not just the last one. The newline ends any trailing
    // `#` comment before the closing brace.
    const std::string full_cmd = "{ " + cmd + "\n} 2>&1";
    FILE* pipe = popen(full_cmd.c_str(), "r");
    if (!pipe) return {-1, "Error: failed to start command"};

    std::array<char, 4096> buffer;
    std::string output;
    size_t n;
    while ((n = fread(buffer.data(), 1, buffer.size(), pipe)) > 0) {
      output.append(buffer.data(), n);
    }

    int status = pclose(pipe);
    int exit_code = (status != -1 && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;
    return {exit_code, std::move(output)};
  }
}
