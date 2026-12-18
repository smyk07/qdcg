#include "core/errors.hpp"
#include "core/lang/ts/common.hpp"
#include "core/lang/ts/cursor.hpp"
#include "core/lang/ts/javascripttsextractor.hpp"
#include "core/lang/ts/tsextractor.hpp"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <tree_sitter/api.h>
extern "C" const TSLanguage *tree_sitter_javascript(void);

namespace qdcg::core::lang::ts {

namespace {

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

struct AssignedScope {
  std::string name;
  NodeKind kind = NodeKind::Function;
  bool is_static = false;
  bool is_async = false;
  Visibility visibility = Visibility::Unknown;
};

using AssignedScopes = std::unordered_map<std::uint32_t, AssignedScope>;
using LocalDefinitions = std::unordered_map<std::uint32_t, NodeId>;

bool has_direct_token(TSNode node, std::string_view type) {
  const std::uint32_t count = ts_node_child_count(node);

  for (std::uint32_t i = 0; i < count; ++i) {
    if (std::string_view(ts_node_type(ts_node_child(node, i))) == type)
      return true;
  }

  return false;
}

std::optional<std::string> member_expression_text(TSNode node,
                                                  std::string_view source) {
  if (ts_node_is_null(node))
    return std::nullopt;

  const std::string_view type = ts_node_type(node);

  if (type == "identifier" || type == "this" || type == "super")
    return trimmed_text(node, source);

  if (type == "member_expression") {
    const TSNode object = child_by_field(node, "object");
    const TSNode property = child_by_field(node, "property");

    if (ts_node_is_null(object) || ts_node_is_null(property))
      return std::nullopt;

    const auto object_text = member_expression_text(object, source);

    if (!object_text)
      return std::nullopt;

    const std::string property_text = trimmed_text(property, source);

    if (property_text.empty())
      return std::nullopt;

    return *object_text + "." + property_text;
  }

  return std::nullopt;
}

std::optional<std::string>
expression_target(TSNode expression, std::string_view source, bool &is_call) {
  if (ts_node_is_null(expression))
    return std::nullopt;

  while (true) {
    const std::string_view type = ts_node_type(expression);

    if (type == "parenthesized_expression" || type == "await_expression") {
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
        return std::nullopt;

      expression = child;
      continue;
    }

    break;
  }

  const std::string_view type = ts_node_type(expression);

  if (type == "new_expression" || type == "call_expression") {
    const char *field = type == "new_expression" ? "constructor" : "function";
    const TSNode callee = child_by_field(expression, field);

    if (ts_node_is_null(callee))
      return std::nullopt;

    auto target = member_expression_text(callee, source);

    if (!target || target->empty())
      return std::nullopt;

    is_call = true;
    return target;
  }

  if (type == "identifier" || type == "member_expression") {
    auto target = member_expression_text(expression, source);

    if (!target || target->empty())
      return std::nullopt;

    is_call = false;
    return target;
  }

  return std::nullopt;
}

std::string scope_ancestor_name(TSNode node, std::string_view source,
                                const AssignedScopes &assigned) {
  const std::string_view type = ts_node_type(node);

  if (type == "arrow_function" || type == "function_expression" ||
      type == "generator_function" || type == "class" || type == "object") {
    if (auto it = assigned.find(ts_node_start_byte(node)); it != assigned.end())
      return it->second.name;
  }

  if (type == "function_declaration" ||
      type == "generator_function_declaration" || type == "class_declaration" ||
      type == "function_expression" || type == "generator_function" ||
      type == "class") {
    const TSNode name = child_by_field(node, "name");

    if (!ts_node_is_null(name))
      return trimmed_text(name, source);
  }

  if (type == "method_definition") {
    const TSNode name = child_by_field(node, "name");

    if (!ts_node_is_null(name) &&
        std::string_view(ts_node_type(name)) != "computed_property_name")
      return trimmed_text(name, source);
  }

  return {};
}

std::string scope_prefix(TSNode span_node, std::string_view source,
                         std::string_view module,
                         const AssignedScopes &assigned) {
  std::vector<std::string> scopes;

  TSNode parent = ts_node_parent(span_node);

  while (!ts_node_is_null(parent)) {
    std::string name = scope_ancestor_name(parent, source, assigned);

    if (!name.empty())
      scopes.emplace_back(std::move(name));

    parent = ts_node_parent(parent);
  }

  std::reverse(scopes.begin(), scopes.end());

  std::string qualified(module);

  for (const auto &scope : scopes) {
    if (!qualified.empty())
      qualified += '.';

    qualified += scope;
  }

  return qualified;
}

std::string qualify(std::string_view prefix, std::string_view name) {
  if (prefix.empty())
    return std::string(name);

  std::string out(prefix);
  out += '.';
  out += name;
  return out;
}

Node make_node(TSNode span_node, std::string_view name, NodeKind kind,
               std::string_view source, std::string_view prefix) {
  const std::uint64_t start_line = node_start_line(span_node);
  const std::uint64_t end_line = node_end_line(span_node);

  Node node{
      .kind = kind,
      .name = std::string(name),
      .qualified_name = qualify(prefix, name),
      .file_id = kInvalidNodeId,
      .start_line = start_line,
      .end_line = end_line,
      .default_snippet = get_default_snippet(source, start_line, end_line),
  };

  if (!name.empty() && name.front() == '#')
    node.visibility = Visibility::Private;

  return node;
}

Node make_node(TSNode span_node, TSNode name_node, NodeKind kind,
               std::string_view source, std::string_view prefix) {
  return make_node(span_node, trimmed_text(name_node, source), kind, source,
                   prefix);
}

void collect_pattern_names(TSNode pattern, std::string_view source,
                           std::vector<TSNode> &out) {
  if (ts_node_is_null(pattern) || !ts_node_is_named(pattern))
    return;

  const std::string_view type = ts_node_type(pattern);

  if (type == "identifier" || type == "shorthand_property_identifier_pattern") {
    if (!trimmed_text(pattern, source).empty())
      out.push_back(pattern);
    return;
  }

  if (type == "member_expression" || type == "computed_property_name")
    return;

  if (type == "pair_pattern") {
    collect_pattern_names(child_by_field(pattern, "value"), source, out);
    return;
  }

  if (type == "assignment_pattern" || type == "rest_pattern" ||
      type == "object_assignment_pattern") {
    const TSNode left = child_by_field(pattern, "left");

    if (!ts_node_is_null(left)) {
      collect_pattern_names(left, source, out);
      return;
    }

    const std::uint32_t count = ts_node_child_count(pattern);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode child = ts_node_child(pattern, i);

      if (ts_node_is_named(child))
        collect_pattern_names(child, source, out);
    }

    return;
  }

