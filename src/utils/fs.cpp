#include <cctype>
#include <fstream>
#include <sstream>

#include "fs.hpp"

namespace utils {
  std::optional<std::string> read_file(const std::filesystem::path& path) {
    std::ifstream file(path);
    if (!file.is_open()) return std::nullopt;

    std::ostringstream ss;
    ss << file.rdbuf();
    return ss.str();
  }

  std::string read_between(const std::filesystem::path& path, const std::string& start_delim, const std::string& end_delim) {
    std::ifstream file(path);
    std::string line, result;
    bool captured = false;

    while (std::getline(file, line)) {
      if (!captured) {
        size_t start = line.find(start_delim);
        if (start != std::string::npos) {
          captured = true;
          start += start_delim.length();

          size_t end = line.find(end_delim, start);
          if (end != std::string::npos) {
            return line.substr(start, end - start);
          }
          result += line.substr(start) + "\n";
        }
      } else {
        size_t end = line.find(end_delim);
        if (end != std::string::npos) {
          result += line.substr(0, end);
          break;
        }
        result += line + "\n";
      }
    }

    return result;
  }

  bool write_file(const std::filesystem::path& path, const std::string& content) {
    std::ofstream file(path);
    if (!file.is_open()) return false;

    file << content;
    return static_cast<bool>(file);
  }

  void read_dir(const std::filesystem::path& path, std::vector<std::filesystem::path>& out) {
    namespace fs = std::filesystem;

    if (!fs::is_directory(path)) return;

    for (const auto& entry : fs::directory_iterator(path)) {
      if (entry.is_directory()) {
        read_dir(entry.path(), out);
      } else {
        out.push_back(entry.path());
      }
    }
  }

  std::string to_uri(const std::string& path) {
    return "file://" + encode_path(to_absolute_path(path));
  }

  std::string to_path(const std::string& uri) {
    const std::string prefix = "file://";
    std::string s = uri.rfind(prefix, 0) == 0 ? uri.substr(prefix.size()) : uri;
    return decode_path(s);
  }

  std::string to_absolute_path(const std::string& path) {
    return std::filesystem::absolute(path).lexically_normal().string();
  }

  std::string uri_to_absolute_path(const std::string& uri) {
    return to_absolute_path(to_path(uri));
  }

  std::string encode_path(const std::string& path) {
    const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(path.size());
    for (unsigned char c : path) {
      bool safe = std::isalnum(c) || c == '-' || c == '.' || c == '_' ||
                  c == '~' || c == '/';
      if (safe) {
        out += static_cast<char>(c);
      } else {
        out += '%';
        out += hex[c >> 4];
        out += hex[c & 0xF];
      }
    }
    return out;
  }

  std::string decode_path(const std::string& path) {
    std::string out;
    out.reserve(path.size());
    for (size_t i = 0; i < path.size(); i++) {
      if (path[i] == '%' && i + 2 < path.size()) {
        auto hexval = [](char c) -> int {
          if (c >= '0' && c <= '9')
            return c - '0';
          if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
          if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
          return -1;
        };
        int hi = hexval(path[i + 1]), lo = hexval(path[i + 2]);
        if (hi >= 0 && lo >= 0) {
          out += static_cast<char>((hi << 4) | lo);
          i += 2;
          continue;
        }
      }
      out += path[i];
    }
    return out;
  }
}
