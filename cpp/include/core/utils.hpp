#pragma once

#include <filesystem>
#include <fstream>
#include <string>

namespace qdcg::core::utils {

inline std::string current_git_head(const std::filesystem::path &repo) {
  auto git_dir = repo / ".git";

  std::ifstream head(git_dir / "HEAD");
  if (!head)
    return {};

  std::string line;
  std::getline(head, line);

  if (line.size() >= 40 && line.find(':') == std::string::npos) {
    return line.substr(0, 40);
  }

  constexpr std::string_view prefix = "ref: ";
  if (!line.starts_with(prefix))
    return {};

  std::string ref = line.substr(prefix.size());

  if (std::ifstream ref_file(git_dir / ref); ref_file) {
    std::string hash;
    std::getline(ref_file, hash);

    if (hash.size() >= 40)
      return hash.substr(0, 40);
  }

  if (std::ifstream packed(git_dir / "packed-refs"); packed) {
    std::string pline;

    while (std::getline(packed, pline)) {
      if (pline.size() > 41 && pline[40] == ' ' && pline.substr(41) == ref) {
        return pline.substr(0, 40);
      }
    }
  }

  return {};
}

} // namespace qdcg::core::utils