  if (type == "object_pattern" || type == "array_pattern") {
    const std::uint32_t count = ts_node_child_count(pattern);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode child = ts_node_child(pattern, i);

      if (ts_node_is_named(child))
        collect_pattern_names(child, source, out);
    }
  }
}

void mark_tree_identifiers(TSNode root,
                           std::unordered_set<std::uint32_t> &binding_names) {
  walk_preorder(root, [&](TSNode n) {
    if (ts_node_is_named(n) &&
        ts_node_type(n) == std::string_view("identifier"))
      binding_names.insert(ts_node_start_byte(n));

    return true;
  });
}

NodeId nearest_local_definition(TSNode n, const LocalDefinitions &local_defs) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    if (auto it = local_defs.find(ts_node_start_byte(parent));
        it != local_defs.end())
      return it->second;

    parent = ts_node_parent(parent);
  }

  return kInvalidNodeId;
}

AssignedScope *find_assigned(AssignedScopes &assigned, TSNode node) {
  auto it = assigned.find(ts_node_start_byte(node));
  return it == assigned.end() ? nullptr : &it->second;
}

NodeModifiers function_modifiers(TSNode node, std::string_view source) {
  NodeModifiers modifiers;
  modifiers.is_async = has_direct_token(node, "async");
  (void)source;
  return modifiers;
}

NodeModifiers method_modifiers(TSNode node) {
  NodeModifiers modifiers;
  modifiers.is_static = has_direct_token(node, "static");
  modifiers.is_async = has_direct_token(node, "async");
  return modifiers;
}

void append_parameter_nodes(TSNode function_node,
                            std::string_view function_prefix,
                            std::string_view source, SynResult &res,
                            std::unordered_set<std::uint32_t> &binding_names) {
  TSNode params = child_by_field(function_node, "parameters");

  std::vector<TSNode> parameter_spans;

  if (!ts_node_is_null(params)) {
    const std::uint32_t count = ts_node_child_count(params);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode child = ts_node_child(params, i);

      if (ts_node_is_named(child))
        parameter_spans.push_back(child);
    }
  } else {
    const TSNode single = child_by_field(function_node, "parameter");

    if (!ts_node_is_null(single))
      parameter_spans.push_back(single);
  }

  for (TSNode param : parameter_spans) {
    std::vector<TSNode> names;
    collect_pattern_names(param, source, names);

    for (TSNode name_node : names) {
      binding_names.insert(ts_node_start_byte(name_node));
      res.nodes.push_back(make_node(param, name_node, NodeKind::Parameter,
                                    source, function_prefix));
    }
  }
}

