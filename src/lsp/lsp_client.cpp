#include <filesystem>

#include "lsp_client.hpp"

namespace lsp {
  std::string client::get_language_id(const std::string& path) const {
    const std::string ext = std::filesystem::path(path).extension().string();
    return _extension_language_map.value(ext, std::string{});
  }
}
