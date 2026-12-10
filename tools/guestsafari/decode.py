#!/usr/bin/env python3
"""Recover bounded Safari diagnostic JSON from raw stderr or ikernel write traces."""
import argparse
import json
import re
import sys

FRAME = re.compile(r"iDroidSafariPart (\d+) (\d+) (\d+)/(\d+) (.*)")


def decode(lines):
    pending = {}
    completed = set()
    found = False
    for number, line in enumerate(lines, 1):
        match = FRAME.search(line.rstrip("\r\n"))
        if not match:
            continue
        found = True
        pid, message, part, count = map(int, match.group(1, 2, 3, 4))
        payload = match.group(5)
        # bsd.cpp renders the write's final newline as a period in its trace.
        prefix = line[:match.start()]
        if "write fd " in prefix or "writev fd " in prefix:
            if not payload.endswith("."):
                raise ValueError(f"line{number}: truncated diagnostic frame")
            payload = payload[:-1]
        if not 1 <= part <= count <= 32 or len(payload.encode("utf-8")) > 128:
            raise ValueError(f"line{number}: invalid diagnostic frame bounds")
        key = (pid, message)
        if key in completed:
            continue  # A raw stderr line and its kernel trace can both be present.
        total, parts = pending.setdefault(key, (count, {}))
        if total != count or (part in parts and parts[part] != payload):
            raise ValueError(f"line{number}: conflicting diagnostic frames")
        parts[part] = payload
        if len(pending) > 128:
            raise ValueError("too many incomplete diagnostic messages")
        if len(parts) != count:
            continue
        raw = "".join(parts[index] for index in range(1, count + 1))
        if len(raw.encode("utf-8")) > 4096:
            raise ValueError("diagnostic message exceeds4096bytes")
        event = json.loads(raw)
        if not isinstance(event, dict) or not isinstance(event.get("event"), str):
            raise ValueError("invalid diagnostic event schema")
        yield {"guestPid": pid, "message": message, **event}
        del pending[key]
        completed.add(key)
        if len(completed) > 4096:
            raise ValueError("too many diagnostic messages for a bounded capture")
    if not found:
        raise ValueError("no framed diagnostics; old truncated writes cannot be recovered")
    if pending:
        raise ValueError(f"{len(pending)} incomplete diagnostic messages")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", nargs="?", default="-")
    args = parser.parse_args()
    stream = sys.stdin if args.log == "-" else open(args.log, encoding="utf-8", errors="strict")
    try:
        for event in decode(stream):
            print(json.dumps(event, sort_keys=True, ensure_ascii=True))
    except (ValueError, UnicodeError) as error:
        print(f"Safari diagnostic decode failed: {error}", file=sys.stderr)
        return 1
    finally:
        if stream is not sys.stdin:
            stream.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