void append_import_facts(TSNode n, std::string_view source, SynResult &res) {
  const TSNode source_node = child_by_field(n, "source");
  const std::string module = string_literal_value(source_node, source);

  if (module.empty())
    return;

  const EdgeLocation location = edge_location(n);
  const std::string snippet =
      get_default_snippet(source, location.line, location.line);

  auto add_import = [&](std::string name, std::string alias, bool is_reexport) {
    res.imports.push_back({
        .src_local = kInvalidNodeId,
        .module = module,
        .name = std::move(name),
        .alias = std::move(alias),
        .level = 0,
        .is_from = true,
        .is_reexport = is_reexport,
        .location = location,
        .default_snippet = snippet,
    });
  };

  if (ts_node_type(n) == std::string_view("import_statement")) {
    bool found_clause = false;
    std::uint32_t clause_count = 0;

    walk_preorder(n, [&](TSNode child) {
      if (ts_node_is_named(child) &&
          ts_node_type(child) == std::string_view("import_clause"))
        ++clause_count;

      return true;
    });

    if (clause_count == 0) {
      add_import({}, {}, false);
      return;
    }

    const std::uint32_t count = ts_node_child_count(n);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode child = ts_node_child(n, i);

      if (!ts_node_is_named(child) ||
          ts_node_type(child) != std::string_view("import_clause"))
        continue;

      found_clause = true;

      const std::uint32_t clause_children = ts_node_child_count(child);

      for (std::uint32_t j = 0; j < clause_children; ++j) {
        const TSNode part = ts_node_child(child, j);

        if (!ts_node_is_named(part))
          continue;

        const std::string_view part_type = ts_node_type(part);

        if (part_type == "identifier") {
          add_import("default", trimmed_text(part, source), false);
        } else if (part_type == "namespace_import") {
          TSNode alias = find_first_of_type(part, "identifier");

          if (!ts_node_is_null(alias))
            add_import("*", trimmed_text(alias, source), false);
        } else if (part_type == "named_imports") {
          const std::uint32_t spec_count = ts_node_child_count(part);

          for (std::uint32_t k = 0; k < spec_count; ++k) {
            const TSNode spec = ts_node_child(part, k);

            if (!ts_node_is_named(spec) ||
                ts_node_type(spec) != std::string_view("import_specifier"))
              continue;

            const TSNode name = child_by_field(spec, "name");
            const TSNode alias = child_by_field(spec, "alias");

            if (ts_node_is_null(name))
              continue;

            add_import(trimmed_text(name, source),
                       ts_node_is_null(alias) ? std::string{}
                                              : trimmed_text(alias, source),
                       false);
          }
        }
      }
    }

    if (!found_clause)
      add_import({}, {}, false);

    return;
  }

  if (ts_node_type(n) != std::string_view("export_statement"))
    return;

  const TSNode source_field = child_by_field(n, "source");

  if (ts_node_is_null(source_field))
    return;

  TSNode export_clause{};
  TSNode namespace_export{};

  const std::uint32_t count = ts_node_child_count(n);

  for (std::uint32_t i = 0; i < count; ++i) {
    const TSNode child = ts_node_child(n, i);

    if (!ts_node_is_named(child))
      continue;

    const std::string_view type = ts_node_type(child);

    if (type == "export_clause")
      export_clause = child;
    else if (type == "namespace_export")
      namespace_export = child;
  }

  if (!ts_node_is_null(namespace_export)) {
    TSNode name = find_first_of_type(namespace_export, "identifier");
    add_import(
        "*", ts_node_is_null(name) ? std::string{} : trimmed_text(name, source),
        true);
    return;
  }

  if (ts_node_is_null(export_clause)) {
    add_import("*", {}, true);
    return;
  }

  bool added = false;
  const std::uint32_t clause_count = ts_node_child_count(export_clause);

  for (std::uint32_t i = 0; i < clause_count; ++i) {
    const TSNode spec = ts_node_child(export_clause, i);

    if (!ts_node_is_named(spec) ||
        ts_node_type(spec) != std::string_view("export_specifier"))
      continue;

    const TSNode name = child_by_field(spec, "name");
    const TSNode alias = child_by_field(spec, "alias");

    if (ts_node_is_null(name))
      continue;

    add_import(trimmed_text(name, source),
               ts_node_is_null(alias) ? std::string{}
                                      : trimmed_text(alias, source),
               true);
    added = true;
  }

  if (!added)
    add_import({}, {}, true);
}

