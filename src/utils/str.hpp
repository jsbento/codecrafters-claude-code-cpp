#pragma once

#include <string>
#include <vector>

namespace utils {
  std::string trim(const std::string& str);
  std::vector<std::string> split(const std::string& str, char delim);
  std::string join(const std::vector<std::string>& parts, const std::string& sep = " ");
}
