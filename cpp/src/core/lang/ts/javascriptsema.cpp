#include "core/lang/ts/javascripttsextractor.hpp"

#include "core/graph.hpp"
#include "core/lang/ts/cursor.hpp"
#include "core/lang/ts/tsextractor.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <tree_sitter/api.h>
extern "C" const TSLanguage *tree_sitter_javascript(void);

namespace qdcg::core::lang::ts {

struct JavaScriptStoredContainer {
  int kind = 0;
  std::string element;
  std::map<std::string, std::string> fields{};
};

struct JavaScriptSharedState {
  std::uint64_t fingerprint = 0;
  bool prepass_done = false;
  bool in_prepass = false;
  std::unordered_map<std::string, std::unordered_map<std::string, std::string>>
      param_types;
  std::unordered_map<std::string,
                     std::unordered_map<std::string, JavaScriptStoredContainer>>
      param_containers;
  std::unordered_map<std::string, std::string> param_modules;
  std::unordered_set<std::string> failed_params;
  std::unordered_set<std::string> failed_containers;
  std::unordered_set<std::string> prepassed_files;
  std::shared_ptr<void> module_cache;
  std::shared_ptr<void> module_index;
  int target_infer_depth = 0;
  std::unordered_map<std::string, std::shared_ptr<SynResult>> target_synres;
  std::unordered_map<std::string, std::shared_ptr<void>> target_resolvers;
};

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
    Namespace,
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

TSNode unwrap_js_node(TSNode expression) {
  if (ts_node_is_null(expression))
    return {};

  while (true) {
    const std::string_view type = ts_node_type(expression);

    if (type != "parenthesized_expression" && type != "await_expression")
      return expression;

    TSNode child{};
    const std::uint32_t count = ts_node_child_count(expression);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode candidate = ts_node_child(expression, i);

      if (ts_node_is_named(candidate)) {
        child = candidate;
        break;
      }
    }

    if (ts_node_is_null(child))
      return expression;

    expression = child;
  }
}

struct RequireInfo {
  std::string module;
  std::string member;
  bool derived = false;
};

std::optional<RequireInfo> parse_require_call_info(TSNode expression,
                                                   std::string_view source) {
  if (ts_node_is_null(expression))
    return std::nullopt;

  expression = unwrap_js_node(expression);

  if (ts_node_is_null(expression) ||
      ts_node_type(expression) != std::string_view("call_expression"))
    return std::nullopt;

  const TSNode function =
      unwrap_js_node(child_by_field(expression, "function"));

  if (ts_node_is_null(function) ||
      ts_node_type(function) != std::string_view("identifier") ||
      trimmed_text(function, source) != "require")
    return std::nullopt;

  const TSNode arguments = child_by_field(expression, "arguments");

  if (ts_node_is_null(arguments))
    return std::nullopt;

  TSNode first_argument{};
  const std::uint32_t count = ts_node_child_count(arguments);

  for (std::uint32_t i = 0; i < count; ++i) {
    const TSNode child = ts_node_child(arguments, i);

    if (!ts_node_is_named(child) ||
        ts_node_type(child) == std::string_view("comment"))
      continue;

    if (!ts_node_is_null(first_argument))
      return std::nullopt;

    first_argument = child;
  }

  if (ts_node_is_null(first_argument))
    return std::nullopt;

  std::string module = string_literal_value(first_argument, source);

  if (module.empty())
    return std::nullopt;

  return RequireInfo{
      .module = std::move(module),
      .member = {},
      .derived = false,
  };
}

std::optional<RequireInfo> parse_require_expr_info(TSNode expression,
                                                   std::string_view source) {
  if (ts_node_is_null(expression))
    return std::nullopt;

  expression = unwrap_js_node(expression);

  if (auto direct = parse_require_call_info(expression, source))
    return direct;

  const std::string_view type = ts_node_type(expression);

  if (type == "member_expression") {
    const TSNode object = unwrap_js_node(child_by_field(expression, "object"));
    const TSNode property = child_by_field(expression, "property");

    if (ts_node_is_null(object) || ts_node_is_null(property))
      return std::nullopt;

    auto required = parse_require_call_info(object, source);

    if (!required)
      return std::nullopt;

    required->member = trimmed_text(property, source);
    return required;
  }

  if (type == "call_expression") {
    const TSNode function =
        unwrap_js_node(child_by_field(expression, "function"));

    if (ts_node_is_null(function))
      return std::nullopt;

    if (auto required = parse_require_call_info(function, source)) {
      required->derived = true;
      return required;
    }

    if (ts_node_type(function) == std::string_view("member_expression")) {
      const TSNode object = unwrap_js_node(child_by_field(function, "object"));

      if (auto required = parse_require_call_info(object, source)) {
        required->derived = true;
        return required;
      }
    }
  }

  return std::nullopt;
}

std::optional<std::string> pattern_alias(TSNode pattern,
                                         std::string_view source) {
  if (ts_node_is_null(pattern))
    return std::nullopt;

  pattern = unwrap_js_node(pattern);

  const std::string_view type = ts_node_type(pattern);

  if (type == "identifier" || type == "shorthand_property_identifier_pattern")
    return trimmed_text(pattern, source);

  if (type == "assignment_pattern" || type == "object_assignment_pattern")
    return pattern_alias(child_by_field(pattern, "left"), source);

  if (type == "pair_pattern")
    return pattern_alias(child_by_field(pattern, "value"), source);

  if (type == "rest_pattern") {
    const std::uint32_t count = ts_node_child_count(pattern);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode child = ts_node_child(pattern, i);

      if (ts_node_is_named(child))
        return pattern_alias(child, source);
    }
  }

  return std::nullopt;
}

void collect_cjs_imports_from_value(TSNode value, TSNode pattern,
                                    std::string_view source,
                                    RawModuleInfo &info) {
  auto required = parse_require_expr_info(value, source);

  if (!required || required->derived)
    return;

  const std::string imported =
      required->member.empty() ? "default" : required->member;
  pattern = unwrap_js_node(pattern);

  const std::string_view pattern_type = ts_node_type(pattern);

  if (pattern_type == "identifier") {
    const std::string local = trimmed_text(pattern, source);

    if (!local.empty())
      info.imports[local] = {required->module, imported};

    return;
  }

  if (pattern_type != "object_pattern" || !required->member.empty())
    return;

  const std::uint32_t count = ts_node_child_count(pattern);

  for (std::uint32_t i = 0; i < count; ++i) {
    const TSNode child = ts_node_child(pattern, i);

    if (!ts_node_is_named(child))
      continue;

    const std::string_view type = ts_node_type(child);

    if (type == "shorthand_property_identifier_pattern" ||
        type == "object_assignment_pattern") {
      auto local = pattern_alias(child, source);

      if (local)
        info.imports[*local] = {required->module, *local};

      continue;
    }

    if (type == "pair_pattern") {
      const TSNode key = child_by_field(child, "key");

      if (ts_node_is_null(key))
        continue;

      const std::string imported_name =
          std::string_view(ts_node_type(key)) == "string"
              ? string_literal_value(key, source)
              : trimmed_text(key, source);
      auto local = pattern_alias(child_by_field(child, "value"), source);

      if (!imported_name.empty() && local)
        info.imports[*local] = {required->module, imported_name};
    }
  }
}

struct CjsExportTarget {
  enum class Kind {
    None,
    ModuleExports,
    ExportsMember,
  };

  Kind kind = Kind::None;
  std::string member = {};
};

CjsExportTarget parse_cjs_export_target(TSNode left, std::string_view source) {
  left = unwrap_js_node(left);

  if (ts_node_is_null(left) ||
      ts_node_type(left) != std::string_view("member_expression"))
    return {};

  const TSNode object = unwrap_js_node(child_by_field(left, "object"));
  const TSNode property = child_by_field(left, "property");

  if (ts_node_is_null(object) || ts_node_is_null(property) ||
      ts_node_type(property) != std::string_view("property_identifier"))
    return {};

  const std::string property_text = trimmed_text(property, source);

  if (ts_node_type(object) == std::string_view("identifier")) {
    const std::string object_text = trimmed_text(object, source);

    if (object_text == "module" && property_text == "exports")
      return {.kind = CjsExportTarget::Kind::ModuleExports, .member = {}};

    if (object_text == "exports")
      return {
          .kind = CjsExportTarget::Kind::ExportsMember,
          .member = property_text,
      };
  }

  if (ts_node_type(object) == std::string_view("member_expression")) {
    const TSNode base = unwrap_js_node(child_by_field(object, "object"));
    const TSNode base_property = child_by_field(object, "property");

    if (!ts_node_is_null(base) && !ts_node_is_null(base_property) &&
        ts_node_type(base) == std::string_view("identifier") &&
        trimmed_text(base, source) == "module" &&
        ts_node_type(base_property) ==
            std::string_view("property_identifier") &&
        trimmed_text(base_property, source) == "exports") {
      return {
          .kind = CjsExportTarget::Kind::ExportsMember,
          .member = property_text,
      };
    }
  }

  return {};
}

