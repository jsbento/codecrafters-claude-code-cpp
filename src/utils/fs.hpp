#pragma once

#include <string>
#include <optional>
#include <filesystem>
#include <vector>

namespace utils {
  std::optional<std::string> read_file(const std::filesystem::path& path);
  std::string read_between(const std::filesystem::path& path, const std::string& start_delim, const std::string& end_delim);

  bool write_file(const std::filesystem::path& path, const std::string& content);

  void read_dir(const std::filesystem::path& path, std::vector<std::filesystem::path>& out);

  std::string to_uri(const std::string& path);
  std::string to_path(const std::string& uri);
  std::string to_absolute_path(const std::string& path);
  std::string uri_to_absolute_path(const std::string& uri);

  std::string encode_path(const std::string& path);
  std::string decode_path(const std::string& path);
}
