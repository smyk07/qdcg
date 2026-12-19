from __future__ import annotations

from typing import Any


class FilterError(ValueError):
    """Raised when an output filter expression is invalid or cannot be applied."""


class _Parser:
    def __init__(self, expr: str):
        self.expr = expr
        self.pos = 0
        self.length = len(expr)

    def skip_ws(self) -> None:
        while self.pos < self.length and self.expr[self.pos].isspace():
            self.pos += 1

    def parse_identifier(self) -> str:
        self.skip_ws()
        if self.pos >= self.length or not (
            self.expr[self.pos].isalpha() or self.expr[self.pos] == "_"
        ):
            raise FilterError(f"expected field name at position {self.pos + 1}")

        start = self.pos
        self.pos += 1
        while self.pos < self.length and (
            self.expr[self.pos].isalnum() or self.expr[self.pos] == "_"
        ):
            self.pos += 1

        return self.expr[start : self.pos]

    def parse_steps(self, stop_chars: set[str]) -> list[tuple[str, Any]]:
        steps: list[tuple[str, Any]] = []

        while self.pos < self.length:
            self.skip_ws()
            if self.pos >= self.length or self.expr[self.pos] in stop_chars:
                break

            char = self.expr[self.pos]

            if char == ".":
                self.pos += 1
                self.skip_ws()
                if self.pos >= self.length or self.expr[self.pos] in stop_chars:
                    raise FilterError("expected field name after '.'")
                continue

            if char == "[":
                if self.expr.startswith("[]", self.pos):
                    steps.append(("each", None))
                    self.pos += 2
                    continue

                next_char = self.expr[self.pos + 1] if self.pos + 1 < self.length else ""
                if next_char.isdigit() or next_char in "+-":
                    raise FilterError(
                        f"only empty '[]' array access is supported at position {self.pos + 1}"
                    )

                self.pos += 1
                inner = self.parse_steps({"]"})
                self.skip_ws()
                if self.pos >= self.length or self.expr[self.pos] != "]":
                    raise FilterError("unclosed '[' in filter expression")
                self.pos += 1
                if not inner:
                    raise FilterError("empty bracket expression in filter")
                steps.extend(inner)
                continue

            if char == "{":
                steps.append(self.parse_projection())
                continue

            name = self.parse_identifier()
            steps.append(("field", name))

        return steps

    def parse_projection(self) -> tuple[str, Any]:
        self.pos += 1  # consume '{'
        entries: list[tuple[str, str, list[tuple[str, Any]] | None]] = []

        while True:
            self.skip_ws()
            if self.pos >= self.length:
                raise FilterError("unclosed '{' in filter projection")
            if self.expr[self.pos] == "}":
                self.pos += 1
                break

            name = self.parse_identifier()
            self.skip_ws()

            if self.pos < self.length and self.expr[self.pos] == ":":
                self.pos += 1
                self.skip_ws()
                if self.pos >= self.length or self.expr[self.pos] == "}":
                    raise FilterError(f"expected expression after '{name}:'")
                sub_steps = self.parse_steps({",", "}"})
                if not sub_steps:
                    raise FilterError(f"expected expression after '{name}:'")
                entries.append(("keyed", name, sub_steps))
            else:
                entries.append(("shorthand", name, None))

            self.skip_ws()
            if self.pos >= self.length:
                raise FilterError("unclosed '{' in filter projection")
            if self.expr[self.pos] == ",":
                self.pos += 1
                continue
            if self.expr[self.pos] == "}":
                self.pos += 1
                break

            raise FilterError(
                f"expected ',' or '}}' in projection at position {self.pos + 1}"
            )

        if not entries:
            raise FilterError("empty filter projection")

        return ("project", tuple(entries))


def parse_filter(expr: str) -> list[tuple[str, Any]]:
    parser = _Parser(expr)
    steps = parser.parse_steps(set())
    parser.skip_ws()
    if parser.pos != parser.length:
        raise FilterError(f"unexpected character at position {parser.pos + 1}")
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
                if isinstance(value, list):
                    if not path:
                        raise FilterError(
                            "results is an array; use [] at the root, "
                            "e.g. [].{file,references}"
                        )
                    raise FilterError(
                        f"cannot select field '{data}' from array at "
                        f"{_format_path(path)}; use [] to traverse arrays"
                    )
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
                if isinstance(value, list) and not path:
                    raise FilterError(
                        "results is an array; use [] at the root, "
                        "e.g. [].{file,references}"
                    )
                if isinstance(value, list):
                    raise FilterError(
                        f"filter projection expects an object at "
                        f"{_format_path(path)}; use [] to traverse arrays"
                    )
                raise FilterError(
                    f"filter projection expects an object at {_format_path(path)}"
                )
            projected: dict[str, Any] = {}
            for entry_kind, name, sub_steps in data:
                if entry_kind == "shorthand":
                    if name in value:
                        projected[name] = value[name]
                else:
                    projected[name] = _evaluate(value, sub_steps, 0, path)
            value = projected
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
