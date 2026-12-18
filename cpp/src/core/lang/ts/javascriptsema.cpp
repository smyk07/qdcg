#include "core/lang/ts/javascripttsextractor.hpp"

#include "core/graph.hpp"
#include "core/lang/ts/cursor.hpp"
#include "core/lang/ts/tsextractor.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <tree_sitter/api.h>
extern "C" const TSLanguage *tree_sitter_javascript(void);

namespace qdcg::core::lang::ts {

namespace {

namespace fs = std::filesystem;

std::string qualify(std::string_view prefix, std::string_view name) {
  if (prefix.empty())
    return std::string(name);

  std::string out(prefix);
  out += '.';
  out += name;
  return out;
}

std::string module_name_for_path(const std::string &path) {
  std::string s = path;

  if (s.ends_with(".jsx"))
    s.resize(s.size() - 4);
  else if (s.ends_with(".js"))
    s.resize(s.size() - 3);

  std::replace(s.begin(), s.end(), '/', '.');
  return s;
}

std::string trimmed_text(TSNode node, std::string_view source) {
  std::string_view text = node_text(node, source);

  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' ||
                           text.front() == '\r' || text.front() == '\n'))
    text.remove_prefix(1);

  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' ||
                           text.back() == '\r' || text.back() == '\n'))
    text.remove_suffix(1);

  return std::string(text);
}

std::string string_literal_value(TSNode node, std::string_view source) {
  if (ts_node_is_null(node))
    return {};

  const TSNode fragment = find_first_of_type(node, "string_fragment");

  if (!ts_node_is_null(fragment))
    return std::string(node_text(fragment, source));

  std::string text = trimmed_text(node, source);

  if (text.size() >= 2 && ((text.front() == '"' && text.back() == '"') ||
                           (text.front() == '\'' && text.back() == '\'') ||
                           (text.front() == '`' && text.back() == '`')))
    text = text.substr(1, text.size() - 2);

  return text;
}

bool has_direct_token(TSNode node, std::string_view type) {
  const std::uint32_t count = ts_node_child_count(node);

  for (std::uint32_t i = 0; i < count; ++i) {
    if (std::string_view(ts_node_type(ts_node_child(node, i))) == type)
      return true;
  }

  return false;
}

void collect_pattern_identifiers(TSNode pattern, std::string_view source,
                                 std::vector<std::string> &out) {
  if (ts_node_is_null(pattern) || !ts_node_is_named(pattern))
    return;

  const std::string_view type = ts_node_type(pattern);

  if (type == "identifier" || type == "shorthand_property_identifier_pattern") {
    std::string name = trimmed_text(pattern, source);

    if (!name.empty())
      out.push_back(std::move(name));

    return;
  }

  if (type == "pair_pattern") {
    collect_pattern_identifiers(child_by_field(pattern, "value"), source, out);
    return;
  }

  if (type == "assignment_pattern" || type == "rest_pattern" ||
      type == "object_assignment_pattern") {
    TSNode left = child_by_field(pattern, "left");

    if (!ts_node_is_null(left)) {
      collect_pattern_identifiers(left, source, out);
      return;
    }

    const std::uint32_t count = ts_node_child_count(pattern);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode child = ts_node_child(pattern, i);

      if (ts_node_is_named(child))
        collect_pattern_identifiers(child, source, out);
    }

    return;
  }

  if (type == "object_pattern" || type == "array_pattern") {
    const std::uint32_t count = ts_node_child_count(pattern);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode child = ts_node_child(pattern, i);

      if (ts_node_is_named(child))
        collect_pattern_identifiers(child, source, out);
    }
  }
}

struct RawExport {
  enum class Kind : std::uint8_t {
    Local,
    Reexport,
    Star,
  };

  Kind kind = Kind::Local;
  std::string exported;
  std::string target;
  std::string imported;
};

struct RawModuleInfo {
  std::vector<RawExport> exports;
  std::unordered_map<std::string, std::pair<std::string, std::string>> imports;
};

void parse_import_clause_into(TSNode clause, std::string_view source,
                              const std::string &module, RawModuleInfo &info) {
  if (ts_node_is_null(clause))
    return;

  const std::uint32_t count = ts_node_child_count(clause);

  for (std::uint32_t i = 0; i < count; ++i) {
    const TSNode part = ts_node_child(clause, i);

    if (!ts_node_is_named(part))
      continue;

    const std::string_view type = ts_node_type(part);

    if (type == "identifier") {
      info.imports[trimmed_text(part, source)] = {module, "default"};
    } else if (type == "named_imports") {
      const std::uint32_t spec_count = ts_node_child_count(part);

      for (std::uint32_t j = 0; j < spec_count; ++j) {
        const TSNode spec = ts_node_child(part, j);

        if (!ts_node_is_named(spec) ||
            ts_node_type(spec) != std::string_view("import_specifier"))
          continue;

        const TSNode name = child_by_field(spec, "name");
        const TSNode alias = child_by_field(spec, "alias");

        if (ts_node_is_null(name))
          continue;

        const std::string imported = trimmed_text(name, source);
        const std::string local =
            ts_node_is_null(alias) ? imported : trimmed_text(alias, source);

        if (!local.empty())
          info.imports[local] = {module, imported};
      }
    }
  }
}

