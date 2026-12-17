#include "core/lang/ts/pythontsextractor.hpp"

#include "core/graph.hpp"
#include "core/lang/ts/tsextractor.hpp"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace qdcg::core::lang::ts {

namespace {

bool is_callable(NodeKind kind) {
  return kind == NodeKind::Function || kind == NodeKind::Method ||
         kind == NodeKind::Class;
}

bool is_class(NodeKind kind) { return kind == NodeKind::Class; }

bool is_reference_target(NodeKind kind) {
  return kind != NodeKind::Unspecified;
}

std::string qualify(std::string_view prefix, std::string_view name) {
  if (prefix.empty())
    return std::string(name);

  std::string out(prefix);
  out += '.';
  out += name;
  return out;
}

std::string_view strip_type_arguments(std::string_view target) {
  const auto bracket = target.find('[');

  if (bracket != std::string_view::npos)
    target = target.substr(0, bracket);

  while (!target.empty() && (target.front() == ' ' || target.front() == '\t'))
    target.remove_prefix(1);

  while (!target.empty() && (target.back() == ' ' || target.back() == '\t'))
    target.remove_suffix(1);

  return target;
}

std::string_view first_component(std::string_view name) {
  return name.substr(0, name.find('.'));
}

std::vector<std::string> split_dotted(std::string_view name) {
  std::vector<std::string> parts;

  while (!name.empty()) {
    const auto dot = name.find('.');

    if (dot == std::string_view::npos) {
      parts.emplace_back(name);
      break;
    }

    parts.emplace_back(name.substr(0, dot));
    name.remove_prefix(dot + 1);
  }

  return parts;
}

std::string join_dotted(const std::vector<std::string> &parts) {
  std::string out;

  for (const auto &part : parts) {
    if (part.empty())
      continue;

    if (!out.empty())
      out += '.';

    out += part;
  }

  return out;
}

std::optional<std::string>
resolve_relative_module(std::string_view current_module, bool is_package,
                        std::string_view module, std::uint32_t level) {
  if (level == 0)
    return std::string(module);

  std::vector<std::string> parts = split_dotted(current_module);

  if (!is_package && !parts.empty())
    parts.pop_back();

  for (std::uint32_t i = 1; i < level; ++i) {
    if (parts.empty())
      return std::nullopt;

    parts.pop_back();
  }

  if (!module.empty()) {
    for (auto &part : split_dotted(module))
      parts.push_back(std::move(part));
  }

  return join_dotted(parts);
}

struct ImportTable {
  std::unordered_map<std::string, std::string> aliases;
  std::vector<std::string> star_modules;
};

struct SemanticResolver {
  const Graph &graph;
  const SynResult &synres;
  const FileId file_id;
  const std::string module;
  const bool is_package;
  const std::unordered_map<std::string, NodeId> &module_files;

  std::unordered_set<std::string_view> class_names;
  std::unordered_map<std::string_view, NodeKind> local_kinds;
  std::unordered_map<std::string, ImportTable> imports_by_scope;
  struct ImportedModule {
    std::string module;
    EdgeLocation location;
    std::string default_snippet;
  };

  std::vector<ImportedModule> imported_modules;

  SemanticResolver(const Graph &graph, const SynResult &synres, FileId file_id,
                   std::string module, bool is_package,
                   const std::unordered_map<std::string, NodeId> &module_files)
      : graph(graph), synres(synres), file_id(file_id),
        module(std::move(module)), is_package(is_package),
        module_files(module_files) {
    for (const Node &node : synres.nodes) {
      local_kinds.emplace(node.qualified_name, node.kind);

      if (node.kind == NodeKind::Class)
        class_names.insert(node.qualified_name);
    }

    build_imports();
  }

  template <typename Predicate>
  std::optional<NodeId> find_exact(std::string_view qualified_name,
                                   Predicate predicate) const {
    NodeId fallback = kInvalidNodeId;

    for (NodeId id : graph.find_exact(qualified_name)) {
      const Node *node = graph.node(id);

      if (!node || !predicate(node->kind))
        continue;

      if (node->file_id == file_id)
        return id;

      if (fallback == kInvalidNodeId)
        fallback = id;
    }

    if (fallback != kInvalidNodeId)
      return fallback;

    return std::nullopt;
  }

  template <typename Predicate>
  std::optional<NodeId> find_fuzzy(std::string_view name,
                                   Predicate predicate) const {
    std::vector<NodeId> in_file;
    std::vector<NodeId> anywhere;

    for (NodeId id : graph.find_fuzzy(name)) {
      const Node *node = graph.node(id);

      if (!node || !predicate(node->kind))
        continue;

      anywhere.push_back(id);

      if (node->file_id == file_id)
        in_file.push_back(id);
    }

    if (in_file.size() == 1)
      return in_file.front();

    if (in_file.empty() && anywhere.size() == 1)
      return anywhere.front();

    return std::nullopt;
  }

  std::optional<NodeId> module_file(std::string_view name) const {
    auto it = module_files.find(std::string(name));

    if (it == module_files.end())
      return std::nullopt;

    return it->second;
  }

