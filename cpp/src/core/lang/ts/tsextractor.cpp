#include "core/lang/ts/tsextractor.hpp"
#include "core/graph.hpp"

#include "core/lang/languages.hpp"
#include "core/lang/ts/javascripttsextractor.hpp"
#include "core/lang/ts/pythontsextractor.hpp"

#include <filesystem>
#include <memory>
#include <mutex>
#include <string>

namespace qdcg::core::lang::ts {

std::shared_ptr<TSExtractor>
make_extractor(Lang lang, const std::filesystem::path &repo_root) {
  static std::mutex mutex;
  static std::unordered_map<std::string, std::shared_ptr<TSExtractor>>
      extractors;

  const std::string cache_key =
      std::to_string(static_cast<std::uint8_t>(lang)) + "|" +
      std::filesystem::absolute(repo_root).lexically_normal().generic_string();

  std::lock_guard lock(mutex);

  if (auto it = extractors.find(cache_key); it != extractors.end())
    return it->second;

  std::shared_ptr<TSExtractor> extractor;

  switch (lang) {
  case Lang::Unspecified:
    return nullptr;

  case Lang::Python:
    extractor = std::make_shared<PythonTSExtractor>(repo_root);
    break;

  case Lang::JavaScript:
    extractor = std::make_shared<JavaScriptTSExtractor>(repo_root);
    break;

  default:
    return nullptr;
  }

  extractors.emplace(cache_key, extractor);
  return extractor;
}

std::shared_ptr<TSExtractor>
make_extractor_for(const std::filesystem::path &repo_root,
                   const std::filesystem::path &path) {
  return make_extractor(lang_from_extension(path.extension().string()),
                        repo_root);
}

} // namespace qdcg::core::lang::ts
