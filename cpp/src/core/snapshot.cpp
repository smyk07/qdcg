#include "core/errors.hpp"
#include "core/graph.hpp"

#include "qdcg.pb.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace qdcg::core {

namespace {

qdcg::proto::NodeKind to_proto(NodeKind k) {
  switch (k) {
  case NodeKind::Unspecified:
    return qdcg::proto::NODE_KIND_UNSPECIFIED;
  case NodeKind::File:
    return qdcg::proto::NODE_KIND_FILE;
  case NodeKind::Module:
    return qdcg::proto::NODE_KIND_MODULE;
  case NodeKind::Class:
    return qdcg::proto::NODE_KIND_CLASS;
  case NodeKind::Function:
    return qdcg::proto::NODE_KIND_FUNCTION;
  case NodeKind::Method:
    return qdcg::proto::NODE_KIND_METHOD;
  case NodeKind::Variable:
    return qdcg::proto::NODE_KIND_VARIABLE;
  case NodeKind::Parameter:
    return qdcg::proto::NODE_KIND_PARAMETER;
  }

  return qdcg::proto::NodeKind::NODE_KIND_UNSPECIFIED;
}

NodeKind from_proto(qdcg::proto::NodeKind k) {
  switch (k) {
  case qdcg::proto::NodeKind::NODE_KIND_UNSPECIFIED:
    return NodeKind::Unspecified;
  case qdcg::proto::NodeKind::NODE_KIND_FILE:
    return NodeKind::File;
  case qdcg::proto::NodeKind::NODE_KIND_MODULE:
    return NodeKind::Module;
  case qdcg::proto::NodeKind::NODE_KIND_CLASS:
    return NodeKind::Class;
  case qdcg::proto::NodeKind::NODE_KIND_FUNCTION:
    return NodeKind::Function;
  case qdcg::proto::NodeKind::NODE_KIND_METHOD:
    return NodeKind::Method;
  case qdcg::proto::NodeKind::NODE_KIND_VARIABLE:
    return NodeKind::Variable;
  case qdcg::proto::NodeKind::NODE_KIND_PARAMETER:
    return NodeKind::Parameter;

  case qdcg::proto::NodeKind::NodeKind_INT_MIN_SENTINEL_DO_NOT_USE_:
  case qdcg::proto::NodeKind::NodeKind_INT_MAX_SENTINEL_DO_NOT_USE_:
    return NodeKind::Unspecified;
  }

  return NodeKind::Unspecified;
}

qdcg::proto::EdgeKind to_proto(EdgeKind k) {
  switch (k) {
  case EdgeKind::Unspecified:
    return qdcg::proto::EdgeKind::EDGE_KIND_UNSPECIFIED;
  case EdgeKind::Contains:
    return qdcg::proto::EdgeKind::EDGE_KIND_CONTAINS;
  case EdgeKind::Defines:
    return qdcg::proto::EdgeKind::EDGE_KIND_DEFINES;
  case EdgeKind::References:
    return qdcg::proto::EdgeKind::EDGE_KIND_REFERENCES;
  case EdgeKind::Calls:
    return qdcg::proto::EdgeKind::EDGE_KIND_CALLS;
  case EdgeKind::Imports:
    return qdcg::proto::EdgeKind::EDGE_KIND_IMPORTS;
  case EdgeKind::Inherits:
    return qdcg::proto::EdgeKind::EDGE_KIND_INHERITS;
  }

  return qdcg::proto::EdgeKind::EDGE_KIND_UNSPECIFIED;
}

EdgeKind from_proto(qdcg::proto::EdgeKind k) {
  switch (k) {
  case qdcg::proto::EdgeKind::EDGE_KIND_UNSPECIFIED:
    return EdgeKind::Unspecified;
  case qdcg::proto::EdgeKind::EDGE_KIND_CONTAINS:
    return EdgeKind::Contains;
  case qdcg::proto::EdgeKind::EDGE_KIND_DEFINES:
    return EdgeKind::Defines;
  case qdcg::proto::EdgeKind::EDGE_KIND_REFERENCES:
    return EdgeKind::References;
  case qdcg::proto::EdgeKind::EDGE_KIND_CALLS:
    return EdgeKind::Calls;
  case qdcg::proto::EdgeKind::EDGE_KIND_IMPORTS:
    return EdgeKind::Imports;
  case qdcg::proto::EdgeKind::EDGE_KIND_INHERITS:
    return EdgeKind::Inherits;

  case qdcg::proto::EdgeKind::EdgeKind_INT_MIN_SENTINEL_DO_NOT_USE_:
  case qdcg::proto::EdgeKind::EdgeKind_INT_MAX_SENTINEL_DO_NOT_USE_:
    return EdgeKind::Unspecified;
  }

  return EdgeKind::Unspecified;
}

qdcg::proto::Visibility to_proto(Visibility v) {
  switch (v) {
  case Visibility::Unknown:
    return qdcg::proto::VISIBILITY_UNSPECIFIED;
  case Visibility::Public:
    return qdcg::proto::VISIBILITY_PUBLIC;
  case Visibility::Protected:
    return qdcg::proto::VISIBILITY_PROTECTED;
  case Visibility::Private:
    return qdcg::proto::VISIBILITY_PRIVATE;
  case Visibility::PackagePrivate:
    return qdcg::proto::VISIBILITY_PACKAGE_PRIVATE;
  case Visibility::Internal:
    return qdcg::proto::VISIBILITY_INTERNAL;
  }

  return qdcg::proto::VISIBILITY_UNSPECIFIED;
}

Visibility from_proto(qdcg::proto::Visibility v) {
  switch (v) {
  case qdcg::proto::VISIBILITY_UNSPECIFIED:
    return Visibility::Unknown;
  case qdcg::proto::VISIBILITY_PUBLIC:
    return Visibility::Public;
  case qdcg::proto::VISIBILITY_PROTECTED:
    return Visibility::Protected;
  case qdcg::proto::VISIBILITY_PRIVATE:
    return Visibility::Private;
  case qdcg::proto::VISIBILITY_PACKAGE_PRIVATE:
    return Visibility::PackagePrivate;
  case qdcg::proto::VISIBILITY_INTERNAL:
    return Visibility::Internal;
  case qdcg::proto::Visibility_INT_MIN_SENTINEL_DO_NOT_USE_:
  case qdcg::proto::Visibility_INT_MAX_SENTINEL_DO_NOT_USE_:
    return Visibility::Unknown;
  }

  return Visibility::Unknown;
}

qdcg::proto::Lang to_proto(Lang k) {
  switch (k) {
  case Lang::Unspecified:
    return qdcg::proto::Lang::LANG_UNSPECIFIED;
  case Lang::Python:
    return qdcg::proto::Lang::LANG_PYTHON;
  case Lang::JavaScript:
    return qdcg::proto::Lang::LANG_JAVASCRIPT;
  }

  return qdcg::proto::Lang::LANG_UNSPECIFIED;
}

Lang from_proto(qdcg::proto::Lang k) {
  switch (k) {
  case qdcg::proto::LANG_UNSPECIFIED:
    return Lang::Unspecified;
  case qdcg::proto::LANG_PYTHON:
    return Lang::Python;
  case qdcg::proto::LANG_JAVASCRIPT:
    return Lang::JavaScript;

  case qdcg::proto::Lang_INT_MIN_SENTINEL_DO_NOT_USE_:
  case qdcg::proto::Lang_INT_MAX_SENTINEL_DO_NOT_USE_:
    return Lang::Unspecified;
  }

  return Lang::Unspecified;
}

} // namespace

