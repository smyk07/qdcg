#include "core/lang/ts/pythontsextractor.hpp"

#include "core/graph.hpp"
#include "core/lang/ts/tsextractor.hpp"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace qdcg::core::lang::ts {

struct PythonSemanticSharedState {
  std::unordered_map<std::string, NodeId> module_files;
  bool module_files_built = false;
  std::unordered_map<std::string, std::shared_ptr<SynResult>> target_synres;
  std::unordered_map<std::string, std::shared_ptr<void>> target_resolvers;
};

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
  const std::filesystem::path &repo_root;

  std::unordered_set<std::string_view> class_names;
  std::unordered_map<std::string_view, NodeKind> local_kinds;
  std::unordered_map<std::string, NodeId> local_by_qname;
  std::unordered_map<std::string,
                     std::unordered_map<std::string, const RawBinding *>>
      bindings_by_scope;

  struct ReturnFact {
    std::string target;
    bool is_call = false;
    bool is_annotation = false;
  };

  struct ParameterMetadata {
    NodeId function_local = kInvalidNodeId;
    std::uint32_t index = 0;
    std::string name;
    std::string type_target;
  };

  std::unordered_map<std::string, std::vector<ReturnFact>> return_facts;
  std::unordered_map<std::string, ParameterMetadata> parameter_metadata;
  mutable std::unordered_map<std::string, NodeId> inferred_param_types;
  mutable std::unordered_map<NodeId, std::unordered_map<std::string, NodeId>>
      inferred_field_types;
  mutable std::unordered_set<NodeId> active_return_resolutions;
  mutable bool inference_done = false;
  mutable std::unordered_map<NodeId, std::vector<NodeId>> graph_base_cache;
  mutable bool graph_base_cache_built = false;
  mutable std::unordered_map<std::string, std::unique_ptr<SynResult>>
      target_synres_cache;
  mutable std::unordered_map<std::string, std::unique_ptr<SemanticResolver>>
      target_resolvers;
  PythonSemanticSharedState *shared_state = nullptr;
  std::unordered_map<std::string, ImportTable> imports_by_scope;
  struct ImportedModule {
    std::string module;
    EdgeLocation location;
    std::string default_snippet;
  };

  std::vector<ImportedModule> imported_modules;

  SemanticResolver(const Graph &graph, const SynResult &synres, FileId file_id,
                   std::string module, bool is_package,
                   const std::unordered_map<std::string, NodeId> &module_files,
                   const std::filesystem::path &repo_root,
                   PythonSemanticSharedState *shared = nullptr)
      : graph(graph), synres(synres), file_id(file_id),
        module(std::move(module)), is_package(is_package),
        module_files(module_files), repo_root(repo_root), shared_state(shared) {
    for (NodeId i = 0; i < synres.nodes.size(); ++i) {
      const Node &node = synres.nodes[i];
      local_kinds.emplace(node.qualified_name, node.kind);
      local_by_qname.emplace(node.qualified_name, i);

      if (node.kind == NodeKind::Class)
        class_names.insert(node.qualified_name);
    }

    for (const RawReturnType &return_type : synres.return_types) {
      if (return_type.node_local >= synres.nodes.size() ||
          return_type.target.empty())
        continue;

      return_facts[synres.nodes[return_type.node_local].qualified_name]
          .push_back({
              .target = return_type.target,
              .is_call = return_type.is_call,
              .is_annotation = return_type.is_annotation,
          });
    }

    for (const RawParameterBinding &parameter : synres.parameter_bindings) {
      if (parameter.parameter_qname.empty())
        continue;

      parameter_metadata.try_emplace(
          parameter.parameter_qname,
          ParameterMetadata{
              .function_local = parameter.function_local,
              .index = parameter.index,
              .name = parameter.name,
              .type_target = parameter.type_target,
          });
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

  std::optional<NodeId> resolve_self_type(NodeId context_local) const {
    if (context_local == kInvalidNodeId || context_local >= synres.nodes.size())
      return std::nullopt;

    const Node &source = synres.nodes[context_local];

    if (source.kind == NodeKind::Class)
      return graph.find_exact(source.qualified_name).empty()
                 ? std::nullopt
                 : std::optional<NodeId>(
                       graph.find_exact(source.qualified_name).front());

    return enclosing_class(context_local);
  }

  std::optional<NodeId> resolve_super_type(NodeId context_local) const {
    auto owner = resolve_self_type(context_local);

    if (!owner)
      return std::nullopt;

    auto bases = class_bases(*owner);

    if (bases.size() == 1)
      return bases.front();

    return std::nullopt;
  }

  std::optional<std::string> find_parameter_qname(std::string_view name,
                                                  NodeId context_local) const {
    if (context_local == kInvalidNodeId || context_local >= synres.nodes.size())
      return std::nullopt;

    std::string current = synres.nodes[context_local].qualified_name;

    while (!current.empty()) {
      auto kind = local_kinds.find(current);

      if (kind != local_kinds.end() && (kind->second == NodeKind::Function ||
                                        kind->second == NodeKind::Method)) {
        const std::string candidate = qualify(current, name);
        auto param = local_by_qname.find(candidate);

        if (param != local_by_qname.end()) {
          auto param_kind = local_kinds.find(candidate);

          if (param_kind != local_kinds.end() &&
              param_kind->second == NodeKind::Parameter)
            return candidate;
        }
      }

      const auto dot = current.rfind('.');

      if (dot == std::string::npos)
        break;

      current.resize(dot);
    }

    return std::nullopt;
  }

  std::optional<NodeId> resolve_parameter_type(std::string_view name,
                                               NodeId context_local) const {
    auto param_qname = find_parameter_qname(name, context_local);

    if (!param_qname)
      return std::nullopt;

    if (auto inferred = inferred_param_types.find(*param_qname);
        inferred != inferred_param_types.end())
      return inferred->second;

    auto metadata = parameter_metadata.find(*param_qname);

    if (metadata == parameter_metadata.end() ||
        metadata->second.type_target.empty())
      return std::nullopt;

    return resolve_type(metadata->second.type_target,
                        metadata->second.function_local);
  }

  void merge_external_param_types(
      const std::unordered_map<std::string, NodeId> &external) const {
    for (const auto &[param, type] : external)
      inferred_param_types.try_emplace(param, type);
  }

  const SemanticResolver *target_resolver_for_file(FileId target_id) const {
    const FileRecord *file = graph.file(target_id);

    if (!file)
      return nullptr;

    if (shared_state) {
      if (auto it = shared_state->target_resolvers.find(file->path);
          it != shared_state->target_resolvers.end())
        return static_cast<SemanticResolver *>(it->second.get());
    } else if (auto it = target_resolvers.find(file->path);
               it != target_resolvers.end()) {
      return it->second.get();
    }

    try {
      const std::filesystem::path abs_path = repo_root / file->path;
      PythonTSExtractor extractor(repo_root);

      if (shared_state) {
        auto syn = std::make_shared<SynResult>();
        *syn = extractor.extract_syn(abs_path);
        syn->tstree.reset();
        const std::string mod = extractor.module_name(abs_path);
        const bool pkg =
            std::filesystem::path(file->path).filename() == "__init__.py";
        auto resolver = std::make_shared<SemanticResolver>(
            graph, *syn, file->id, mod, pkg, shared_state->module_files,
            repo_root, shared_state);
        const SemanticResolver *ptr = resolver.get();
        shared_state->target_synres.emplace(file->path, syn);
        shared_state->target_resolvers.emplace(file->path, std::move(resolver));
        ptr->infer_types();
        return ptr;
      }

      auto syn = std::make_unique<SynResult>();
      *syn = extractor.extract_syn(abs_path);
      auto resolver = std::make_unique<SemanticResolver>(
          graph, *syn, file->id, extractor.module_name(abs_path),
          std::filesystem::path(file->path).filename() == "__init__.py",
          module_files, repo_root, shared_state);
      const SemanticResolver *ptr = resolver.get();
      target_synres_cache.emplace(file->path, std::move(syn));
      target_resolvers.emplace(file->path, std::move(resolver));
      ptr->infer_types();
      return ptr;
    } catch (const std::exception &) {
      return nullptr;
    }
  }

  std::optional<NodeId> resolve_field_type_on_hierarchy(
      NodeId class_id, std::string_view name,
      std::unordered_set<NodeId> &visited_classes,
      std::unordered_set<const RawBinding *> &visited_bindings) const {
    if (!visited_classes.insert(class_id).second)
      return std::nullopt;

    const Node *class_node = graph.node(class_id);

    if (!class_node)
      return std::nullopt;

    if (class_node->file_id != file_id) {
      if (const SemanticResolver *target =
              target_resolver_for_file(class_node->file_id)) {
        target->merge_external_param_types(inferred_param_types);
        return target->resolve_field_type_on_hierarchy(
            class_id, name, visited_classes, visited_bindings);
      }
    }

    if (auto fields = inferred_field_types.find(class_id);
        fields != inferred_field_types.end()) {
      auto field = fields->second.find(std::string(name));

      if (field != fields->second.end())
        return field->second;
    }

    if (const RawBinding *binding =
            find_scope_binding(class_node->qualified_name, name)) {
      if (auto id =
              resolve_binding_fact_type(binding, is_class, visited_bindings))
        return id;
    }

    for (NodeId base_id : class_bases(class_id)) {
      if (auto inherited = resolve_field_type_on_hierarchy(
              base_id, name, visited_classes, visited_bindings))
        return inherited;
    }

    return std::nullopt;
  }

  std::optional<NodeId> resolve_expression_type(
      std::string_view raw_target, NodeId context_local,
      bool (*predicate)(NodeKind),
      std::unordered_set<const RawBinding *> &visited) const {
    std::string_view target = raw_target;

    while (!target.empty() &&
           (target.front() == ' ' || target.front() == '\t' ||
            target.front() == '\r' || target.front() == '\n'))
      target.remove_prefix(1);

    while (!target.empty() && (target.back() == ' ' || target.back() == '\t' ||
                               target.back() == '\r' || target.back() == '\n'))
      target.remove_suffix(1);

    if (target.size() >= 2 &&
        ((target.front() == '"' && target.back() == '"') ||
         (target.front() == '\'' && target.back() == '\'')))
      target = target.substr(1, target.size() - 2);

    if (target.empty())
      return std::nullopt;

    if (target == "self" || target == "cls") {
      auto id = resolve_self_type(context_local);

      if (!id)
        return std::nullopt;

      const Node *node = graph.node(*id);
      return node && predicate(node->kind) ? id : std::nullopt;
    }

    if (target == "super") {
      auto id = resolve_super_type(context_local);

      if (!id)
        return std::nullopt;

      const Node *node = graph.node(*id);
      return node && predicate(node->kind) ? id : std::nullopt;
    }

    const auto dot = target.rfind('.');

    if (dot != std::string_view::npos && dot > 0 && dot + 1 < target.size()) {
      const std::string_view receiver = target.substr(0, dot);
      const std::string_view member = target.substr(dot + 1);
      std::optional<NodeId> receiver_type;

      if (receiver == "self" || receiver == "cls")
        receiver_type = resolve_self_type(context_local);
      else
        receiver_type =
            resolve_expression_type(receiver, context_local, is_class, visited);

      if (receiver_type) {
        std::unordered_set<NodeId> visited_classes;
        if (auto field = resolve_field_type_on_hierarchy(
                *receiver_type, member, visited_classes, visited)) {
          const Node *field_node = graph.node(*field);

          if (field_node && predicate(field_node->kind))
            return field;
        }
      }

      return resolve_target(target, context_local, predicate, false, false);
    }

    if (const RawBinding *binding = find_binding(target, context_local)) {
      if (!binding->target.empty()) {
        if (auto id = resolve_binding_fact_type(binding, predicate, visited))
          return id;

        return std::nullopt;
      }
    }

    if (auto param_qname = find_parameter_qname(target, context_local)) {
      if (auto id = resolve_parameter_type(target, context_local)) {
        const Node *node = graph.node(*id);
        return node && predicate(node->kind) ? id : std::nullopt;
      }

      (void)param_qname;
      return std::nullopt;
    }

    return resolve_target(target, context_local, predicate, false, false);
  }

  std::optional<NodeId> resolve_callable_expression(
      std::string_view target, NodeId context_local,
      std::unordered_set<const RawBinding *> &visited) const {
    if (target.empty())
      return std::nullopt;

    const auto dot = target.rfind('.');

    if (dot != std::string_view::npos && dot > 0 && dot + 1 < target.size()) {
      const std::string_view receiver = target.substr(0, dot);
      const std::string_view member = target.substr(dot + 1);
      std::optional<NodeId> receiver_type;

      if (receiver == "super")
        receiver_type = resolve_super_type(context_local);
      else if (receiver == "self" || receiver == "cls")
        receiver_type = resolve_self_type(context_local);
      else
        receiver_type =
            resolve_expression_type(receiver, context_local, is_class, visited);

      if (receiver_type) {
        if (auto method = resolve_class_method(*receiver_type, member))
          return method;
      }
    }

    return resolve_target(target, context_local, is_callable, false, false);
  }

  std::optional<NodeId>
  resolve_value_type(std::string_view target, bool is_call, bool is_new,
                     NodeId context_local, bool (*predicate)(NodeKind),
                     std::unordered_set<const RawBinding *> &visited) const {
    (void)is_new;

    if (target.empty())
      return std::nullopt;

    if (!is_call)
      return resolve_expression_type(target, context_local, predicate, visited);

    if (target == "super") {
      auto type = resolve_super_type(context_local);

      if (!type)
        return std::nullopt;

      const Node *node = graph.node(*type);
      return node && predicate(node->kind) ? type : std::nullopt;
    }

    if (auto class_id =
            resolve_target(target, context_local, is_class, false, false)) {
      const Node *node = graph.node(*class_id);

      if (node && predicate(node->kind))
        return class_id;
    }

    auto callee = resolve_callable_expression(target, context_local, visited);

    if (!callee)
      return std::nullopt;

    const Node *callee_node = graph.node(*callee);

    if (!callee_node)
      return std::nullopt;

    if (callee_node->kind == NodeKind::Class) {
      if (predicate(callee_node->kind))
        return callee;
      return std::nullopt;
    }

    return resolve_function_return_type(*callee, predicate, visited);
  }

  std::optional<NodeId> resolve_function_return_type(
      NodeId callee_id, bool (*predicate)(NodeKind),
      std::unordered_set<const RawBinding *> &visited) const {
    const Node *callee = graph.node(callee_id);

    if (!callee)
      return std::nullopt;

    if (callee->file_id != file_id) {
      if (const SemanticResolver *target =
              target_resolver_for_file(callee->file_id)) {
        target->merge_external_param_types(inferred_param_types);
        return target->resolve_function_return_type(callee_id, predicate,
                                                    visited);
      }

      return std::nullopt;
    }

    auto facts = return_facts.find(callee->qualified_name);

    if (facts == return_facts.end())
      return std::nullopt;

    if (!active_return_resolutions.insert(callee_id).second)
      return std::nullopt;

    struct ActiveGuard {
      std::unordered_set<NodeId> &active;
      NodeId id;

      ~ActiveGuard() { active.erase(id); }
    } guard{active_return_resolutions, callee_id};

    auto local_it = local_by_qname.find(callee->qualified_name);

    if (local_it == local_by_qname.end())
      return std::nullopt;

    const NodeId callee_local = local_it->second;

    struct Eval {
      bool had = false;
      bool ambiguous = false;
      std::optional<NodeId> type;
    };

    auto evaluate = [&](bool annotations) {
      Eval out;

      for (const ReturnFact &fact : facts->second) {
        if (fact.is_annotation != annotations)
          continue;

        out.had = true;

        if (fact.target.empty())
          continue;

        std::unordered_set<const RawBinding *> fact_visited = visited;
        auto type = resolve_value_type(fact.target, fact.is_call, false,
                                       callee_local, is_class, fact_visited);

        if (!type)
          continue;

        const Node *type_node = graph.node(*type);

        if (!type_node || !predicate(type_node->kind))
          continue;

        if (!out.type)
          out.type = *type;
        else if (*out.type != *type) {
          out.ambiguous = true;
          return out;
        }
      }

      return out;
    };

    auto annotation_eval = evaluate(true);

    if (annotation_eval.ambiguous)
      return std::nullopt;

    if (annotation_eval.type)
      return annotation_eval.type;

    auto inferred_eval = evaluate(false);

    if (inferred_eval.ambiguous)
      return std::nullopt;

    return inferred_eval.type;
  }

  std::optional<NodeId> resolve_binding_fact_type(
      const RawBinding *binding, bool (*predicate)(NodeKind),
      std::unordered_set<const RawBinding *> &visited) const {
    if (!binding || binding->target.empty() || !visited.insert(binding).second)
      return std::nullopt;

    return resolve_value_type(binding->target, binding->is_call,
                              binding->is_new, binding->scope_local, predicate,
                              visited);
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
    std::unordered_set<const RawBinding *> visited;
    return resolve_expression_type(receiver, src_local, is_class, visited);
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

  void infer_types() const {
    if (inference_done)
      return;

    inference_done = true;

    using ParamState = std::vector<std::pair<std::string, NodeId>>;
    using FieldState = std::vector<std::tuple<NodeId, std::string, NodeId>>;
    using InferenceState = std::pair<ParamState, FieldState>;

    const auto state_key = [](const auto &params, const auto &fields) {
      ParamState param_key(params.begin(), params.end());
      std::sort(param_key.begin(), param_key.end());

      FieldState field_key;

      for (const auto &[owner, owner_fields] : fields) {
        for (const auto &[field_name, field_type] : owner_fields)
          field_key.emplace_back(owner, field_name, field_type);
      }

      std::sort(field_key.begin(), field_key.end());
      return InferenceState{std::move(param_key), std::move(field_key)};
    };

    std::set<InferenceState> seen_states;
    seen_states.insert(state_key(inferred_param_types, inferred_field_types));

    while (true) {
      std::unordered_map<std::string, std::set<NodeId>> candidates;

      for (const RawRef &ref : synres.unresolved_refs) {
        if (ref.kind != EdgeKind::Calls || ref.call_arguments.empty())
          continue;

        auto callee = resolve_call(ref);

        if (!callee)
          continue;

        const Node *callee_node = graph.node(*callee);

        if (!callee_node)
          continue;

        std::vector<const Node *> params;

        for (EdgeId eid : graph.out_edges(*callee)) {
          const Edge &edge = graph.edges[eid];

          if (edge.kind != EdgeKind::Contains)
            continue;

          const Node *child = graph.node(edge.dst);

          if (child && child->kind == NodeKind::Parameter)
            params.push_back(child);
        }

        std::sort(params.begin(), params.end(),
                  [](const Node *a, const Node *b) { return a->id < b->id; });

        const auto metadata_for =
            [&](const Node *param) -> const ParameterMetadata * {
          auto it = parameter_metadata.find(param->qualified_name);
          return it == parameter_metadata.end() ? nullptr : &it->second;
        };
        const bool has_metadata =
            std::ranges::any_of(params, [&](const Node *param) {
              return metadata_for(param) != nullptr;
            });

        auto add_argument_candidate = [&](const Node *param,
                                          const RawCallArgument &arg) {
          if (arg.target.empty())
            return;

          std::unordered_set<const RawBinding *> visited;
          auto type = resolve_value_type(arg.target, arg.is_call, arg.is_new,
                                         ref.src_local, is_class, visited);

          if (!type)
            return;

          const Node *type_node = graph.node(*type);

          if (!type_node || !is_class(type_node->kind))
            return;

          candidates[param->qualified_name].insert(*type);
        };

        const bool skip_first = callee_node->kind == NodeKind::Method &&
                                !callee_node->modifiers.is_static;
        const std::size_t offset = skip_first ? 1 : 0;
        std::size_t positional_index = 0;

        for (const RawCallArgument &arg : ref.call_arguments) {
          if (!arg.keyword.empty()) {
            for (const Node *param : params) {
              const ParameterMetadata *meta = metadata_for(param);
              const std::string &param_name =
                  meta && !meta->name.empty() ? meta->name : param->name;

              if (param_name == arg.keyword)
                add_argument_candidate(param, arg);
            }

            continue;
          }

          const std::size_t target_index = positional_index + offset;
          ++positional_index;

          if (arg.target.empty())
            continue;

          if (has_metadata) {
            for (const Node *param : params) {
              const ParameterMetadata *meta = metadata_for(param);

              if (meta && meta->index == target_index)
                add_argument_candidate(param, arg);
            }
          } else if (target_index < params.size()) {
            add_argument_candidate(params[target_index], arg);
          }
        }
      }

      std::unordered_map<NodeId,
                         std::unordered_map<std::string, std::set<NodeId>>>
          field_candidates;

      for (const RawPropertyAssignment &assignment :
           synres.property_assignments) {
        if (assignment.receiver.empty() || assignment.property.empty() ||
            assignment.target.empty())
          continue;

        std::optional<NodeId> receiver_type;

        if (assignment.receiver == "self" || assignment.receiver == "cls") {
          receiver_type = resolve_self_type(assignment.scope_local);
        } else {
          std::unordered_set<const RawBinding *> receiver_visited;
          receiver_type = resolve_expression_type(assignment.receiver,
                                                  assignment.scope_local,
                                                  is_class, receiver_visited);
        }

        if (!receiver_type)
          continue;

        const Node *receiver_node = graph.node(*receiver_type);

        if (!receiver_node || receiver_node->kind != NodeKind::Class)
          continue;

        std::unordered_set<const RawBinding *> value_visited;
        auto value_type = resolve_value_type(
            assignment.target, assignment.is_call, assignment.is_new,
            assignment.scope_local, is_class, value_visited);

        if (!value_type)
          continue;

        const Node *value_node = graph.node(*value_type);

        if (!value_node || value_node->kind != NodeKind::Class)
          continue;

        field_candidates[*receiver_type][assignment.property].insert(
            *value_type);
      }

      std::unordered_map<std::string, NodeId> next_params;

      for (const auto &[param_name, types] : candidates) {
        if (types.size() == 1)
          next_params.emplace(param_name, *types.begin());
      }

      std::unordered_map<NodeId, std::unordered_map<std::string, NodeId>>
          next_fields;

      for (const auto &[owner, owner_fields] : field_candidates) {
        for (const auto &[field_name, types] : owner_fields) {
          if (types.size() == 1)
            next_fields[owner][field_name] = *types.begin();
        }
      }

      if (next_params == inferred_param_types &&
          next_fields == inferred_field_types)
        break;

      InferenceState next_state = state_key(next_params, next_fields);

      if (!seen_states.insert(next_state).second)
        break;

      inferred_param_types = std::move(next_params);
      inferred_field_types = std::move(next_fields);
    }
  }

  SemaResult resolve() const {
    SemaResult result;
    infer_types();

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

void PythonTSExtractor::begin_semantic_pass() {
  if (!shared_state_)
    return;

  shared_state_->module_files.clear();
  shared_state_->module_files_built = false;
  shared_state_->target_synres.clear();
  shared_state_->target_resolvers.clear();
}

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

  if (!shared_state_)
    shared_state_ = std::make_shared<PythonSemanticSharedState>();

  if (!shared_state_->module_files_built) {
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
        shared_state_->module_files.emplace(name, file_node);
    }

    shared_state_->module_files_built = true;
  }

  const SemanticResolver resolver(
      graph, synres, file_id, module_name(abs_path),
      abs_path.filename() == std::filesystem::path("__init__.py"),
      shared_state_->module_files, repo_root(), shared_state_.get());

  return resolver.resolve();
}

} // namespace qdcg::core::lang::ts
