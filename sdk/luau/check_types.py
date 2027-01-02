#!/usr/bin/env python3
"""Verify VISE Luau SDK type definitions (`vise.d.luau` & `vise_stdlib.d.luau`).

Zero external dependencies (Python 3.11+ stdlib only).

Checks performed with `--check`:
  1. Verifies every `vise.*` runtime export in `plugins/luau/src/plugin.cpp`
     (including `vise.state`, `vise.hotreload.*`, and `vise.services.*`) is
     declared in `sdk/luau/vise.d.luau` with zero missing or stale entries.
  2. Verifies every module listed in `ViseStdlibModules` in
     `sdk/luau/vise_stdlib.d.luau` exists under `scripts/lib/<name>.luau` and
     that every top-level `function <Mod>.<fn>(...)` export in that module is
     declared in its corresponding `*Module` type block.

Optional helper:
  `--emit-service-stub <service_name> [--methods a,b,c] [--version 1.0.0]`
  prints a ready-to-paste Luau provider + typed consumer stub using
  `vise.services` and `vise.hotreload.preserve`.

Usage:
  python3 sdk/luau/check_types.py --check
  python3 sdk/luau/check_types.py --check --json
  python3 sdk/luau/check_types.py --emit-service-stub economy --methods get_balance,transfer
"""

from __future__ import annotations

import argparse
import importlib.util
import json
import pathlib
import re
import sys
from typing import Any


SDK_LUAU_DIR = pathlib.Path(__file__).resolve().parent
REPO_ROOT = SDK_LUAU_DIR.parent.parent
DEFAULT_PLUGIN_CPP = REPO_ROOT / "plugins" / "luau" / "src" / "plugin.cpp"
DEFAULT_VISE_D_LUAU = SDK_LUAU_DIR / "vise.d.luau"
DEFAULT_STDLIB_D_LUAU = SDK_LUAU_DIR / "vise_stdlib.d.luau"
DEFAULT_LIB_DIR = REPO_ROOT / "scripts" / "lib"
DEFAULT_SYNC_SCRIPT = REPO_ROOT / "scripts" / "sync-luau-stubs.py"

TYPE_BLOCK_RE = re.compile(r"^type\s+([A-Za-z_][A-Za-z0-9_]*)\s*=\s*\{\s*$")
FIELD_RE = re.compile(r"^\s+([A-Za-z_][A-Za-z0-9_]*)\s*:\s*(.+)$")
MOD_FUNC_RE = re.compile(r"^function\s+([A-Za-z_][A-Za-z0-9_]*)\.([A-Za-z_][A-Za-z0-9_]*)\s*\(")
RETURN_MOD_RE = re.compile(r"^return\s+([A-Za-z_][A-Za-z0-9_]*)\s*$")


def _parse_type_blocks(text: str) -> dict[str, dict[str, str]]:
    blocks: dict[str, dict[str, str]] = {}
    lines = text.splitlines()
    i = 0
    while i < len(lines):
        m = TYPE_BLOCK_RE.match(lines[i])
        i += 1
        if not m:
            continue
        tname = m.group(1)
        fields: dict[str, str] = {}
        depth = 1
        while i < len(lines) and depth > 0:
            raw = lines[i].split("--", 1)[0]
            if depth == 1:
                fm = FIELD_RE.match(raw)
                if fm:
                    fields[fm.group(1)] = fm.group(2).rstrip(",").strip()
            depth += raw.count("{") - raw.count("}")
            i += 1
        blocks[tname] = fields
    return blocks


def _extract_module_exports(luau_text: str) -> set[str]:
    mod_var: str | None = None
    for line in reversed(luau_text.splitlines()):
        rm = RETURN_MOD_RE.match(line.strip())
        if rm:
            mod_var = rm.group(1)
            break
    if mod_var is None:
        return set()
    exports: set[str] = set()
    for line in luau_text.splitlines():
        fm = MOD_FUNC_RE.match(line)
        if fm and fm.group(1) == mod_var and not fm.group(2).startswith("_"):
            exports.add(fm.group(2))
    return exports


