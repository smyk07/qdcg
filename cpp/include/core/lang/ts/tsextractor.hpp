#pragma once

#include "core/graph.hpp"

#include "tree_sitter/api.h"

#include <filesystem>
#include <memory>
#include <vector>

namespace qdcg::core::lang::ts {

struct LocalEdge {
  NodeId src_local;
  NodeId dst_local;
  EdgeKind kind;
};

struct RawCallArgumentProperty {
  std::string name;
  std::string target;
  bool is_call = false;
  bool is_new = false;
};

struct RawCallArgument {
  std::string target;
  bool is_call = false;
  bool is_new = false;
  std::vector<RawCallArgumentProperty> properties{};
  std::string keyword = {};
};

struct RawRef {
  NodeId src_local;
  std::string target;
  EdgeKind kind;
  EdgeLocation location{};
  std::string default_snippet = "";
  std::vector<RawCallArgument> call_arguments{};
};

struct RawImport {
  NodeId src_local;
  std::string module;
  std::string name;
  std::string alias;
  std::uint32_t level;
  bool is_from;
  bool is_reexport = false;
  EdgeLocation location{};
  std::string default_snippet = "";
  bool is_cjs = false;
};

struct RawBinding {
  NodeId scope_local = kInvalidNodeId;
  NodeId node_local = kInvalidNodeId;
  std::string name;
  std::string target;
  bool is_call = false;
  bool is_new = false;
  EdgeLocation location{};
  std::string default_snippet = "";
};

struct RawReturnType {
  NodeId node_local = kInvalidNodeId;
  std::string target;
  bool is_call = false;
  bool is_new = false;
  bool is_annotation = false;
};

struct RawPropertyAssignment {
  NodeId scope_local = kInvalidNodeId;
  std::string receiver;
  std::string property;
  std::string target;
  bool is_call = false;
  bool is_new = false;
};

struct RawParameterBinding {
  NodeId function_local = kInvalidNodeId;
  std::string parameter_qname;
  std::uint32_t index = 0;
  std::string property = {};
  std::string name = {};
  std::string type_target = {};
};

struct SynResult {
private:
  struct TSTreeDeleter {
    void operator()(TSTree *tree) const noexcept {
      if (tree)
        ts_tree_delete(tree);
    }
  };

public:
  std::vector<Node> nodes;
  std::vector<LocalEdge> local_edges;
  std::vector<RawRef> unresolved_refs;
  std::vector<RawImport> imports;
  std::vector<RawBinding> bindings;
  std::vector<RawReturnType> return_types;
  std::vector<RawPropertyAssignment> property_assignments;
  std::vector<RawParameterBinding> parameter_bindings;

  std::unique_ptr<TSTree, TSTreeDeleter> tstree;
};

struct SemaEdge {
  NodeId src_local;
  NodeId dst;
  EdgeKind kind;
  EdgeLocation location{};
  std::string default_snippet = "";
};

struct SemaResult {
  std::vector<SemaEdge> edges;
  std::vector<RawRef> unresolved_refs;
};

struct TSExtractor {

private:
  std::filesystem::path repo_root_;

public:
  explicit TSExtractor(std::filesystem::path repo_root)
      : repo_root_(std::move(repo_root)) {}

  virtual ~TSExtractor() = default;

  virtual Lang language() const = 0;

  virtual std::string
  module_name(const std::filesystem::path &abs_path) const = 0;

  virtual SynResult extract_syn(const std::filesystem::path &abs_path) = 0;

  virtual SemaResult extract_sema(const Graph &graph,
                                  const std::filesystem::path &abs_path,
                                  const SynResult &synres) = 0;

protected:
  const std::filesystem::path &repo_root() const { return repo_root_; }
};

std::shared_ptr<TSExtractor>
make_extractor(Lang lang, const std::filesystem::path &repo_root);

std::shared_ptr<TSExtractor>
make_extractor_for(const std::filesystem::path &repo_root,
                   const std::filesystem::path &path);

} // namespace qdcg::core::lang::ts
