#include "core/lang/ts/cursor.hpp"

namespace qdcg::core::lang::ts {

bool Cursor::goto_next_preorder() {
  if (ts_tree_cursor_goto_first_child(&cursor))
    return true;

  while (true) {
    if (ts_tree_cursor_goto_next_sibling(&cursor))
      return true;

    if (!ts_tree_cursor_goto_parent(&cursor))
      return false;
  }
}

std::string_view Cursor::current_type() const {
  TSNode n = current_node();
  return ts_node_type(n);
}

std::string_view Cursor::current_field_name() const {
  const char *name = ts_tree_cursor_current_field_name(&cursor);
  return name ? std::string_view(name) : std::string_view{};
}

namespace {

bool type_equals(TSNode node, std::string_view type) {
  return ts_node_type(node) == type;
}

} // namespace

void walk_preorder(TSNode root, std::function<bool(TSNode)> &&visit) {
  Cursor c(root);
  do {
    if (!visit(c.current_node()))
      return;
  } while (c.goto_next_preorder());
}

TSNode find_first_of_type(TSNode root, std::string_view type) {
  TSNode result = {};

  walk_preorder(root, [&](TSNode n) {
    if (ts_node_is_named(n) && type_equals(n, type)) {
      result = n;
      return false;
    }

    return true;
  });

  return result;
}

std::vector<TSNode> find_all_of_type(TSNode root, std::string_view type) {
  std::vector<TSNode> out;

  walk_preorder(root, [&](TSNode n) {
    if (ts_node_is_named(n) && type_equals(n, type))
      out.push_back(n);

    return true;
  });

  return out;
}

TSNode child_by_field(TSNode node, std::string_view field) {
  return ts_node_child_by_field_name(node, field.data(),
                                     static_cast<std::uint32_t>(field.size()));
}

std::string_view node_text(TSNode node, std::string_view source) {
  std::uint32_t start = ts_node_start_byte(node);
  std::uint32_t end = ts_node_end_byte(node);

  if (end > source.size())
    return {};

  return source.substr(start, end - start);
}

std::uint64_t node_start_line(TSNode node) {
  return static_cast<std::uint64_t>(ts_node_start_point(node).row) + 1;
}

std::uint64_t node_end_line(TSNode node) {
  return static_cast<std::uint64_t>(ts_node_end_point(node).row) + 1;
}

EdgeLocation edge_location(TSNode node) {
  const TSPoint point = ts_node_start_point(node);
  return {
      .line = static_cast<std::uint64_t>(point.row) + 1,
      .column = static_cast<std::uint64_t>(point.column),
  };
}

} // namespace qdcg::core::lang::ts
