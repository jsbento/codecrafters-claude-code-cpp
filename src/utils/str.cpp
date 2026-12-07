#include <sstream>

#include "str.hpp"

namespace utils {
  std::string trim(const std::string& str) {
    const std::string whitespace = " \t\n\r\f\v";

    size_t start = str.find_first_not_of(whitespace);
    if (start == std::string::npos) return "";

    size_t end = str.find_last_not_of(whitespace);
    return str.substr(start, end - start + 1);
  }

  std::vector<std::string> split(const std::string& str, char delim) {
    std::vector<std::string> parts;
    std::stringstream ss(str);
    std::string part;

    while (std::getline(ss, part, delim)) {
      if (!part.empty()) parts.push_back(std::move(part));
    }
    return parts;
  }

  std::string join(const std::vector<std::string>& words, const std::string& sep) {
    std::string out;
    for (size_t i = 0; i < words.size(); i++) {
      if (i > 0) out += sep;
      out += words[i];
    }
    return out;
  }
}