  std::string scope_key(NodeId src_local) const {
    if (src_local == kInvalidNodeId || src_local >= synres.nodes.size())
      return {};

    return synres.nodes[src_local].qualified_name;
  }

  void merge_imports(ImportTable &dst, const ImportTable &src) const {
    for (const auto &[name, target] : src.aliases)
      dst.aliases.insert_or_assign(name, target);

    for (const auto &module_name : src.star_modules) {
      if (std::ranges::find(dst.star_modules, module_name) ==
          dst.star_modules.end()) {
        dst.star_modules.push_back(module_name);
      }
    }
  }

  void build_imports() {
    for (const RawImport &import : synres.imports) {
      const auto resolved = resolve_relative_module(
          module, is_package, import.module, import.level);

      if (!resolved)
        continue;

      ImportTable &table = imports_by_scope[scope_key(import.src_local)];

      if (import.is_from) {
        if (import.name == "*") {
          table.star_modules.push_back(*resolved);
        } else {
          const std::string local =
              import.alias.empty() ? import.name : import.alias;
          const std::string target =
              resolved->empty() ? import.name : qualify(*resolved, import.name);

          if (!local.empty())
            table.aliases.insert_or_assign(local, target);
        }

        if (!resolved->empty())
          imported_modules.push_back(
              {*resolved, import.location, import.default_snippet});

        if (!import.name.empty() && import.name != "*") {
          const std::string submodule = qualify(*resolved, import.name);

          if (module_files.contains(submodule))
            imported_modules.push_back(
                {submodule, import.location, import.default_snippet});
        }
      } else {
        const std::string local =
            import.alias.empty() ? std::string(first_component(import.module))
                                 : import.alias;
        const std::string target =
            import.alias.empty() ? std::string(first_component(import.module))
                                 : import.module;

        if (!local.empty())
          table.aliases.insert_or_assign(local, target);

        if (!import.module.empty())
          imported_modules.push_back(
              {import.module, import.location, import.default_snippet});
      }
    }
  }

  ImportTable visible_imports(NodeId src_local) const {
    ImportTable out;

    if (auto it = imports_by_scope.find(""); it != imports_by_scope.end())
      merge_imports(out, it->second);

    if (src_local == kInvalidNodeId || src_local >= synres.nodes.size())
      return out;

    std::vector<std::string_view> scopes;
    std::string_view current = synres.nodes[src_local].qualified_name;

    while (true) {
      scopes.push_back(current);

      const auto dot = current.rfind('.');

      if (dot == std::string_view::npos)
        break;

      current = current.substr(0, dot);
    }

    for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
      auto found = imports_by_scope.find(std::string(*it));

      if (found != imports_by_scope.end())
        merge_imports(out, found->second);
    }

    return out;
  }

  std::optional<std::string> expand_alias(std::string_view target,
                                          const ImportTable &imports) const {
    const auto dot = target.find('.');
    const std::string_view head = target.substr(0, dot);
    const auto it = imports.aliases.find(std::string(head));

    if (it == imports.aliases.end())
      return std::nullopt;

    std::string out = it->second;

    if (dot != std::string_view::npos)
      out += target.substr(dot);

    return out;
  }

  std::optional<NodeId> enclosing_class(NodeId src_local) const {
    if (src_local == kInvalidNodeId || src_local >= synres.nodes.size())
      return std::nullopt;

    std::string_view qualified = synres.nodes[src_local].qualified_name;

    while (true) {
      const auto dot = qualified.rfind('.');

      if (dot == std::string_view::npos)
        return std::nullopt;

      qualified = qualified.substr(0, dot);

      if (class_names.contains(qualified))
        return graph.find_exact(qualified).empty()
                   ? std::nullopt
                   : std::optional<NodeId>(graph.find_exact(qualified).front());
    }
  }

  template <typename Predicate>
  std::optional<NodeId> resolve_self_member(std::string_view target,
                                            NodeId src_local,
                                            Predicate predicate) const {
    if (!target.starts_with("self.") && !target.starts_with("cls."))
      return std::nullopt;

    const auto class_id = enclosing_class(src_local);

    if (!class_id)
      return std::nullopt;

    const Node *class_node = graph.node(*class_id);

    if (!class_node)
      return std::nullopt;

    const std::string qualified = qualify(class_node->qualified_name,
                                          target.substr(target.find('.') + 1));

    return find_exact(qualified, predicate);
  }

  template <typename Predicate>
  std::optional<NodeId> resolve_scoped(std::string_view target,
                                       NodeId src_local,
                                       Predicate predicate) const {
    if (src_local != kInvalidNodeId && src_local < synres.nodes.size()) {
      const Node &source = synres.nodes[src_local];
      const bool in_function =
          source.kind == NodeKind::Function || source.kind == NodeKind::Method;

      std::string prefix = source.qualified_name;

      while (true) {
        auto it = local_kinds.find(prefix);

        if (it != local_kinds.end()) {
          const bool lexical_scope =
              it->second == NodeKind::Function ||
              it->second == NodeKind::Method ||
              (!in_function && it->second == NodeKind::Class);

          if (lexical_scope) {
            if (auto id = find_exact(qualify(prefix, target), predicate))
              return id;
          }
        }

        const auto dot = prefix.rfind('.');

        if (dot == std::string::npos)
          break;

        prefix.resize(dot);
      }
    }

    return find_exact(qualify(module, target), predicate);
  }

