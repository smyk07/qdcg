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
  std::unordered_map<std::string, NodeId> local_by_qname;
  std::unordered_map<std::string,
                     std::unordered_map<std::string, const RawBinding *>>
      bindings_by_scope;
  std::unordered_map<std::string, std::string> return_type_by_qname;
  mutable std::unordered_map<NodeId, std::vector<NodeId>> graph_base_cache;
  mutable bool graph_base_cache_built = false;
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
    for (NodeId i = 0; i < synres.nodes.size(); ++i) {
      const Node &node = synres.nodes[i];
      local_kinds.emplace(node.qualified_name, node.kind);
      local_by_qname.emplace(node.qualified_name, i);

      if (node.kind == NodeKind::Class)
        class_names.insert(node.qualified_name);
    }

    for (const RawReturnType &return_type : synres.return_types) {
      if (return_type.node_local < synres.nodes.size()) {
        return_type_by_qname.insert_or_assign(
            synres.nodes[return_type.node_local].qualified_name,
            return_type.target);
      }
    }

    for (const RawBinding &binding : synres.bindings) {
      std::string scope;

      if (binding.scope_local < synres.nodes.size())
        scope = synres.nodes[binding.scope_local].qualified_name;

      bindings_by_scope[std::move(scope)][binding.name] = &binding;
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

  std::optional<std::string> canonical_module(std::string_view name) const {
    if (name.empty())
      return std::nullopt;

    const std::string exact(name);

    if (module_files.contains(exact))
      return exact;

    const std::string suffix = "." + exact;
    std::optional<std::string> match;

    for (const auto &[module_name, file_id] : module_files) {
      if (!module_name.ends_with(suffix))
        continue;

      if (match && *match != module_name)
        return std::nullopt;

      match = module_name;
    }

    return match;
  }

  std::optional<NodeId> module_file(std::string_view name) const {
    auto it = module_files.find(std::string(name));

    if (it != module_files.end())
      return it->second;

    if (auto canonical = canonical_module(name)) {
      it = module_files.find(*canonical);
      if (it != module_files.end())
        return it->second;
    }

    return std::nullopt;
  }

  std::string scope_key(NodeId src_local) const {
    if (src_local == kInvalidNodeId || src_local >= synres.nodes.size())
      return {};

    return synres.nodes[src_local].qualified_name;
  }

  std::optional<NodeId> local_node_id(std::string_view qname) const {
    auto it = local_by_qname.find(std::string(qname));

    if (it == local_by_qname.end())
      return std::nullopt;

    return it->second;
  }

  const RawBinding *find_scope_binding(std::string_view scope,
                                       std::string_view name) const {
    auto scope_it = bindings_by_scope.find(std::string(scope));
    if (scope_it == bindings_by_scope.end())
      return nullptr;

    auto binding_it = scope_it->second.find(std::string(name));
    return binding_it == scope_it->second.end() ? nullptr : binding_it->second;
  }

  const RawBinding *find_binding(std::string_view name,
                                 NodeId src_local) const {
    if (src_local != kInvalidNodeId && src_local < synres.nodes.size()) {
      std::string_view current = synres.nodes[src_local].qualified_name;

      while (true) {
        if (const RawBinding *binding = find_scope_binding(current, name))
          return binding;

        const auto dot = current.rfind('.');
        if (dot == std::string_view::npos)
          break;

        current = current.substr(0, dot);
      }
    }

    return find_scope_binding("", name);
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
      const auto raw_resolved = resolve_relative_module(
          module, is_package, import.module, import.level);

      if (!raw_resolved)
        continue;

      std::string resolved = *raw_resolved;
      if (auto canonical = canonical_module(resolved))
        resolved = *canonical;

      ImportTable &table = imports_by_scope[scope_key(import.src_local)];

      if (import.is_from) {
        if (import.name == "*") {
          table.star_modules.push_back(resolved);
        } else {
          const std::string local =
              import.alias.empty() ? import.name : import.alias;
          const std::string target =
              resolved.empty() ? import.name : qualify(resolved, import.name);

          if (!local.empty())
            table.aliases.insert_or_assign(local, target);
        }

        const std::string submodule = !import.name.empty() && import.name != "*"
                                          ? qualify(resolved, import.name)
                                          : std::string{};
        const bool has_submodule =
            !submodule.empty() && module_files.contains(submodule);
        const bool base_has_symbol =
            !import.name.empty() && import.name != "*" && !resolved.empty() &&
            !graph.find_exact(qualify(resolved, import.name)).empty();

        if (has_submodule && !base_has_symbol) {
          imported_modules.push_back(
              {submodule, import.location, import.default_snippet});
        } else if (!resolved.empty()) {
          imported_modules.push_back(
              {resolved, import.location, import.default_snippet});
        }
      } else {
        const std::string local =
            import.alias.empty() ? std::string(first_component(import.module))
                                 : import.alias;

        std::string canonical_full = import.module;
        if (auto canonical = canonical_module(import.module))
          canonical_full = *canonical;

        std::string target;
        if (import.alias.empty()) {
          if (auto canonical = canonical_module(local))
            target = *canonical;
          else
            target = local;
        } else {
          target = canonical_full;
        }

        if (!local.empty())
          table.aliases.insert_or_assign(local, target);

        if (!canonical_full.empty())
          imported_modules.push_back(
              {canonical_full, import.location, import.default_snippet});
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

  std::optional<NodeId> resolve_type(std::string_view raw_type,
                                     NodeId context_src) const {
    std::string_view type = strip_type_arguments(raw_type);

    while (!type.empty() && (type.front() == ' ' || type.front() == '\t'))
      type.remove_prefix(1);

    while (!type.empty() && (type.back() == ' ' || type.back() == '\t'))
      type.remove_suffix(1);

    if (type.empty())
      return std::nullopt;

    return resolve_target(type, context_src, is_class, false, false);
  }

  std::optional<NodeId> resolve_binding_type(std::string_view name,
                                             NodeId src_local) const {
    const RawBinding *binding = find_binding(name, src_local);

    if (!binding || !binding->is_call || binding->target.empty())
      return std::nullopt;

    if (auto class_id = resolve_target(binding->target, binding->scope_local,
                                       is_class, false, false))
      return class_id;

    auto callee = resolve_target(binding->target, binding->scope_local,
                                 is_callable, false, false);

    if (!callee)
      return std::nullopt;

    const Node *callee_node = graph.node(*callee);

    if (!callee_node)
      return std::nullopt;

    auto return_type = return_type_by_qname.find(callee_node->qualified_name);

    if (return_type == return_type_by_qname.end())
      return std::nullopt;

    NodeId context = binding->scope_local;

    if (auto callee_local = local_node_id(callee_node->qualified_name))
      context = *callee_local;

    return resolve_type(return_type->second, context);
  }

  void ensure_graph_base_cache() const {
    if (graph_base_cache_built)
      return;

    graph_base_cache_built = true;

    for (const Edge &edge : graph.edges) {
      if (edge.kind != EdgeKind::Inherits)
        continue;

      const Node *base = graph.node(edge.dst);

      if (!base || base->kind != NodeKind::Class)
        continue;

      auto &bases = graph_base_cache[edge.src];
      if (std::ranges::find(bases, base->id) == bases.end())
        bases.push_back(base->id);
    }
  }

  std::vector<NodeId> class_bases(NodeId class_id) const {
    ensure_graph_base_cache();

    std::vector<NodeId> bases;
    std::unordered_set<NodeId> seen;
    const Node *class_node = graph.node(class_id);

    if (!class_node)
      return bases;

    if (auto it = graph_base_cache.find(class_id);
        it != graph_base_cache.end()) {
      for (NodeId base_id : it->second) {
        if (seen.insert(base_id).second)
          bases.push_back(base_id);
      }
    }

    if (auto local_id = local_node_id(class_node->qualified_name)) {
      for (const RawRef &ref : synres.unresolved_refs) {
        if (ref.kind != EdgeKind::Inherits || ref.src_local != *local_id)
          continue;

        if (auto base_id = resolve_inherit(ref)) {
          const Node *base = graph.node(*base_id);

          if (base && base->kind == NodeKind::Class &&
              seen.insert(base->id).second)
            bases.push_back(base->id);
        }
      }
    }

    return bases;
  }

  struct MemberHit {
    NodeId node = kInvalidNodeId;
    NodeId owner = kInvalidNodeId;
  };

  template <typename Predicate>
  std::optional<MemberHit> find_direct_member(NodeId class_id,
                                              std::string_view name,
                                              Predicate predicate) const {
    const Node *class_node = graph.node(class_id);

    if (!class_node)
      return std::nullopt;

    if (const RawBinding *binding =
            find_scope_binding(class_node->qualified_name, name)) {
      if (!binding->is_call) {
        if (auto target = resolve_target(binding->target, binding->scope_local,
                                         predicate, false, false))
          return MemberHit{.node = *target, .owner = class_id};
      }
    }

    for (EdgeId eid : graph.out_edges(class_id)) {
      const Edge &edge = graph.edges[eid];

      if (edge.kind != EdgeKind::Contains)
        continue;

      const Node *child = graph.node(edge.dst);

      if (!child || child->name != name)
        continue;

      if (predicate(child->kind))
        return MemberHit{.node = child->id, .owner = class_id};

      if (child->kind == NodeKind::Variable) {
        for (EdgeId alias_eid : graph.out_edges(child->id)) {
          const Edge &alias_edge = graph.edges[alias_eid];

          if (alias_edge.kind != EdgeKind::References)
            continue;

          const Node *target = graph.node(alias_edge.dst);

          if (target && predicate(target->kind))
            return MemberHit{.node = target->id, .owner = class_id};
        }
      }
    }

    return std::nullopt;
  }

  template <typename Predicate>
  std::optional<MemberHit>
  find_member_on_hierarchy(NodeId class_id, std::string_view name,
                           Predicate predicate,
                           std::unordered_set<NodeId> &visited) const {
    if (!visited.insert(class_id).second)
      return std::nullopt;

    if (auto direct = find_direct_member(class_id, name, predicate))
      return direct;

    for (NodeId base_id : class_bases(class_id)) {
      if (auto inherited =
              find_member_on_hierarchy(base_id, name, predicate, visited))
        return inherited;
    }

    return std::nullopt;
  }

  template <typename Predicate>
  std::optional<NodeId> find_unique_override(NodeId owner,
                                             std::string_view name,
                                             Predicate predicate) const {
    std::vector<NodeId> overrides;

    for (const Node &node : graph.nodes) {
      if (node.kind != NodeKind::Class || node.id == owner)
        continue;

      bool derives = false;

      for (NodeId base : class_bases(node.id)) {
        if (base == owner) {
          derives = true;
          break;
        }
      }

      if (!derives)
        continue;

      if (auto direct = find_direct_member(node.id, name, predicate);
          direct && direct->owner == node.id) {
        overrides.push_back(direct->node);
      }
    }

    std::sort(overrides.begin(), overrides.end());
    overrides.erase(std::unique(overrides.begin(), overrides.end()),
                    overrides.end());

    if (overrides.size() == 1)
      return overrides.front();

    return std::nullopt;
  }

  std::optional<NodeId> resolve_class_method(NodeId class_id,
                                             std::string_view name) const {
    std::unordered_set<NodeId> visited;
    auto hit = find_member_on_hierarchy(class_id, name, is_callable, visited);

    if (!hit)
      return std::nullopt;

    if (auto override_id = find_unique_override(hit->owner, name, is_callable))
      return override_id;

    return hit->node;
  }

  std::optional<NodeId> resolve_receiver_type(std::string_view receiver,
                                              NodeId src_local) const {
    if (receiver == "self" || receiver == "cls")
      return enclosing_class(src_local);

    if (auto binding_type = resolve_binding_type(receiver, src_local))
      return binding_type;

    return resolve_target(receiver, src_local, is_class, false, false);
  }

  std::optional<NodeId> resolve_call(const RawRef &ref) const {
    if (ref.target.find('(') != std::string::npos ||
        ref.target.find('[') != std::string::npos) {
      return std::nullopt;
    }

    const auto dot = ref.target.rfind('.');

    if (dot != std::string::npos && dot > 0 && dot + 1 < ref.target.size()) {
      const std::string_view receiver(ref.target.data(), dot);
      const std::string_view member =
          std::string_view(ref.target).substr(dot + 1);

      if (auto class_id = resolve_receiver_type(receiver, ref.src_local)) {
        if (auto method = resolve_class_method(*class_id, member))
          return method;

        return std::nullopt;
      }
    }

    const bool dotted = ref.target.find('.') != std::string::npos;
    return resolve_target(ref.target, ref.src_local, is_callable, false,
                          !dotted);
  }

  std::optional<NodeId> resolve_inherit(const RawRef &ref) const {
    const std::string_view target = strip_type_arguments(ref.target);

    if (target.empty())
      return std::nullopt;

    const bool dotted = target.find('.') != std::string::npos;
    return resolve_target(target, ref.src_local, is_class, false, !dotted);
  }

  std::optional<NodeId> resolve_reference(const RawRef &ref) const {
    const bool dotted = ref.target.find('.') != std::string::npos;
    return resolve_target(ref.target, ref.src_local, is_reference_target, true,
                          !dotted);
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
