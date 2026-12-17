#pragma once

#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace qdcg::core {

using NodeId = std::uint64_t;
using FileId = NodeId;
using EdgeId = std::uint64_t;

inline constexpr NodeId kInvalidNodeId = std::numeric_limits<NodeId>::max();
inline constexpr std::uint32_t kFormatVersion = 1;

enum class NodeKind : std::uint8_t {
  Unspecified = 0,
  File = 1,
  Module = 2,
  Class = 3,
  Function = 4,
  Method = 5,
  Variable = 6,
  Parameter = 7,
};

enum class EdgeKind : std::uint8_t {
  Unspecified = 0,
  Contains = 1,
  Defines = 2,
  References = 3,
  Calls = 4,
  Imports = 5,
  Inherits = 6,
};

enum class Lang : std::uint8_t {
  Unspecified = 0,
  Python = 1,
  JavaScript = 2,
};

enum class Visibility : std::uint8_t {
  Unknown = 0,
  Public = 1,
  Protected = 2,
  Private = 3,
  PackagePrivate = 4,
  Internal = 5,
};

struct NodeModifiers {
  bool is_static = false;
  bool is_async = false;
  bool is_abstract = false;
  bool is_override = false;
  bool is_overload = false;
};

struct Decorator {
  std::string name;
  std::string args;
  std::uint64_t line = 0;
};

struct FileRecord {
  FileId id = kInvalidNodeId;
  std::string path;
  std::string sha256;
  Lang language = Lang::Unspecified;
};

struct Node {
  NodeId id = kInvalidNodeId;
  NodeKind kind = NodeKind::Unspecified;
  std::string name;
  std::string qualified_name;
  FileId file_id = kInvalidNodeId;
  std::uint64_t start_line = 0;
  std::uint64_t end_line = 0;
  std::string default_snippet = "";
  Visibility visibility = Visibility::Unknown;
  NodeModifiers modifiers{};
  std::vector<Decorator> decorators{};
};

struct EdgeLocation {
  std::uint64_t line = 0;
  std::uint64_t column = 0;
};

struct Edge {
  NodeId src = kInvalidNodeId;
  NodeId dst = kInvalidNodeId;
  EdgeKind kind = EdgeKind::Unspecified;
  EdgeLocation location{};
  std::string default_snippet = "";
};

struct Graph {

private:
  std::vector<std::uint64_t> out_offsets;
  std::vector<EdgeId> out_edge_ids;

  std::vector<std::uint64_t> in_offsets;
  std::vector<EdgeId> in_edge_ids;

  std::unordered_map<std::string, std::vector<NodeId>> exact_index;
  std::unordered_map<std::string, std::vector<NodeId>> fuzzy_index;

  bool indexes_built = false;

public:
  std::vector<Node> nodes;
  std::vector<Edge> edges;
  std::vector<FileRecord> files;

  NodeId add_node(Node n);
  EdgeId add_edge(Edge e);
  FileId add_file(FileRecord f);

  void build_indexes();

  [[nodiscard]] const Node *node(NodeId id) const;
  [[nodiscard]] const FileRecord *file(FileId id) const;

  [[nodiscard]] std::size_t node_count() const { return nodes.size(); }
  [[nodiscard]] std::size_t edge_count() const { return edges.size(); }
  [[nodiscard]] std::size_t file_count() const { return files.size(); }

  [[nodiscard]] std::span<const NodeId>
  find_exact(std::string_view qualified_name) const;

  [[nodiscard]] std::span<const NodeId> find_fuzzy(std::string_view name) const;

  [[nodiscard]] std::span<const EdgeId> out_edges(NodeId id) const;
  [[nodiscard]] std::span<const EdgeId> in_edges(NodeId id) const;
};

} // namespace qdcg::core