Graph snapshot_load(const std::filesystem::path &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) [[unlikely]]
    throw errors::snapshot_corrupt("cannot open " + path.string());

  std::string bytes((std::istreambuf_iterator<char>(in)),
                    std::istreambuf_iterator<char>());

  if (bytes.empty()) [[unlikely]]
    throw errors::snapshot_corrupt("empty file: " + path.string());

  qdcg::proto::Graph pb;
  if (!pb.ParseFromArray(bytes.data(), bytes.size())) [[unlikely]]
    throw errors::snapshot_corrupt("parse failed: " + path.string());

  if (pb.format_version() != kFormatVersion) [[unlikely]]
    throw errors::schema_mismatch(pb.format_version(), kFormatVersion);

  Graph g;

  g.nodes.reserve(pb.nodes_size());
  for (const auto &pn : pb.nodes()) {
    std::vector<Decorator> decorators;
    decorators.reserve(static_cast<std::size_t>(pn.decorators_size()));

    for (const auto &pd : pn.decorators()) {
      decorators.push_back(Decorator{
          .name = pd.name(),
          .args = pd.args(),
          .line = pd.line(),
      });
    }

    g.add_node(Node{
        .kind = from_proto(pn.kind()),
        .name = pn.name(),
        .qualified_name = pn.qualified_name(),
        .file_id = pn.file_id(),
        .start_line = pn.start_line(),
        .end_line = pn.end_line(),
        .default_snippet = pn.default_snippet(),
        .visibility = from_proto(pn.visibility()),
        .modifiers =
            {
                .is_static = pn.modifiers().is_static(),
                .is_async = pn.modifiers().is_async(),
                .is_abstract = pn.modifiers().is_abstract(),
                .is_override = pn.modifiers().is_override(),
                .is_overload = pn.modifiers().is_overload(),
            },
        .decorators = std::move(decorators),
    });
  }

  g.files.reserve(pb.files_size());
  for (const auto &pf : pb.files()) {
    g.add_file(FileRecord{
        .path = pf.path(),
        .sha256 = pf.sha256(),
        .language = from_proto(pf.language()),
    });
  }

  g.edges.reserve(pb.edges_size());
  for (const auto &pe : pb.edges()) {
    g.add_edge(Edge{
        .src = pe.src(),
        .dst = pe.dst(),
        .kind = from_proto(pe.kind()),
        .location = {.line = pe.location().line(),
                     .column = pe.location().column()},
        .default_snippet = pe.default_snippet(),
    });
  }

  g.build_indexes();

  return g;
}

