from __future__ import annotations

import io
import json
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest.mock import patch

from qdcg.cli import install_skill, main, skill_source_path
from qdcg.filtering import FilterError, apply_filter

ROOT = Path(__file__).resolve().parents[1]


class InstallSkillTest(unittest.TestCase):
    def test_install_skill_copies_bundled_skill(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            repo = Path(temp_dir)
            result = install_skill(repo)
            destination = repo / ".agents" / "skills" / "qdcg" / "SKILL.md"

            self.assertEqual(result, 0)
            self.assertTrue(destination.is_file())
            self.assertEqual(
                destination.read_text(encoding="utf-8"),
                skill_source_path().read_text(encoding="utf-8"),
            )

    def test_install_skill_cli_flag(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            repo = Path(temp_dir)
            output = io.StringIO()
            with redirect_stdout(output):
                result = main(["--install-skill", "--repo", str(repo)])

            destination = repo / ".agents" / "skills" / "qdcg" / "SKILL.md"
            self.assertEqual(result, 0)
            self.assertTrue(destination.is_file())
            self.assertIn(str(destination), output.getvalue())

    def test_install_skill_overwrites_existing_file(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            repo = Path(temp_dir)
            destination = repo / ".agents" / "skills" / "qdcg" / "SKILL.md"
            destination.parent.mkdir(parents=True)
            destination.write_text("old skill", encoding="utf-8")

            result = install_skill(repo)

            self.assertEqual(result, 0)
            self.assertNotEqual(
                destination.read_text(encoding="utf-8"), "old skill"
            )
            self.assertTrue(destination.read_text(encoding="utf-8").startswith("---\n"))


class OutputFilterTest(unittest.TestCase):
    def response(self, results):
        return {
            "format_version": 1,
            "id": 42,
            "status": True,
            "results": results,
        }

    def test_array_projection(self) -> None:
        response = self.response(
            [
                {
                    "file": "pkg/mod.py",
                    "name": "func",
                    "line": 10,
                    "end_line": 20,
                    "qualified_name": "pkg.mod.func",
                }
            ]
        )

        filtered = apply_filter(response, "[].{file,line,qualified_name}")

        self.assertEqual(filtered["id"], 42)
        self.assertEqual(filtered["status"], True)
        self.assertEqual(
            filtered["results"],
            [{"file": "pkg/mod.py", "line": 10, "qualified_name": "pkg.mod.func"}],
        )
        self.assertIn("end_line", response["results"][0])

    def test_nodes_and_edges_filters(self) -> None:
        results = {
            "nodes": [
                {
                    "id": 0,
                    "file": "pkg/mod.py",
                    "line": 10,
                    "end_line": 20,
                    "qualified_name": "pkg.mod.func",
                    "depth": 0,
                }
            ],
            "edges": [
                {"src": 1, "dst": 0, "kind": "calls", "line": 42, "column": 8}
            ],
        }
        response = self.response(results)

        node_names = apply_filter(response, "nodes[].qualified_name")
        self.assertEqual(node_names["results"], ["pkg.mod.func"])

        edge_fields = apply_filter(response, "edges[].{src,dst,kind,line}")
        self.assertEqual(
            edge_fields["results"],
            [{"src": 1, "dst": 0, "kind": "calls", "line": 42}],
        )

        both = apply_filter(response, "{nodes,edges}")
        self.assertEqual(both["results"], results)

    def test_nested_keyed_projections(self) -> None:
        response = self.response(
            {
                "nodes": [
                    {
                        "file": "a.py",
                        "line": 10,
                        "end_line": 20,
                        "qualified_name": "a.func",
                        "depth": 0,
                    }
                ],
                "edges": [
                    {"src": 1, "dst": 0, "kind": "calls", "line": 42, "column": 8}
                ],
            }
        )

        filtered = apply_filter(
            response,
            "{nodes: nodes[].{file,line,qualified_name,depth}, "
            "edges: edges[].{src,dst,kind,line}}",
        )
        self.assertEqual(
            filtered["results"],
            {
                "nodes": [
                    {
                        "file": "a.py",
                        "line": 10,
                        "qualified_name": "a.func",
                        "depth": 0,
                    }
                ],
                "edges": [{"src": 1, "dst": 0, "kind": "calls", "line": 42}],
            },
        )

        bracketed = apply_filter(
            response,
            "{nodes: [nodes[].{qualified_name}], edges: [edges[].{src,dst}]}",
        )
        self.assertEqual(
            bracketed["results"],
            {
                "nodes": [{"qualified_name": "a.func"}],
                "edges": [{"src": 1, "dst": 0}],
            },
        )

    def test_find_refs_array_root_projection(self) -> None:
        response = self.response(
            [
                {
                    "file": "a.py",
                    "references": [
                        {"line": 10, "kind": "calls", "snippet": "foo()"},
                        {"line": 12, "kind": "references", "snippet": "foo"},
                    ],
                }
            ]
        )

        filtered = apply_filter(
            response,
            "[].{file,references: [references[].{line,kind,snippet}]}",
        )

        self.assertEqual(
            filtered["results"],
            [
                {
                    "file": "a.py",
                    "references": [
                        {"line": 10, "kind": "calls", "snippet": "foo()"},
                        {"line": 12, "kind": "references", "snippet": "foo"},
                    ],
                }
            ],
        )

    def test_array_root_field_selector_hint(self) -> None:
        response = self.response(
            [{"file": "a.py", "references": [{"line": 10, "kind": "calls"}]}]
        )

        with self.assertRaisesRegex(
            FilterError, "results is an array; use \[\] at the root"
        ):
            apply_filter(response, "references[].{line,kind}")

        with self.assertRaisesRegex(FilterError, "use \[\] to traverse arrays"):
            apply_filter(response, "[].references.{line}")

    def test_nested_file_summary_projection(self) -> None:
        response = self.response(
            {
                "file": "a.py",
                "line_count": 50,
                "imports": [{"file": "b.py", "import_lines": [1, 2]}],
                "symbols": [
                    {
                        "name": "func",
                        "qualified_name": "a.func",
                        "line": 10,
                        "end_line": 20,
                    }
                ],
            }
        )

        filtered = apply_filter(
            response,
            "{file, "
            "imports: [imports[].{file,import_lines}], "
            "symbols: [symbols[].{name,qualified_name,line,end_line}]}",
        )
        self.assertEqual(
            filtered["results"],
            {
                "file": "a.py",
                "imports": [{"file": "b.py", "import_lines": [1, 2]}],
                "symbols": [
                    {
                        "name": "func",
                        "qualified_name": "a.func",
                        "line": 10,
                        "end_line": 20,
                    }
                ],
            },
        )

    def test_projection_omits_missing_fields(self) -> None:
        response = self.response(
            [{"qualified_name": "pkg.func", "call_sites": [{"line": 3}]}]
        )

        filtered = apply_filter(response, "[].{qualified_name,missing}")

        self.assertEqual(filtered["results"], [{"qualified_name": "pkg.func"}])

    def test_missing_path_and_invalid_syntax_raise(self) -> None:
        response = self.response({"nodes": []})

        with self.assertRaisesRegex(FilterError, "filter field not found"):
            apply_filter(response, "missing")
        with self.assertRaisesRegex(FilterError, "array access"):
            apply_filter(response, "nodes[0]")
        with self.assertRaisesRegex(FilterError, "empty filter"):
            apply_filter(response, "")

    def test_error_response_bypasses_filter(self) -> None:
        response = {"format_version": 1, "id": 1, "status": False, "error": "boom"}
        self.assertEqual(apply_filter(response, "nodes["), response)

    def test_cli_query_filter_and_error_handling(self) -> None:
        response = self.response({"nodes": [{"qualified_name": "pkg.func"}]})

        class FakeIPC:
            def __init__(self, *args, **kwargs):
                pass

            def request(self, op, **params):
                return response

        output = io.StringIO()
        with patch("qdcg.cli.IPC", FakeIPC), redirect_stdout(output):
            result = main(
                [
                    "query",
                    "find_symbols",
                    "^func$",
                    "--filter",
                    "nodes[].qualified_name",
                    "--worker-bin",
                    "/nonexistent",
                ]
            )
        self.assertEqual(result, 0)
        self.assertEqual(len(output.getvalue().splitlines()), 1)
        self.assertEqual(
            json.loads(output.getvalue())["results"], ["pkg.func"]
        )

        error = io.StringIO()
        with patch("qdcg.cli.IPC", FakeIPC), redirect_stderr(error):
            result = main(
                [
                    "query",
                    "find_symbols",
                    "^func$",
                    "--filter",
                    "nodes[0]",
                    "--worker-bin",
                    "/nonexistent",
                ]
            )
        self.assertEqual(result, 1)
        self.assertIn("invalid filter", error.getvalue())


if __name__ == "__main__":
    unittest.main()
