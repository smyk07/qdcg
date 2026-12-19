#pragma once

#include "core/lang/ts/tsextractor.hpp"

namespace qdcg::core::lang::ts {

struct JavaScriptSharedState;

struct JavaScriptTSExtractor : public TSExtractor {

public:
  explicit JavaScriptTSExtractor(std::filesystem::path repo_root);

  Lang language() const override { return Lang::JavaScript; }

  std::string module_name(const std::filesystem::path &abs_path) const override;

  SynResult extract_syn(const std::filesystem::path &abs_path) override;

  SemaResult extract_sema(const Graph &graph,
                          const std::filesystem::path &abs_path,
                          const SynResult &synres) override;

  void begin_semantic_pass() override;

private:
  std::shared_ptr<JavaScriptSharedState> shared_state_;
};

} // namespace qdcg::core::lang::ts
