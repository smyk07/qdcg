from __future__ import annotations

from typing import Any


class FilterError(ValueError):
    """Raised when an output filter expression is invalid or cannot be applied."""


def _skip_ws(expr: str, pos: int) -> int:
    while pos < len(expr) and expr[pos].isspace():
        pos += 1
    return pos


def _parse_identifier(expr: str, pos: int) -> tuple[str, int]:
    if pos >= len(expr) or not (expr[pos].isalpha() or expr[pos] == "_"):
        raise FilterError(f"expected field name at position {pos + 1}")

    start = pos
    pos += 1
    while pos < len(expr) and (expr[pos].isalnum() or expr[pos] == "_"):
        pos += 1

    return expr[start:pos], pos


def parse_filter(expr: str) -> list[tuple[str, Any]]:
    steps: list[tuple[str, Any]] = []
    pos = 0
    n = len(expr)

    while pos < n:
        pos = _skip_ws(expr, pos)
        if pos >= n:
            break

        char = expr[pos]

        if char == ".":
            pos = _skip_ws(expr, pos + 1)
            if pos >= n:
                raise FilterError("expected field name after '.'")
            continue
        elif char == "[":
            if not expr.startswith("[]", pos):
                raise FilterError(
                    f"only empty '[]' array access is supported at position {pos + 1}"
                )
            steps.append(("each", None))
            pos += 2
        elif char == "{":
            pos += 1
            fields: list[str] = []

            while True:
                pos = _skip_ws(expr, pos)
                if pos < n and expr[pos] == "}":
                    pos += 1
                    break

                name, pos = _parse_identifier(expr, pos)
                fields.append(name)
                pos = _skip_ws(expr, pos)

                if pos < n and expr[pos] == ",":
                    pos += 1
                    continue
                if pos < n and expr[pos] == "}":
                    pos += 1
                    break

                raise FilterError(
                    f"expected ',' or '}}' in projection at position {pos + 1}"
                )

            if not fields:
                raise FilterError("empty filter projection")
            steps.append(("project", tuple(fields)))
        else:
            name, pos = _parse_identifier(expr, pos)
            steps.append(("field", name))

    if not steps:
        raise FilterError("empty filter expression")

    return steps


def _format_path(parts: list[str]) -> str:
    return ".".join(parts) if parts else "<root>"


def _evaluate(
    value: Any,
    steps: list[tuple[str, Any]],
    index: int,
    path: list[str],
) -> Any:
    pos = index

    while pos < len(steps):
        kind, data = steps[pos]

        if kind == "field":
            if not isinstance(value, dict):
                raise FilterError(
                    f"cannot select field '{data}' from non-object at {_format_path(path)}"
                )
            if data not in value:
                raise FilterError(
                    f"filter field not found: {_format_path(path + [data])}"
                )
            value = value[data]
            path.append(data)
            pos += 1
        elif kind == "each":
            if not isinstance(value, list):
                raise FilterError(
                    f"filter '[]' expects an array at {_format_path(path)}"
                )
            return [
                _evaluate(item, steps, pos + 1, path + ["[]"])
                for item in value
            ]
        else:  # project
            if not isinstance(value, dict):
                raise FilterError(
                    f"filter projection expects an object at {_format_path(path)}"
                )
            value = {field: value[field] for field in data if field in value}
            pos += 1

    return value


def apply_filter(response: dict[str, Any], expression: str) -> dict[str, Any]:
    if response.get("status") is not True:
        return response

    if "results" not in response:
        raise FilterError("response contains no results to filter")

    steps = parse_filter(expression)
    filtered = _evaluate(response["results"], steps, 0, [])
    result = dict(response)
    result["results"] = filtered
    return result
