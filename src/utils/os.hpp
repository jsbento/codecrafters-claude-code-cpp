#pragma once

#include <string>

namespace utils {
  struct cmd_result {
    int exit_code;
    std::string output;
  };

  cmd_result exec_cmd(const std::string& cmd);
}