  template <typename Predicate>
  std::optional<NodeId>
  resolve_target(std::string_view target, NodeId src_local, Predicate predicate,
                 bool allow_module, bool allow_fuzzy) const {
    if (target.empty())
      return std::nullopt;

    if (auto id = resolve_self_member(target, src_local, predicate))
      return id;

    const ImportTable imports = visible_imports(src_local);
    const bool dotted = target.find('.') != std::string_view::npos;

    if (!dotted) {
      if (auto id = resolve_scoped(target, src_local, predicate))
        return id;
    }

    if (auto expanded = expand_alias(target, imports)) {
      if (auto id = find_exact(*expanded, predicate))
        return id;

      if (allow_module) {
        if (auto id = module_file(*expanded))
          return id;
      }
    }

    if (auto id = find_exact(target, predicate))
      return id;

    if (allow_module) {
      if (auto id = module_file(target))
        return id;
    }

    if (dotted) {
      if (auto id = resolve_scoped(target, src_local, predicate))
        return id;
    }

    for (const auto &star_module : imports.star_modules) {
      if (auto id = find_exact(qualify(star_module, target), predicate))
        return id;
    }

    if (!allow_fuzzy)
      return std::nullopt;

    if (dotted) {
      const std::string_view leaf = target.substr(target.rfind('.') + 1);
      return find_fuzzy(leaf, predicate);
    }

    return find_fuzzy(target, predicate);
  }

  std::optional<NodeId> resolve_call(const RawRef &ref) const {
    if (ref.target.find('(') != std::string::npos ||
        ref.target.find('[') != std::string::npos) {
      return std::nullopt;
    }

    return resolve_target(ref.target, ref.src_local, is_callable, false, true);
  }

  std::optional<NodeId> resolve_inherit(const RawRef &ref) const {
    const std::string_view target = strip_type_arguments(ref.target);

    if (target.empty())
      return std::nullopt;

    return resolve_target(target, ref.src_local, is_class, false, true);
  }

  std::optional<NodeId> resolve_reference(const RawRef &ref) const {
    return resolve_target(ref.target, ref.src_local, is_reference_target, true,
                          true);
  }

  SemaResult resolve() const {
    SemaResult result;

    for (const ImportedModule &imported : imported_modules) {
      if (auto id = module_file(imported.module)) {
        result.edges.push_back({
            .src_local = kInvalidNodeId,
            .dst = *id,
            .kind = EdgeKind::Imports,
            .location = imported.location,
            .default_snippet = imported.default_snippet,
        });
      }
    }

    for (const RawRef &ref : synres.unresolved_refs) {
      std::optional<NodeId> target;

      switch (ref.kind) {
      case EdgeKind::Calls:
        target = resolve_call(ref);
        break;

      case EdgeKind::Inherits:
        target = resolve_inherit(ref);
        break;

      case EdgeKind::References:
        target = resolve_reference(ref);
        break;

      default:
        break;
      }

      if (target) {
        result.edges.push_back({
            .src_local = ref.src_local,
            .dst = *target,
            .kind = ref.kind,
            .location = ref.location,
            .default_snippet = ref.default_snippet,
        });
      } else {
        result.unresolved_refs.push_back(ref);
      }
    }

    return result;
  }
};

} // namespace

SemaResult
PythonTSExtractor::extract_sema(const Graph &graph,
                                const std::filesystem::path &abs_path,
                                const SynResult &synres) {
  const std::string relative_path =
      std::filesystem::relative(abs_path, repo_root()).generic_string();

  FileId file_id = kInvalidNodeId;

  for (const FileRecord &file : graph.files) {
    if (file.path == relative_path) {
      file_id = file.id;
      break;
    }
  }

  if (file_id == kInvalidNodeId)
    return SemaResult{};

  std::unordered_map<std::string, NodeId> module_files;

  for (const FileRecord &file : graph.files) {
    NodeId file_node = kInvalidNodeId;

    for (NodeId id : graph.find_exact(file.path)) {
      const Node *node = graph.node(id);

      if (node && node->kind == NodeKind::File) {
        file_node = id;
        break;
      }
    }

    if (file_node == kInvalidNodeId) {
      const Node *node = graph.node(file.id);

      if (node && node->kind == NodeKind::File)
        file_node = file.id;
    }

    if (file_node == kInvalidNodeId)
      continue;

    const std::string name = module_name(repo_root() / file.path);

    if (!name.empty())
      module_files.emplace(name, file_node);
  }

  const SemanticResolver resolver(graph, synres, file_id, module_name(abs_path),
                                  abs_path.filename() ==
                                      std::filesystem::path("__init__.py"),
                                  module_files);

  return resolver.resolve();
}

} // namespace qdcg::core::lang::ts
