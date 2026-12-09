#!/usr/bin/env python3
"""Extract one plugin's JSON from a merged plugin-info file, applying the common section."""
import argparse
import json
import sys
from pathlib import Path


def main(argv=None) -> int:
    #print(f"CWD at: {str(Path.cwd())}")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", required=True, type=Path, help="merged JSON file")
    parser.add_argument("--plugin", required=True, help="plugin name to extract")
    parser.add_argument("--output", required=True, type=Path, help="output file path")
    args = parser.parse_args(argv)

    print(f"Extracting plugin '{args.plugin}' from {args.input} to {args.output}")

    try:
        merged = json.loads(args.input.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as e:
        print(f"error: cannot read {args.input}: {e}", file=sys.stderr)
        return 1

    common = merged.get("common", {})
    matches = [p for p in merged.get("plugins", []) if p.get("name") == args.plugin]

    if not matches:
        print(f"error: plugin '{args.plugin}' not found in {args.input}", file=sys.stderr)
        return 1
    if len(matches) > 1:
        print(f"error: plugin '{args.plugin}' is defined more than once in {args.input}",
              file=sys.stderr)
        return 1

    plugin = dict(matches[0])

    # version.core <- common.core (creates "version" if missing)
    if "core" in common:
        version = dict(plugin.get("version", {}))
        version["core"] = common["core"]
        plugin["version"] = version

    # dependencies <- common + plugin, deduplicated, common first
    deps = list(dict.fromkeys(common.get("dependencies", []) + plugin.get("dependencies", [])))
    if deps:
        plugin["dependencies"] = deps

    text = json.dumps(plugin, indent=4, ensure_ascii=False) + "\n"

    # Don't touch the file if nothing changed, so downstream targets don't rebuild
    try:
        if args.output.read_text(encoding="utf-8") == text:
            return 0
    except OSError:
        pass

    args.output.parent.mkdir(parents=True, exist_ok=True)
    with open(args.output, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())