void snapshot_save(const Graph &graph, const std::filesystem::path &path) {
  qdcg::proto::Graph pb;
  pb.set_format_version(kFormatVersion);

  for (const auto &n : graph.nodes) {
    auto *pn = pb.add_nodes();
    pn->set_id(n.id);
    pn->set_kind(to_proto(n.kind));
    pn->set_name(n.name);
    pn->set_qualified_name(n.qualified_name);
    pn->set_file_id(n.file_id);
    pn->set_start_line(n.start_line);
    pn->set_end_line(n.end_line);
    pn->set_default_snippet(n.default_snippet);
    pn->set_visibility(to_proto(n.visibility));
    pn->mutable_modifiers()->set_is_static(n.modifiers.is_static);
    pn->mutable_modifiers()->set_is_async(n.modifiers.is_async);
    pn->mutable_modifiers()->set_is_abstract(n.modifiers.is_abstract);
    pn->mutable_modifiers()->set_is_override(n.modifiers.is_override);
    pn->mutable_modifiers()->set_is_overload(n.modifiers.is_overload);

    for (const auto &decorator : n.decorators) {
      auto *pd = pn->add_decorators();
      pd->set_name(decorator.name);
      pd->set_args(decorator.args);
      pd->set_line(decorator.line);
    }
  }

  for (const auto &f : graph.files) {
    auto *pf = pb.add_files();
    pf->set_id(f.id);
    pf->set_path(f.path);
    pf->set_sha256(f.sha256);
    pf->set_language(to_proto(f.language));
  }

  for (const auto &e : graph.edges) {
    auto *pe = pb.add_edges();
    pe->set_src(e.src);
    pe->set_dst(e.dst);
    pe->set_kind(to_proto(e.kind));
    pe->mutable_location()->set_line(e.location.line);
    pe->mutable_location()->set_column(e.location.column);
    pe->set_default_snippet(e.default_snippet);
  }

  auto tmp = path;
  tmp += ".tmp";

  std::ofstream out(tmp, std::ios::binary | std::ios::trunc);

  if (!out) [[unlikely]]
    throw std::runtime_error("save_snapshot: cannot open " + tmp.string());

  if (!pb.SerializeToOstream(&out)) [[unlikely]] {
    std::filesystem::remove(tmp);
    throw std::runtime_error("save_snapshot: serialize failed");
  }

  out.close();

  std::filesystem::rename(tmp, path);
}

} // namespace qdcg::core
