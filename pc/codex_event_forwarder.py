#!/usr/bin/env python3
"""Best-effort Codex notify/hook forwarder for the VFD bridge."""

from __future__ import annotations

import argparse
import json
import os
import sys
import urllib.request


DEFAULT_BASE_URL = "http://127.0.0.1:8765"


def post_json(endpoint: str, payload: dict) -> None:
    base_url = os.environ.get("CODEX_SIGNAL_URL", DEFAULT_BASE_URL).rstrip("/")
    timeout = float(os.environ.get("CODEX_FORWARD_TIMEOUT", "1"))
    request = urllib.request.Request(
        f"{base_url}{endpoint}",
        data=json.dumps(payload).encode("utf-8"),
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    urllib.request.urlopen(request, timeout=timeout)


def forward_notify(args: argparse.Namespace) -> None:
    if args.payload is None:
        raise ValueError("notify payload argument is missing")
    payload = json.loads(args.payload)
    endpoint = os.environ.get("CODEX_NOTIFY_ENDPOINT", "/codex")
    post_json(endpoint, payload)


def forward_hook(args: argparse.Namespace) -> None:
    payload = json.load(sys.stdin)
    if args.event_name:
        payload["codex_port_event"] = args.event_name
    elif "codex_port_event" not in payload:
        payload["codex_port_event"] = payload.get("hook_event_name")
    endpoint = os.environ.get("CODEX_HOOK_ENDPOINT", "/codex-hook")
    post_json(endpoint, payload)


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Forward Codex notify/hook events to a local HTTP listener."
    )
    subparsers = parser.add_subparsers(dest="mode", required=True)

    notify = subparsers.add_parser("notify")
    notify.add_argument("payload", nargs="?")
    notify.set_defaults(func=forward_notify)

    hook = subparsers.add_parser("hook")
    hook.add_argument("event_name", nargs="?")
    hook.set_defaults(func=forward_hook)

    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv or sys.argv[1:])
    try:
        args.func(args)
    except Exception:
        return 0
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