def check_runtime_and_stdlib(
    *,
    plugin_cpp: pathlib.Path,
    vise_d_luau: pathlib.Path,
    stdlib_d_luau: pathlib.Path,
    lib_dir: pathlib.Path,
) -> dict[str, Any]:
    errors: list[str] = []

    # 1. Runtime vise.* parity via scripts/sync-luau-stubs.py parser when available.
    runtime_count = 0
    stub_count = 0
    if DEFAULT_SYNC_SCRIPT.is_file():
        spec = importlib.util.spec_from_file_location("vise_sync_luau_stubs", DEFAULT_SYNC_SCRIPT)
        assert spec is not None and spec.loader is not None
        mod = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = mod
        spec.loader.exec_module(mod)

        exports = mod.extract_plugin_exports(plugin_cpp.read_text(encoding="utf-8"))
        stub = mod.extract_luau_stub(vise_d_luau.read_text(encoding="utf-8"))
        runtime_paths = exports.all_vise_paths()
        stub_paths = stub.all_vise_paths()
        runtime_count = len(runtime_paths)
        stub_count = len(stub_paths)
        for path in sorted(runtime_paths - stub_paths):
            errors.append(f"vise.d.luau missing runtime export `{path}`")
        for path in sorted(stub_paths - runtime_paths):
            errors.append(f"vise.d.luau has stale export `{path}` not in plugin.cpp")

    # Verify non-namespace mutable state table is declared in ViseApi.
    vise_blocks = _parse_type_blocks(vise_d_luau.read_text(encoding="utf-8"))
    vise_api = vise_blocks.get("ViseApi", {})
    if "state" not in vise_api:
        errors.append("vise.d.luau ViseApi is missing `state: { [string]: any }`")
    if "hotreload" not in vise_api:
        errors.append("vise.d.luau ViseApi is missing `hotreload: ViseHotReloadApi`")
    if "services" not in vise_api:
        errors.append("vise.d.luau ViseApi is missing `services: ViseServicesApi`")

    # 2. Stdlib module parity (`sdk/luau/vise_stdlib.d.luau` vs `scripts/lib/*.luau`).
    stdlib_blocks = _parse_type_blocks(stdlib_d_luau.read_text(encoding="utf-8"))
    registry = stdlib_blocks.get("ViseStdlibModules", {})
    if not registry:
        errors.append("vise_stdlib.d.luau is missing `ViseStdlibModules` registry block")

    modules_checked = 0
    functions_checked = 0
    for mod_name, type_name in sorted(registry.items()):
        modules_checked += 1
        mod_file = lib_dir / f"{mod_name}.luau"
        if not mod_file.is_file():
            errors.append(f"ViseStdlibModules references missing file `{mod_file.name}`")
            continue
        declared_fields = stdlib_blocks.get(type_name)
        if declared_fields is None:
            errors.append(f"ViseStdlibModules.{mod_name} references undefined type `{type_name}`")
            continue
        exported_fns = _extract_module_exports(mod_file.read_text(encoding="utf-8"))
        functions_checked += len(exported_fns)
        for fn in sorted(exported_fns - set(declared_fields.keys())):
            errors.append(
                f"vise_stdlib.d.luau `{type_name}` is missing exported function `{mod_name}.{fn}`"
            )

    return {
        "ok": len(errors) == 0,
        "runtime_exports": runtime_count,
        "stub_exports": stub_count,
        "stdlib_modules_checked": modules_checked,
        "stdlib_functions_checked": functions_checked,
        "errors": errors,
    }


def emit_service_stub(service_name: str, version: str, methods: list[str]) -> str:
    safe_type = "".join(part.capitalize() for part in re.split(r"[^A-Za-z0-9]+", service_name) if part) + "Service"
    lines = [
        f"-- Typed VISE service contract for `{service_name}` (v{version})",
        f"export type {safe_type} = {{",
    ]
    for method in methods:
        lines.append(f"    {method}: (...any) -> ...any,")
    lines += [
        "}",
        "",
        "-- Provider side (auto-cleaned on unload, seamlessly handed off on hot-reload):",
        f'local state = vise.hotreload.preserve("{service_name}.state", function() return {{}} end)',
        f'vise.services.register("{service_name}", "{version}", {{',
    ]
    for method in methods:
        lines.append(f"    {method} = function(...)")
        lines.append("        -- implement method using `state`")
        lines.append("    end,")
    lines += [
        "})",
        "",
        "-- Consumer side (works regardless of script load order and refreshes on provider reload):",
        f'vise.services.on_ready("{service_name}", function(api: {safe_type}, info: ViseServiceInfo)',
        f'    vise.log("{service_name} ready v" .. info.version .. " from " .. info.provider)',
        "end)",
    ]
    return "\n".join(lines) + "\n"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Verify VISE Luau SDK type definitions.")
    parser.add_argument("--check", action="store_true", help="Run runtime and stdlib type audits.")
    parser.add_argument("--json", action="store_true", help="Print machine-readable JSON output.")
    parser.add_argument("--emit-service-stub", type=str, default=None, help="Emit typed service template.")
    parser.add_argument("--version", type=str, default="1.0.0", help="Service version for --emit-service-stub.")
    parser.add_argument("--methods", type=str, default="ping", help="Comma-separated method names for --emit-service-stub.")
    parser.add_argument("--plugin-cpp", type=pathlib.Path, default=DEFAULT_PLUGIN_CPP)
    parser.add_argument("--vise-d-luau", type=pathlib.Path, default=DEFAULT_VISE_D_LUAU)
    parser.add_argument("--stdlib-d-luau", type=pathlib.Path, default=DEFAULT_STDLIB_D_LUAU)
    parser.add_argument("--lib-dir", type=pathlib.Path, default=DEFAULT_LIB_DIR)
    args = parser.parse_args(argv)

    if args.emit_service_stub is not None:
        methods = [m.strip() for m in args.methods.split(",") if m.strip()]
        sys.stdout.write(emit_service_stub(args.emit_service_stub, args.version, methods))
        return 0

    report = check_runtime_and_stdlib(
        plugin_cpp=args.plugin_cpp,
        vise_d_luau=args.vise_d_luau,
        stdlib_d_luau=args.stdlib_d_luau,
        lib_dir=args.lib_dir,
    )
    if args.json:
        print(json.dumps(report, indent=2))
    elif report["ok"]:
        print(
            f"OK: {report['runtime_exports']} vise.* exports and "
            f"{report['stdlib_modules_checked']} stdlib modules "
            f"({report['stdlib_functions_checked']} functions) verified"
        )
    else:
        for err in report["errors"]:
            print(f"[ERROR] {err}", file=sys.stderr)
        print(f"FAIL: {len(report['errors'])} error(s)", file=sys.stderr)
    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