void append_inherit_refs(TSNode class_node, NodeId class_local,
                         std::string_view source, SynResult &res) {
  const TSNode heritage = find_first_of_type(class_node, "class_heritage");

  if (ts_node_is_null(heritage))
    return;

  TSNode expression{};
  const std::uint32_t count = ts_node_child_count(heritage);

  for (std::uint32_t i = 0; i < count; ++i) {
    const TSNode child = ts_node_child(heritage, i);

    if (ts_node_is_named(child)) {
      expression = child;
      break;
    }
  }

  if (ts_node_is_null(expression))
    return;

  auto target = member_expression_text(expression, source);

  if (!target || target->empty())
    return;

  const EdgeLocation location = edge_location(expression);
  res.unresolved_refs.push_back({
      .src_local = class_local,
      .target = std::move(*target),
      .kind = EdgeKind::Inherits,
      .location = location,
      .default_snippet =
          get_default_snippet(source, location.line, location.line),
  });
}

void append_call_ref(TSNode call_or_new, std::string_view source,
                     const LocalDefinitions &local_defs, SynResult &res) {
  const bool is_new =
      ts_node_type(call_or_new) == std::string_view("new_expression");
  TSNode callee =
      child_by_field(call_or_new, is_new ? "constructor" : "function");

  if (ts_node_is_null(callee))
    return;

  auto target = member_expression_text(callee, source);

  if (!target || target->empty())
    return;

  const EdgeLocation location = edge_location(call_or_new);
  res.unresolved_refs.push_back({
      .src_local = nearest_local_definition(call_or_new, local_defs),
      .target = std::move(*target),
      .kind = EdgeKind::Calls,
      .location = location,
      .default_snippet =
          get_default_snippet(source, location.line, location.line),
  });
}

bool is_inside_type(TSNode n, std::string_view type) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    if (ts_node_type(parent) == type)
      return true;

    parent = ts_node_parent(parent);
  }

  return false;
}

bool is_call_or_new_callee(TSNode n) {
  TSNode parent = ts_node_parent(n);

  if (ts_node_is_null(parent))
    return false;

  const std::string_view type = ts_node_type(parent);

  if (type == "call_expression")
    return ts_node_eq(child_by_field(parent, "function"), n);

  if (type == "new_expression")
    return ts_node_eq(child_by_field(parent, "constructor"), n);

  return false;
}

bool is_inside_class_heritage(TSNode n) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    if (ts_node_type(parent) == std::string_view("class_heritage"))
      return true;

    if (ts_node_type(parent) == std::string_view("class_declaration") ||
        ts_node_type(parent) == std::string_view("class") ||
        ts_node_type(parent) == std::string_view("method_definition") ||
        ts_node_type(parent) == std::string_view("function_declaration") ||
        ts_node_type(parent) == std::string_view("arrow_function"))
      return false;

    parent = ts_node_parent(parent);
  }

  return false;
}

bool is_jsx_tag_name(TSNode n) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    const std::string_view type = ts_node_type(parent);

    if (type == "jsx_opening_element" || type == "jsx_closing_element" ||
        type == "jsx_self_closing_element") {
      const TSNode name = child_by_field(parent, "name");

      return !ts_node_is_null(name) &&
             ts_node_start_byte(n) >= ts_node_start_byte(name) &&
             ts_node_end_byte(n) <= ts_node_end_byte(name);
    }

    if (type == "jsx_expression" || type == "statement_block" ||
        type == "program")
      return false;

    parent = ts_node_parent(parent);
  }

  return false;
}

bool is_inside_export_specifier(TSNode n) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    const std::string_view type = ts_node_type(parent);

    if (type == "export_clause" || type == "namespace_export")
      return true;

    if (type == "program" || type == "statement_block")
      return false;

    parent = ts_node_parent(parent);
  }

  return false;
}

bool is_assignment_target(TSNode n) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    const std::string_view type = ts_node_type(parent);

    if (type == "assignment_expression" ||
        type == "augmented_assignment_expression") {
      const TSNode left = child_by_field(parent, "left");

      return !ts_node_is_null(left) &&
             ts_node_start_byte(n) >= ts_node_start_byte(left) &&
             ts_node_end_byte(n) <= ts_node_end_byte(left);
    }

    if (type == "variable_declarator" || type == "formal_parameters" ||
        type == "statement_block" || type == "program")
      return false;

    parent = ts_node_parent(parent);
  }

  return false;
}

bool is_nested_member(TSNode n) {
  TSNode parent = ts_node_parent(n);

  if (ts_node_is_null(parent) ||
      ts_node_type(parent) != std::string_view("member_expression"))
    return false;

  return ts_node_eq(child_by_field(parent, "object"), n);
}

