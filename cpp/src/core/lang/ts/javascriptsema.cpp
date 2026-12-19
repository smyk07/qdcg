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

  struct ReturnFact {
    std::string target;
    bool is_call = false;
    bool is_new = false;
  };

  struct ParameterMetadata {
    std::uint32_t index = 0;
    std::string property;
  };

  std::unordered_map<std::string, std::vector<ReturnFact>> return_facts;
  std::unordered_map<std::string, ParameterMetadata> parameter_metadata;
  mutable std::unordered_map<std::string, NodeId> inferred_param_types;
  mutable std::unordered_map<NodeId, std::unordered_map<std::string, NodeId>>
      inferred_field_types;
  mutable std::unordered_set<NodeId> active_return_resolutions;
  mutable std::unordered_set<std::string> active_dotted_targets;
  mutable bool parameter_inference_done = false;

  mutable std::unordered_map<std::string, std::optional<RawModuleInfo>>
      module_info_cache;
  mutable std::unordered_map<std::string, std::unique_ptr<SynResult>>
      target_synres_cache;
  mutable std::unordered_map<std::string, std::unique_ptr<JavaScriptResolver>>
      target_resolvers;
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

    for (const RawReturnType &return_type : synres.return_types) {
      if (return_type.node_local >= synres.nodes.size() ||
          return_type.target.empty())
        continue;

      return_facts[synres.nodes[return_type.node_local].qualified_name]
          .push_back({
              .target = return_type.target,
              .is_call = return_type.is_call,
              .is_new = return_type.is_new,
          });
    }

    for (const RawParameterBinding &parameter : synres.parameter_bindings) {
      if (parameter.parameter_qname.empty())
        continue;

      parameter_metadata.try_emplace(parameter.parameter_qname,
                                     ParameterMetadata{
                                         .index = parameter.index,
                                         .property = parameter.property,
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
      auto symbol = lookup_export(*target_path, imported_name);
      std::optional<std::string> module_path;

      if (!symbol && import.is_cjs && imported_name == "default")
        module_path = *target_path;

      import_bindings[local] = {
          .symbol = std::move(symbol),
          .module_path = std::move(module_path),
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
      auto id = local_graph_id(source.qualified_name);

      if (id && node_has_contains_kind(*id, NodeKind::Method))
        return id;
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

  const JavaScriptResolver *target_resolver_for_file(FileId target_id) const {
    const FileRecord *file = graph.file(target_id);

    if (!file)
      return nullptr;

    if (auto it = target_resolvers.find(file->path);
        it != target_resolvers.end())
      return it->second.get();

    auto module_it = modules.by_path.find(file->path);

    if (module_it == modules.by_path.end())
      return nullptr;

    try {
      JavaScriptTSExtractor extractor(repo_root);
      auto syn = std::make_unique<SynResult>();
      *syn = extractor.extract_syn(repo_root / file->path);

      const ModuleInfo &info = module_it->second;
      auto resolver = std::make_unique<JavaScriptResolver>(
          graph, *syn, info.file_id, info.path, info.module, repo_root,
          modules);
      const JavaScriptResolver *ptr = resolver.get();
      target_synres_cache.emplace(file->path, std::move(syn));
      target_resolvers.emplace(file->path, std::move(resolver));
      ptr->infer_parameter_types();
      return ptr;
    } catch (const std::exception &) {
      return nullptr;
    }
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
      if (fact.target.empty())
        continue;

      std::unordered_set<const RawBinding *> fact_visited = visited;
      std::optional<NodeId> type;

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
    if (!binding || binding->target.empty() || !visited.insert(binding).second)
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

    if (const RawBinding *binding = find_binding(target, context_local)) {
      if (!binding->target.empty()) {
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

  void infer_parameter_types() const {
    if (parameter_inference_done)
      return;

    parameter_inference_done = true;

    using ParamState = std::vector<std::pair<std::string, NodeId>>;
    using FieldState = std::vector<std::tuple<NodeId, std::string, NodeId>>;
    using InferenceState = std::pair<ParamState, FieldState>;

    const auto state_key = [](const auto &params, const auto &fields) {
      ParamState param_key(params.begin(), params.end());
      std::sort(param_key.begin(), param_key.end());

      FieldState field_key;

      for (const auto &[owner, owner_fields] : fields) {
        for (const auto &[field_name, field_type] : owner_fields) {
          field_key.emplace_back(owner, field_name, field_type);
        }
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

        auto add_argument_candidate = [&](const Node *param,
                                          const std::string &target,
                                          bool is_call, bool is_new) {
          if (target.empty() || (is_call && !is_new))
            return;

          std::unordered_set<const RawBinding *> visited;
          auto type = resolve_expression_type(target, ref.src_local,
                                              is_receiver_type, visited);

          if (!type)
            return;

          const Node *type_node = graph.node(*type);

          if (!type_node || !is_receiver_type(type_node->kind))
            return;

          candidates[param->qualified_name].insert(*type);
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

                add_argument_candidate(param, property.target, property.is_call,
                                       property.is_new);
              }
            }

            continue;
          }

          if (argument.target.empty())
            continue;

          if (has_metadata) {
            for (const Node *param : params) {
              const ParameterMetadata *meta = metadata_for(param);

              if (!meta || meta->index != i || !meta->property.empty())
                continue;

              add_argument_candidate(param, argument.target, argument.is_call,
                                     argument.is_new);
            }
          } else if (i < params.size()) {
            add_argument_candidate(params[i], argument.target, argument.is_call,
                                   argument.is_new);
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

        RawBinding value_binding{};
        value_binding.scope_local = assignment.scope_local;
        value_binding.target = assignment.target;
        value_binding.is_call = assignment.is_call;
        value_binding.is_new = assignment.is_new;

        std::unordered_set<const RawBinding *> value_visited;
        auto value_type = resolve_binding_target_type(
            &value_binding, is_receiver_type, value_visited);

        if (!value_type)
          continue;

        const Node *value_node = graph.node(*value_type);

        if (!value_node || !is_receiver_type(value_node->kind))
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
