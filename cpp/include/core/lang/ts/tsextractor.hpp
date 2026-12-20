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

enum class RawContainerKind : std::uint8_t {
  None = 0,
  Array,
  Object,
  Map,
  Set,
};

struct RawContainerLiteral;

struct RawCallArgumentProperty {
  std::string name;
  std::string target;
  bool is_call = false;
  bool is_new = false;
  std::shared_ptr<RawContainerLiteral> container{};
};

struct RawContainerLiteral {
  RawContainerKind kind = RawContainerKind::None;
  std::string element_target;
  bool element_is_call = false;
  bool element_is_new = false;
  std::string spread_source = {};
  std::vector<RawCallArgumentProperty> properties{};
};

struct RawExpressionStep {
  enum class Kind : std::uint8_t {
    Base = 0,
    Member,
    Call,
  };

  Kind kind = Kind::Base;
  std::string name;
  bool is_new = false;
};

struct RawCallArgument {
  std::string target;
  bool is_call = false;
  bool is_new = false;
  std::vector<RawCallArgumentProperty> properties{};
  std::string keyword = {};
  RawContainerLiteral container = {};
  bool is_spread = false;
  std::vector<RawExpressionStep> chain{};
};

struct RawRef {
  NodeId src_local;
  std::string target;
  EdgeKind kind;
  EdgeLocation location{};
  std::string default_snippet = "";
  std::uint64_t byte_offset = 0;
  std::vector<RawCallArgument> call_arguments{};
  std::vector<RawExpressionStep> chain{};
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
  std::uint64_t scope_start_line = 0;
  std::uint64_t scope_end_line = 0;
  std::uint64_t scope_start_byte = 0;
  std::uint64_t scope_end_byte = 0;
  NodeId node_local = kInvalidNodeId;
  NodeId self_local = kInvalidNodeId;
  std::string name;
  std::string target;
  bool is_call = false;
  bool is_new = false;
  EdgeLocation location{};
  std::string default_snippet = "";
  RawContainerLiteral container{};
  std::string destructure_source = {};
  std::string destructure_property = {};
  std::int32_t destructure_index = -1;
  bool destructure_rest = false;
  bool loop_element = false;
  std::vector<RawExpressionStep> chain{};
};

struct RawReturnType {
  NodeId node_local = kInvalidNodeId;
  std::string target;
  bool is_call = false;
  bool is_new = false;
  bool is_annotation = false;
  RawContainerLiteral container = {};
  std::vector<RawExpressionStep> chain{};
};

struct RawPropertyAssignment {
  NodeId scope_local = kInvalidNodeId;
  std::string receiver;
  std::string property;
  std::string target;
  bool is_call = false;
  bool is_new = false;
  RawContainerLiteral container = {};
  std::vector<RawExpressionStep> chain{};
};

struct RawParameterBinding {
  NodeId function_local = kInvalidNodeId;
  std::string parameter_qname;
  std::uint32_t index = 0;
  std::string property = {};
  std::string name = {};
  std::string type_target = {};
  bool is_rest = false;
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
  std::vector<NodeId> arrow_functions;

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

  virtual void begin_semantic_pass() {}

protected:
  const std::filesystem::path &repo_root() const { return repo_root_; }
};

std::shared_ptr<TSExtractor>
make_extractor(Lang lang, const std::filesystem::path &repo_root);

std::shared_ptr<TSExtractor>
make_extractor_for(const std::filesystem::path &repo_root,
                   const std::filesystem::path &path);

} // namespace qdcg::core::lang::ts