bool is_component_name(std::string_view name) {
  if (name.empty())
    return false;

  const unsigned char first = static_cast<unsigned char>(name.front());
  return first >= 'A' && first <= 'Z';
}

void append_jsx_refs(TSNode root, std::string_view source,
                     const LocalDefinitions &local_defs, SynResult &res) {
  walk_preorder(root, [&](TSNode n) {
    if (!ts_node_is_named(n))
      return true;

    const std::string_view type = ts_node_type(n);

    if (type != "jsx_opening_element" && type != "jsx_self_closing_element")
      return true;

    const TSNode name = child_by_field(n, "name");

    if (ts_node_is_null(name))
      return true;

    std::optional<std::string> target;

    if (ts_node_type(name) == std::string_view("identifier")) {
      std::string view = trimmed_text(name, source);

      if (is_component_name(view))
        target = std::move(view);
    } else if (ts_node_type(name) == std::string_view("member_expression")) {
      target = member_expression_text(name, source);
    }

    if (!target || target->empty())
      return true;

    const EdgeLocation location = edge_location(name);
    res.unresolved_refs.push_back({
        .src_local = nearest_local_definition(n, local_defs),
        .target = std::move(*target),
        .kind = EdgeKind::References,
        .location = location,
        .default_snippet =
            get_default_snippet(source, location.line, location.line),
    });

    return true;
  });
}

void append_reference_refs(
    TSNode root, std::string_view source, const LocalDefinitions &local_defs,
    const std::unordered_set<std::uint32_t> &binding_names, SynResult &res) {
  walk_preorder(root, [&](TSNode n) {
    if (!ts_node_is_named(n))
      return true;

    const std::string_view type = ts_node_type(n);
    const bool identifier = type == "identifier";
    const bool member = type == "member_expression";

    if (!identifier && !member)
      return true;

    if (is_inside_type(n, "import_statement") ||
        is_inside_type(n, "formal_parameters") ||
        is_inside_type(n, "catch_clause") || is_inside_export_specifier(n) ||
        is_inside_class_heritage(n) || is_jsx_tag_name(n) ||
        is_assignment_target(n))
      return true;

    if (identifier) {
      if (binding_names.contains(ts_node_start_byte(n)) ||
          is_inside_type(n, "member_expression") || is_call_or_new_callee(n))
        return true;
    } else {
      if (is_nested_member(n) || is_call_or_new_callee(n))
        return true;

      const TSNode object = child_by_field(n, "object");
      const TSNode property = child_by_field(n, "property");

      if (ts_node_is_null(object) || ts_node_is_null(property))
        return true;

      if (ts_node_type(property) == std::string_view("computed_property_name"))
        return true;

      const std::string_view object_type = ts_node_type(object);

      if (object_type == "call_expression" ||
          object_type == "subscript_expression")
        return true;
    }

    std::optional<std::string> target;

    if (member)
      target = member_expression_text(n, source);
    else
      target = trimmed_text(n, source);

    if (!target || target->empty())
      return true;

    const EdgeLocation location = edge_location(n);
    res.unresolved_refs.push_back({
        .src_local = nearest_local_definition(n, local_defs),
        .target = std::move(*target),
        .kind = EdgeKind::References,
        .location = location,
        .default_snippet =
            get_default_snippet(source, location.line, location.line),
    });

    return true;
  });
}

void append_local_edges(SynResult &res) {
  std::unordered_map<std::string, NodeId> definitions;

  for (NodeId i = 0; i < res.nodes.size(); ++i) {
    const Node &n = res.nodes[i];

    if (n.kind == NodeKind::Class || n.kind == NodeKind::Function ||
        n.kind == NodeKind::Method || n.kind == NodeKind::Variable)
      definitions.try_emplace(n.qualified_name, i);
  }

  for (NodeId i = 0; i < res.nodes.size(); ++i) {
    const Node &n = res.nodes[i];
    const auto dot = n.qualified_name.rfind('.');

    if (dot == std::string::npos)
      continue;

    auto parent = definitions.find(n.qualified_name.substr(0, dot));

    if (parent != definitions.end() && parent->second != i) {
      res.local_edges.push_back({
          .src_local = parent->second,
          .dst_local = i,
          .kind = EdgeKind::Contains,
      });
    }
  }
}

TSNode nearest_class_node(TSNode n) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    const std::string_view type = ts_node_type(parent);

    if (type == "class_declaration" || type == "class")
      return parent;

    parent = ts_node_parent(parent);
  }

  return {};
}

} // namespace