std::optional<RawModuleInfo> scan_module_info(const fs::path &abs_path) {
  std::ifstream in(abs_path, std::ios::binary);

  if (!in)
    return std::nullopt;

  std::string source((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());

  thread_local TSParser *parser = [] {
    TSParser *p = ts_parser_new();
    ts_parser_set_language(p, tree_sitter_javascript());
    return p;
  }();

  using TreePtr = std::unique_ptr<TSTree, decltype(&ts_tree_delete)>;
  TreePtr tree(
      ts_parser_parse_string(parser, nullptr, source.c_str(),
                             static_cast<std::uint32_t>(source.size())),
      &ts_tree_delete);

  if (!tree)
    return std::nullopt;

  const TSNode root = ts_tree_root_node(tree.get());

  if (ts_node_has_error(root))
    return std::nullopt;

  RawModuleInfo info;
  const std::uint32_t count = ts_node_child_count(root);

  for (std::uint32_t i = 0; i < count; ++i) {
    const TSNode statement = ts_node_child(root, i);

    if (!ts_node_is_named(statement))
      continue;

    const std::string_view type = ts_node_type(statement);

    if (type == "import_statement") {
      const std::string module =
          string_literal_value(child_by_field(statement, "source"), source);

      if (module.empty())
        continue;

      const std::uint32_t stmt_count = ts_node_child_count(statement);

      for (std::uint32_t j = 0; j < stmt_count; ++j) {
        const TSNode child = ts_node_child(statement, j);

        if (ts_node_is_named(child) &&
            ts_node_type(child) == std::string_view("import_clause"))
          parse_import_clause_into(child, source, module, info);
      }

      continue;
    }

    if (type != "export_statement")
      continue;

    const bool is_default = has_direct_token(statement, "default");
    const std::string source_module =
        string_literal_value(child_by_field(statement, "source"), source);

    TSNode export_clause{};
    TSNode namespace_export{};
    TSNode declaration{};
    TSNode value{};

    const std::uint32_t stmt_count = ts_node_child_count(statement);

    for (std::uint32_t j = 0; j < stmt_count; ++j) {
      const TSNode child = ts_node_child(statement, j);

      if (!ts_node_is_named(child))
        continue;

      const std::string_view child_type = ts_node_type(child);

      if (child_type == "export_clause")
        export_clause = child;
      else if (child_type == "namespace_export")
        namespace_export = child;
      else if (child_type == "function_declaration" ||
               child_type == "generator_function_declaration" ||
               child_type == "class_declaration" ||
               child_type == "lexical_declaration" ||
               child_type == "variable_declaration" ||
               child_type == "using_declaration")
        declaration = child;
      else if (child_type == "identifier" ||
               child_type == "member_expression" ||
               child_type == "call_expression" ||
               child_type == "new_expression")
        value = child;
    }

    const TSNode declaration_field = child_by_field(statement, "declaration");

    if (!ts_node_is_null(declaration_field))
      declaration = declaration_field;

    if (!source_module.empty()) {
      if (!ts_node_is_null(export_clause)) {
        const std::uint32_t clause_count = ts_node_child_count(export_clause);

        for (std::uint32_t j = 0; j < clause_count; ++j) {
          const TSNode spec = ts_node_child(export_clause, j);

          if (!ts_node_is_named(spec) ||
              ts_node_type(spec) != std::string_view("export_specifier"))
            continue;

          const TSNode name = child_by_field(spec, "name");
          const TSNode alias = child_by_field(spec, "alias");

          if (ts_node_is_null(name))
            continue;

          const std::string imported = trimmed_text(name, source);

          info.exports.push_back({
              .kind = RawExport::Kind::Reexport,
              .exported = ts_node_is_null(alias) ? imported
                                                 : trimmed_text(alias, source),
              .target = source_module,
              .imported = imported,
          });
        }
      } else if (ts_node_is_null(namespace_export)) {
        info.exports.push_back({
            .kind = RawExport::Kind::Star,
            .exported = "*",
            .target = source_module,
            .imported = {},
        });
      }

      continue;
    }

    if (!ts_node_is_null(export_clause)) {
      const std::uint32_t clause_count = ts_node_child_count(export_clause);

      for (std::uint32_t j = 0; j < clause_count; ++j) {
        const TSNode spec = ts_node_child(export_clause, j);

        if (!ts_node_is_named(spec) ||
            ts_node_type(spec) != std::string_view("export_specifier"))
          continue;

        const TSNode name = child_by_field(spec, "name");
        const TSNode alias = child_by_field(spec, "alias");

        if (ts_node_is_null(name))
          continue;

        const std::string local = trimmed_text(name, source);

        info.exports.push_back({
            .kind = RawExport::Kind::Local,
            .exported =
                ts_node_is_null(alias) ? local : trimmed_text(alias, source),
            .target = local,
            .imported = {},
        });
      }

      continue;
    }

    if (!ts_node_is_null(declaration)) {
      const std::string_view declaration_type = ts_node_type(declaration);

      if (declaration_type == "function_declaration" ||
          declaration_type == "generator_function_declaration" ||
          declaration_type == "class_declaration") {
        const TSNode name = child_by_field(declaration, "name");

        if (!ts_node_is_null(name)) {
          const std::string local = trimmed_text(name, source);

          if (!local.empty()) {
            info.exports.push_back({
                .kind = RawExport::Kind::Local,
                .exported = is_default ? "default" : local,
                .target = local,
                .imported = {},
            });
          }
        }
      } else if (declaration_type == "lexical_declaration" ||
                 declaration_type == "variable_declaration" ||
                 declaration_type == "using_declaration") {
        const std::uint32_t decl_count = ts_node_child_count(declaration);

        for (std::uint32_t j = 0; j < decl_count; ++j) {
          const TSNode declarator = ts_node_child(declaration, j);

          if (!ts_node_is_named(declarator) ||
              ts_node_type(declarator) !=
                  std::string_view("variable_declarator"))
            continue;

          std::vector<std::string> names;
          collect_pattern_identifiers(child_by_field(declarator, "name"),
                                      source, names);

          for (const auto &local : names) {
            info.exports.push_back({
                .kind = RawExport::Kind::Local,
                .exported = local,
                .target = local,
                .imported = {},
            });
          }
        }
      }

      continue;
    }

    if (is_default) {
      TSNode default_value = child_by_field(statement, "value");

      if (ts_node_is_null(default_value))
        default_value = value;

      if (!ts_node_is_null(default_value) &&
          ts_node_type(default_value) == std::string_view("identifier")) {
        const std::string local = trimmed_text(default_value, source);

        if (!local.empty()) {
          info.exports.push_back({
              .kind = RawExport::Kind::Local,
              .exported = "default",
              .target = local,
              .imported = {},
          });
        }
      }
    }
  }

  return info;
}

struct ModuleInfo {
  std::string path;
  std::string module;
  FileId file_id = kInvalidNodeId;
  NodeId file_node = kInvalidNodeId;
};

struct ModuleIndex {
  const Graph &graph;
  std::unordered_map<std::string, ModuleInfo> by_path;
  std::unordered_map<std::string, std::string> path_by_module;

  explicit ModuleIndex(const Graph &graph) : graph(graph) {
    for (const FileRecord &file : graph.files) {
      if (file.language != Lang::JavaScript)
        continue;

      const std::string path =
          fs::path(file.path).lexically_normal().generic_string();
      const std::string module = module_name_for_path(path);

      NodeId file_node = kInvalidNodeId;
      const Node *direct = graph.node(file.id);

      if (direct && direct->kind == NodeKind::File) {
        file_node = direct->id;
      } else {
        for (NodeId id : graph.find_exact(path)) {
          const Node *node = graph.node(id);

          if (node && node->kind == NodeKind::File &&
              node->file_id == file.id) {
            file_node = id;
            break;
          }
        }
      }

      if (file_node == kInvalidNodeId)
        continue;

      ModuleInfo info{
          .path = path,
          .module = module,
          .file_id = file.id,
          .file_node = file_node,
      };

      by_path.emplace(path, info);
      path_by_module.emplace(module, path);
    }
  }

  std::optional<std::string>
  resolve_specifier(const std::string &from_path,
                    std::string_view specifier) const {
    if (specifier.empty() || specifier.front() != '.')
      return std::nullopt;

    const fs::path base = fs::path(from_path).parent_path();
    const fs::path joined =
        (base / fs::path(std::string(specifier))).lexically_normal();
    const std::string normalized = joined.generic_string();

    if (normalized.empty() || normalized == "." || normalized == ".." ||
        normalized.starts_with("../") || joined.is_absolute())
      return std::nullopt;

    std::vector<std::string> candidates;
    candidates.push_back(normalized);

    if (!normalized.ends_with(".js") && !normalized.ends_with(".jsx")) {
      candidates.push_back(normalized + ".js");
      candidates.push_back(normalized + ".jsx");
      candidates.push_back(normalized + "/index.js");
      candidates.push_back(normalized + "/index.jsx");
    }

    for (const std::string &candidate : candidates) {
      if (by_path.contains(candidate))
        return candidate;
    }

    return std::nullopt;
  }
};

struct ImportedModule {
  NodeId file_node = kInvalidNodeId;
  EdgeLocation location{};
  std::string default_snippet;
};

bool is_callable(NodeKind kind) {
  return kind == NodeKind::Function || kind == NodeKind::Method ||
         kind == NodeKind::Class;
}

bool is_class(NodeKind kind) { return kind == NodeKind::Class; }

bool is_reference_target(NodeKind kind) {
  return kind != NodeKind::Unspecified && kind != NodeKind::File;
}

struct JavaScriptResolver {
  const Graph &graph;
  const SynResult &synres;
  const FileId file_id;
  const std::string file_path;
  const std::string module;
  const fs::path &repo_root;
  const ModuleIndex &modules;

  std::unordered_map<std::string, NodeKind> local_kinds;
  std::unordered_map<std::string, NodeId> local_by_qname;
  std::unordered_map<std::string, NodeId> local_graph_ids;
  std::unordered_map<std::string,
                     std::unordered_map<std::string, const RawBinding *>>
      bindings_by_scope;
  std::unordered_set<std::string_view> class_names;

  struct ImportBinding {
    std::optional<NodeId> symbol;
    std::optional<std::string> module_path;
  };

  std::unordered_map<std::string, ImportBinding> import_bindings;
  std::vector<ImportedModule> imported_modules;

  mutable std::unordered_map<std::string, std::optional<RawModuleInfo>>
      module_info_cache;
  mutable std::unordered_map<NodeId, std::vector<NodeId>> graph_base_cache;
  mutable bool graph_base_cache_built = false;

  JavaScriptResolver(const Graph &graph, const SynResult &synres,
                     FileId file_id, std::string file_path, std::string module,
                     const fs::path &repo_root, const ModuleIndex &modules)
      : graph(graph), synres(synres), file_id(file_id),
        file_path(std::move(file_path)), module(std::move(module)),
        repo_root(repo_root), modules(modules) {
    for (NodeId i = 0; i < synres.nodes.size(); ++i) {
      const Node &node = synres.nodes[i];
      local_kinds.emplace(node.qualified_name, node.kind);
      local_by_qname.emplace(node.qualified_name, i);

      if (node.kind == NodeKind::Class)
        class_names.insert(node.qualified_name);

      for (NodeId graph_id : graph.find_exact(node.qualified_name)) {
        const Node *candidate = graph.node(graph_id);

        if (!candidate || candidate->file_id != file_id ||
            candidate->kind != node.kind ||
            candidate->start_line != node.start_line)
          continue;

        local_graph_ids.emplace(node.qualified_name, graph_id);
        break;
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

  std::optional<NodeId> local_graph_id(std::string_view qname) const {
    if (auto it = local_graph_ids.find(std::string(qname));
        it != local_graph_ids.end())
      return it->second;

    for (NodeId id : graph.find_exact(qname)) {
      const Node *node = graph.node(id);

      if (node && node->file_id == file_id)
        return id;
    }

    return std::nullopt;
  }

  std::optional<NodeId> find_exact_local_or_global(std::string_view qname,
                                                   NodeKind kind) const {
    if (auto local = local_by_qname.find(std::string(qname));
        local != local_by_qname.end()) {
      auto kind_it = local_kinds.find(std::string(qname));

      if (kind_it != local_kinds.end() && kind_it->second == kind)
        return local_graph_id(qname);
    }

    for (NodeId id : graph.find_exact(qname)) {
      const Node *node = graph.node(id);

      if (!node || node->kind != kind)
        continue;

      if (node->file_id == file_id)
        return id;

      return id;
    }

    return std::nullopt;
  }

  std::optional<RawModuleInfo> module_info(const std::string &path) const {
    auto it = module_info_cache.find(path);

    if (it != module_info_cache.end())
      return it->second;

    auto info = scan_module_info(repo_root / path);
    module_info_cache.emplace(path, info);
    return info;
  }

  std::optional<NodeId>
  resolve_local_symbol_in_module(const std::string &path,
                                 std::string_view name) const {
    auto module_it = modules.by_path.find(path);

    if (module_it == modules.by_path.end())
      return std::nullopt;

    const ModuleInfo &info = module_it->second;
    const std::string qname = qualify(info.module, name);

    for (NodeId id : graph.find_exact(qname)) {
      const Node *node = graph.node(id);

      if (!node || node->file_id != info.file_id ||
          node->kind == NodeKind::File)
        continue;

      return id;
    }

    return std::nullopt;
  }

  std::optional<NodeId> lookup_export(const std::string &path,
                                      std::string_view exported_name,
                                      std::unordered_set<std::string> &visited,
                                      std::size_t depth = 0) const {
    if (depth > 32)
      return std::nullopt;

    const std::string key = path + "#" + std::string(exported_name);

    if (!visited.insert(key).second)
      return std::nullopt;

    auto info = module_info(path);

    if (!info)
      return std::nullopt;

    std::vector<NodeId> local_candidates;
    std::vector<RawExport> star_exports;

    for (const RawExport &entry : info->exports) {
      if (entry.kind == RawExport::Kind::Star) {
        star_exports.push_back(entry);
        continue;
      }

      if (entry.exported != exported_name)
        continue;

      std::optional<NodeId> resolved;

      if (entry.kind == RawExport::Kind::Local) {
        resolved = resolve_local_symbol_in_module(path, entry.target);

        if (!resolved) {
          if (auto import_it = info->imports.find(entry.target);
              import_it != info->imports.end()) {
            if (auto source_path =
                    modules.resolve_specifier(path, import_it->second.first)) {
              resolved = lookup_export(*source_path, import_it->second.second,
                                       visited, depth + 1);
            }
          }
        }
      } else if (entry.kind == RawExport::Kind::Reexport) {
        if (auto source_path = modules.resolve_specifier(path, entry.target)) {
          resolved =
              lookup_export(*source_path, entry.imported, visited, depth + 1);
        }
      }

      if (resolved) {
        if (std::ranges::find(local_candidates, *resolved) ==
            local_candidates.end())
          local_candidates.push_back(*resolved);
      }
    }

    if (!local_candidates.empty())
      return local_candidates.size() == 1
                 ? std::optional<NodeId>(local_candidates.front())
                 : std::nullopt;

    if (exported_name == "default")
      return std::nullopt;

    for (const RawExport &entry : star_exports) {
      auto source_path = modules.resolve_specifier(path, entry.target);

      if (!source_path)
        continue;

      if (auto resolved =
              lookup_export(*source_path, exported_name, visited, depth + 1)) {
        if (std::ranges::find(local_candidates, *resolved) ==
            local_candidates.end())
          local_candidates.push_back(*resolved);
      }
    }

    if (local_candidates.size() == 1)
      return local_candidates.front();

    return std::nullopt;
  }

  std::optional<NodeId> lookup_export(const std::string &path,
                                      std::string_view exported_name) const {
    std::unordered_set<std::string> visited;
    return lookup_export(path, exported_name, visited, 0);
  }

  void build_imports() {
    for (const RawImport &import : synres.imports) {
      auto target_path = modules.resolve_specifier(file_path, import.module);

      if (!target_path)
        continue;

      auto module_it = modules.by_path.find(*target_path);

      if (module_it == modules.by_path.end())
        continue;

      imported_modules.push_back({
          .file_node = module_it->second.file_node,
          .location = import.location,
          .default_snippet = import.default_snippet,
      });

      if (import.is_reexport)
        continue;

      if (import.name.empty() && import.alias.empty())
        continue;

      if (import.name == "*") {
        if (!import.alias.empty()) {
          import_bindings[import.alias] = {
              .symbol = std::nullopt,
              .module_path = *target_path,
          };
        }

        continue;
      }

      const std::string local =
          import.alias.empty() ? import.name : import.alias;

      if (local.empty())
        continue;

      const std::string imported_name =
          import.name.empty() ? "default" : import.name;

      import_bindings[local] = {
          .symbol = lookup_export(*target_path, imported_name),
          .module_path = std::nullopt,
      };
    }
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
      std::string current = synres.nodes[src_local].qualified_name;

      while (!current.empty()) {
        auto kind_it = local_kinds.find(current);

        if (kind_it == local_kinds.end() ||
            kind_it->second != NodeKind::Class) {
          if (const RawBinding *binding = find_scope_binding(current, name))
            return binding;
        }

        const auto dot = current.rfind('.');

        if (dot == std::string::npos)
          break;

        current.resize(dot);
      }
    }

    return find_scope_binding("", name);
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
        return local_graph_id(qualified);
    }
  }

  struct LocalHit {
    std::string qualified_name;
    NodeKind kind = NodeKind::Unspecified;
  };

  std::optional<LocalHit> find_lexical_symbol(std::string_view name,
                                              NodeId src_local) const {
    if (src_local != kInvalidNodeId && src_local < synres.nodes.size()) {
      std::string current = synres.nodes[src_local].qualified_name;

      while (!current.empty()) {
        auto kind_it = local_kinds.find(current);

        if (kind_it == local_kinds.end() ||
            kind_it->second != NodeKind::Class) {
          const std::string candidate = qualify(current, name);

          if (local_by_qname.contains(candidate)) {
            auto local_kind = local_kinds.find(candidate);

            if (local_kind != local_kinds.end()) {
              return LocalHit{
                  .qualified_name = candidate,
                  .kind = local_kind->second,
              };
            }
          }
        }

        const auto dot = current.rfind('.');

        if (dot == std::string::npos)
          break;

        current.resize(dot);
      }
    }

    const std::string top_level = qualify(module, name);

    if (local_by_qname.contains(top_level)) {
      auto local_kind = local_kinds.find(top_level);

      if (local_kind != local_kinds.end()) {
        return LocalHit{
            .qualified_name = top_level,
            .kind = local_kind->second,
        };
      }
    }

    return std::nullopt;
  }

  std::optional<NodeId> resolve_symbol(std::string_view name, NodeId src_local,
                                       bool (*predicate)(NodeKind)) const {
    if (auto lexical = find_lexical_symbol(name, src_local)) {
      if (!predicate(lexical->kind))
        return std::nullopt;

      return local_graph_id(lexical->qualified_name);
    }

    if (auto import_it = import_bindings.find(std::string(name));
        import_it != import_bindings.end()) {
      if (import_it->second.symbol) {
        const Node *node = graph.node(*import_it->second.symbol);

        if (node && predicate(node->kind))
          return import_it->second.symbol;
      }
    }

    return std::nullopt;
  }

  std::optional<NodeId> resolve_target(std::string_view target,
                                       NodeId src_local,
                                       bool (*predicate)(NodeKind)) const {
    if (target.empty())
      return std::nullopt;

    const auto dot = target.find('.');

    if (dot == std::string_view::npos)
      return resolve_symbol(target, src_local, predicate);

    const std::string_view head = target.substr(0, dot);
    const std::string_view rest = target.substr(dot + 1);

    if (auto import_it = import_bindings.find(std::string(head));
        import_it != import_bindings.end()) {
      if (import_it->second.module_path &&
          rest.find('.') == std::string_view::npos) {
        if (auto resolved =
                lookup_export(*import_it->second.module_path, rest)) {
          const Node *node = graph.node(*resolved);

          if (node && predicate(node->kind))
            return resolved;
        }
      }

      if (import_it->second.symbol) {
        if (auto container = resolve_container_member(*import_it->second.symbol,
                                                      rest, predicate))
          return container;
      }
    }

    return std::nullopt;
  }

  std::optional<NodeId>
  resolve_container_member(NodeId container_id, std::string_view member,
                           bool (*predicate)(NodeKind)) const {
    const Node *container = graph.node(container_id);

    if (!container)
      return std::nullopt;

    if (container->kind == NodeKind::Class)
      return resolve_class_member(container_id, member, predicate, true);

    for (EdgeId eid : graph.out_edges(container_id)) {
      const Edge &edge = graph.edges[eid];

      if (edge.kind != EdgeKind::Contains)
        continue;

      const Node *child = graph.node(edge.dst);

      if (!child || child->name != member)
        continue;

      if (predicate(child->kind))
        return child->id;
    }

    return std::nullopt;
  }

  std::optional<NodeId> resolve_binding_target_type(
      const RawBinding *binding, bool (*predicate)(NodeKind),
      std::unordered_set<const RawBinding *> &visited) const {
    if (!binding || binding->target.empty() || !visited.insert(binding).second)
      return std::nullopt;

    return resolve_expression_type(binding->target, binding->scope_local,
                                   predicate, visited);
  }

  std::optional<NodeId> resolve_expression_type(
      std::string_view target, NodeId context_local,
      bool (*predicate)(NodeKind),
      std::unordered_set<const RawBinding *> &visited) const {
    if (target.empty())
      return std::nullopt;

    if (target.starts_with("this.")) {
      const auto class_id = enclosing_class(context_local);

      if (!class_id)
        return std::nullopt;

      const std::string_view member = target.substr(5);
      const Node *class_node = graph.node(*class_id);

      if (!class_node)
        return std::nullopt;

      if (const RawBinding *binding =
              find_scope_binding(class_node->qualified_name, member)) {
        if (auto id = resolve_binding_target_type(binding, predicate, visited))
          return id;
      }

      return resolve_container_member(*class_id, member, predicate);
    }

    if (auto direct = resolve_target(target, context_local, predicate))
      return direct;

    if (target.find('.') == std::string_view::npos) {
      if (const RawBinding *binding = find_binding(target, context_local)) {
        if (!binding->is_call) {
          if (auto id =
                  resolve_binding_target_type(binding, predicate, visited))
            return id;
        }
      }
    }

    return std::nullopt;
  }

  std::optional<NodeId> resolve_receiver_type(std::string_view receiver,
                                              NodeId src_local) const {
    if (receiver == "this")
      return enclosing_class(src_local);

    if (receiver.starts_with("this.")) {
      std::unordered_set<const RawBinding *> visited;
      return resolve_expression_type(receiver, src_local, is_class, visited);
    }

    if (receiver.find('.') == std::string_view::npos) {
      if (const RawBinding *binding = find_binding(receiver, src_local)) {
        std::unordered_set<const RawBinding *> visited;
        if (auto id = resolve_binding_target_type(binding, is_class, visited))
          return id;
      }
    }

    return resolve_target(receiver, src_local, is_class);
  }

  std::optional<NodeId> resolve_receiver_container(std::string_view receiver,
                                                   NodeId src_local) const {
    if (receiver == "this")
      return enclosing_class(src_local);

    if (receiver.starts_with("this.")) {
      std::unordered_set<const RawBinding *> visited;
      if (auto id =
              resolve_expression_type(receiver, src_local, is_class, visited))
        return id;

      if (auto id = resolve_expression_type(receiver, src_local,
                                            is_reference_target, visited)) {
        const Node *node = graph.node(*id);

        if (node && node->kind == NodeKind::Variable)
          return id;
      }

      return std::nullopt;
    }

    if (receiver.find('.') == std::string_view::npos) {
      if (const RawBinding *binding = find_binding(receiver, src_local)) {
        std::unordered_set<const RawBinding *> visited;
        if (auto id = resolve_binding_target_type(binding, is_class, visited))
          return id;
      }

      if (auto id = resolve_symbol(receiver, src_local, is_reference_target)) {
        const Node *node = graph.node(*id);

        if (node &&
            (node->kind == NodeKind::Class || node->kind == NodeKind::Variable))
          return id;
      }

      return std::nullopt;
    }

    if (auto id = resolve_target(receiver, src_local, is_reference_target)) {
      const Node *node = graph.node(*id);

      if (node &&
          (node->kind == NodeKind::Class || node->kind == NodeKind::Variable))
        return id;
    }

    return std::nullopt;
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

    if (class_node->file_id == file_id &&
        local_by_qname.contains(class_node->qualified_name)) {
      const NodeId local_id = local_by_qname.at(class_node->qualified_name);

      for (const RawRef &ref : synres.unresolved_refs) {
        if (ref.kind != EdgeKind::Inherits || ref.src_local != local_id)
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

  std::optional<MemberHit>
  find_direct_member(NodeId container_id, std::string_view name,
                     bool (*predicate)(NodeKind)) const {
    for (EdgeId eid : graph.out_edges(container_id)) {
      const Edge &edge = graph.edges[eid];

      if (edge.kind != EdgeKind::Contains)
        continue;

      const Node *child = graph.node(edge.dst);

      if (!child || child->name != name)
        continue;

      if (predicate(child->kind))
        return MemberHit{.node = child->id, .owner = container_id};
    }

    return std::nullopt;
  }

  std::optional<MemberHit>
  find_member_on_hierarchy(NodeId class_id, std::string_view name,
                           bool (*predicate)(NodeKind),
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

  std::optional<NodeId>
  find_unique_override(NodeId owner, std::string_view name,
                       bool (*predicate)(NodeKind)) const {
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
          direct && direct->owner == node.id)
        overrides.push_back(direct->node);
    }

    std::sort(overrides.begin(), overrides.end());
    overrides.erase(std::unique(overrides.begin(), overrides.end()),
                    overrides.end());

    if (overrides.size() == 1)
      return overrides.front();

    return std::nullopt;
  }

  std::optional<NodeId> resolve_class_member(NodeId class_id,
                                             std::string_view member,
                                             bool (*predicate)(NodeKind),
                                             bool allow_override) const {
    std::unordered_set<NodeId> visited;
    auto hit = find_member_on_hierarchy(class_id, member, predicate, visited);

    if (!hit)
      return std::nullopt;

    if (allow_override) {
      if (auto override_id =
              find_unique_override(hit->owner, member, predicate))
        return override_id;
    }

    return hit->node;
  }

  std::optional<NodeId> resolve_binding_callable(std::string_view name,
                                                 NodeId src_local) const {
    if (const RawBinding *binding = find_binding(name, src_local)) {
      std::unordered_set<const RawBinding *> visited;
      if (auto id = resolve_binding_target_type(binding, is_callable, visited))
        return id;
    }

    return std::nullopt;
  }

  std::optional<NodeId> resolve_call(const RawRef &ref) const {
    if (ref.target.empty())
      return std::nullopt;

    const auto dot = ref.target.rfind('.');

    if (dot != std::string::npos && dot > 0 && dot + 1 < ref.target.size()) {
      const std::string_view receiver(ref.target.data(), dot);
      const std::string_view member =
          std::string_view(ref.target).substr(dot + 1);

      if (receiver == "super") {
        const auto class_id = enclosing_class(ref.src_local);

        if (!class_id)
          return std::nullopt;

        for (NodeId base_id : class_bases(*class_id)) {
          std::unordered_set<NodeId> visited;
          if (auto hit = find_member_on_hierarchy(base_id, member, is_callable,
                                                  visited))
            return hit->node;
        }

        return std::nullopt;
      }

      if (auto import_it = import_bindings.find(std::string(receiver));
          import_it != import_bindings.end() && import_it->second.module_path) {
        if (member.find('.') == std::string_view::npos) {
          if (auto resolved =
                  lookup_export(*import_it->second.module_path, member)) {
            const Node *node = graph.node(*resolved);

            if (node && is_callable(node->kind))
              return resolved;
          }
        }
      }

      if (auto container =
              resolve_receiver_container(receiver, ref.src_local)) {
        const Node *node = graph.node(*container);

        if (node && node->kind == NodeKind::Class)
          return resolve_class_member(*container, member, is_callable, true);

        if (auto member_id =
                resolve_container_member(*container, member, is_callable))
          return member_id;
      }

      return std::nullopt;
    }

    if (auto symbol = resolve_symbol(ref.target, ref.src_local, is_callable))
      return symbol;

    return resolve_binding_callable(ref.target, ref.src_local);
  }

  std::optional<NodeId> resolve_inherit(const RawRef &ref) const {
    return resolve_target(ref.target, ref.src_local, is_class);
  }

  std::optional<NodeId> resolve_reference(const RawRef &ref) const {
    if (ref.target.empty())
      return std::nullopt;

    const auto dot = ref.target.rfind('.');

    if (dot != std::string::npos && dot > 0 && dot + 1 < ref.target.size()) {
      const std::string_view receiver(ref.target.data(), dot);
      const std::string_view member =
          std::string_view(ref.target).substr(dot + 1);

      if (receiver == "super") {
        const auto class_id = enclosing_class(ref.src_local);

        if (!class_id)
          return std::nullopt;

        for (NodeId base_id : class_bases(*class_id)) {
          std::unordered_set<NodeId> visited;
          if (auto hit = find_member_on_hierarchy(base_id, member,
                                                  is_reference_target, visited))
            return hit->node;
        }

        return std::nullopt;
      }

      if (auto import_it = import_bindings.find(std::string(receiver));
          import_it != import_bindings.end() && import_it->second.module_path) {
        if (member.find('.') == std::string_view::npos) {
          if (auto resolved =
                  lookup_export(*import_it->second.module_path, member)) {
            const Node *node = graph.node(*resolved);

            if (node && is_reference_target(node->kind))
              return resolved;
          }
        }
      }

      if (auto container =
              resolve_receiver_container(receiver, ref.src_local)) {
        if (auto member_id = resolve_container_member(*container, member,
                                                      is_reference_target))
          return member_id;

        const auto class_id = resolve_receiver_type(receiver, ref.src_local);

        if (class_id) {
          if (auto method = resolve_class_member(*class_id, member,
                                                 is_reference_target, false))
            return method;
        }
      }

      return resolve_target(ref.target, ref.src_local, is_reference_target);
    }

    return resolve_symbol(ref.target, ref.src_local, is_reference_target);
  }

  SemaResult resolve() const {
    SemaResult result;

    for (const ImportedModule &imported : imported_modules) {
      result.edges.push_back({
          .src_local = kInvalidNodeId,
          .dst = imported.file_node,
          .kind = EdgeKind::Imports,
          .location = imported.location,
          .default_snippet = imported.default_snippet,
      });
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
JavaScriptTSExtractor::extract_sema(const Graph &graph,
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

  const ModuleIndex modules(graph);
  const JavaScriptResolver resolver(graph, synres, file_id, relative_path,
                                    module_name_for_path(relative_path),
                                    repo_root(), modules);

  return resolver.resolve();
}

} // namespace qdcg::core::lang::ts
