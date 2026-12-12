import argparse
import json
import os
import shutil
import sys
from pathlib import Path

from .ipc import IPC


def default_worker_path() -> Path:
    configured = os.environ.get("QDCG_WORKER")
    if configured:
        return Path(configured)

    name = "qdcg-worker.exe" if os.name == "nt" else "qdcg-worker"

    bundled = Path(__file__).resolve().parent / "bin" / name
    if bundled.exists():
        return bundled

    found = shutil.which(name)
    if found:
        return Path(found)

    root = Path(__file__).resolve().parents[2]
    return root / "build" / "bin" / name


def add_worker_options(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--repo",
        type=Path,
        default=Path("."),
        help="project root; worker files live in <repo>/.qdcg (default: .)",
    )

    parser.add_argument(
        "--worker-bin",
        type=Path,
        default=default_worker_path(),
        help="path to qdcg-worker",
    )

    parser.add_argument(
        "--idle-timeout",
        type=int,
        default=300,
        help="worker idle timeout in seconds (default: 300)",
    )

    parser.add_argument(
        "--start-timeout",
        type=float,
        default=5.0,
        help="seconds to wait for a new worker (default: 5.0)",
    )

    parser.add_argument(
        "--request-timeout",
        type=float,
        default=30.0,
        help="seconds to wait for a response (default: 30.0)",
    )


def run_worker_op(args: argparse.Namespace) -> int:
    ipc = IPC(
        worker_bin=args.worker_bin,
        project_dir=args.repo,
        idle_timeout=args.idle_timeout,
        start_timeout=args.start_timeout,
        request_timeout=args.request_timeout,
    )

    params = {}
    if args.command == "query":
        params = {
            "qop": args.qop,
            "symbol": args.symbol,
            "context": args.context,
        }

    try:
        response = ipc.request(args.command, **params)
    except Exception as exc:  # noqa: BLE001 - CLI prints a single error
        print(f"qdcg: {exc}", file=sys.stderr)
        return 1

    # simple json dump for now
    print(json.dumps(response, indent=2))

    return 0 if response.get("status") else 1


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="qdcg",
        description="Queryable Directed Code Graph: Interface for Agents and Users",
    )

    subparsers = parser.add_subparsers(
        dest="command",
        required=True,
    )

    # index sub-command
    index_parser = subparsers.add_parser(
        "index",
        help="temporary help, pls update me",
        description="temporary desc, pls update me",
    )
    add_worker_options(index_parser)
    index_parser.set_defaults(func=run_worker_op)

    # query sub-command
    query_parser = subparsers.add_parser(
        "query",
        help="temporary help, pls update me",
        description="temporary desc, pls update me",
    )

    query_parser.add_argument(
        "qop",
        type=str,
        help="temporary help, pls update me",
    )

    query_parser.add_argument(
        "symbol",
        type=str,
        help="temporary help, pls update me",
    )

    query_parser.add_argument(
        "-c",
        "--context",
        type=int,
        default=0,
        help="temporary help, pls update me",
    )

    add_worker_options(query_parser)
    query_parser.set_defaults(func=run_worker_op)

    # worker related sub-commands
    worker_ping_parser = subparsers.add_parser(
        "ping",
        help="temporary help, pls update me",
        description="temporary desc, pls update me",
    )
    add_worker_options(worker_ping_parser)
    worker_ping_parser.set_defaults(func=run_worker_op)

    worker_status_parser = subparsers.add_parser(
        "status",
        help="temporary help, pls update me",
        description="temporary desc, pls update me",
    )
    add_worker_options(worker_status_parser)
    worker_status_parser.set_defaults(func=run_worker_op)

    worker_shutdown_parser = subparsers.add_parser(
        "shutdown",
        help="temporary help, pls update me",
        description="temporary desc, pls update me",
    )
    add_worker_options(worker_shutdown_parser)
    worker_shutdown_parser.set_defaults(func=run_worker_op)

    args = parser.parse_args(argv)

    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