void collect_cjs_exports_from_expression(
    TSNode expression, std::string_view source,
    const std::optional<std::string> &top_binding, RawModuleInfo &info) {
  if (ts_node_is_null(expression))
    return;

  expression = unwrap_js_node(expression);

  if (ts_node_type(expression) != std::string_view("assignment_expression"))
    return;

  const TSNode left = child_by_field(expression, "left");
  const TSNode right = child_by_field(expression, "right");
  const TSNode unwrapped_right = unwrap_js_node(right);

  if (!ts_node_is_null(unwrapped_right) &&
      ts_node_type(unwrapped_right) ==
          std::string_view("assignment_expression")) {
    collect_cjs_exports_from_expression(unwrapped_right, source, top_binding,
                                        info);
  }

  const CjsExportTarget target = parse_cjs_export_target(left, source);

  if (target.kind == CjsExportTarget::Kind::None)
    return;

  TSNode ultimate = unwrapped_right;

  while (!ts_node_is_null(ultimate) &&
         ts_node_type(ultimate) == std::string_view("assignment_expression")) {
    ultimate = unwrap_js_node(child_by_field(ultimate, "right"));
  }

  if (ts_node_is_null(ultimate))
    return;

  const bool default_export =
      target.kind == CjsExportTarget::Kind::ModuleExports;
  const std::string exported = default_export ? "default" : target.member;
  auto required = parse_require_expr_info(ultimate, source);

  if (required && !required->derived) {
    info.exports.push_back({
        .kind = RawExport::Kind::Reexport,
        .exported = exported,
        .target = required->module,
        .imported = required->member.empty() ? "default" : required->member,
    });
    return;
  }

  const std::string_view ultimate_type = ts_node_type(ultimate);

  if (ultimate_type == std::string_view("identifier")) {
    const std::string local = trimmed_text(ultimate, source);

    if (!local.empty()) {
      info.exports.push_back({
          .kind = RawExport::Kind::Local,
          .exported = exported,
          .target = local,
          .imported = {},
      });
    }

    return;
  }

  if (required && required->derived) {
    if (!default_export) {
      info.exports.push_back({
          .kind = RawExport::Kind::Local,
          .exported = exported,
          .target = exported,
          .imported = {},
      });
    }
    return;
  }

  if (default_export) {
    if (ultimate_type == std::string_view("function_expression") ||
        ultimate_type == std::string_view("generator_function") ||
        ultimate_type == std::string_view("class")) {
      const TSNode name = child_by_field(ultimate, "name");

      if (!ts_node_is_null(name)) {
        const std::string local = trimmed_text(name, source);

        if (!local.empty()) {
          info.exports.push_back({
              .kind = RawExport::Kind::Local,
              .exported = "default",
              .target = local,
              .imported = {},
          });
        }
      } else if (top_binding) {
        info.exports.push_back({
            .kind = RawExport::Kind::Local,
            .exported = "default",
            .target = *top_binding,
            .imported = {},
        });
      }
    } else if (ultimate_type == std::string_view("object")) {
      const std::uint32_t object_count = ts_node_child_count(ultimate);

      for (std::uint32_t i = 0; i < object_count; ++i) {
        const TSNode member = ts_node_child(ultimate, i);

        if (!ts_node_is_named(member))
          continue;

        const std::string_view member_type = ts_node_type(member);

        if (member_type == std::string_view("shorthand_property_identifier")) {
          const std::string name = trimmed_text(member, source);

          if (!name.empty()) {
            info.exports.push_back({
                .kind = RawExport::Kind::Local,
                .exported = name,
                .target = name,
                .imported = {},
            });
          }

          continue;
        }

        if (member_type == std::string_view("method_definition")) {
          const TSNode name = child_by_field(member, "name");

          if (!ts_node_is_null(name)) {
            const std::string exported_name = trimmed_text(name, source);

            if (!exported_name.empty()) {
              info.exports.push_back({
                  .kind = RawExport::Kind::Local,
                  .exported = exported_name,
                  .target = exported_name,
                  .imported = {},
              });
            }
          }

          continue;
        }

        if (member_type == std::string_view("pair")) {
          const TSNode key = child_by_field(member, "key");
          const TSNode value = child_by_field(member, "value");

          if (ts_node_is_null(key) || ts_node_is_null(value))
            continue;

          const std::string exported_name =
              std::string_view(ts_node_type(key)) == "string"
                  ? string_literal_value(key, source)
                  : trimmed_text(key, source);
          const std::string_view value_type = ts_node_type(value);
          std::string target;

          if (value_type == std::string_view("identifier")) {
            target = trimmed_text(value, source);
          } else if (value_type == std::string_view("function_expression") ||
                     value_type == std::string_view("generator_function") ||
                     value_type == std::string_view("class") ||
                     value_type == std::string_view("arrow_function")) {
            target = exported_name;
          }

          if (!exported_name.empty() && !target.empty()) {
            info.exports.push_back({
                .kind = RawExport::Kind::Local,
                .exported = exported_name,
                .target = std::move(target),
                .imported = {},
            });
          }
        }
      }

      if (top_binding) {
        info.exports.push_back({
            .kind = RawExport::Kind::Local,
            .exported = "default",
            .target = *top_binding,
            .imported = {},
        });
      }
    } else if (top_binding) {
      info.exports.push_back({
          .kind = RawExport::Kind::Local,
          .exported = "default",
          .target = *top_binding,
          .imported = {},
      });
    }

    return;
  }

  info.exports.push_back({
      .kind = RawExport::Kind::Local,
      .exported = exported,
      .target = exported,
      .imported = {},
  });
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

    if (type == "lexical_declaration" || type == "variable_declaration" ||
        type == "using_declaration") {
      const std::uint32_t decl_count = ts_node_child_count(statement);

      for (std::uint32_t j = 0; j < decl_count; ++j) {
        const TSNode declarator = ts_node_child(statement, j);

        if (!ts_node_is_named(declarator) ||
            ts_node_type(declarator) != std::string_view("variable_declarator"))
          continue;

        const TSNode name = child_by_field(declarator, "name");
        const TSNode value = child_by_field(declarator, "value");

        if (ts_node_is_null(value))
          continue;

        collect_cjs_imports_from_value(value, name, source, info);

        std::optional<std::string> top_binding;

        if (!ts_node_is_null(name) &&
            ts_node_type(name) == std::string_view("identifier")) {
          const std::string binding_name = trimmed_text(name, source);

          if (!binding_name.empty())
            top_binding = binding_name;
        }

        collect_cjs_exports_from_expression(value, source, top_binding, info);
      }

      continue;
    }

    if (type == "expression_statement") {
      const std::uint32_t stmt_count = ts_node_child_count(statement);

      for (std::uint32_t j = 0; j < stmt_count; ++j) {
        const TSNode child = ts_node_child(statement, j);

        if (ts_node_is_named(child))
          collect_cjs_exports_from_expression(child, source, std::nullopt,
                                              info);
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
      if (!ts_node_is_null(namespace_export)) {
        TSNode name = find_first_of_type(namespace_export, "identifier");

        if (!ts_node_is_null(name)) {
          const std::string exported = trimmed_text(name, source);

          if (!exported.empty()) {
            info.exports.push_back({
                .kind = RawExport::Kind::Namespace,
                .exported = exported,
                .target = source_module,
                .imported = {},
            });
          }
        }
      } else if (!ts_node_is_null(export_clause)) {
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
      } else {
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

std::string strip_json_comments(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  bool in_string = false;
  bool escaped = false;

  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];

    if (in_string) {
      out.push_back(c);

      if (escaped)
        escaped = false;
      else if (c == '\\')
        escaped = true;
      else if (c == '"')
        in_string = false;
      continue;
    }

    if (c == '"') {
      in_string = true;
      out.push_back(c);
      continue;
    }

    if (c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
      while (i < text.size() && text[i] != '\n')
        ++i;
      if (i < text.size())
        out.push_back('\n');
      continue;
    }

    if (c == '/' && i + 1 < text.size() && text[i + 1] == '*') {
      i += 2;
      while (i + 1 < text.size() && !(text[i] == '*' && text[i + 1] == '/'))
        ++i;
      ++i;
      continue;
    }

    out.push_back(c);
  }

  return out;
}

std::optional<nlohmann::json> read_json_file(const fs::path &path) {
  std::ifstream in(path, std::ios::binary);

  if (!in)
    return std::nullopt;

  std::string text((std::istreambuf_iterator<char>(in)),
                   std::istreambuf_iterator<char>());
  text = strip_json_comments(text);

  auto parsed = nlohmann::json::parse(text, nullptr, false);

  if (parsed.is_discarded())
    return std::nullopt;

  return parsed;
}

std::optional<std::string> select_export_target(const nlohmann::json &value,
                                                bool prefer_require = false) {
  if (value.is_string()) {
    const std::string target = value.get<std::string>();
    return target.empty() ? std::nullopt : std::optional<std::string>(target);
  }

  if (value.is_array()) {
    for (const auto &entry : value) {
      if (auto target = select_export_target(entry, prefer_require))
        return target;
    }
    return std::nullopt;
  }

  if (value.is_object()) {
    static constexpr const char *import_preferred[] = {
        "import", "node", "default", "require", "browser"};
    static constexpr const char *require_preferred[] = {
        "require", "node", "default", "import", "browser"};
    const auto &preferred =
        prefer_require ? require_preferred : import_preferred;

    for (const char *key : preferred) {
      if (value.contains(key)) {
        if (auto target = select_export_target(value.at(key), prefer_require))
          return target;
      }
    }

    for (const auto &[key, entry] : value.items()) {
      (void)key;
      if (auto target = select_export_target(entry, prefer_require))
        return target;
    }
  }

  return std::nullopt;
}

std::optional<std::string> match_wildcard_pattern(std::string_view pattern,
                                                  std::string_view input) {
  const auto star = pattern.find('*');

  if (star == std::string_view::npos)
    return std::nullopt;

  const std::string_view prefix = pattern.substr(0, star);
  const std::string_view suffix = pattern.substr(star + 1);

  if (input.size() < prefix.size() + suffix.size() ||
      !input.starts_with(prefix) || !input.ends_with(suffix))
    return std::nullopt;

  return std::string(input.substr(prefix.size(), input.size() - prefix.size() -
                                                     suffix.size()));
}

std::string replace_wildcard(std::string target, std::string_view value) {
  const auto star = target.find('*');

  if (star != std::string::npos)
    target.replace(star, 1, value);

  return target;
}

struct ModuleConfigCache {
  std::unordered_map<std::string, std::optional<nlohmann::json>> json_files;
  std::unordered_map<std::string, std::optional<std::string>> workspace_dirs;
  std::unordered_map<std::string, std::optional<std::string>> tsconfig_files;
  std::unordered_map<std::string, std::optional<std::string>> package_files;
};

struct ModuleIndex {
  const Graph &graph;
  fs::path repo_root;
  std::shared_ptr<ModuleConfigCache> config_cache;
  std::unordered_map<std::string, ModuleInfo> by_path;
  std::unordered_map<std::string, std::string> path_by_module;

  ModuleIndex(const Graph &graph, const fs::path &repo_root,
              JavaScriptSharedState *shared = nullptr)
      : graph(graph), repo_root(repo_root) {
    if (shared) {
      if (!shared->module_cache)
        shared->module_cache = std::make_shared<ModuleConfigCache>();
      config_cache =
          std::static_pointer_cast<ModuleConfigCache>(shared->module_cache);
    } else {
      config_cache = std::make_shared<ModuleConfigCache>();
    }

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

  std::optional<nlohmann::json> cached_json(const fs::path &path) const {
    const std::string key = path.lexically_normal().generic_string();
    auto it = config_cache->json_files.find(key);

    if (it != config_cache->json_files.end())
      return it->second;

    auto parsed = read_json_file(path);
    config_cache->json_files.emplace(key, parsed);
    return parsed;
  }

  std::optional<std::string> resolve_candidate(const fs::path &base_dir,
                                               std::string_view target) const {
    if (target.empty())
      return std::nullopt;

    fs::path joined =
        (base_dir / fs::path(std::string(target))).lexically_normal();

    if (joined.is_absolute()) {
      const fs::path rel = fs::relative(joined, repo_root).lexically_normal();
      joined = rel;
    }

    std::string normalized = joined.generic_string();

    while (normalized.starts_with("./"))
      normalized.erase(0, 2);

    if (normalized == ".." || normalized.starts_with("../"))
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

  std::optional<std::string>
  resolve_relative(const std::string &from_path,
                   std::string_view specifier) const {
    const fs::path base = fs::path(from_path).parent_path();
    const fs::path joined =
        (base / fs::path(std::string(specifier))).lexically_normal();
    std::string normalized = joined.generic_string();

    if (normalized == ".")
      normalized.clear();

    if (normalized == ".." || normalized.starts_with("../") ||
        joined.is_absolute())
      return std::nullopt;

    std::vector<std::string> candidates;

    if (normalized.empty()) {
      candidates.push_back("index.js");
      candidates.push_back("index.jsx");
    } else {
      candidates.push_back(normalized);

      if (!normalized.ends_with(".js") && !normalized.ends_with(".jsx")) {
        candidates.push_back(normalized + ".js");
        candidates.push_back(normalized + ".jsx");
        candidates.push_back(normalized + "/index.js");
        candidates.push_back(normalized + "/index.jsx");
      }
    }

    for (const std::string &candidate : candidates) {
      if (by_path.contains(candidate))
        return candidate;
    }

    return std::nullopt;
  }

  std::optional<std::string>
  resolve_tsconfig_alias(const std::string &from_path,
                         std::string_view specifier) const {
    const fs::path from_dir = repo_root / fs::path(from_path).parent_path();
    const std::string config_key = from_dir.lexically_normal().generic_string();
    fs::path config_path;

    if (auto cached = config_cache->tsconfig_files.find(config_key);
        cached != config_cache->tsconfig_files.end()) {
      if (cached->second && !cached->second->empty())
        config_path = *cached->second;
    } else {
      fs::path search = from_dir;

      while (true) {
        for (const char *name : {"jsconfig.json", "tsconfig.json"}) {
          const fs::path candidate = search / name;

          if (fs::exists(candidate)) {
            config_path = candidate;
            break;
          }
        }

        if (!config_path.empty())
          break;

        if (fs::exists(search / "package.json"))
          break;

        const fs::path rel = fs::relative(search, repo_root).lexically_normal();

        if (!search.has_parent_path() ||
            search.lexically_normal() == repo_root.lexically_normal())
          break;

        if (rel == "." || rel.empty() || rel.generic_string().starts_with(".."))
          break;

        search = search.parent_path();
      }

      if (config_path.empty()) {
        for (const char *name : {"jsconfig.json", "tsconfig.json"}) {
          const fs::path candidate = repo_root / name;

          if (fs::exists(candidate)) {
            config_path = candidate;
            break;
          }
        }
      }

      config_cache->tsconfig_files.emplace(
          config_key,
          config_path.empty()
              ? std::optional<std::string>{}
              : std::optional<std::string>(
                    config_path.lexically_normal().generic_string()));
    }

    if (config_path.empty())
      return std::nullopt;

    auto config = cached_json(config_path);

    if (!config || !config->is_object())
      return std::nullopt;

    const auto options_it = config->find("compilerOptions");

    if (options_it == config->end() || !options_it->is_object())
      return std::nullopt;

    const auto &options = *options_it;
    fs::path base_dir = config_path.parent_path();

    if (options.contains("baseUrl") && options.at("baseUrl").is_string()) {
      base_dir = (config_path.parent_path() /
                  fs::path(options.at("baseUrl").get<std::string>()))
                     .lexically_normal();
    }

    if (options.contains("paths") && options.at("paths").is_object()) {
      const auto &paths = options.at("paths");

      for (const auto &[pattern, targets] : paths.items()) {
        if (!targets.is_array())
          continue;

        std::optional<std::string> captured;

        if (pattern == specifier) {
          captured = std::string{};
        } else if (pattern.find('*') != std::string::npos) {
          captured = match_wildcard_pattern(pattern, specifier);
        }

        if (!captured)
          continue;

        for (const auto &target_value : targets) {
          if (!target_value.is_string())
            continue;

          const std::string target =
              replace_wildcard(target_value.get<std::string>(), *captured);

          if (auto resolved = resolve_candidate(base_dir, target))
            return resolved;
        }
      }
    }

    return std::nullopt;
  }

  std::optional<std::string>
  resolve_package_imports(const std::string &from_path,
                          std::string_view specifier,
                          bool prefer_require = false) const {
    fs::path search = (repo_root / fs::path(from_path)).parent_path();
    const std::string package_key = search.lexically_normal().generic_string();
    fs::path package_json;

    if (auto cached = config_cache->package_files.find(package_key);
        cached != config_cache->package_files.end()) {
      if (cached->second && !cached->second->empty())
        package_json = *cached->second;
    } else {
      while (true) {
        const fs::path candidate = search / "package.json";

        if (fs::exists(candidate)) {
          package_json = candidate;
          break;
        }

        if (search.lexically_normal() == repo_root.lexically_normal() ||
            !search.has_parent_path())
          break;

        const fs::path rel = fs::relative(search, repo_root).lexically_normal();

        if (rel.generic_string().starts_with(".."))
          break;

        search = search.parent_path();
      }

      config_cache->package_files.emplace(
          package_key,
          package_json.empty()
              ? std::optional<std::string>{}
              : std::optional<std::string>(
                    package_json.lexically_normal().generic_string()));
    }

    if (package_json.empty())
      return std::nullopt;

    auto parsed = cached_json(package_json);

    if (!parsed || !parsed->is_object() || !parsed->contains("imports") ||
        !parsed->at("imports").is_object())
      return std::nullopt;

    const auto &imports = parsed->at("imports");

    for (const auto &[key, value] : imports.items()) {
      std::optional<std::string> captured;

      if (key == specifier)
        captured = std::string{};
      else if (key.find('*') != std::string::npos)
        captured = match_wildcard_pattern(key, specifier);

      if (!captured)
        continue;

      auto target = select_export_target(value, prefer_require);

      if (!target)
        continue;

      const std::string replaced = replace_wildcard(*target, *captured);

      if (!replaced.starts_with("./") && !replaced.starts_with("../"))
        continue;

      if (auto resolved =
              resolve_candidate(package_json.parent_path(), replaced))
        return resolved;
    }

    return std::nullopt;
  }

  std::optional<std::string> resolve_package_target(
      const fs::path &package_dir, const nlohmann::json &package_json,
      const std::string &subpath, bool prefer_require = false) const {
    if (package_json.contains("exports")) {
      const auto &exports = package_json.at("exports");
      const std::string lookup = subpath.empty() ? "." : "./" + subpath;
      std::optional<std::string> target;

      if (exports.is_string() || exports.is_array()) {
        if (subpath.empty())
          target = select_export_target(exports, prefer_require);
      } else if (exports.is_object()) {
        bool has_subpath_keys = false;

        for (const auto &[key, value] : exports.items()) {
          (void)value;
          if (!key.empty() && key.front() == '.') {
            has_subpath_keys = true;
            break;
          }
        }

        if (!has_subpath_keys) {
          if (subpath.empty())
            target = select_export_target(exports, prefer_require);
        } else {
          for (const auto &[key, value] : exports.items()) {
            std::optional<std::string> captured;

            if (key == lookup)
              captured = std::string{};
            else if (key.find('*') != std::string::npos)
              captured = match_wildcard_pattern(key, lookup);

            if (!captured)
              continue;

            auto selected = select_export_target(value, prefer_require);

            if (selected)
              target = replace_wildcard(*selected, *captured);
            break;
          }
        }
      }

      if (target)
        return resolve_candidate(package_dir, *target);

      return std::nullopt;
    }

    if (!subpath.empty()) {
      if (auto direct = resolve_candidate(package_dir, subpath))
        return direct;
    }

    for (const char *field : {"module", "main"}) {
      if (package_json.contains(field) && package_json.at(field).is_string()) {
        if (auto resolved = resolve_candidate(
                package_dir, package_json.at(field).get<std::string>()))
          return resolved;
      }
    }

    if (auto resolved = resolve_candidate(package_dir, "index.js"))
      return resolved;

    return resolve_candidate(package_dir, "index.jsx");
  }

  std::optional<std::string>
  workspace_package_dir(std::string_view package_name) const {
    const std::string cache_key(package_name);

    if (auto cached = config_cache->workspace_dirs.find(cache_key);
        cached != config_cache->workspace_dirs.end()) {
      if (!cached->second || cached->second->empty())
        return std::nullopt;
      return *cached->second;
    }

    const auto root_package = cached_json(repo_root / "package.json");

    if (!root_package || !root_package->is_object()) {
      config_cache->workspace_dirs.emplace(cache_key, std::nullopt);
      return std::nullopt;
    }

    if (root_package->contains("name") &&
        root_package->at("name").is_string() &&
        root_package->at("name").get<std::string>() == package_name) {
      const std::string value = repo_root.generic_string();
      config_cache->workspace_dirs.emplace(cache_key, value);
      return value;
    }

    if (!root_package->contains("workspaces")) {
      config_cache->workspace_dirs.emplace(cache_key, std::nullopt);
      return std::nullopt;
    }

    std::vector<std::string> patterns;
    const auto &workspaces = root_package->at("workspaces");

    if (workspaces.is_array()) {
      for (const auto &entry : workspaces) {
        if (entry.is_string())
          patterns.push_back(entry.get<std::string>());
      }
    } else if (workspaces.is_object() && workspaces.contains("packages") &&
               workspaces.at("packages").is_array()) {
      for (const auto &entry : workspaces.at("packages")) {
        if (entry.is_string())
          patterns.push_back(entry.get<std::string>());
      }
    }

    for (const std::string &pattern : patterns) {
      std::vector<fs::path> dirs;

      if (pattern.ends_with("/*")) {
        const fs::path base = repo_root / pattern.substr(0, pattern.size() - 2);

        if (!fs::exists(base) || !fs::is_directory(base))
          continue;

        for (const auto &entry : fs::directory_iterator(base)) {
          if (entry.is_directory())
            dirs.push_back(entry.path());
        }
      } else {
        const fs::path dir = repo_root / pattern;

        if (fs::exists(dir) && fs::is_directory(dir))
          dirs.push_back(dir);
      }

      for (const fs::path &dir : dirs) {
        auto pkg = cached_json(dir / "package.json");

        if (pkg && pkg->is_object() && pkg->contains("name") &&
            pkg->at("name").is_string() &&
            pkg->at("name").get<std::string>() == package_name) {
          const std::string value = dir.generic_string();
          config_cache->workspace_dirs.emplace(cache_key, value);
          return value;
        }
      }
    }

    config_cache->workspace_dirs.emplace(cache_key, std::nullopt);
    return std::nullopt;
  }

  std::optional<std::string>
  resolve_bare_package(const std::string &from_path, std::string_view specifier,
                       bool prefer_require = false) const {
    const std::size_t slash = specifier.find('/');
    std::string package_name;
    std::size_t rest_begin = std::string_view::npos;

    if (!specifier.empty() && specifier.front() == '@') {
      const std::size_t second = slash == std::string_view::npos
                                     ? std::string_view::npos
                                     : specifier.find('/', slash + 1);

      if (second == std::string_view::npos)
        package_name = specifier;
      else {
        package_name = specifier.substr(0, second);
        rest_begin = second + 1;
      }
    } else if (slash == std::string_view::npos) {
      package_name = specifier;
    } else {
      package_name = specifier.substr(0, slash);
      rest_begin = slash + 1;
    }

    if (package_name.empty())
      return std::nullopt;

    const std::string subpath = rest_begin == std::string_view::npos
                                    ? std::string{}
                                    : std::string(specifier.substr(rest_begin));

    const auto try_package_dir =
        [&](const fs::path &dir) -> std::optional<std::string> {
      auto pkg = cached_json(dir / "package.json");

      if (!pkg || !pkg->is_object())
        return std::nullopt;

      return resolve_package_target(dir, *pkg, subpath, prefer_require);
    };

    fs::path search = (repo_root / fs::path(from_path)).parent_path();

    while (true) {
      if (auto self = try_package_dir(search))
        return self;

      const fs::path node_module = search / "node_modules" / package_name;

      if (fs::exists(node_module / "package.json")) {
        if (auto resolved = try_package_dir(node_module))
          return resolved;
      }

      if (search.lexically_normal() == repo_root.lexically_normal() ||
          !search.has_parent_path())
        break;

      const fs::path rel = fs::relative(search, repo_root).lexically_normal();

      if (rel.generic_string().starts_with(".."))
        break;

      search = search.parent_path();
    }

    if (auto dir = workspace_package_dir(package_name)) {
      if (auto resolved = try_package_dir(*dir))
        return resolved;
    }

    return std::nullopt;
  }

  std::optional<std::string>
  resolve_specifier(const std::string &from_path, std::string_view specifier,
                    bool prefer_require = false) const {
    if (specifier.empty())
      return std::nullopt;

    if (specifier.front() == '.')
      return resolve_relative(from_path, specifier);

    if (specifier.front() == '#')
      return resolve_package_imports(from_path, specifier, prefer_require);

    if (auto alias = resolve_tsconfig_alias(from_path, specifier))
      return alias;

    return resolve_bare_package(from_path, specifier, prefer_require);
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

bool is_receiver_type(NodeKind kind) {
  return kind == NodeKind::Class || kind == NodeKind::Function;
}

bool is_reference_target(NodeKind kind) {
  return kind != NodeKind::Unspecified && kind != NodeKind::File;
}

struct ContainerSnapshot {
  int kind = 0;
  NodeId element = kInvalidNodeId;
  std::vector<std::pair<std::string, NodeId>> fields{};

  bool operator==(const ContainerSnapshot &) const = default;
  auto operator<=>(const ContainerSnapshot &) const = default;
};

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
  std::unordered_map<
      std::string,
      std::unordered_map<std::string, std::vector<const RawBinding *>>>
      bindings_by_scope;
  mutable std::uint64_t active_line = 0;
  mutable std::uint64_t active_byte = 0;
  std::unordered_set<std::string_view> class_names;
  std::unordered_set<NodeId> arrow_local_ids;

  struct ImportBinding {
    std::optional<NodeId> symbol;
    std::optional<std::string> module_path;
  };

  std::unordered_map<std::string, ImportBinding> import_bindings;
  std::vector<ImportedModule> imported_modules;

  struct ContainerInfo {
    RawContainerKind kind = RawContainerKind::None;
    NodeId element = kInvalidNodeId;
    std::unordered_map<std::string, NodeId> fields{};
  };

  struct ChainValue {
    std::optional<NodeId> symbol;
    std::optional<ContainerInfo> container;
    std::string module_path;
    std::string pending_member;
  };

  struct ReturnFact {
    std::string target;
    bool is_call = false;
    bool is_new = false;
    RawContainerLiteral container{};
    std::vector<RawExpressionStep> chain{};
  };

  struct ParameterMetadata {
    std::uint32_t index = 0;
    std::string property;
    bool is_rest = false;
  };

  std::unordered_map<std::string, std::vector<ReturnFact>> return_facts;
  std::unordered_map<std::string, ParameterMetadata> parameter_metadata;
  std::unordered_map<NodeId, const RawBinding *> binding_by_variable_node;
  mutable std::unordered_map<std::string, NodeId> inferred_param_types;
  mutable std::unordered_map<std::string, ContainerInfo>
      inferred_param_containers;
  mutable std::unordered_map<const RawBinding *, ContainerInfo>
      inferred_binding_containers;
  mutable std::unordered_map<NodeId, std::unordered_map<std::string, NodeId>>
      inferred_field_types;
  mutable std::unordered_map<NodeId,
                             std::unordered_map<std::string, ContainerInfo>>
      inferred_field_containers;
  mutable std::unordered_set<NodeId> active_return_resolutions;
  mutable std::unordered_set<NodeId> active_return_container_resolutions;
  mutable std::unordered_set<std::string> active_dotted_targets;
  mutable std::unordered_set<std::string> active_chain_values;
  mutable bool parameter_inference_done = false;

  mutable std::unordered_map<std::string, std::optional<RawModuleInfo>>
      module_info_cache;
  mutable std::unordered_map<std::string, std::unique_ptr<SynResult>>
      target_synres_cache;
  mutable std::unordered_map<std::string, std::unique_ptr<JavaScriptResolver>>
      target_resolvers;
  mutable std::unordered_map<NodeId, std::vector<NodeId>> graph_base_cache;
  mutable bool graph_base_cache_built = false;
  JavaScriptSharedState *shared_state = nullptr;

  JavaScriptResolver(const Graph &graph, const SynResult &synres,
                     FileId file_id, std::string file_path, std::string module,
                     const fs::path &repo_root, const ModuleIndex &modules,
                     JavaScriptSharedState *shared = nullptr)
      : graph(graph), synres(synres), file_id(file_id),
        file_path(std::move(file_path)), module(std::move(module)),
        repo_root(repo_root), modules(modules), shared_state(shared) {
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

    for (NodeId arrow_local : synres.arrow_functions)
      arrow_local_ids.insert(arrow_local);

    for (const RawBinding &binding : synres.bindings) {
      std::string scope;

      if (binding.scope_local < synres.nodes.size())
        scope = synres.nodes[binding.scope_local].qualified_name;

      bindings_by_scope[std::move(scope)][binding.name].push_back(&binding);

      if (binding.node_local < synres.nodes.size()) {
        if (auto id =
                local_graph_id(synres.nodes[binding.node_local].qualified_name))
          binding_by_variable_node.emplace(*id, &binding);
      }
    }

    for (const RawReturnType &return_type : synres.return_types) {
      if (return_type.node_local >= synres.nodes.size() ||
          (return_type.target.empty() &&
           return_type.container.kind == RawContainerKind::None &&
           return_type.chain.empty()))
        continue;

      return_facts[synres.nodes[return_type.node_local].qualified_name]
          .push_back({
              .target = return_type.target,
              .is_call = return_type.is_call,
              .is_new = return_type.is_new,
              .container = return_type.container,
              .chain = return_type.chain,
          });
    }

    for (const RawParameterBinding &parameter : synres.parameter_bindings) {
      if (parameter.parameter_qname.empty())
        continue;

      parameter_metadata.try_emplace(parameter.parameter_qname,
                                     ParameterMetadata{
                                         .index = parameter.index,
                                         .property = parameter.property,
                                         .is_rest = parameter.is_rest,
                                     });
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
      } else if (entry.kind == RawExport::Kind::Namespace) {
        if (auto source_path = modules.resolve_specifier(path, entry.target)) {
          if (auto module_it = modules.by_path.find(*source_path);
              module_it != modules.by_path.end())
            resolved = module_it->second.file_node;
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
      auto target_path =
          modules.resolve_specifier(file_path, import.module, import.is_cjs);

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
      auto symbol = lookup_export(*target_path, imported_name);
      std::optional<std::string> module_path;

      if (symbol) {
        if (const Node *symbol_node = graph.node(*symbol);
            symbol_node && symbol_node->kind == NodeKind::File) {
          if (const FileRecord *file = graph.file(symbol_node->file_id))
            module_path = file->path;
          symbol.reset();
        }
      }

      if (!symbol && !module_path && import.is_cjs &&
          imported_name == "default")
        module_path = *target_path;

      import_bindings[local] = {
          .symbol = std::move(symbol),
          .module_path = std::move(module_path),
      };
    }
  }

  const RawBinding *find_scope_binding(std::string_view scope,
                                       std::string_view name,
                                       bool use_line = true) const {
    auto scope_it = bindings_by_scope.find(std::string(scope));

    if (scope_it == bindings_by_scope.end())
      return nullptr;

    auto binding_it = scope_it->second.find(std::string(name));

    if (binding_it == scope_it->second.end() || binding_it->second.empty())
      return nullptr;

    const RawBinding *best = nullptr;
    std::uint64_t best_span = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t best_line = 0;
    std::uint64_t best_column = 0;

    for (const RawBinding *binding : binding_it->second) {
      if (!binding)
        continue;

      const bool has_byte_range =
          binding->scope_start_byte != 0 || binding->scope_end_byte != 0;
      const bool has_line_range =
          binding->scope_start_line != 0 || binding->scope_end_line != 0;

      if (use_line && active_byte != 0 && has_byte_range &&
          (active_byte < binding->scope_start_byte ||
           active_byte > binding->scope_end_byte))
        continue;

      if (use_line && active_line != 0 && has_line_range && !has_byte_range &&
          (active_line < binding->scope_start_line ||
           active_line > binding->scope_end_line))
        continue;

      std::uint64_t span = std::numeric_limits<std::uint64_t>::max();

      if (has_byte_range) {
        span = binding->scope_end_byte >= binding->scope_start_byte
                   ? binding->scope_end_byte - binding->scope_start_byte
                   : 0;
      } else if (has_line_range) {
        span = binding->scope_end_line >= binding->scope_start_line
                   ? binding->scope_end_line - binding->scope_start_line
                   : 0;
      }

      const std::uint64_t line = binding->location.line;
      const std::uint64_t column = binding->location.column;

      if (!best || span < best_span ||
          (span == best_span &&
           (line > best_line ||
            (line == best_line && column >= best_column)))) {
        best = binding;
        best_span = span;
        best_line = line;
        best_column = column;
      }
    }

    if (best)
      return best;

    if (active_line == 0 && active_byte == 0)
      return binding_it->second.back();

    return nullptr;
  }

  const RawBinding *find_binding(std::string_view name,
                                 NodeId src_local) const {
    bool use_line = true;

    if (active_line != 0 && src_local != kInvalidNodeId &&
        src_local < synres.nodes.size()) {
      const Node &source = synres.nodes[src_local];

      if (active_line < source.start_line || active_line > source.end_line)
        use_line = false;
    }

    if (src_local != kInvalidNodeId && src_local < synres.nodes.size()) {
      std::string current = synres.nodes[src_local].qualified_name;

      while (!current.empty()) {
        auto kind_it = local_kinds.find(current);

        if (kind_it == local_kinds.end() ||
            kind_it->second != NodeKind::Class) {
          if (const RawBinding *binding =
                  find_scope_binding(current, name, use_line))
            return binding;
        }

        const auto dot = current.rfind('.');

        if (dot == std::string::npos)
          break;

        current.resize(dot);
      }
    }

    return find_scope_binding("", name, use_line);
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

  bool node_has_contains_kind(NodeId id, NodeKind kind) const {
    for (EdgeId eid : graph.out_edges(id)) {
      const Edge &edge = graph.edges[eid];

      if (edge.kind != EdgeKind::Contains)
        continue;

      const Node *child = graph.node(edge.dst);

      if (child && child->kind == kind)
        return true;
    }

    return false;
  }

  std::optional<NodeId> find_this_owner(NodeId src_local) const {
    if (src_local == kInvalidNodeId || src_local >= synres.nodes.size())
      return std::nullopt;

    const Node &source = synres.nodes[src_local];

    if (source.kind == NodeKind::Class)
      return local_graph_id(source.qualified_name);

    if (source.kind == NodeKind::Method) {
      const auto dot = source.qualified_name.rfind('.');

      if (dot == std::string::npos)
        return std::nullopt;

      const std::string owner_qname = source.qualified_name.substr(0, dot);
      auto owner_local = local_by_qname.find(owner_qname);

      if (owner_local == local_by_qname.end())
        return std::nullopt;

      auto owner_kind = local_kinds.find(owner_qname);

      if (owner_kind == local_kinds.end() ||
          (owner_kind->second != NodeKind::Class &&
           owner_kind->second != NodeKind::Function &&
           owner_kind->second != NodeKind::Variable))
        return std::nullopt;

      return local_graph_id(owner_qname);
    }

    if (source.kind == NodeKind::Function) {
      std::string current = source.qualified_name;

      while (!current.empty()) {
        auto kind_it = local_kinds.find(current);

        if (kind_it != local_kinds.end() && kind_it->second == NodeKind::Class)
          return local_graph_id(current);

        if (kind_it != local_kinds.end() &&
            kind_it->second == NodeKind::Method) {
          const auto dot = current.rfind('.');

          if (dot == std::string::npos)
            return std::nullopt;

          const std::string owner_qname = current.substr(0, dot);

          if (auto owner_kind = local_kinds.find(owner_qname);
              owner_kind != local_kinds.end() &&
              (owner_kind->second == NodeKind::Class ||
               owner_kind->second == NodeKind::Function ||
               owner_kind->second == NodeKind::Variable))
            return local_graph_id(owner_qname);

          return std::nullopt;
        }

        if (kind_it != local_kinds.end() &&
            kind_it->second == NodeKind::Function) {
          auto local = local_by_qname.find(current);

          if (local == local_by_qname.end())
            return std::nullopt;

          if (!arrow_local_ids.contains(local->second)) {
            auto id = local_graph_id(current);

            if (id && node_has_contains_kind(*id, NodeKind::Method))
              return id;

            return std::nullopt;
          }
        }

        const auto dot = current.rfind('.');

        if (dot == std::string::npos)
          break;

        current.resize(dot);
      }
    }

    return std::nullopt;
  }

  std::optional<NodeId> resolve_super_type(NodeId src_local) const {
    auto owner = find_this_owner(src_local);

    if (!owner)
      return std::nullopt;

    const Node *owner_node = graph.node(*owner);

    if (!owner_node || owner_node->kind != NodeKind::Class)
      return std::nullopt;

    auto bases = class_bases(*owner);

    if (bases.size() == 1)
      return bases.front();

    return std::nullopt;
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
        const bool container_scope = kind_it != local_kinds.end() &&
                                     (kind_it->second == NodeKind::Class ||
                                      kind_it->second == NodeKind::Variable);

        if (!container_scope) {
          const std::string candidate = qualify(current, name);

          if (local_by_qname.contains(candidate)) {
            auto local_kind = local_kinds.find(candidate);

            if (local_kind != local_kinds.end()) {
              const bool prototype_member =
                  kind_it != local_kinds.end() &&
                  kind_it->second == NodeKind::Function &&
                  local_kind->second == NodeKind::Method;

              if (!prototype_member) {
                return LocalHit{
                    .qualified_name = candidate,
                    .kind = local_kind->second,
                };
              }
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
      if (lexical->kind == NodeKind::Parameter) {
        auto inferred = inferred_param_types.find(lexical->qualified_name);

        if (inferred != inferred_param_types.end()) {
          const Node *target = graph.node(inferred->second);

          if (target && predicate(target->kind))
            return inferred->second;
        }

        return std::nullopt;
      }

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

    if (!active_dotted_targets.insert(std::string(target)).second)
      return std::nullopt;

    struct DottedGuard {
      std::unordered_set<std::string> &active;
      std::string target;

      ~DottedGuard() { active.erase(target); }
    } dotted_guard{active_dotted_targets, std::string(target)};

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

    const auto last_dot = target.rfind('.');
    if (last_dot != std::string_view::npos && last_dot > 0 &&
        last_dot + 1 < target.size()) {
      const std::string_view receiver = target.substr(0, last_dot);
      const std::string_view member = target.substr(last_dot + 1);

      if (auto container = resolve_receiver_container(receiver, src_local)) {
        if (auto resolved =
                resolve_container_member(*container, member, predicate))
          return resolved;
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

  void merge_external_param_types(
      const std::unordered_map<std::string, NodeId> &external) const {
    for (const auto &[param, type] : external)
      inferred_param_types.try_emplace(param, type);
  }

  void ensure_target_inference(const JavaScriptResolver *target) const {
    if (!target)
      return;

    bool run_inference = true;

    if (shared_state) {
      run_inference = shared_state->target_infer_depth == 0;

      if (run_inference)
        ++shared_state->target_infer_depth;
    }

    if (run_inference) {
      struct DepthGuard {
        JavaScriptSharedState *state;

        ~DepthGuard() {
          if (state)
            --state->target_infer_depth;
        }
      } depth_guard{shared_state};
      target->infer_parameter_types();
    }
  }

  const JavaScriptResolver *target_resolver_for_file(FileId target_id) const {
    const FileRecord *file = graph.file(target_id);

    if (!file)
      return nullptr;

    if (shared_state) {
      if (auto it = shared_state->target_resolvers.find(file->path);
          it != shared_state->target_resolvers.end()) {
        auto *target = static_cast<JavaScriptResolver *>(it->second.get());
        ensure_target_inference(target);
        return target;
      }
    } else if (auto it = target_resolvers.find(file->path);
               it != target_resolvers.end()) {
      ensure_target_inference(it->second.get());
      return it->second.get();
    }

    auto module_it = modules.by_path.find(file->path);

    if (module_it == modules.by_path.end())
      return nullptr;

    try {
      const ModuleInfo &info = module_it->second;

      if (shared_state) {
        std::shared_ptr<SynResult> syn;

        if (auto cached = shared_state->target_synres.find(file->path);
            cached != shared_state->target_synres.end()) {
          syn = cached->second;
        } else {
          JavaScriptTSExtractor extractor(repo_root);
          syn = std::make_shared<SynResult>();
          *syn = extractor.extract_syn(repo_root / file->path);
          syn->tstree.reset();
          shared_state->target_synres.emplace(file->path, syn);
        }

        auto resolver = std::make_shared<JavaScriptResolver>(
            graph, *syn, info.file_id, info.path, info.module, repo_root,
            modules, shared_state);
        const JavaScriptResolver *ptr = resolver.get();
        shared_state->target_resolvers.emplace(file->path, std::move(resolver));
        ensure_target_inference(ptr);
        return ptr;
      }

      JavaScriptTSExtractor extractor(repo_root);
      auto syn = std::make_unique<SynResult>();
      *syn = extractor.extract_syn(repo_root / file->path);

      auto resolver = std::make_unique<JavaScriptResolver>(
          graph, *syn, info.file_id, info.path, info.module, repo_root, modules,
          shared_state);
      const JavaScriptResolver *ptr = resolver.get();
      target_synres_cache.emplace(file->path, std::move(syn));
      target_resolvers.emplace(file->path, std::move(resolver));
      ensure_target_inference(ptr);
      return ptr;
    } catch (const std::exception &) {
      return nullptr;
    }
  }

  static bool same_container(const ContainerInfo &a, const ContainerInfo &b) {
    return a.kind == b.kind && a.element == b.element && a.fields == b.fields;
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

  std::optional<NodeId> resolve_value_ref(
      std::string_view target, bool is_call, bool is_new, NodeId scope,
      bool (*predicate)(NodeKind),
      const std::unordered_set<const RawBinding *> &visited) const {
    if (target.empty())
      return std::nullopt;

    RawBinding value_binding{};
    value_binding.scope_local = scope;
    value_binding.target = std::string(target);
    value_binding.is_call = is_call;
    value_binding.is_new = is_new;
    std::unordered_set<const RawBinding *> local_visited = visited;
    return resolve_binding_target_type(&value_binding, predicate,
                                       local_visited);
  }

  std::optional<ContainerInfo> resolve_container_literal(
      const RawContainerLiteral &literal, NodeId scope,
      const std::unordered_set<const RawBinding *> &visited) const {
    if (literal.kind == RawContainerKind::None)
      return std::nullopt;

    ContainerInfo info;
    info.kind = literal.kind;

    if (literal.kind == RawContainerKind::Object &&
        !literal.spread_source.empty()) {
      std::unordered_set<const RawBinding *> spread_visited = visited;
      if (auto base = resolve_expression_container(literal.spread_source, scope,
                                                   spread_visited)) {
        if (base->kind == RawContainerKind::Object) {
          for (const auto &[name, id] : base->fields)
            info.fields.try_emplace(name, id);
        }
      }
    }

    if ((literal.kind == RawContainerKind::Array ||
         literal.kind == RawContainerKind::Set) &&
        !literal.properties.empty()) {
      std::optional<NodeId> chosen;
      bool ambiguous = false;

      for (const RawCallArgumentProperty &property : literal.properties) {
        std::unordered_set<const RawBinding *> local_visited = visited;
        RawBinding value_binding{};
        value_binding.scope_local = scope;
        value_binding.target = property.target;
        value_binding.is_call = property.is_call;
        value_binding.is_new = property.is_new;
        auto element = resolve_binding_target_type(
            &value_binding, is_reference_target, local_visited);

        if (!element) {
          ambiguous = true;
          break;
        }

        const Node *node = graph.node(*element);

        if (!node || node->kind == NodeKind::File) {
          ambiguous = true;
          break;
        }

        if (!chosen)
          chosen = *element;
        else if (*chosen != *element) {
          ambiguous = true;
          break;
        }
      }

      if (ambiguous)
        info.element = kInvalidNodeId;
      else if (chosen)
        info.element = *chosen;
    } else if ((literal.kind == RawContainerKind::Array ||
                literal.kind == RawContainerKind::Set ||
                literal.kind == RawContainerKind::Map) &&
               !literal.element_target.empty()) {
      std::unordered_set<const RawBinding *> local_visited = visited;
      RawBinding value_binding{};
      value_binding.scope_local = scope;
      value_binding.target = literal.element_target;
      value_binding.is_call = literal.element_is_call;
      value_binding.is_new = literal.element_is_new;
      auto element = resolve_binding_target_type(
          &value_binding, is_reference_target, local_visited);

      if (element) {
        const Node *node = graph.node(*element);

        if (node && node->kind != NodeKind::File)
          info.element = *element;
      }
    }

    if (info.element == kInvalidNodeId && !literal.spread_source.empty() &&
        literal.kind != RawContainerKind::Object) {
      std::unordered_set<const RawBinding *> spread_visited = visited;
      if (auto base = resolve_expression_container(literal.spread_source, scope,
                                                   spread_visited)) {
        if (base->kind == RawContainerKind::Array ||
            base->kind == RawContainerKind::Set ||
            base->kind == RawContainerKind::Map)
          info.element = base->element;
      }
    }

    if (literal.kind == RawContainerKind::Object) {
      for (const RawCallArgumentProperty &property : literal.properties) {
        std::optional<NodeId> field;

        if (property.container &&
            property.container->kind != RawContainerKind::None) {
          if (auto value = resolve_container_literal(*property.container, scope,
                                                     visited)) {
            if (value->element != kInvalidNodeId)
              field = value->element;
          }
        }

        if (!field) {
          field = resolve_value_ref(property.target, property.is_call,
                                    property.is_new, scope, is_reference_target,
                                    visited);
        }

        if (field) {
          const Node *node = graph.node(*field);

          if (node && node->kind != NodeKind::File)
            info.fields[property.name] = *field;
        }
      }
    }

    return info;
  }

  std::optional<ContainerInfo> resolve_field_container(
      NodeId container_id, std::string_view member,
      const std::unordered_set<const RawBinding *> &visited) const {
    if (auto fields = inferred_field_containers.find(container_id);
        fields != inferred_field_containers.end()) {
      auto field = fields->second.find(std::string(member));

      if (field != fields->second.end())
        return field->second;
    }

    const Node *container = graph.node(container_id);

    if (!container)
      return std::nullopt;

    if (const RawBinding *binding =
            find_scope_binding(container->qualified_name, member)) {
      if (auto info = resolve_binding_container(binding, visited))
        return info;
    }

    return std::nullopt;
  }

  std::optional<ContainerInfo> resolve_expression_container(
      std::string_view raw_target, NodeId context_local,
      const std::unordered_set<const RawBinding *> &visited) const {
    std::string_view target = raw_target;

    while (!target.empty() && (target.front() == ' ' || target.front() == '\t'))
      target.remove_prefix(1);

    while (!target.empty() && (target.back() == ' ' || target.back() == '\t'))
      target.remove_suffix(1);

    if (target.empty())
      return std::nullopt;

    const auto dot = target.rfind('.');

    if (dot != std::string_view::npos && dot > 0 && dot + 1 < target.size()) {
      const std::string_view receiver = target.substr(0, dot);
      const std::string_view member = target.substr(dot + 1);

      if (member == "values" || member == "entries") {
        if (auto base = resolve_expression_container(receiver, context_local,
                                                     visited)) {
          ContainerInfo out;
          out.kind = member == "entries" ? base->kind : RawContainerKind::Array;

          if (base->kind == RawContainerKind::Map && member == "values")
            out.kind = RawContainerKind::Array;

          out.element = base->element;
          return out;
        }
      }

      if (receiver == "this") {
        if (auto owner = find_this_owner(context_local)) {
          if (auto info = resolve_field_container(*owner, member, visited))
            return info;
        }
      } else {
        std::unordered_set<const RawBinding *> receiver_visited = visited;
        if (auto receiver_type = resolve_expression_type(
                receiver, context_local, is_receiver_type, receiver_visited)) {
          if (auto info =
                  resolve_field_container(*receiver_type, member, visited))
            return info;
        }
      }

      return std::nullopt;
    }

    if (auto param = find_parameter_qname(target, context_local)) {
      auto info = inferred_param_containers.find(*param);

      if (info != inferred_param_containers.end())
        return info->second;

      return std::nullopt;
    }

    if (const RawBinding *binding = find_binding(target, context_local))
      return resolve_binding_container(binding, visited);

    return std::nullopt;
  }

  std::optional<ContainerInfo> resolve_binding_container(
      const RawBinding *binding,
      const std::unordered_set<const RawBinding *> &visited) const {
    if (!binding)
      return std::nullopt;

    std::unordered_set<const RawBinding *> local_visited = visited;

    if (!local_visited.insert(binding).second)
      return std::nullopt;

    if (binding->destructure_rest &&
        (!binding->destructure_source.empty() ||
         binding->container.kind != RawContainerKind::None)) {
      std::unordered_set<const RawBinding *> source_visited = local_visited;
      std::optional<ContainerInfo> source;

      if (!binding->destructure_source.empty()) {
        if (binding->is_call && !binding->is_new)
          source = resolve_call_result_container(binding->destructure_source,
                                                 binding->scope_local,
                                                 source_visited);
        else
          source = resolve_expression_container(binding->destructure_source,
                                                binding->scope_local,
                                                source_visited);
      } else {
        source = resolve_container_literal(
            binding->container, binding->scope_local, source_visited);
      }

      if (source)
        return source;
    }

    std::optional<ContainerInfo> result;

    if (binding->container.kind != RawContainerKind::None) {
      result = resolve_container_literal(binding->container,
                                         binding->scope_local, local_visited);
    } else if (binding->target.empty() && !binding->chain.empty()) {
      auto value = resolve_chain_value(binding->chain, binding->scope_local,
                                       binding->chain.size());
      if (value && value->container)
        result = value->container;
    } else if (!binding->target.empty()) {
      if (binding->is_call) {
        if (!binding->is_new)
          result = resolve_call_result_container(
              binding->target, binding->scope_local, local_visited);
      } else {
        result = resolve_expression_container(
            binding->target, binding->scope_local, local_visited);
      }
    }

    if (auto inferred = inferred_binding_containers.find(binding);
        inferred != inferred_binding_containers.end()) {
      if (!result)
        result = inferred->second;
      else if (result->element == kInvalidNodeId &&
               inferred->second.element != kInvalidNodeId)
        result->element = inferred->second.element;
    }

    return result;
  }

  std::optional<ContainerInfo> resolve_call_result_container(
      std::string_view target, NodeId context_local,
      const std::unordered_set<const RawBinding *> &visited) const {
    if (target.empty())
      return std::nullopt;

    const auto dot = target.rfind('.');

    if (dot != std::string_view::npos && dot > 0 && dot + 1 < target.size()) {
      const std::string_view receiver = target.substr(0, dot);
      const std::string_view member = target.substr(dot + 1);

      if (member == "values" || member == "entries") {
        if (auto base = resolve_expression_container(receiver, context_local,
                                                     visited)) {
          ContainerInfo out;
          out.kind = member == "entries" ? base->kind : RawContainerKind::Array;
          out.element = base->element;
          return out;
        }
      }
    }

    std::unordered_set<const RawBinding *> local_visited = visited;
    auto callee = resolve_expression_type(target, context_local, is_callable,
                                          local_visited);

    if (!callee)
      return std::nullopt;

    return resolve_function_return_container(*callee, local_visited);
  }

  std::optional<ContainerInfo> resolve_function_return_container(
      NodeId callee_id,
      const std::unordered_set<const RawBinding *> &visited) const {
    const Node *callee = graph.node(callee_id);

    if (!callee)
      return std::nullopt;

    if (callee->file_id != file_id) {
      if (const JavaScriptResolver *target =
              target_resolver_for_file(callee->file_id)) {
        target->merge_external_param_types(inferred_param_types);
        return target->resolve_function_return_container(callee_id, visited);
      }

      return std::nullopt;
    }

    if (!active_return_container_resolutions.insert(callee_id).second)
      return std::nullopt;

    struct ActiveGuard {
      std::unordered_set<NodeId> &active;
      NodeId id;

      ~ActiveGuard() { active.erase(id); }
    } guard{active_return_container_resolutions, callee_id};

    auto facts = return_facts.find(callee->qualified_name);

    if (facts == return_facts.end())
      return std::nullopt;

    auto local_it = local_by_qname.find(callee->qualified_name);

    if (local_it == local_by_qname.end())
      return std::nullopt;

    const NodeId callee_local = local_it->second;
    std::optional<ContainerInfo> chosen;

    for (const ReturnFact &fact : facts->second) {
      std::optional<ContainerInfo> info;

      if (fact.container.kind != RawContainerKind::None) {
        info = resolve_container_literal(fact.container, callee_local, visited);
      } else if (fact.target.empty() && !fact.chain.empty()) {
        info = resolve_chain_container(fact.chain, callee_local);
      } else if (!fact.target.empty()) {
        std::unordered_set<const RawBinding *> local_visited = visited;

        if (fact.is_call && !fact.is_new)
          info = resolve_call_result_container(fact.target, callee_local,
                                               local_visited);
        else
          info = resolve_expression_container(fact.target, callee_local,
                                              local_visited);
      }

      if (!info || info->kind == RawContainerKind::None)
        continue;

      if (!chosen)
        chosen = info;
      else if (!same_container(*chosen, *info))
        return std::nullopt;
    }

    return chosen;
  }

  std::optional<NodeId>
  resolve_field_type(NodeId container_id, std::string_view member,
                     bool (*predicate)(NodeKind),
                     std::unordered_set<const RawBinding *> &visited) const {
    const Node *container = graph.node(container_id);

    if (!container)
      return std::nullopt;

    if (container->file_id != file_id) {
      if (const JavaScriptResolver *target =
              target_resolver_for_file(container->file_id)) {
        target->merge_external_param_types(inferred_param_types);
        return target->resolve_field_type(container_id, member, predicate,
                                          visited);
      }
    }

    if (container->kind == NodeKind::Variable) {
      if (auto binding = binding_by_variable_node.find(container_id);
          binding != binding_by_variable_node.end()) {
        std::unordered_set<const RawBinding *> local_visited = visited;
        if (auto info =
                resolve_binding_container(binding->second, local_visited)) {
          if (info->kind == RawContainerKind::Object) {
            auto field = info->fields.find(std::string(member));

            if (field != info->fields.end()) {
              const Node *node = graph.node(field->second);

              if (node && predicate(node->kind))
                return field->second;
            }
          } else if ((info->kind == RawContainerKind::Array ||
                      info->kind == RawContainerKind::Set ||
                      info->kind == RawContainerKind::Map) &&
                     info->element != kInvalidNodeId && !member.empty() &&
                     std::all_of(member.begin(), member.end(),
                                 [](unsigned char c) {
                                   return std::isdigit(c) != 0;
                                 })) {
            const Node *node = graph.node(info->element);

            if (node && predicate(node->kind))
              return info->element;
          }
        }
      }
    }

    if (auto fields = inferred_field_types.find(container_id);
        fields != inferred_field_types.end()) {
      auto field = fields->second.find(std::string(member));

      if (field != fields->second.end()) {
        const Node *field_node = graph.node(field->second);

        if (field_node && predicate(field_node->kind))
          return field->second;
      }
    }

    if (const RawBinding *binding =
            find_scope_binding(container->qualified_name, member)) {
      if (auto id = resolve_binding_target_type(binding, predicate, visited))
        return id;
    }

    return resolve_container_member(container_id, member, predicate);
  }

  std::optional<NodeId> resolve_function_return_type(
      NodeId callee_id, bool (*predicate)(NodeKind),
      std::unordered_set<const RawBinding *> &visited) const {
    const Node *callee = graph.node(callee_id);

    if (!callee)
      return std::nullopt;

    if (callee->file_id != file_id) {
      if (const JavaScriptResolver *target =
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
    std::optional<NodeId> chosen;

    for (const ReturnFact &fact : facts->second) {
      if (fact.target.empty() && fact.chain.empty())
        continue;

      std::optional<NodeId> type;

      if (fact.target.empty() && !fact.chain.empty()) {
        type = resolve_chain_type(fact.chain, callee_local, predicate);

        if (!type)
          continue;

        if (!chosen)
          chosen = *type;
        else if (*chosen != *type)
          return std::nullopt;
        continue;
      }

      std::unordered_set<const RawBinding *> fact_visited = visited;

      if (fact.is_call) {
        if (fact.is_new) {
          type = resolve_expression_type(fact.target, callee_local,
                                         is_receiver_type, fact_visited);
        } else {
          auto called = resolve_expression_type(fact.target, callee_local,
                                                is_callable, fact_visited);

          if (called) {
            const Node *called_node = graph.node(*called);

            if (called_node && called_node->kind == NodeKind::Class) {
              if (predicate(called_node->kind))
                type = called;
            } else {
              type = resolve_function_return_type(*called, predicate,
                                                  fact_visited);
            }
          }
        }
      } else {
        type = resolve_expression_type(fact.target, callee_local,
                                       is_receiver_type, fact_visited);
      }

      if (!type)
        continue;

      const Node *type_node = graph.node(*type);

      if (!type_node || !predicate(type_node->kind))
        continue;

      if (!chosen)
        chosen = *type;
      else if (*chosen != *type)
        return std::nullopt;
    }

    return chosen;
  }

  std::optional<NodeId> resolve_binding_target_type(
      const RawBinding *binding, bool (*predicate)(NodeKind),
      std::unordered_set<const RawBinding *> &visited) const {
    if (!binding || !visited.insert(binding).second)
      return std::nullopt;

    if (binding->self_local != kInvalidNodeId &&
        binding->self_local < synres.nodes.size()) {
      auto id =
          local_graph_id(synres.nodes[binding->self_local].qualified_name);

      if (id) {
        const Node *node = graph.node(*id);

        if (node && predicate(node->kind))
          return id;
      }

      return std::nullopt;
    }

    if (!binding->destructure_source.empty() ||
        binding->container.kind != RawContainerKind::None) {
      std::unordered_set<const RawBinding *> local_visited = visited;
      std::optional<ContainerInfo> info;

      if (!binding->destructure_source.empty()) {
        if (binding->is_call && !binding->is_new)
          info = resolve_call_result_container(
              binding->destructure_source, binding->scope_local, local_visited);
        else
          info = resolve_expression_container(
              binding->destructure_source, binding->scope_local, local_visited);
      } else {
        info = resolve_container_literal(binding->container,
                                         binding->scope_local, local_visited);
      }

      if (!info)
        return std::nullopt;

      std::optional<NodeId> type;

      if (!binding->destructure_property.empty()) {
        if (!binding->destructure_rest &&
            info->kind == RawContainerKind::Object) {
          auto field = info->fields.find(binding->destructure_property);

          if (field != info->fields.end())
            type = field->second;
        }
      } else if (info->kind == RawContainerKind::Array ||
                 info->kind == RawContainerKind::Set) {
        type = info->element;
      } else if (info->kind == RawContainerKind::Map &&
                 binding->destructure_index == 1) {
        type = info->element;
      }

      if (!type || *type == kInvalidNodeId)
        return std::nullopt;

      const Node *node = graph.node(*type);
      return node && predicate(node->kind) ? type : std::nullopt;
    }

    if (binding->target.empty() && !binding->chain.empty()) {
      auto value = resolve_chain_value(binding->chain, binding->scope_local,
                                       binding->chain.size());

      if (!value || !value->symbol)
        return std::nullopt;

      const Node *node = graph.node(*value->symbol);
      return node && predicate(node->kind) ? value->symbol : std::nullopt;
    }

    if (binding->target.empty())
      return std::nullopt;

    if (binding->is_call) {
      if (binding->is_new) {
        auto type = resolve_expression_type(
            binding->target, binding->scope_local, is_receiver_type, visited);

        if (!type)
          return std::nullopt;

        const Node *type_node = graph.node(*type);

        if (type_node && predicate(type_node->kind))
          return type;

        return std::nullopt;
      }

      const auto call_dot = binding->target.rfind('.');

      if (call_dot != std::string::npos && call_dot > 0 &&
          call_dot + 1 < binding->target.size()) {
        const std::string_view receiver(binding->target.data(), call_dot);
        const std::string_view member =
            std::string_view(binding->target).substr(call_dot + 1);
        std::unordered_set<const RawBinding *> local_visited = visited;

        if (auto info = resolve_expression_container(
                receiver, binding->scope_local, local_visited)) {
          if (info->kind == RawContainerKind::Map && member == "get" &&
              info->element != kInvalidNodeId) {
            const Node *node = graph.node(info->element);

            if (node && predicate(node->kind))
              return info->element;
          }
        }
      }

      auto callee = resolve_expression_type(
          binding->target, binding->scope_local, is_callable, visited);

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

    return resolve_expression_type(binding->target, binding->scope_local,
                                   predicate, visited);
  }

  std::optional<NodeId> resolve_expression_type(
      std::string_view target, NodeId context_local,
      bool (*predicate)(NodeKind),
      std::unordered_set<const RawBinding *> &visited) const {
    if (target.empty())
      return std::nullopt;

    if (target == "this" || target == "super") {
      auto owner = target == "this" ? find_this_owner(context_local)
                                    : resolve_super_type(context_local);

      if (!owner)
        return std::nullopt;

      const Node *owner_node = graph.node(*owner);

      if (owner_node && predicate(owner_node->kind))
        return owner;

      return std::nullopt;
    }

    const auto dot = target.rfind('.');

    if (dot != std::string_view::npos && dot > 0 && dot + 1 < target.size()) {
      const std::string_view receiver = target.substr(0, dot);
      const std::string_view member = target.substr(dot + 1);

      {
        std::unordered_set<const RawBinding *> container_visited = visited;
        if (auto container = resolve_expression_container(
                receiver, context_local, container_visited)) {
          std::optional<NodeId> field;

          if (container->kind == RawContainerKind::Object) {
            auto found = container->fields.find(std::string(member));

            if (found != container->fields.end())
              field = found->second;
          } else if ((container->kind == RawContainerKind::Array ||
                      container->kind == RawContainerKind::Set ||
                      container->kind == RawContainerKind::Map) &&
                     container->element != kInvalidNodeId && !member.empty() &&
                     std::all_of(member.begin(), member.end(),
                                 [](unsigned char c) {
                                   return std::isdigit(c) != 0;
                                 })) {
            field = container->element;
          }

          if (field) {
            const Node *field_node = graph.node(*field);

            if (field_node && predicate(field_node->kind))
              return field;
          }
        }
      }

      std::optional<NodeId> receiver_type;

      if (receiver == "this") {
        receiver_type = find_this_owner(context_local);
      } else {
        receiver_type = resolve_expression_type(receiver, context_local,
                                                is_reference_target, visited);
      }

      if (receiver_type) {
        const Node *receiver_node = graph.node(*receiver_type);

        if (receiver_node && (receiver_node->kind == NodeKind::Class ||
                              receiver_node->kind == NodeKind::Function ||
                              receiver_node->kind == NodeKind::Variable)) {
          if (auto field = resolve_field_type(*receiver_type, member, predicate,
                                              visited))
            return field;
        }
      }

      return resolve_target(target, context_local, predicate);
    }

    if (auto param_qname = find_parameter_qname(target, context_local)) {
      auto inferred = inferred_param_types.find(*param_qname);

      if (inferred != inferred_param_types.end()) {
        const Node *type_node = graph.node(inferred->second);

        if (type_node && predicate(type_node->kind))
          return inferred->second;
      }

      return std::nullopt;
    }

    if (const RawBinding *binding = find_binding(target, context_local)) {
      if (!binding->target.empty() || !binding->destructure_source.empty() ||
          !binding->chain.empty() ||
          binding->container.kind != RawContainerKind::None) {
        if (auto id = resolve_binding_target_type(binding, predicate, visited))
          return id;

        return std::nullopt;
      }
    }

    return resolve_target(target, context_local, predicate);
  }

  std::optional<NodeId> resolve_receiver_type(std::string_view receiver,
                                              NodeId src_local) const {
    std::unordered_set<const RawBinding *> visited;
    return resolve_expression_type(receiver, src_local, is_receiver_type,
                                   visited);
  }

  std::optional<NodeId> resolve_receiver_container(std::string_view receiver,
                                                   NodeId src_local) const {
    if (receiver == "this")
      return find_this_owner(src_local);

    std::unordered_set<const RawBinding *> visited;

    if (auto id = resolve_expression_type(receiver, src_local,
                                          is_reference_target, visited)) {
      const Node *node = graph.node(*id);

      if (node &&
          (node->kind == NodeKind::Class || node->kind == NodeKind::Function ||
           node->kind == NodeKind::Variable))
        return id;
    }

    if (auto id = resolve_target(receiver, src_local, is_reference_target)) {
      const Node *node = graph.node(*id);

      if (node &&
          (node->kind == NodeKind::Class || node->kind == NodeKind::Function ||
           node->kind == NodeKind::Variable))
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

  std::optional<ChainValue>
  resolve_chain_value(const std::vector<RawExpressionStep> &chain,
                      NodeId context_local, std::size_t step_limit) const {
    if (chain.size() < 2 || chain.front().kind != RawExpressionStep::Kind::Base)
      return std::nullopt;

    step_limit = std::min(step_limit, chain.size());
    std::string chain_key = std::to_string(context_local);
    chain_key += '|';

    for (std::size_t i = 0; i < step_limit; ++i) {
      chain_key += static_cast<char>('0' + static_cast<int>(chain[i].kind));
      chain_key += ':';
      chain_key += chain[i].name;
      chain_key += '|';
    }

    if (!active_chain_values.insert(chain_key).second)
      return std::nullopt;

    struct ChainGuard {
      std::unordered_set<std::string> &active;
      std::string key;

      ~ChainGuard() { active.erase(key); }
    } chain_guard{active_chain_values, chain_key};

    ChainValue current;
    const std::string &base = chain.front().name;

    if (base == "this" || base == "super") {
      current.symbol = base == "this" ? find_this_owner(context_local)
                                      : resolve_super_type(context_local);
    } else {
      if (auto import_it = import_bindings.find(base);
          import_it != import_bindings.end() && import_it->second.module_path) {
        current.module_path = *import_it->second.module_path;
      }

      if (current.module_path.empty()) {
        std::unordered_set<const RawBinding *> visited;
        current.container =
            resolve_expression_container(base, context_local, visited);

        const bool object_without_fields =
            current.container &&
            current.container->kind == RawContainerKind::Object &&
            current.container->fields.empty();

        if (!current.container || object_without_fields) {
          std::unordered_set<const RawBinding *> type_visited;
          current.symbol = resolve_expression_type(
              base, context_local, is_reference_target, type_visited);

          if (!current.symbol)
            current.symbol =
                resolve_target(base, context_local, is_reference_target);
        }
      }
    }

    if (!current.symbol && !current.container && current.module_path.empty())
      return std::nullopt;

    for (std::size_t i = 1; i < step_limit; ++i) {
      const RawExpressionStep &step = chain[i];

      if (step.kind == RawExpressionStep::Kind::Member) {
        if (!current.pending_member.empty())
          return std::nullopt;

        if (!current.module_path.empty()) {
          auto resolved = lookup_export(current.module_path, step.name);

          if (!resolved)
            return std::nullopt;

          current.symbol = resolved;
          current.module_path.clear();
          continue;
        }

        if (current.container) {
          if (current.container->kind == RawContainerKind::Object) {
            auto field = current.container->fields.find(step.name);

            if (field != current.container->fields.end()) {
              current.symbol = field->second;
              current.container.reset();
              continue;
            }

            if (!current.symbol)
              return std::nullopt;

            current.container.reset();
          } else if ((current.container->kind == RawContainerKind::Map ||
                      current.container->kind == RawContainerKind::Set ||
                      current.container->kind == RawContainerKind::Array) &&
                     (step.name == "get" || step.name == "values" ||
                      step.name == "entries")) {
            current.pending_member = step.name;
            continue;
          } else if ((current.container->kind == RawContainerKind::Array ||
                      current.container->kind == RawContainerKind::Set ||
                      current.container->kind == RawContainerKind::Map) &&
                     !step.name.empty() &&
                     std::all_of(step.name.begin(), step.name.end(),
                                 [](unsigned char c) {
                                   return std::isdigit(c) != 0;
                                 }) &&
                     current.container->element != kInvalidNodeId) {
            current.symbol = current.container->element;
            current.container.reset();
            continue;
          } else if (current.symbol) {
            current.container.reset();
          } else {
            return std::nullopt;
          }
        }

        if (!current.symbol)
          return std::nullopt;

        std::unordered_set<const RawBinding *> field_visited;
        if (auto field_container = resolve_field_container(
                *current.symbol, step.name, field_visited)) {
          current.container = field_container;
          current.symbol.reset();
          continue;
        }

        const Node *container_node = graph.node(*current.symbol);

        if (!container_node)
          return std::nullopt;

        std::optional<NodeId> member;

        if (container_node->kind == NodeKind::Class) {
          member = resolve_class_member(*current.symbol, step.name,
                                        is_reference_target, true);
        } else if (container_node->kind == NodeKind::Function ||
                   container_node->kind == NodeKind::Variable) {
          member = resolve_container_member(*current.symbol, step.name,
                                            is_reference_target);
        }

        if (!member)
          return std::nullopt;

        current.symbol = member;
        continue;
      }

      if (step.kind == RawExpressionStep::Kind::Call) {
        if (!current.pending_member.empty()) {
          const std::string member = current.pending_member;
          current.pending_member.clear();

          if (!current.container ||
              current.container->element == kInvalidNodeId)
            return std::nullopt;

          if (member == "get" &&
              current.container->kind == RawContainerKind::Map) {
            current.symbol = current.container->element;
            current.container.reset();
            continue;
          }

          if (member == "values" || member == "entries") {
            ContainerInfo out;
            out.kind = member == "entries" &&
                               current.container->kind == RawContainerKind::Map
                           ? RawContainerKind::Map
                           : RawContainerKind::Array;
            out.element = current.container->element;
            current.container = std::move(out);
            current.symbol.reset();
            continue;
          }

          return std::nullopt;
        }

        if (current.container || !current.symbol)
          return std::nullopt;

        const Node *callee = graph.node(*current.symbol);

        if (!callee)
          return std::nullopt;

        if (step.is_new) {
          if (callee->kind != NodeKind::Class &&
              callee->kind != NodeKind::Function)
            return std::nullopt;

          continue;
        }

        if (callee->kind == NodeKind::Class)
          continue;

        if (callee->kind != NodeKind::Function &&
            callee->kind != NodeKind::Method)
          return std::nullopt;

        std::unordered_set<const RawBinding *> visited;
        auto return_type = resolve_function_return_type(
            *current.symbol, is_reference_target, visited);

        if (return_type) {
          current.symbol = return_type;
          continue;
        }

        auto return_container =
            resolve_function_return_container(*current.symbol, visited);

        if (return_container) {
          current.container = std::move(return_container);
          current.symbol.reset();
          continue;
        }

        return std::nullopt;
      }

      return std::nullopt;
    }

    return current;
  }

  std::optional<NodeId>
  resolve_chain_type(const std::vector<RawExpressionStep> &chain,
                     NodeId context_local, bool (*predicate)(NodeKind)) const {
    if (chain.empty())
      return std::nullopt;

    auto value = resolve_chain_value(chain, context_local, chain.size());

    if (!value || !value->symbol)
      return std::nullopt;

    const Node *node = graph.node(*value->symbol);
    return node && predicate(node->kind) ? value->symbol : std::nullopt;
  }

  std::optional<ContainerInfo>
  resolve_chain_container(const std::vector<RawExpressionStep> &chain,
                          NodeId context_local) const {
    if (chain.empty())
      return std::nullopt;

    auto value = resolve_chain_value(chain, context_local, chain.size());

    if (value && value->container)
      return value->container;

    return std::nullopt;
  }

  std::optional<NodeId> resolve_call_chain(const RawRef &ref) const {
    if (ref.chain.size() < 2 ||
        ref.chain.front().kind != RawExpressionStep::Kind::Base ||
        ref.chain.back().kind != RawExpressionStep::Kind::Call)
      return std::nullopt;

    auto value =
        resolve_chain_value(ref.chain, ref.src_local, ref.chain.size() - 1);

    if (!value || !value->symbol || !value->pending_member.empty())
      return std::nullopt;

    const Node *target = graph.node(*value->symbol);

    if (!target || !is_callable(target->kind))
      return std::nullopt;

    return value->symbol;
  }

  std::optional<NodeId> resolve_call(const RawRef &ref) const {
    for (std::size_t i = 0; i + 1 < ref.chain.size(); ++i) {
      if (ref.chain[i].kind == RawExpressionStep::Kind::Call)
        return resolve_call_chain(ref);
    }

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

        const auto receiver_type =
            resolve_receiver_type(receiver, ref.src_local);

        if (receiver_type) {
          const Node *type_node = graph.node(*receiver_type);

          if (type_node && type_node->kind == NodeKind::Class) {
            if (auto method = resolve_class_member(*receiver_type, member,
                                                   is_reference_target, false))
              return method;
          } else if (auto member_id = resolve_container_member(
                         *receiver_type, member, is_reference_target)) {
            return member_id;
          }
        }
      }

      return resolve_target(ref.target, ref.src_local, is_reference_target);
    }

    return resolve_symbol(ref.target, ref.src_local, is_reference_target);
  }

  std::optional<NodeId> shared_qname_id(std::string_view qname) const {
    for (NodeId id : graph.find_exact(qname)) {
      const Node *node = graph.node(id);

      if (node && node->kind != NodeKind::File)
        return id;
    }

    return std::nullopt;
  }

  void apply_shared_inference(
      std::unordered_map<std::string, NodeId> &params,
      std::unordered_map<NodeId, std::unordered_map<std::string, NodeId>>
          &fields,
      std::unordered_map<std::string, ContainerInfo> &param_containers,
      std::unordered_map<NodeId, std::unordered_map<std::string, ContainerInfo>>
          &field_containers,
      std::unordered_map<const RawBinding *, ContainerInfo> &binding_containers)
      const {
    (void)fields;
    (void)field_containers;
    (void)binding_containers;

    if (!shared_state)
      return;

    if (auto module_it = shared_state->param_types.find(module);
        module_it != shared_state->param_types.end()) {
      for (const auto &[param, type_qname] : module_it->second) {
        if (shared_state->failed_params.contains(param))
          continue;

        if (auto id = shared_qname_id(type_qname))
          params.try_emplace(param, *id);
      }
    }

    if (auto module_it = shared_state->param_containers.find(module);
        module_it != shared_state->param_containers.end()) {
      for (const auto &[param, stored] : module_it->second) {
        if (shared_state->failed_containers.contains(param))
          continue;

        if (stored.kind == static_cast<int>(RawContainerKind::None))
          continue;

        ContainerInfo info;
        info.kind = static_cast<RawContainerKind>(stored.kind);

        if (!stored.element.empty()) {
          if (auto id = shared_qname_id(stored.element))
            info.element = *id;
        }

        for (const auto &[name, qname] : stored.fields) {
          if (auto id = shared_qname_id(qname))
            info.fields.emplace(name, *id);
        }

        param_containers.try_emplace(param, std::move(info));
      }
    }
  }

  std::string shared_param_module(const std::string &param) const {
    if (!shared_state)
      return {};

    if (auto it = shared_state->param_modules.find(param);
        it != shared_state->param_modules.end())
      return it->second;

    for (NodeId id : graph.find_exact(param)) {
      const Node *node = graph.node(id);

      if (!node || node->kind != NodeKind::Parameter)
        continue;

      if (const FileRecord *file = graph.file(node->file_id)) {
        const std::string mod = module_name_for_path(file->path);
        shared_state->param_modules.emplace(param, mod);
        return mod;
      }
    }

    return {};
  }

  void publish_shared_inference(
      const std::unordered_map<std::string, std::set<NodeId>> &candidates,
      const std::map<std::string, ContainerInfo> &param_containers,
      const std::set<std::string> &failed_containers) const {
    if (!shared_state)
      return;

    for (const auto &[param, types] : candidates) {
      const std::string mod = shared_param_module(param);

      if (types.size() != 1) {
        if (types.size() > 1) {
          shared_state->failed_params.insert(param);

          if (auto module_it = shared_state->param_types.find(mod);
              module_it != shared_state->param_types.end())
            module_it->second.erase(param);
        }
        continue;
      }

      if (shared_state->failed_params.contains(param) || mod.empty())
        continue;

      const Node *node = graph.node(*types.begin());

      if (!node || node->kind == NodeKind::File)
        continue;

      const std::string type_qname = node->qualified_name;
      auto &module_types = shared_state->param_types[mod];
      auto [it, inserted] = module_types.emplace(param, type_qname);

      if (!inserted && it->second != type_qname) {
        module_types.erase(it);
        shared_state->failed_params.insert(param);
      }
    }

    for (const auto &[param, info] : param_containers) {
      const std::string mod = shared_param_module(param);

      if (failed_containers.contains(param) ||
          info.kind == RawContainerKind::None)
        continue;

      if (shared_state->failed_containers.contains(param) || mod.empty())
        continue;

      JavaScriptStoredContainer stored;
      stored.kind = static_cast<int>(info.kind);

      if (info.element != kInvalidNodeId) {
        if (const Node *node = graph.node(info.element);
            node && node->kind != NodeKind::File)
          stored.element = node->qualified_name;
      }

      for (const auto &[name, id] : info.fields) {
        if (const Node *node = graph.node(id);
            node && node->kind != NodeKind::File)
          stored.fields.emplace(name, node->qualified_name);
      }

      auto &module_containers = shared_state->param_containers[mod];
      auto [it, inserted] = module_containers.emplace(param, stored);

      if (!inserted) {
        bool same = it->second.kind == stored.kind &&
                    it->second.element == stored.element &&
                    it->second.fields == stored.fields;

        if (!same) {
          module_containers.erase(it);
          shared_state->failed_containers.insert(param);
        }
      }
    }

    for (const auto &param : failed_containers) {
      const std::string mod = shared_param_module(param);
      shared_state->failed_containers.insert(param);

      if (!mod.empty()) {
        auto module_it = shared_state->param_containers.find(mod);

        if (module_it != shared_state->param_containers.end())
          module_it->second.erase(param);
      }
    }
  }

  void infer_parameter_types() const {
    if (parameter_inference_done)
      return;

    parameter_inference_done = true;

    struct InferenceDepthGuard {
      JavaScriptSharedState *state = nullptr;

      ~InferenceDepthGuard() {
        if (state)
          --state->target_infer_depth;
      }
    } inference_depth_guard;

    if (shared_state) {
      ++shared_state->target_infer_depth;
      inference_depth_guard.state = shared_state;
    }

    using ParamState = std::vector<std::pair<std::string, NodeId>>;
    using FieldState = std::vector<std::tuple<NodeId, std::string, NodeId>>;
    using ParamContainerState =
        std::vector<std::tuple<std::string, ContainerSnapshot>>;
    using FieldContainerState =
        std::vector<std::tuple<NodeId, std::string, ContainerSnapshot>>;
    using BindingContainerState =
        std::vector<std::tuple<std::uint64_t, std::uint64_t, NodeId, NodeId,
                               std::string, std::string, ContainerSnapshot>>;
    using InferenceState =
        std::tuple<ParamState, FieldState, ParamContainerState,
                   FieldContainerState, BindingContainerState>;

    const auto snapshot = [](const ContainerInfo &info) {
      ContainerSnapshot out;
      out.kind = static_cast<int>(info.kind);
      out.element = info.element;
      out.fields.assign(info.fields.begin(), info.fields.end());
      std::sort(out.fields.begin(), out.fields.end());
      return out;
    };

    const auto state_key = [&](const auto &params, const auto &fields,
                               const auto &param_containers,
                               const auto &field_containers,
                               const auto &binding_containers) {
      ParamState param_key(params.begin(), params.end());
      std::sort(param_key.begin(), param_key.end());

      FieldState field_key;

      for (const auto &[owner, owner_fields] : fields) {
        for (const auto &[field_name, field_type] : owner_fields) {
          field_key.emplace_back(owner, field_name, field_type);
        }
      }

      std::sort(field_key.begin(), field_key.end());

      ParamContainerState param_container_key;

      for (const auto &[name, info] : param_containers)
        param_container_key.emplace_back(name, snapshot(info));

      std::sort(param_container_key.begin(), param_container_key.end());

      FieldContainerState field_container_key;

      for (const auto &[owner, owner_fields] : field_containers) {
        for (const auto &[field_name, info] : owner_fields) {
          field_container_key.emplace_back(owner, field_name, snapshot(info));
        }
      }

      std::sort(field_container_key.begin(), field_container_key.end());

      BindingContainerState binding_container_key;

      for (const auto &[binding, info] : binding_containers) {
        if (!binding)
          continue;

        binding_container_key.emplace_back(
            binding->location.line, binding->location.column,
            binding->scope_local, binding->node_local, binding->name,
            binding->target, snapshot(info));
      }

      std::sort(binding_container_key.begin(), binding_container_key.end());

      return InferenceState{std::move(param_key), std::move(field_key),
                            std::move(param_container_key),
                            std::move(field_container_key),
                            std::move(binding_container_key)};
    };

    apply_shared_inference(inferred_param_types, inferred_field_types,
                           inferred_param_containers, inferred_field_containers,
                           inferred_binding_containers);

    std::set<InferenceState> seen_states;
    InferenceState current_state = state_key(
        inferred_param_types, inferred_field_types, inferred_param_containers,
        inferred_field_containers, inferred_binding_containers);
    seen_states.insert(current_state);

    while (true) {
      std::unordered_map<std::string, std::set<NodeId>> candidates;
      std::map<std::string, ContainerInfo> param_container_candidates;
      std::set<std::string> failed_param_containers;

      const auto merge_param_container = [&](const std::string &key,
                                             const ContainerInfo &incoming) {
        if (incoming.kind == RawContainerKind::None ||
            failed_param_containers.contains(key))
          return;

        auto it = param_container_candidates.find(key);

        if (it == param_container_candidates.end()) {
          param_container_candidates.emplace(key, incoming);
          return;
        }

        ContainerInfo &base = it->second;
        bool compatible = base.kind == incoming.kind;

        if (compatible && incoming.element != kInvalidNodeId) {
          if (base.element == kInvalidNodeId)
            base.element = incoming.element;
          else if (base.element != incoming.element)
            compatible = false;
        }

        if (compatible) {
          for (const auto &[field_name, field_type] : incoming.fields) {
            auto field = base.fields.find(field_name);

            if (field == base.fields.end())
              base.fields.emplace(field_name, field_type);
            else if (field->second != field_type)
              compatible = false;
          }
        }

        if (!compatible) {
          param_container_candidates.erase(it);
          failed_param_containers.insert(key);
        }
      };

      std::unordered_map<NodeId,
                         std::unordered_map<std::string, std::set<NodeId>>>
          field_candidates;
      std::map<std::pair<NodeId, std::string>, ContainerInfo>
          field_container_candidates;
      std::set<std::pair<NodeId, std::string>> failed_field_containers;

      const auto merge_field_container = [&](NodeId owner,
                                             const std::string &field_name,
                                             const ContainerInfo &incoming) {
        if (incoming.kind == RawContainerKind::None)
          return;

        const auto key = std::make_pair(owner, field_name);

        if (failed_field_containers.contains(key))
          return;

        auto it = field_container_candidates.find(key);

        if (it == field_container_candidates.end()) {
          field_container_candidates.emplace(key, incoming);
          return;
        }

        ContainerInfo &base = it->second;
        bool compatible = base.kind == incoming.kind;

        if (compatible && incoming.element != kInvalidNodeId) {
          if (base.element == kInvalidNodeId)
            base.element = incoming.element;
          else if (base.element != incoming.element)
            compatible = false;
        }

        if (compatible) {
          for (const auto &[name, type] : incoming.fields) {
            auto field = base.fields.find(name);

            if (field == base.fields.end())
              base.fields.emplace(name, type);
            else if (field->second != type)
              compatible = false;
          }
        }

        if (!compatible) {
          field_container_candidates.erase(it);
          failed_field_containers.insert(key);
        }
      };

      std::map<const RawBinding *, ContainerInfo> binding_container_candidates;
      std::set<const RawBinding *> failed_binding_containers;

      const auto merge_binding_container = [&](const RawBinding *binding,
                                               const ContainerInfo &incoming) {
        if (!binding || incoming.kind == RawContainerKind::None ||
            failed_binding_containers.contains(binding))
          return;

        auto it = binding_container_candidates.find(binding);

        if (it == binding_container_candidates.end()) {
          binding_container_candidates.emplace(binding, incoming);
          return;
        }

        ContainerInfo &base = it->second;
        bool compatible = base.kind == incoming.kind;

        if (compatible && incoming.element != kInvalidNodeId) {
          if (base.element == kInvalidNodeId)
            base.element = incoming.element;
          else if (base.element != incoming.element)
            compatible = false;
        }

        if (compatible) {
          for (const auto &[name, type] : incoming.fields) {
            auto field = base.fields.find(name);

            if (field == base.fields.end())
              base.fields.emplace(name, type);
            else if (field->second != type)
              compatible = false;
          }
        }

        if (!compatible) {
          binding_container_candidates.erase(it);
          failed_binding_containers.insert(binding);
        }
      };

      for (const RawRef &ref : synres.unresolved_refs) {
        if (ref.kind != EdgeKind::Calls || ref.call_arguments.empty())
          continue;

        active_line = ref.location.line;
        active_byte = ref.byte_offset;
        auto callee = resolve_call(ref);

        if (!callee)
          continue;

        const Node *callee_node = graph.node(*callee);

        if (!callee_node)
          continue;

        if (callee_node->kind != NodeKind::Function &&
            callee_node->kind != NodeKind::Method)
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

        auto add_argument_candidate =
            [&](const Node *param, const std::string &target, bool is_call,
                bool is_new, const RawContainerLiteral *container,
                bool is_spread, const std::vector<RawExpressionStep> *chain) {
              std::optional<ContainerInfo> argument_container;

              if (target.empty() && chain && !chain->empty()) {
                auto value =
                    resolve_chain_value(*chain, ref.src_local, chain->size());

                if (!value)
                  return;

                if (is_spread) {
                  if (!value->container ||
                      value->container->element == kInvalidNodeId)
                    return;
                  const Node *element = graph.node(value->container->element);
                  if (!element || !is_receiver_type(element->kind))
                    return;
                  candidates[param->qualified_name].insert(element->id);
                  ContainerInfo spread_container;
                  spread_container.kind = RawContainerKind::Array;
                  spread_container.element = element->id;
                  merge_param_container(param->qualified_name,
                                        spread_container);
                  return;
                }

                if (value->symbol) {
                  const Node *type_node = graph.node(*value->symbol);
                  if (type_node && is_receiver_type(type_node->kind))
                    candidates[param->qualified_name].insert(*value->symbol);
                }

                if (value->container &&
                    value->container->kind != RawContainerKind::None)
                  merge_param_container(param->qualified_name,
                                        *value->container);
                return;
              }

              if (container && container->kind != RawContainerKind::None) {
                std::unordered_set<const RawBinding *> visited;
                argument_container = resolve_container_literal(
                    *container, ref.src_local, visited);
              }

              if (is_spread) {
                if (!argument_container && !target.empty()) {
                  std::unordered_set<const RawBinding *> visited;

                  if (is_call && !is_new)
                    argument_container = resolve_call_result_container(
                        target, ref.src_local, visited);
                  else if (!is_call)
                    argument_container = resolve_expression_container(
                        target, ref.src_local, visited);
                }

                if (!argument_container ||
                    argument_container->element == kInvalidNodeId)
                  return;

                const Node *element = graph.node(argument_container->element);

                if (!element || !is_receiver_type(element->kind))
                  return;

                candidates[param->qualified_name].insert(element->id);
                ContainerInfo spread_container;
                spread_container.kind = RawContainerKind::Array;
                spread_container.element = element->id;
                merge_param_container(param->qualified_name, spread_container);
                return;
              }

              if (!target.empty()) {
                RawBinding value_binding{};
                value_binding.scope_local = ref.src_local;
                value_binding.target = target;
                value_binding.is_call = is_call;
                value_binding.is_new = is_new;

                std::unordered_set<const RawBinding *> value_visited;
                auto type = resolve_binding_target_type(
                    &value_binding, is_receiver_type, value_visited);

                if (type) {
                  const Node *type_node = graph.node(*type);

                  if (type_node && is_receiver_type(type_node->kind))
                    candidates[param->qualified_name].insert(*type);
                }

                if (!argument_container) {
                  std::unordered_set<const RawBinding *> container_visited;

                  if (is_call && !is_new)
                    argument_container = resolve_call_result_container(
                        target, ref.src_local, container_visited);
                  else if (!is_call)
                    argument_container = resolve_expression_container(
                        target, ref.src_local, container_visited);
                }
              }

              if (argument_container &&
                  argument_container->kind != RawContainerKind::None)
                merge_param_container(param->qualified_name,
                                      *argument_container);
            };

        for (std::size_t i = 0; i < ref.call_arguments.size(); ++i) {
          const RawCallArgument &argument = ref.call_arguments[i];

          if (!argument.properties.empty()) {
            for (const RawCallArgumentProperty &property :
                 argument.properties) {
              for (const Node *param : params) {
                const ParameterMetadata *meta = metadata_for(param);

                if (!meta || meta->index != i ||
                    meta->property != property.name)
                  continue;

                add_argument_candidate(
                    param, property.target, property.is_call, property.is_new,
                    property.container ? property.container.get() : nullptr,
                    false, nullptr);
              }
            }

            continue;
          }

          if (argument.target.empty() &&
              (argument.container.kind == RawContainerKind::None) &&
              argument.chain.empty())
            continue;

          bool handled_rest = false;

          for (const Node *param : params) {
            const ParameterMetadata *meta = metadata_for(param);

            if (!meta || !meta->is_rest || meta->index > i)
              continue;

            handled_rest = true;
            std::optional<ContainerInfo> value_container;

            if (argument.container.kind != RawContainerKind::None) {
              std::unordered_set<const RawBinding *> visited;
              value_container = resolve_container_literal(
                  argument.container, ref.src_local, visited);
            }

            NodeId element_type = kInvalidNodeId;

            if (!argument.target.empty()) {
              std::unordered_set<const RawBinding *> visited;

              if (auto type = resolve_value_ref(
                      argument.target, argument.is_call, argument.is_new,
                      ref.src_local, is_receiver_type, visited))
                element_type = *type;
            }

            if (element_type == kInvalidNodeId && value_container &&
                value_container->element != kInvalidNodeId)
              element_type = value_container->element;

            if (element_type != kInvalidNodeId) {
              if (argument.is_spread && value_container &&
                  value_container->kind == RawContainerKind::Array)
                element_type = value_container->element;

              ContainerInfo rest_container;
              rest_container.kind = RawContainerKind::Array;
              rest_container.element = element_type;
              merge_param_container(param->qualified_name, rest_container);
            }
          }

          if (handled_rest)
            continue;

          if (has_metadata) {
            for (const Node *param : params) {
              const ParameterMetadata *meta = metadata_for(param);

              if (!meta || meta->index != i || !meta->property.empty())
                continue;

              add_argument_candidate(
                  param, argument.target, argument.is_call, argument.is_new,
                  &argument.container, argument.is_spread,
                  argument.chain.empty() ? nullptr : &argument.chain);
            }
          } else if (i < params.size()) {
            add_argument_candidate(
                params[i], argument.target, argument.is_call, argument.is_new,
                &argument.container, argument.is_spread,
                argument.chain.empty() ? nullptr : &argument.chain);
          }
        }
      }

      active_line = 0;
      active_byte = 0;

      for (const RawPropertyAssignment &assignment :
           synres.property_assignments) {
        if (assignment.receiver.empty() || assignment.property.empty())
          continue;

        std::unordered_set<const RawBinding *> receiver_visited;
        auto receiver_type =
            resolve_expression_type(assignment.receiver, assignment.scope_local,
                                    is_reference_target, receiver_visited);

        if (!receiver_type)
          continue;

        const Node *receiver_node = graph.node(*receiver_type);

        if (!receiver_node || (receiver_node->kind != NodeKind::Class &&
                               receiver_node->kind != NodeKind::Function &&
                               receiver_node->kind != NodeKind::Variable))
          continue;

        if (!assignment.target.empty() || !assignment.chain.empty()) {
          RawBinding value_binding{};
          value_binding.scope_local = assignment.scope_local;
          value_binding.target = assignment.target;
          value_binding.is_call = assignment.is_call;
          value_binding.is_new = assignment.is_new;
          value_binding.chain = assignment.chain;

          std::unordered_set<const RawBinding *> value_visited;
          auto value_type = resolve_binding_target_type(
              &value_binding, is_receiver_type, value_visited);

          if (value_type) {
            const Node *value_node = graph.node(*value_type);

            if (value_node && is_receiver_type(value_node->kind))
              field_candidates[*receiver_type][assignment.property].insert(
                  *value_type);
          }
        }

        std::optional<ContainerInfo> value_container;

        if (assignment.container.kind != RawContainerKind::None) {
          std::unordered_set<const RawBinding *> value_visited;
          value_container = resolve_container_literal(
              assignment.container, assignment.scope_local, value_visited);
        } else if (assignment.target.empty() && !assignment.chain.empty()) {
          value_container =
              resolve_chain_container(assignment.chain, assignment.scope_local);
        } else if (!assignment.target.empty()) {
          std::unordered_set<const RawBinding *> value_visited;

          if (assignment.is_call && !assignment.is_new)
            value_container = resolve_call_result_container(
                assignment.target, assignment.scope_local, value_visited);
          else if (!assignment.is_call)
            value_container = resolve_expression_container(
                assignment.target, assignment.scope_local, value_visited);
        }

        if (value_container)
          merge_field_container(*receiver_type, assignment.property,
                                *value_container);
      }

      for (const RawRef &ref : synres.unresolved_refs) {
        if (ref.kind != EdgeKind::Calls || ref.target.empty())
          continue;

        active_line = ref.location.line;
        active_byte = ref.byte_offset;
        const auto dot = ref.target.rfind('.');

        if (dot == std::string::npos || dot == 0 ||
            dot + 1 >= ref.target.size())
          continue;

        const std::string_view receiver(ref.target.data(), dot);
        const std::string_view member =
            std::string_view(ref.target).substr(dot + 1);

        if (member != "push" && member != "add" && member != "set" &&
            member != "unshift")
          continue;

        std::size_t value_index = 0;

        if (member == "set") {
          if (ref.call_arguments.size() < 2)
            continue;
          value_index = 1;
        } else if (ref.call_arguments.empty()) {
          continue;
        }

        if (value_index >= ref.call_arguments.size())
          continue;

        std::unordered_set<const RawBinding *> receiver_visited;
        auto receiver_container = resolve_expression_container(
            receiver, ref.src_local, receiver_visited);

        if (!receiver_container ||
            receiver_container->kind == RawContainerKind::None)
          continue;

        const RawCallArgument &value = ref.call_arguments[value_index];
        const NodeId value_type = [&]() -> NodeId {
          std::unordered_set<const RawBinding *> visited;
          if (auto type = resolve_value_ref(value.target, value.is_call,
                                            value.is_new, ref.src_local,
                                            is_reference_target, visited))
            return *type;
          return kInvalidNodeId;
        }();

        if (value_type == kInvalidNodeId)
          continue;

        ContainerInfo updated = *receiver_container;
        updated.element = value_type;

        if (receiver.find('.') == std::string_view::npos) {
          if (const RawBinding *binding = find_binding(receiver, ref.src_local))
            merge_binding_container(binding, updated);

          if (auto param = find_parameter_qname(receiver, ref.src_local))
            merge_param_container(*param, updated);
          continue;
        }

        const auto owner_dot = receiver.rfind('.');
        const std::string_view owner_target = receiver.substr(0, owner_dot);
        const std::string_view field_name = receiver.substr(owner_dot + 1);
        std::optional<NodeId> owner;

        if (owner_target == "this")
          owner = find_this_owner(ref.src_local);
        else {
          std::unordered_set<const RawBinding *> owner_visited;
          owner = resolve_expression_type(owner_target, ref.src_local,
                                          is_reference_target, owner_visited);
        }

        if (owner)
          merge_field_container(*owner, std::string(field_name), updated);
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

      std::unordered_map<std::string, ContainerInfo> next_param_containers;

      for (const auto &[key, info] : param_container_candidates) {
        if (!failed_param_containers.contains(key))
          next_param_containers.emplace(key, info);
      }

      std::unordered_map<NodeId, std::unordered_map<std::string, ContainerInfo>>
          next_field_containers;

      for (const auto &[key, info] : field_container_candidates) {
        if (!failed_field_containers.contains(key))
          next_field_containers[key.first][key.second] = info;
      }

      std::unordered_map<const RawBinding *, ContainerInfo>
          next_binding_containers;

      for (const auto &[binding, info] : binding_container_candidates) {
        if (!failed_binding_containers.contains(binding))
          next_binding_containers.emplace(binding, info);
      }

      publish_shared_inference(candidates, param_container_candidates,
                               failed_param_containers);

      apply_shared_inference(next_params, next_fields, next_param_containers,
                             next_field_containers, next_binding_containers);

      InferenceState next_state =
          state_key(next_params, next_fields, next_param_containers,
                    next_field_containers, next_binding_containers);
      const bool unchanged = next_state == current_state;
      const bool repeated = !seen_states.insert(next_state).second;

      inferred_param_types = std::move(next_params);
      inferred_field_types = std::move(next_fields);
      inferred_param_containers = std::move(next_param_containers);
      inferred_field_containers = std::move(next_field_containers);
      inferred_binding_containers = std::move(next_binding_containers);

      if (unchanged || repeated)
        break;

      current_state = std::move(next_state);
    }
  }

  SemaResult resolve() const {
    SemaResult result;
    infer_parameter_types();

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
      active_line = ref.location.line;
      active_byte = ref.byte_offset;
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

JavaScriptTSExtractor::JavaScriptTSExtractor(std::filesystem::path repo_root)
    : TSExtractor(std::move(repo_root)),
      shared_state_(std::make_shared<JavaScriptSharedState>()) {}

namespace {

std::uint64_t graph_fingerprint(const Graph &graph) {
  std::uint64_t hash = 1469598103934665603ULL ^ graph.file_count();
  const auto mix = [&](std::string_view text) {
    for (unsigned char c : text) {
      hash ^= c;
      hash *= 1099511628211ULL;
    }
  };

  for (const FileRecord &file : graph.files) {
    mix(file.path);
    mix(file.sha256);
  }

  return hash;
}

} // namespace

void JavaScriptTSExtractor::begin_semantic_pass() {
  if (!shared_state_)
    return;

  shared_state_->fingerprint = 0;
  shared_state_->param_types.clear();
  shared_state_->param_containers.clear();
  shared_state_->param_modules.clear();
  shared_state_->failed_params.clear();
  shared_state_->failed_containers.clear();
  shared_state_->module_cache.reset();
  shared_state_->module_index.reset();
  shared_state_->target_synres.clear();
  shared_state_->target_resolvers.clear();
  shared_state_->target_infer_depth = 0;
}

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

  if (!shared_state_)
    shared_state_ = std::make_shared<JavaScriptSharedState>();

  const std::uint64_t fingerprint = graph_fingerprint(graph);

  if (shared_state_->fingerprint != fingerprint) {
    shared_state_->fingerprint = fingerprint;
    shared_state_->param_types.clear();
    shared_state_->param_containers.clear();
    shared_state_->param_modules.clear();
    shared_state_->failed_params.clear();
    shared_state_->failed_containers.clear();
    shared_state_->module_cache.reset();
    shared_state_->module_index.reset();
    shared_state_->target_synres.clear();
    shared_state_->target_resolvers.clear();
  }

  std::shared_ptr<ModuleIndex> modules_ptr;

  if (shared_state_->module_index) {
    modules_ptr =
        std::static_pointer_cast<ModuleIndex>(shared_state_->module_index);
  } else {
    modules_ptr =
        std::make_shared<ModuleIndex>(graph, repo_root(), shared_state_.get());
    shared_state_->module_index = modules_ptr;
  }

  const JavaScriptResolver resolver(graph, synres, file_id, relative_path,
                                    module_name_for_path(relative_path),
                                    repo_root(), *modules_ptr,
                                    shared_state_.get());
  return resolver.resolve();
}

} // namespace qdcg::core::lang::ts