std::string JavaScriptTSExtractor::module_name(
    const std::filesystem::path &abs_path) const {
  auto rel = std::filesystem::relative(abs_path, repo_root());
  std::string s = rel.generic_string();

  if (s.ends_with(".jsx"))
    s.resize(s.size() - 4);
  else if (s.ends_with(".js"))
    s.resize(s.size() - 3);

  std::replace(s.begin(), s.end(), '/', '.');

  return s;
}

SynResult
JavaScriptTSExtractor::extract_syn(const std::filesystem::path &abs_path) {
  SynResult res;

  std::ifstream in(abs_path, std::ios::binary);

  if (!in)
    throw errors::extraction_error("cannot open " + abs_path.string());

  std::string source((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());

  thread_local TSParser *parser = [] {
    TSParser *p = ts_parser_new();
    ts_parser_set_language(p, tree_sitter_javascript());
    return p;
  }();

  res.tstree.reset(
      ts_parser_parse_string(parser, nullptr, source.c_str(),
                             static_cast<std::uint32_t>(source.size())));

  if (!res.tstree)
    throw errors::extraction_error("parse failed for " + abs_path.string());

  TSNode root = ts_tree_root_node(res.tstree.get());

  if (ts_node_has_error(root))
    throw errors::extraction_error("syntax errors in " + abs_path.string());

  const std::string module = module_name(abs_path);
  AssignedScopes assigned;
  LocalDefinitions local_defs;
  std::unordered_set<std::uint32_t> binding_names;

  walk_preorder(root, [&](TSNode n) {
    if (!ts_node_is_named(n))
      return true;

    const std::string_view type = ts_node_type(n);

    if (type == "class_declaration" || type == "class") {
      std::optional<std::string> name;
      TSNode name_node = child_by_field(n, "name");

      if (const AssignedScope *pending = find_assigned(assigned, n);
          pending && !pending->name.empty()) {
        name = pending->name;
      } else if (!ts_node_is_null(name_node)) {
        name = trimmed_text(name_node, source);
      }

      if (!name || name->empty())
        return true;

      const NodeId local = res.nodes.size();
      Node node = make_node(n, *name, NodeKind::Class, source,
                            scope_prefix(n, source, module, assigned));
      res.nodes.push_back(std::move(node));
      local_defs.emplace(ts_node_start_byte(n), local);

      if (!ts_node_is_null(name_node))
        binding_names.insert(ts_node_start_byte(name_node));

      append_inherit_refs(n, local, source, res);
    }

    else if (type == "function_declaration" ||
             type == "generator_function_declaration") {
      TSNode name_node = child_by_field(n, "name");

      if (ts_node_is_null(name_node))
        return true;

      std::string name = trimmed_text(name_node, source);

      if (name.empty())
        return true;

      const std::string prefix = scope_prefix(n, source, module, assigned);
      const NodeId local = res.nodes.size();
      Node node = make_node(n, name, NodeKind::Function, source, prefix);
      node.modifiers = function_modifiers(n, source);
      res.nodes.push_back(std::move(node));
      local_defs.emplace(ts_node_start_byte(n), local);
      binding_names.insert(ts_node_start_byte(name_node));

      append_parameter_nodes(n, qualify(prefix, name), source, res,
                             binding_names);
    }

    else if (type == "function_expression" || type == "generator_function" ||
             type == "arrow_function") {
      const AssignedScope *pending = find_assigned(assigned, n);
      TSNode own_name = child_by_field(n, "name");
      std::string name;
      NodeKind kind = NodeKind::Function;
      bool is_static = false;
      bool is_async = false;
      Visibility visibility = Visibility::Unknown;

      if (pending) {
        name = pending->name;
        kind = pending->kind;
        is_static = pending->is_static;
        is_async = pending->is_async;
        visibility = pending->visibility;
      } else if (!ts_node_is_null(own_name)) {
        name = trimmed_text(own_name, source);
      }

      if (name.empty())
        return true;

      const std::string prefix = scope_prefix(n, source, module, assigned);
      const NodeId local = res.nodes.size();
      Node node = make_node(n, name, kind, source, prefix);
      node.modifiers = function_modifiers(n, source);
      node.modifiers.is_static = node.modifiers.is_static || is_static;
      node.modifiers.is_async = node.modifiers.is_async || is_async;
      if (visibility != Visibility::Unknown)
        node.visibility = visibility;
      res.nodes.push_back(std::move(node));
      local_defs.emplace(ts_node_start_byte(n), local);

      if (!ts_node_is_null(own_name))
        binding_names.insert(ts_node_start_byte(own_name));

      append_parameter_nodes(n, qualify(prefix, name), source, res,
                             binding_names);
    }

    else if (type == "method_definition") {
      TSNode name_node = child_by_field(n, "name");

      if (ts_node_is_null(name_node))
        return true;

      const std::string_view name_type = ts_node_type(name_node);

      if (name_type == "computed_property_name")
        return true;

      const std::string name = trimmed_text(name_node, source);

      if (name.empty())
        return true;

      const TSNode parent = ts_node_parent(n);
      bool has_named_container = false;

      if (!ts_node_is_null(parent)) {
        const std::string_view parent_type = ts_node_type(parent);

        if (parent_type == "class_body") {
          const TSNode class_node = ts_node_parent(parent);
          has_named_container =
              !ts_node_is_null(class_node) &&
              !scope_ancestor_name(class_node, source, assigned).empty();
        } else if (parent_type == "object") {
          has_named_container = find_assigned(assigned, parent) != nullptr;
        }
      }

      if (!has_named_container)
        return true;

      const std::string prefix = scope_prefix(n, source, module, assigned);
      Node node = make_node(n, name, NodeKind::Method, source, prefix);
      node.modifiers = method_modifiers(n);
      const NodeId local = res.nodes.size();
      res.nodes.push_back(std::move(node));
      local_defs.emplace(ts_node_start_byte(n), local);
      binding_names.insert(ts_node_start_byte(name_node));

      append_parameter_nodes(n, qualify(prefix, name), source, res,
                             binding_names);
    }

    else if (type == "field_definition") {
      TSNode property = child_by_field(n, "property");

      if (ts_node_is_null(property))
        return true;

      const std::string_view prop_type = ts_node_type(property);

      if (prop_type == "computed_property_name")
        return true;

      const std::string name = trimmed_text(property, source);
      const TSNode value = child_by_field(n, "value");
      const TSNode parent = ts_node_parent(n);

      if (!ts_node_is_null(parent) &&
          ts_node_type(parent) == std::string_view("class_body")) {
        const TSNode class_node = ts_node_parent(parent);

        if (ts_node_is_null(class_node) ||
            scope_ancestor_name(class_node, source, assigned).empty())
          return true;
      }

      if (!ts_node_is_null(value)) {
        const std::string_view value_type = ts_node_type(value);

        if (value_type == "arrow_function" ||
            value_type == "function_expression" ||
            value_type == "generator_function") {
          AssignedScope pending{
              .name = name,
              .kind = NodeKind::Method,
              .is_static = has_direct_token(n, "static"),
              .is_async = has_direct_token(n, "async") ||
                          has_direct_token(value, "async"),
              .visibility = name.starts_with('#') ? Visibility::Private
                                                  : Visibility::Unknown,
          };
          assigned.insert_or_assign(ts_node_start_byte(value),
                                    std::move(pending));
          return true;
        }
      }

      const std::string prefix = scope_prefix(n, source, module, assigned);
      Node node = make_node(n, name, NodeKind::Variable, source, prefix);
      node.modifiers.is_static = has_direct_token(n, "static");
      const NodeId local = res.nodes.size();
      res.nodes.push_back(std::move(node));
      binding_names.insert(ts_node_start_byte(property));

      bool is_call = false;
      if (auto target = expression_target(value, source, is_call)) {
        const NodeId scope = nearest_local_definition(n, local_defs);
        res.bindings.push_back({
            .scope_local = scope == local ? kInvalidNodeId : scope,
            .node_local = local,
            .name = name,
            .target = std::move(*target),
            .is_call = is_call,
            .location = edge_location(value),
            .default_snippet = get_default_snippet(
                source, node_start_line(value), node_start_line(value)),
        });
      }
    }

    else if (type == "variable_declarator") {
      TSNode target = child_by_field(n, "name");
      TSNode value = child_by_field(n, "value");

      if (ts_node_is_null(target))
        return true;

      std::vector<TSNode> names;
      collect_pattern_names(target, source, names);

      for (TSNode name_node : names)
        binding_names.insert(ts_node_start_byte(name_node));

      const bool simple =
          ts_node_type(target) == std::string_view("identifier");
      const std::string_view value_type =
          ts_node_is_null(value) ? std::string_view{} : ts_node_type(value);

      if (simple && !ts_node_is_null(value) &&
          (value_type == "arrow_function" ||
           value_type == "function_expression" ||
           value_type == "generator_function")) {
        const std::string name = trimmed_text(target, source);
        AssignedScope pending{
            .name = name,
            .kind = NodeKind::Function,
            .is_async = has_direct_token(value, "async"),
        };
        assigned.insert_or_assign(ts_node_start_byte(value),
                                  std::move(pending));
        return true;
      }

      if (simple && !ts_node_is_null(value) && value_type == "class") {
        const std::string name = trimmed_text(target, source);
        AssignedScope pending{
            .name = name,
            .kind = NodeKind::Class,
        };
        assigned.insert_or_assign(ts_node_start_byte(value),
                                  std::move(pending));
        return true;
      }

      if (simple && !ts_node_is_null(value) && value_type == "object") {
        const std::string name = trimmed_text(target, source);
        AssignedScope pending{
            .name = name,
            .kind = NodeKind::Variable,
        };
        assigned.insert_or_assign(ts_node_start_byte(value),
                                  std::move(pending));
      }

      const std::string prefix = scope_prefix(n, source, module, assigned);
      NodeId created = kInvalidNodeId;

      for (TSNode name_node : names) {
        const std::string name = trimmed_text(name_node, source);
        Node node = make_node(n, name, NodeKind::Variable, source, prefix);
        const NodeId local = res.nodes.size();
        res.nodes.push_back(std::move(node));

        if (created == kInvalidNodeId)
          created = local;
      }

      if (simple && created != kInvalidNodeId && !ts_node_is_null(value)) {
        bool is_call = false;

        if (auto target_expr = expression_target(value, source, is_call)) {
          const NodeId scope = nearest_local_definition(n, local_defs);
          res.bindings.push_back({
              .scope_local = scope,
              .node_local = created,
              .name = trimmed_text(target, source),
              .target = std::move(*target_expr),
              .is_call = is_call,
              .location = edge_location(value),
              .default_snippet = get_default_snippet(
                  source, node_start_line(value), node_start_line(value)),
          });
        }
      }
    }

    else if (type == "pair") {
      const TSNode key = child_by_field(n, "key");
      const TSNode value = child_by_field(n, "value");

      if (ts_node_is_null(key) || ts_node_is_null(value))
        return true;

      if (std::string_view(ts_node_type(key)) != "property_identifier")
        return true;

      const std::string_view value_type = ts_node_type(value);

      if (value_type != "arrow_function" &&
          value_type != "function_expression" &&
          value_type != "generator_function")
        return true;

      const TSNode object = ts_node_parent(n);

      if (ts_node_is_null(object) ||
          ts_node_type(object) != std::string_view("object"))
        return true;

      if (!find_assigned(assigned, object))
        return true;

      AssignedScope pending{
          .name = trimmed_text(key, source),
          .kind = NodeKind::Method,
          .is_async = has_direct_token(value, "async"),
      };
      assigned.insert_or_assign(ts_node_start_byte(value), std::move(pending));
    }

    else if (type == "assignment_expression") {
      const TSNode left = child_by_field(n, "left");
      const TSNode right = child_by_field(n, "right");

      if (ts_node_is_null(left) || ts_node_is_null(right) ||
          ts_node_type(left) != std::string_view("member_expression"))
        return true;

      const TSNode object = child_by_field(left, "object");
      const TSNode property = child_by_field(left, "property");

      if (ts_node_is_null(object) || ts_node_is_null(property) ||
          ts_node_type(object) != std::string_view("this") ||
          ts_node_type(property) != std::string_view("property_identifier"))
        return true;

      TSNode class_node = nearest_class_node(n);

      if (ts_node_is_null(class_node))
        return true;

      const auto it = local_defs.find(ts_node_start_byte(class_node));

      if (it == local_defs.end())
        return true;

      bool is_call = false;
      auto target = expression_target(right, source, is_call);

      if (!target)
        return true;

      const EdgeLocation location = edge_location(right);
      res.bindings.push_back({
          .scope_local = it->second,
          .node_local = kInvalidNodeId,
          .name = trimmed_text(property, source),
          .target = std::move(*target),
          .is_call = is_call,
          .location = location,
          .default_snippet =
              get_default_snippet(source, location.line, location.line),
      });
    }

    else if (type == "import_statement" || type == "export_statement") {
      append_import_facts(n, source, res);
    }

    else if (type == "call_expression" || type == "new_expression") {
      append_call_ref(n, source, local_defs, res);
    }

    else if (type == "catch_clause") {
      const TSNode parameter = child_by_field(n, "parameter");

      if (!ts_node_is_null(parameter))
        mark_tree_identifiers(parameter, binding_names);
    }

    return true;
  });

  append_jsx_refs(root, source, local_defs, res);
  append_reference_refs(root, source, local_defs, binding_names, res);
  append_local_edges(res);

  return res;
}

} // namespace qdcg::core::lang::ts
