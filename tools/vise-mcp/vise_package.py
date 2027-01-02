#!/usr/bin/env python3
"""VISE 1.4.0 offline package validation, conflict checking, vise.log diagnostics,
and mod scaffolding helpers (zero external dependencies, Python 3.10+).

Mirrors the exact C++ contracts in:
  - core/include/vise/mod_package.hpp (vise.mod.v1, 512 MiB / 512 scripts caps)
  - core/src/modshop_tables.cpp (vise.modshop.v1 / compact version: 1)
  - plugins/vise-vfs/src/package_labels.hpp (packages/<id>/labels/<lang>.json)
  - plugins/vise-vfs/src/vfs_index.hpp (Layer 1 overrides/ precedence & conflict rules)
"""

from __future__ import annotations

import json
import math
import os
import pathlib
import re
import shutil
from datetime import datetime, timezone
from typing import Any, Optional

# ---------------------------------------------------------------------------
# 1.4.0 Limits & Constants (mirrors C++ headers)
# ---------------------------------------------------------------------------

MOD_PACKAGE_SCHEMA = "vise.mod.v1"
MOD_PACKAGE_MANIFEST_FILENAME = "vise.mod.json"
MOD_PACKAGE_MAX_MANIFEST_BYTES = 64 * 1024
MOD_PACKAGE_MAX_ID_BYTES = 64
MOD_PACKAGE_MAX_REL_PATH_BYTES = 512
MOD_PACKAGE_MAX_MODSHOP_FILES = 64
MOD_PACKAGE_MAX_LOAD_ORDER = 1_000_000
MOD_PACKAGE_MIN_LOAD_ORDER = -1_000_000

# Two-tier package caps (core/include/vise/mod_package.hpp, raised in 1.4.0).
MOD_PACKAGE_MAX_FILES = 2048
MOD_PACKAGE_MAX_BYTES = 512 * 1024 * 1024  # 512 MiB
MOD_PACKAGE_MAX_SCAN_ENTRIES = 8192
MOD_PACKAGE_MAX_ASSET_FILES = 4096
MOD_PACKAGE_MAX_ASSET_BYTES = 2 * 1024 * 1024 * 1024  # 2 GiB
MOD_PACKAGE_MAX_ASSET_SCAN_ENTRIES = 16384

# Luau 1.4.0 script caps (plugins/luau/src/luau_config.hpp).
LUAU_DEFAULT_MAX_SCRIPTS = 64
LUAU_MAX_SCRIPTS_CAP = 512

ASSET_SUBSYSTEM_DIRS = frozenset(
    {
        "stream",
        "textures",
        "patches",
        "overrides",
        "ranges",
        "tables",
        "entries",
        "labels",
    }
)

RESERVED_PACKAGE_IDS = frozenset({"lib", "examples", ".data", ".disabled"})
RESERVED_BRIDGE_STEMS = frozenset({"vise-menu", "vise-luau", "vise-vfs", "vise-mnk"})
WINDOWS_RESERVED_NAMES = frozenset(
    {
        "con",
        "prn",
        "aux",
        "nul",
        *(f"com{i}" for i in range(1, 10)),
        *(f"lpt{i}" for i in range(1, 10)),
    }
)

# .modshop.json limits (core/include/vise/modshop_tables.hpp & core/src/modshop_tables.cpp).
MODSHOP_SCHEMA = "vise.modshop.v1"
MODSHOP_MAX_BYTES = 64 * 1024
MODSHOP_MAX_DEPTH = 8
MODSHOP_MAX_TABS = 32
MODSHOP_MAX_ITEMS = 64
MODSHOP_MAX_PARTS = 64
MODSHOP_MAX_MODELS_PER_PART = 32
MODSHOP_MAX_PRICE = 100_000_000

# labels/<language>.json limits (plugins/vise-vfs/src/package_labels.hpp).
LABELS_MAX_FILE_BYTES = 1024 * 1024
LABELS_MAX_FILES_PER_PACKAGE = 64
LABELS_MAX_LANGUAGE_NAME_BYTES = 32
LABELS_MAX_KEY_BYTES = 128
LABELS_MAX_VALUE_BYTES = 511
LABELS_GAMEUI_MAX_BYTES = 255
LABELS_MAX_MERGED = 4096
STANDARD_GTA_LANGUAGES = frozenset(
    {
        "american",
        "french",
        "german",
        "italian",
        "spanish",
        "portuguese",
        "polish",
        "russian",
        "korean",
        "chinese",
        "japanese",
        "mexican",
        "chinesesimp",
    }
)

# Layer 1 VFS overrides limits (plugins/vise-vfs/src/vfs_index.hpp).
VFS_MAX_LOCAL_PATH_BYTES = 250
VFS_LAYER1_SKIP_ROOT_DIRS = frozenset(
    {
        "stream",
        "modshop",
        "textures",
        "patches",
        "ranges",
        "tables",
        "entries",
        "labels",
        ".vise_cache",
    }
)

SCAFFOLD_TEMPLATES = ("luau-package", "vfs-labels", "modshop-vehicle")
VALID_LOG_LEVELS = ("trace", "debug", "info", "warn", "error")
_LOG_LEVEL_RANK = {"trace": 0, "debug": 1, "info": 2, "warn": 3, "error": 4}

_REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
_HEX8_RE = re.compile(r"^0[xX]([0-9A-Fa-f]{8})$")
_HEX_U32_RE = re.compile(r"^0[xX]([0-9A-Fa-f]{1,8})$")
_HEX_U64_RE = re.compile(r"^0[xX]([0-9A-Fa-f]{1,16})$")
_PACKAGE_ID_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$")
_SCAFFOLD_ID_RE = re.compile(r"^[a-z0-9][a-z0-9_-]{0,63}$")
_LANG_STEM_RE = re.compile(r"^[a-z0-9][a-z0-9_-]{0,31}$")


# ---------------------------------------------------------------------------
# Hashing & Strict JSON Parsing Utilities
# ---------------------------------------------------------------------------


def joaat32_lower(text: str) -> int:
    """Standard GTA/RAGE lowercased JOAAT32 hash (matches package_labels.hpp & modshop)."""
    h = 0
    for b in text.encode("utf-8"):
        if 65 <= b <= 90:  # ASCII 'A'..'Z'
            b += 32
        h = (h + b) & 0xFFFFFFFF
        h = (h + ((h << 10) & 0xFFFFFFFF)) & 0xFFFFFFFF
        h ^= h >> 6
    h = (h + ((h << 3) & 0xFFFFFFFF)) & 0xFFFFFFFF
    h ^= h >> 11
    h = (h + ((h << 15) & 0xFFFFFFFF)) & 0xFFFFFFFF
    return h


def format_hex32(value: int) -> str:
    return f"0x{value & 0xFFFFFFFF:08x}"


def _is_reparse_or_symlink(path: pathlib.Path) -> bool:
    try:
        if path.is_symlink():
            return True
    except OSError:
        return False
    if os.name == "nt":
        try:
            st = os.lstat(path)
            # FILE_ATTRIBUTE_REPARSE_POINT = 0x0400
            attrs = getattr(st, "st_file_attributes", 0)
            if attrs & 0x0400:
                return True
        except FileNotFoundError:
            return False
        except OSError:
            return False
    return False


def _json_max_depth(obj: Any, depth: int = 0) -> int:
    if isinstance(obj, dict):
        if not obj:
            return depth + 1
        return max(_json_max_depth(v, depth + 1) for v in obj.values())
    if isinstance(obj, list):
        if not obj:
            return depth + 1
        return max(_json_max_depth(v, depth + 1) for v in obj)
    return depth


def _loads_strict_json(
    raw: bytes,
    *,
    allow_bom: bool = False,
    max_depth: Optional[int] = None,
    reject_proto: bool = False,
) -> tuple[Any, Optional[str]]:
    """Parse UTF-8 JSON strictly, rejecting duplicate keys, NaN/Inf, and optional BOM/depth."""
    if raw.startswith(b"\xef\xbb\xbf"):
        if not allow_bom:
            return None, "UTF-8 BOM is not allowed"
        raw = raw[3:]
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError as exc:
        return None, f"invalid UTF-8: {exc}"

    dup_error: list[str] = []

    def _pairs_hook(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
        out: dict[str, Any] = {}
        for k, v in pairs:
            if "\x00" in k:
                dup_error.append(f"object key contains NUL byte: {k!r}")
            if reject_proto and k == "__proto__":
                dup_error.append("forbidden object key '__proto__'")
            if k in out:
                dup_error.append(f"duplicate object key '{k}'")
            out[k] = v
        return out

    def _bad_constant(tok: str) -> Any:
        raise ValueError(f"non-standard JSON constant {tok!r} is not allowed")

    try:
        parsed = json.loads(
            text,
            object_pairs_hook=_pairs_hook,
            parse_constant=_bad_constant,
        )
    except (json.JSONDecodeError, ValueError) as exc:
        return None, f"malformed JSON: {exc}"

    if dup_error:
        return None, dup_error[0]

    if max_depth is not None and _json_max_depth(parsed) > max_depth:
        return None, f"JSON nesting depth exceeds maximum of {max_depth}"

    return parsed, None


def _is_strict_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _is_strict_number(value: Any) -> bool:
    if isinstance(value, bool):
        return False
    if isinstance(value, int):
        return True
    if isinstance(value, float):
        return math.isfinite(value)
    return False


# ---------------------------------------------------------------------------
# Path & ID Validators (mirrors mod_package.hpp)
# ---------------------------------------------------------------------------


def validate_package_id(pkg_id: str) -> Optional[str]:
    """Return error string if invalid, else None (mirrors valid_package_id)."""
    if not pkg_id:
        return "id is empty"
    if len(pkg_id.encode("utf-8")) > MOD_PACKAGE_MAX_ID_BYTES:
        return f"id is longer than {MOD_PACKAGE_MAX_ID_BYTES} bytes"
    if not _PACKAGE_ID_RE.fullmatch(pkg_id):
        return (
            "id must start with an ASCII letter or digit and contain only "
            "ASCII letters, digits, '.', '_', and '-'"
        )
    lower = pkg_id.lower()
    if lower in RESERVED_PACKAGE_IDS:
        return f"id '{pkg_id}' is reserved"
    if pkg_id.endswith("."):
        return "id must not end with '.'"
    if ".." in pkg_id:
        return "id must not contain '..'"
    stem = lower.split(".", 1)[0]
    if stem in WINDOWS_RESERVED_NAMES:
        return f"id '{pkg_id}' is a Windows reserved device name"
    return None


def validate_relative_file(rel: str, extension: str) -> Optional[str]:
    """Return error string if invalid relative package path, else None."""
    if not rel:
        return "path is empty"
    if len(rel.encode("utf-8")) > MOD_PACKAGE_MAX_REL_PATH_BYTES:
        return f"path is longer than {MOD_PACKAGE_MAX_REL_PATH_BYTES} bytes"
    if rel.startswith("/"):
        return "path must be relative"
    if "\\" in rel:
        return "path must use '/' separators"
    if "\x00" in rel:
        return "path contains a NUL byte"
    if len(rel) >= 2 and rel[0].isascii() and rel[0].isalnum() and rel[1] == ":":
        return "path must not contain a drive letter"
    if rel.endswith("/"):
        return "path must name a file"
    for comp in rel.split("/"):
        if not comp:
            return "path contains an empty component"
        if comp in (".", ".."):
            return "path must not contain '.' or '..' components"
    if not rel.lower().endswith(extension.lower()) or len(rel) <= len(extension):
        return f"path must end with '{extension}'"
    return None


def is_bridge_plugin_name(rel_or_name: str) -> bool:
    filename = rel_or_name.rsplit("/", 1)[-1]
    dot = filename.rfind(".")
    if dot < 0:
        return False
    ext = filename[dot:].lower()
    if ext not in (".asi", ".so"):
        return False
    stem = filename[:dot].lower()
    if ext == ".so":
        if not stem.startswith("lib"):
            return False
        stem = stem[3:]
    return stem in RESERVED_BRIDGE_STEMS


def _path_is_within(child: pathlib.Path, root: pathlib.Path) -> bool:
    try:
        c_res = child.resolve()
        r_res = root.resolve()
        c_res.relative_to(r_res)
        return c_res != r_res
    except (OSError, ValueError):
        return False


# ---------------------------------------------------------------------------
# .modshop.json Validator (mirrors core/src/modshop_tables.cpp)
# ---------------------------------------------------------------------------


def _parse_modshop_u32(val: Any) -> Optional[int]:
    if _is_strict_int(val):
        if 1 <= val <= 0xFFFFFFFF:
            return int(val)
        return None
    if isinstance(val, str):
        if not val or len(val) > 128:
            return None
        m = _HEX_U32_RE.fullmatch(val)
        if m:
            parsed = int(m.group(1), 16)
            return parsed if parsed != 0 else None
        h = joaat32_lower(val)
        return h if h != 0 else None
    return None


def validate_modshop_json(
    raw: bytes,
    *,
    source_name: str = "<memory>",
    fallback_id: str = "",
) -> dict[str, Any]:
    """Validate declarative .modshop.json bytes against core/src/modshop_tables.cpp."""
    errors: list[str] = []
    warnings: list[str] = []
    result: dict[str, Any] = {
        "ok": False,
        "source": source_name,
        "size_bytes": len(raw),
        "id": None,
        "schema": None,
        "load_order": 0,
        "tabs_count": 0,
        "items_count": 0,
        "parts_count": 0,
        "labels_count": 0,
        "item_hashes": [],
        "part_hashes": [],
        "errors": errors,
        "warnings": warnings,
    }

    if len(raw) > MODSHOP_MAX_BYTES:
        errors.append(
            f"file size {len(raw)} bytes exceeds {MODSHOP_MAX_BYTES} byte (64 KiB) cap"
        )
        return result

    data, parse_err = _loads_strict_json(
        raw,
        allow_bom=False,
        max_depth=MODSHOP_MAX_DEPTH,
        reject_proto=True,
    )
    if parse_err is not None:
        errors.append(parse_err)
        return result
    if not isinstance(data, dict):
        errors.append("modshop root must be a JSON object")
        return result

    has_schema = False
    has_version = False
    if "schema" in data:
        if data["schema"] != MODSHOP_SCHEMA:
            errors.append(f"unsupported schema (expected '{MODSHOP_SCHEMA}')")
        else:
            has_schema = True
            result["schema"] = MODSHOP_SCHEMA
    if "version" in data:
        if not _is_strict_int(data["version"]) or data["version"] != 1:
            errors.append("unsupported version (expected integer 1)")
        else:
            has_version = True
            if result["schema"] is None:
                result["schema"] = "version:1"
    if not has_schema and not has_version:
        errors.append(f"missing 'schema' ('{MODSHOP_SCHEMA}') or 'version' (1)")

    # id
    if "id" in data:
        raw_id = data["id"]
        if not isinstance(raw_id, str):
            errors.append("'id' must be a string")
        else:
            id_err = validate_package_id(raw_id)
            if id_err:
                errors.append(f"invalid modshop id: {id_err}")
            else:
                result["id"] = raw_id
    elif fallback_id:
        result["id"] = fallback_id
    elif has_version:
        result["id"] = "modshop"
    else:
        errors.append("missing required 'id'")

    # load_order
    if "load_order" in data:
        lo = data["load_order"]
        if not _is_strict_int(lo) or lo < MOD_PACKAGE_MIN_LOAD_ORDER or lo > MOD_PACKAGE_MAX_LOAD_ORDER:
            errors.append("load_order must be an integer in -1000000..1000000")
        else:
            result["load_order"] = lo

    # shop
    if "shop" in data and _parse_modshop_u32(data["shop"]) is None:
        errors.append("invalid 'shop' identifier")

    # tab (string or object)
    if "tab" in data:
        tab = data["tab"]
        if isinstance(tab, str):
            if not tab or len(tab.encode("utf-8")) > 64:
                errors.append("'tab' string must be 1..64 bytes")
        elif isinstance(tab, dict):
            if "id" in tab and _parse_modshop_u32(tab["id"]) is None:
                errors.append("invalid tab.id")
            if "parent" in tab and _parse_modshop_u32(tab["parent"]) is None:
                errors.append("invalid tab.parent")
            if "label" in tab:
                lbl = tab["label"]
                if not isinstance(lbl, str) or not lbl or len(lbl.encode("utf-8")) > 64:
                    errors.append("tab.label must be a 1..64 byte string")
        else:
            errors.append("'tab' must be a string or object")

    # tabs[]
    declared_tabs: set[str] = set()
    if "tabs" in data:
        tabs = data["tabs"]
        if not isinstance(tabs, list):
            errors.append("'tabs' must be an array")
        else:
            if len(tabs) > MODSHOP_MAX_TABS:
                errors.append(f"too many tabs ({len(tabs)}, max {MODSHOP_MAX_TABS})")
            for idx, t in enumerate(tabs):
                if not isinstance(t, dict):
                    errors.append(f"tabs[{idx}] must be an object")
                    continue
                tid = t.get("id")
                if not isinstance(tid, str) or not tid or len(tid.encode("utf-8")) > 64:
                    errors.append(f"tabs[{idx}].id must be a 1..64 byte string")
                elif tid in declared_tabs:
                    errors.append(f"duplicate tab id '{tid}'")
                else:
                    declared_tabs.add(tid)
                if "label" in t:
                    lbl = t["label"]
                    if not isinstance(lbl, str) or not lbl or len(lbl.encode("utf-8")) > 64:
                        errors.append(f"tabs[{idx}].label must be a 1..64 byte string")
                for field in ("shop", "list", "parent"):
                    if field in t and _parse_modshop_u32(t[field]) is None:
                        errors.append(f"invalid tabs[{idx}].{field}")
            result["tabs_count"] = len(tabs)

    # labels[]
    if "labels" in data:
        labels = data["labels"]
        if not isinstance(labels, list):
            errors.append("'labels' must be an array")
        else:
            for idx, entry in enumerate(labels):
                if not isinstance(entry, dict):
                    errors.append(f"labels[{idx}] must be an object")
                    continue
                lid = entry.get("id")
                ltxt = entry.get("text")
                if (
                    not isinstance(lid, str)
                    or not lid
                    or not isinstance(ltxt, str)
                    or not ltxt
                    or len(ltxt.encode("utf-8")) > LABELS_MAX_VALUE_BYTES
                ):
                    errors.append(
                        f"labels[{idx}] requires non-empty string 'id' and 'text' (<= {LABELS_MAX_VALUE_BYTES} bytes)"
                    )
            result["labels_count"] = len(labels)

    # models[]
    if "models" in data:
        models = data["models"]
        if not isinstance(models, list):
            errors.append("'models' must be an array")
        else:
            for idx, m in enumerate(models):
                if isinstance(m, str):
                    if not m:
                        errors.append(f"models[{idx}] is empty")
                elif _is_strict_int(m):
                    if m <= 0:
                        errors.append(f"models[{idx}] must be a positive integer")
                else:
                    errors.append(f"models[{idx}] must be a string or positive integer")

    # categories_with_glass / categories_without_glass
    for cat_key in ("categories_with_glass", "categories_without_glass"):
        if cat_key in data:
            arr = data[cat_key]
            if not isinstance(arr, list):
                errors.append(f"'{cat_key}' must be an array")
            else:
                for idx, val in enumerate(arr):
                    if _parse_modshop_u32(val) is None:
                        errors.append(f"invalid hash in {cat_key}[{idx}]")

    # items[] (optional 1..64)
    seen_items: set[int] = set()
    item_hashes_out: list[dict[str, Any]] = []
    has_valid_items = False
    if "items" in data:
        items = data["items"]
        if not isinstance(items, list) or not items:
            errors.append("'items' must be a non-empty array")
        else:
            if len(items) > MODSHOP_MAX_ITEMS:
                errors.append(f"'items' exceeds cap of {MODSHOP_MAX_ITEMS} entries ({len(items)})")
            for idx, it in enumerate(items):
                if not isinstance(it, dict):
                    errors.append(f"items[{idx}] must be an object")
                    continue
                item_h = _parse_modshop_u32(it.get("item"))
                copy_h = _parse_modshop_u32(it.get("copy"))
                if item_h is None:
                    errors.append(f"items[{idx}].item must be a name or non-zero u32 hash")
                if copy_h is None:
                    errors.append(f"items[{idx}].copy must be a name or non-zero u32 hash")
                prices_h = None
                if "prices" in it:
                    prices_h = _parse_modshop_u32(it["prices"])
                    if prices_h is None:
                        errors.append(f"invalid items[{idx}].prices")
                if "kit" in it and _parse_modshop_u32(it["kit"]) is None:
                    errors.append(f"invalid items[{idx}].kit")
                if "price" in it:
                    pr = it["price"]
                    if not _is_strict_int(pr) or pr < 0 or pr > MODSHOP_MAX_PRICE:
                        errors.append(
                            f"items[{idx}].price must be an integer in 0..{MODSHOP_MAX_PRICE}"
                        )
                if item_h is not None:
                    if copy_h is not None and item_h == copy_h:
                        errors.append(f"items[{idx}].item must differ from its copy template")
                    if prices_h is not None and item_h == prices_h:
                        errors.append(f"items[{idx}].item must differ from its prices template")
                    if item_h in seen_items:
                        errors.append(
                            f"duplicate item hash {format_hex32(item_h)} inside manifest (items[{idx}])"
                        )
                    else:
                        seen_items.add(item_h)
                        item_hashes_out.append(
                            {
                                "key": str(it.get("item")),
                                "hash": format_hex32(item_h),
                                "kind": "item",
                            }
                        )
            result["items_count"] = len(items)
            has_valid_items = len(items) > 0

    # parts[] (1..64; optional only when items[] is present)
    part_hashes_out: list[dict[str, Any]] = []
    if "parts" not in data:
        if not has_valid_items:
            errors.append("missing required 'parts' array (or non-empty 'items' array)")
    else:
        parts = data["parts"]
        if not isinstance(parts, list):
            errors.append("'parts' must be an array")
        elif not parts:
            errors.append("'parts' array must not be empty")
        else:
            if len(parts) > MODSHOP_MAX_PARTS:
                errors.append(f"'parts' exceeds cap of {MODSHOP_MAX_PARTS} entries ({len(parts)})")
            seen_id_grade: set[tuple[str, str]] = set()
            seen_metal_ids: set[int] = set()
            for idx, p in enumerate(parts):
                if not isinstance(p, dict):
                    errors.append(f"parts[{idx}] must be an object")
                    continue
                part_id = ""
                part_grade = ""
                if "id" in p:
                    if not isinstance(p["id"], str) or not p["id"] or len(p["id"].encode("utf-8")) > 64:
                        errors.append(f"parts[{idx}].id must be a 1..64 byte string")
                    else:
                        part_id = p["id"]
                if "grade" in p:
                    if not isinstance(p["grade"], str) or not p["grade"] or len(p["grade"].encode("utf-8")) > 64:
                        errors.append(f"parts[{idx}].grade must be a 1..64 byte string")
                    else:
                        part_grade = p["grade"]
                if "tab" in p:
                    ptab = p["tab"]
                    if not isinstance(ptab, str) or not ptab:
                        errors.append(f"parts[{idx}].tab must be a non-empty string")
                    elif declared_tabs and ptab not in declared_tabs:
                        errors.append(
                            f"parts[{idx}].tab '{ptab}' does not match any declared tab"
                        )
                if "label" in p:
                    plbl = p["label"]
                    if not isinstance(plbl, str) or len(plbl.encode("utf-8")) > 255:
                        errors.append(f"parts[{idx}].label must be a string <= 255 bytes")

                part_item_h: Optional[int] = None
                if "item" in p:
                    part_item_h = _parse_modshop_u32(p["item"])
                    if part_item_h is None:
                        errors.append(f"invalid parts[{idx}].item")
                    elif not part_id and isinstance(p["item"], str):
                        part_id = p["item"]
                elif "template_item" in p:
                    part_item_h = _parse_modshop_u32(p["template_item"])
                    if part_item_h is None:
                        errors.append(f"invalid parts[{idx}].template_item")

                part_h: Optional[int] = None
                if "part" in p:
                    part_h = _parse_modshop_u32(p["part"])
                    if part_h is None:
                        errors.append(f"invalid parts[{idx}].part")
                elif "template_part" in p:
                    part_h = _parse_modshop_u32(p["template_part"])
                    if part_h is None:
                        errors.append(f"invalid parts[{idx}].template_part")

                for u32_key in (
                    "slot",
                    "list",
                    "category",
                    "fits",
                    "name",
                    "about",
                    "offer_group",
                    "offer_anchor",
                ):
                    if u32_key in p and _parse_modshop_u32(p[u32_key]) is None:
                        errors.append(f"invalid parts[{idx}].{u32_key}")

                if not part_id and part_item_h is None and part_h is None:
                    errors.append(f"parts[{idx}] requires 'id' or 'item'")
                if part_id:
                    key_pair = (part_id, part_grade)
                    if key_pair in seen_id_grade:
                        errors.append(f"duplicate part id/grade '{part_id}' in parts[{idx}]")
                    else:
                        seen_id_grade.add(key_pair)
                    if part_item_h is None:
                        synth = f"{part_id}:{part_grade}" if part_grade else part_id
                        part_item_h = joaat32_lower(synth)
                if part_item_h is not None:
                    if part_item_h in seen_items:
                        errors.append(
                            f"duplicate part item hash {format_hex32(part_item_h)} inside manifest (parts[{idx}])"
                        )
                    else:
                        seen_items.add(part_item_h)
                        part_hashes_out.append(
                            {
                                "key": part_id or str(p.get("item", "")),
                                "hash": format_hex32(part_item_h),
                                "kind": "part",
                            }
                        )

                if "price" in p:
                    pr = p["price"]
                    if not _is_strict_int(pr) or pr < 0 or pr > MODSHOP_MAX_PRICE:
                        errors.append(
                            f"parts[{idx}].price must be an integer in 0..{MODSHOP_MAX_PRICE}"
                        )
                if "strength" in p:
                    sv = p["strength"]
                    if not _is_strict_number(sv) or sv <= 0.0 or sv > 10.0:
                        errors.append(f"parts[{idx}].strength must be a finite number in (0, 10]")
                if "share" in p:
                    sh = p["share"]
                    if not _is_strict_number(sh) or sh <= 0.0 or sh > 1.0:
                        errors.append(f"parts[{idx}].share must be a finite number in (0, 1]")
                if "coverage" in p:
                    cov = p["coverage"]
                    if not _is_strict_number(cov) or cov < 0.0 or cov > 1.0:
                        errors.append(f"parts[{idx}].coverage must be a finite number in [0, 1]")
                if "dent_scale" in p:
                    ds = p["dent_scale"]
                    if not _is_strict_number(ds) or ds < 0.0 or ds > 4.0:
                        errors.append(f"parts[{idx}].dent_scale must be a finite number in [0, 4]")
                for bkey in ("stock", "replace"):
                    if bkey in p and not isinstance(p[bkey], bool):
                        errors.append(f"parts[{idx}].{bkey} must be a boolean")
                if "list_pattern" in p and not isinstance(p["list_pattern"], str):
                    errors.append(f"parts[{idx}].list_pattern must be a string")
                if "offer_after" in p:
                    oa = p["offer_after"]
                    if not _is_strict_int(oa) or oa not in (0, 1):
                        errors.append(f"parts[{idx}].offer_after must be 0 or 1")

                for ml_key in ("allow_models", "deny_models"):
                    if ml_key in p:
                        ml = p[ml_key]
                        if not isinstance(ml, list):
                            errors.append(f"parts[{idx}].{ml_key} must be an array")
                        elif len(ml) > MODSHOP_MAX_MODELS_PER_PART:
                            errors.append(
                                f"parts[{idx}].{ml_key} exceeds {MODSHOP_MAX_MODELS_PER_PART} entries"
                            )
                        else:
                            for midx, mv in enumerate(ml):
                                if isinstance(mv, str) and (not mv or len(mv.encode("utf-8")) > 64):
                                    errors.append(
                                        f"parts[{idx}].{ml_key}[{midx}] model name must be 1..64 bytes"
                                    )
                                elif _parse_modshop_u32(mv) is None:
                                    errors.append(
                                        f"invalid model hash in parts[{idx}].{ml_key}[{midx}]"
                                    )

                if "metals" in p:
                    metals = p["metals"]
                    if not isinstance(metals, list):
                        errors.append(f"parts[{idx}].metals must be an array")
                    else:
                        for midx, metal in enumerate(metals):
                            if not isinstance(metal, dict):
                                errors.append(f"parts[{idx}].metals[{midx}] must be an object")
                                continue
                            mid = _parse_modshop_u32(metal.get("id"))
                            if mid is None:
                                errors.append(
                                    f"parts[{idx}].metals[{midx}] requires valid 'id'"
                                )
                            elif mid in seen_metal_ids:
                                errors.append(
                                    f"duplicate metal box id in parts[{idx}].metals[{midx}]"
                                )
                            else:
                                seen_metal_ids.add(mid)
                            if "place" in metal:
                                pl = metal["place"]
                                if isinstance(pl, str):
                                    if pl.lower() not in ("front", "rear", "aabb", "custom"):
                                        errors.append(
                                            f"invalid parts[{idx}].metals[{midx}].place string"
                                        )
                                elif not _is_strict_int(pl) or pl < 0 or pl > 2:
                                    errors.append(
                                        f"parts[{idx}].metals[{midx}].place integer must be 0..2"
                                    )
                            if "strength" in metal:
                                ms = metal["strength"]
                                if not _is_strict_number(ms) or ms <= 0.0 or ms > 10.0:
                                    errors.append(
                                        f"parts[{idx}].metals[{midx}].strength must be in (0, 10]"
                                    )
                            if "share" in metal:
                                msh = metal["share"]
                                if not _is_strict_number(msh) or msh <= 0.0 or msh > 1.0:
                                    errors.append(
                                        f"parts[{idx}].metals[{midx}].share must be in (0, 1]"
                                    )
                            for vkey in ("low", "high"):
                                if vkey in metal:
                                    vec = metal[vkey]
                                    if (
                                        not isinstance(vec, list)
                                        or len(vec) != 3
                                        or not all(_is_strict_number(c) for c in vec)
                                    ):
                                        errors.append(
                                            f"parts[{idx}].metals[{midx}].{vkey} must be a 3-number array"
                                        )
            result["parts_count"] = len(parts)

    result["item_hashes"] = item_hashes_out
    result["part_hashes"] = part_hashes_out
    result["ok"] = len(errors) == 0
    return result


def validate_modshop_file(
    path: pathlib.Path,
    *,
    fallback_id: str = "",
) -> dict[str, Any]:
    if _is_reparse_or_symlink(path):
        return {
            "ok": False,
            "source": str(path),
            "size_bytes": 0,
            "errors": [f"'{path}' must not be a symbolic link or reparse point"],
            "warnings": [],
            "item_hashes": [],
            "part_hashes": [],
        }
    if not path.is_file():
        return {
            "ok": False,
            "source": str(path),
            "size_bytes": 0,
            "errors": [f"'{path}' does not exist or is not a regular file"],
            "warnings": [],
            "item_hashes": [],
            "part_hashes": [],
        }
    raw = path.read_bytes()
    return validate_modshop_json(raw, source_name=str(path), fallback_id=fallback_id)


# ---------------------------------------------------------------------------
# labels/<language>.json Validator (mirrors package_labels.hpp)
# ---------------------------------------------------------------------------


def validate_language_stem(stem: str) -> tuple[Optional[str], Optional[str]]:
    """Return (normalized_stem, error). Matches valid_language_stem in package_labels.hpp."""
    if not stem or len(stem.encode("utf-8")) > LABELS_MAX_LANGUAGE_NAME_BYTES:
        return None, f"language filename stem must be 1..{LABELS_MAX_LANGUAGE_NAME_BYTES} bytes"
    lower = stem.lower()
    if not _LANG_STEM_RE.fullmatch(lower):
        return (
            None,
            f"language stem '{stem}' must start with a-z/0-9 and use only a-z, 0-9, '_', '-'",
        )
    if lower in WINDOWS_RESERVED_NAMES:
        return None, f"language stem '{stem}' is a Windows reserved device name"
    return lower, None


def _has_forbidden_label_control_chars(text: str) -> bool:
    for ch in text:
        cp = ord(ch)
        if cp < 0x20 or cp == 0x7F or (0x80 <= cp <= 0x9F):
            return True
    return False


def parse_label_key(key: str) -> tuple[Optional[int], Optional[str]]:
    """Return (hash_u32, error). Matches parse_label_key in package_labels.hpp."""
    if not key or len(key.encode("utf-8")) > LABELS_MAX_KEY_BYTES:
        return None, f"key must be 1..{LABELS_MAX_KEY_BYTES} characters"
    if key.startswith(("0x", "0X")):
        m = _HEX8_RE.fullmatch(key)
        if not m:
            return None, "hex key must be '0x' followed by 8 hex digits"
        val = int(m.group(1), 16)
        if val == 0:
            return None, "hash 0x00000000 is reserved"
        return val, None
    for ch in key:
        oc = ord(ch)
        if oc <= 0x20 or oc >= 0x7F:
            return (
                None,
                "label name must contain only printable ASCII characters without spaces",
            )
    h = joaat32_lower(key)
    if h == 0:
        return None, "label hashes to reserved 0x00000000"
    return h, None


def validate_label_file(path: pathlib.Path) -> dict[str, Any]:
    """Validate one packages/<id>/labels/<language>.json file."""
    errors: list[str] = []
    warnings: list[str] = []
    entries: dict[str, dict[str, str]] = {}  # hex_hash -> {key, value}
    out: dict[str, Any] = {
        "ok": False,
        "path": str(path),
        "language": None,
        "size_bytes": 0,
        "entry_count": 0,
        "entries": entries,
        "errors": errors,
        "warnings": warnings,
    }

    if _is_reparse_or_symlink(path):
        errors.append(f"'{path}' must not be a symbolic link or reparse point")
        return out
    if not path.is_file():
        errors.append(f"'{path}' is not a regular file")
        return out
    if path.suffix.lower() != ".json":
        errors.append(f"'{path.name}' must end with '.json'")
        return out

    lang, stem_err = validate_language_stem(path.stem)
    if stem_err is not None:
        errors.append(stem_err)
    else:
        out["language"] = lang
        if lang not in STANDARD_GTA_LANGUAGES:
            warnings.append(
                f"non-standard GTA language archive name '{lang}' "
                f"(standard: {', '.join(sorted(STANDARD_GTA_LANGUAGES))})"
            )

    raw = path.read_bytes()
    out["size_bytes"] = len(raw)
    if len(raw) > LABELS_MAX_FILE_BYTES:
        errors.append(
            f"file size {len(raw)} bytes exceeds {LABELS_MAX_FILE_BYTES} byte (1 MiB) cap"
        )
        return out

    parsed, parse_err = _loads_strict_json(raw, allow_bom=True)
    if parse_err is not None:
        errors.append(parse_err)
        return out
    if not isinstance(parsed, dict):
        errors.append("label file root must be a flat JSON object")
        return out

    for k, v in parsed.items():
        h, k_err = parse_label_key(k)
        if k_err is not None:
            errors.append(f"key {k!r}: {k_err}")
            continue
        if not isinstance(v, str):
            errors.append(f"key {k!r}: value must be a string (got {type(v).__name__})")
            continue
        val_bytes = len(v.encode("utf-8"))
        if val_bytes == 0:
            errors.append(f"key {k!r}: value must not be empty")
            continue
        if val_bytes > LABELS_MAX_VALUE_BYTES:
            errors.append(
                f"key {k!r}: value length {val_bytes} bytes exceeds {LABELS_MAX_VALUE_BYTES} bytes"
            )
            continue
        if _has_forbidden_label_control_chars(v):
            errors.append(
                f"key {k!r}: value contains forbidden C0/DEL/C1 control characters"
            )
            continue
        if val_bytes > LABELS_GAMEUI_MAX_BYTES:
            warnings.append(
                f"key {k!r}: value ({val_bytes} B) exceeds GameUI 255-byte direct override cap "
                "(will fall back to VISE::_SET_TEXT_LABEL)"
            )
        assert h is not None
        hex_h = format_hex32(h)
        if hex_h in entries:
            errors.append(
                f"key {k!r} collides with earlier key {entries[hex_h]['key']!r} (same JOAAT32 hash {hex_h})"
            )
            continue
        entries[hex_h] = {"key": k, "value": v}

    out["entry_count"] = len(entries)
    out["ok"] = len(errors) == 0
    return out


def validate_labels_dir(labels_dir: pathlib.Path) -> dict[str, Any]:
    """Validate an entire packages/<id>/labels/ directory."""
    errors: list[str] = []
    warnings: list[str] = []
    files_out: list[dict[str, Any]] = []
    languages: list[str] = []
    total_entries = 0

    if _is_reparse_or_symlink(labels_dir):
        errors.append(f"labels directory '{labels_dir}' must not be a symlink or reparse point")
        return {
            "ok": False,
            "path": str(labels_dir),
            "languages": [],
            "file_count": 0,
            "total_entries": 0,
            "files": [],
            "errors": errors,
            "warnings": warnings,
        }
    if not labels_dir.is_dir():
        return {
            "ok": True,
            "path": str(labels_dir),
            "languages": [],
            "file_count": 0,
            "total_entries": 0,
            "files": [],
            "errors": [],
            "warnings": [],
        }

    json_files = sorted(
        (p for p in labels_dir.iterdir() if p.name.lower().endswith(".json")),
        key=lambda p: p.name.lower(),
    )
    if len(json_files) > LABELS_MAX_FILES_PER_PACKAGE:
        errors.append(
            f"labels/ contains {len(json_files)} .json files (exceeds cap of {LABELS_MAX_FILES_PER_PACKAGE})"
        )

    for fp in json_files:
        fres = validate_label_file(fp)
        files_out.append(fres)
        if fres.get("language"):
            languages.append(fres["language"])
        total_entries += int(fres.get("entry_count", 0))
        for e in fres["errors"]:
            errors.append(f"labels/{fp.name}: {e}")
        for w in fres["warnings"]:
            warnings.append(f"labels/{fp.name}: {w}")

    if languages and "american" not in languages:
        warnings.append(
            "labels/ has localized language file(s) without 'american.json' fallback"
        )
    if total_entries > LABELS_MAX_MERGED:
        warnings.append(
            f"labels/ defines {total_entries} entries (runtime merged cap is {LABELS_MAX_MERGED})"
        )

    return {
        "ok": len(errors) == 0,
        "path": str(labels_dir),
        "languages": languages,
        "file_count": len(json_files),
        "total_entries": total_entries,
        "files": files_out,
        "errors": errors,
        "warnings": warnings,
    }


# ---------------------------------------------------------------------------
# Package Manifest & Two-Tier Cap Validation (mirrors mod_package.hpp)
# ---------------------------------------------------------------------------


def inspect_package_caps(pkg_dir: pathlib.Path) -> dict[str, Any]:
    """Walk pkg_dir enforcing VISE 1.4.0 two-tier caps without following symlinks."""
    errors: list[str] = []
    warnings: list[str] = []
    core_files = 0
    core_bytes = 0
    core_scanned = 0
    asset_files = 0
    asset_bytes = 0
    asset_scanned = 0
    luau_script_count = 0
    symlinks_skipped = 0

    def _walk(folder: pathlib.Path, in_asset_dir: bool, depth: int) -> None:
        nonlocal core_files, core_bytes, core_scanned
        nonlocal asset_files, asset_bytes, asset_scanned
        nonlocal luau_script_count, symlinks_skipped
        try:
            children = sorted(folder.iterdir(), key=lambda p: p.name.lower())
        except OSError as exc:
            errors.append(f"cannot read directory '{folder}': {exc}")
            return

        for entry in children:
            is_link = _is_reparse_or_symlink(entry)
            child_in_asset = in_asset_dir
            if depth == 0 and not is_link and entry.is_dir():
                if entry.name.lower() in ASSET_SUBSYSTEM_DIRS:
                    child_in_asset = True

            if child_in_asset:
                asset_scanned += 1
            else:
                core_scanned += 1

            if is_link:
                symlinks_skipped += 1
                warnings.append(
                    f"symlink/reparse point skipped (loader ignores it): {entry.relative_to(pkg_dir).as_posix()}"
                )
                continue

            if entry.is_dir():
                _walk(entry, child_in_asset, depth + 1)
                continue

            if not entry.is_file():
                continue

            try:
                fsize = entry.stat().st_size
            except OSError as exc:
                errors.append(f"cannot stat '{entry}': {exc}")
                continue

            if entry.suffix.lower() == ".luau":
                luau_script_count += 1

            if child_in_asset:
                asset_files += 1
                asset_bytes += fsize
            else:
                core_files += 1
                core_bytes += fsize

    _walk(pkg_dir, False, 0)

    if core_scanned > MOD_PACKAGE_MAX_SCAN_ENTRIES:
        errors.append(
            f"core package entries ({core_scanned}) exceed cap of {MOD_PACKAGE_MAX_SCAN_ENTRIES}"
        )
    if core_files > MOD_PACKAGE_MAX_FILES:
        errors.append(
            f"core package files ({core_files}) exceed cap of {MOD_PACKAGE_MAX_FILES}"
        )
    if core_bytes > MOD_PACKAGE_MAX_BYTES:
        errors.append(
            f"core package size ({core_bytes} B / {core_bytes / (1024 * 1024):.1f} MiB) "
            f"exceeds 1.4.0 cap of 512 MiB ({MOD_PACKAGE_MAX_BYTES} B)"
        )
    if asset_scanned > MOD_PACKAGE_MAX_ASSET_SCAN_ENTRIES:
        errors.append(
            f"asset subsystem entries ({asset_scanned}) exceed cap of {MOD_PACKAGE_MAX_ASSET_SCAN_ENTRIES}"
        )
    if asset_files > MOD_PACKAGE_MAX_ASSET_FILES:
        errors.append(
            f"asset subsystem files ({asset_files}) exceed cap of {MOD_PACKAGE_MAX_ASSET_FILES}"
        )
    if asset_bytes > MOD_PACKAGE_MAX_ASSET_BYTES:
        errors.append(
            f"asset subsystem size ({asset_bytes} B) exceeds cap of 2 GiB ({MOD_PACKAGE_MAX_ASSET_BYTES} B)"
        )
    if luau_script_count > LUAU_MAX_SCRIPTS_CAP:
        errors.append(
            f"package contains {luau_script_count} .luau files (exceeds 1.4.0 max_scripts cap of {LUAU_MAX_SCRIPTS_CAP})"
        )
    elif luau_script_count > LUAU_DEFAULT_MAX_SCRIPTS:
        warnings.append(
            f"package contains {luau_script_count} .luau files (> default max_scripts={LUAU_DEFAULT_MAX_SCRIPTS}); "
            f"users must raise [luau] max_scripts in vise.ini (up to {LUAU_MAX_SCRIPTS_CAP})"
        )

    return {
        "ok": len(errors) == 0,
        "core_files": core_files,
        "core_bytes": core_bytes,
        "core_max_bytes": MOD_PACKAGE_MAX_BYTES,
        "core_scanned_entries": core_scanned,
        "asset_files": asset_files,
        "asset_bytes": asset_bytes,
        "asset_max_bytes": MOD_PACKAGE_MAX_ASSET_BYTES,
        "asset_scanned_entries": asset_scanned,
        "luau_script_count": luau_script_count,
        "luau_max_scripts_cap": LUAU_MAX_SCRIPTS_CAP,
        "symlinks_skipped": symlinks_skipped,
        "errors": errors,
        "warnings": warnings,
    }


def validate_single_package(
    pkg_dir: pathlib.Path,
    *,
    check_dir_name: bool = True,
    strict: bool = False,
) -> dict[str, Any]:
    """Validate one VISE 1.4.0 package directory (vise.mod.json, caps, modshop, labels)."""
    errors: list[str] = []
    warnings: list[str] = []
    manifest_path = pkg_dir / MOD_PACKAGE_MANIFEST_FILENAME

    out: dict[str, Any] = {
        "ok": False,
        "kind": "package",
        "path": str(pkg_dir),
        "manifest": None,
        "caps": None,
        "modshop": [],
        "labels": None,
        "errors": errors,
        "warnings": warnings,
    }

    if _is_reparse_or_symlink(pkg_dir) or not pkg_dir.is_dir():
        errors.append(f"package path '{pkg_dir}' is not a regular directory")
        return out

    if _is_reparse_or_symlink(manifest_path):
        errors.append(f"'{manifest_path}' must not be a symlink or reparse point")
        return out
    if not manifest_path.is_file():
        errors.append(f"missing required '{MOD_PACKAGE_MANIFEST_FILENAME}' in '{pkg_dir}'")
        return out

    raw_manifest = manifest_path.read_bytes()
    if len(raw_manifest) > MOD_PACKAGE_MAX_MANIFEST_BYTES:
        errors.append(
            f"vise.mod.json ({len(raw_manifest)} B) exceeds {MOD_PACKAGE_MAX_MANIFEST_BYTES} byte cap"
        )
        return out

    parsed, parse_err = _loads_strict_json(raw_manifest, allow_bom=True, max_depth=16)
    if parse_err is not None:
        errors.append(f"vise.mod.json: {parse_err}")
        return out
    if not isinstance(parsed, dict):
        errors.append("vise.mod.json: manifest root must be a JSON object")
        return out

    # Required fields: schema, id
    schema = parsed.get("schema")
    if schema is None:
        errors.append("vise.mod.json: missing required 'schema'")
    elif not isinstance(schema, str):
        errors.append("vise.mod.json: 'schema' must be a string")
    elif schema != MOD_PACKAGE_SCHEMA:
        errors.append(
            f"vise.mod.json: unsupported schema '{schema}' (expected '{MOD_PACKAGE_SCHEMA}')"
        )

    pkg_id = parsed.get("id")
    if pkg_id is None:
        errors.append("vise.mod.json: missing required 'id'")
        pkg_id_str = ""
    elif not isinstance(pkg_id, str):
        errors.append("vise.mod.json: 'id' must be a string")
        pkg_id_str = ""
    else:
        pkg_id_str = pkg_id
        id_err = validate_package_id(pkg_id_str)
        if id_err is not None:
            errors.append(f"vise.mod.json: invalid id '{pkg_id_str}': {id_err}")
        elif check_dir_name and pkg_dir.name.lower() != pkg_id_str.lower():
            errors.append(
                f"vise.mod.json: id '{pkg_id_str}' does not match folder name '{pkg_dir.name}'"
            )

    # Optional: name, version, entry, plugins, modshop, load_order
    name = parsed.get("name", pkg_id_str)
    if not isinstance(name, str):
        errors.append("vise.mod.json: 'name' must be a string")
        name = pkg_id_str

    version = parsed.get("version", "")
    if not isinstance(version, str):
        errors.append("vise.mod.json: 'version' must be a string")
        version = ""

    entry = parsed.get("entry")
    if entry is not None:
        if not isinstance(entry, str):
            errors.append("vise.mod.json: 'entry' must be a string")
        else:
            e_err = validate_relative_file(entry, ".luau")
            if e_err is not None:
                errors.append(f"vise.mod.json: invalid entry '{entry}': {e_err}")
            else:
                entry_path = pkg_dir / pathlib.PurePosixPath(entry)
                if _is_reparse_or_symlink(entry_path):
                    errors.append(f"vise.mod.json: entry '{entry}' must not be a symlink")
                elif not entry_path.is_file():
                    errors.append(f"vise.mod.json: declared entry '{entry}' does not exist")
                elif not _path_is_within(entry_path, pkg_dir):
                    errors.append(f"vise.mod.json: entry '{entry}' escapes package directory")

    plugins_list: list[str] = []
    if "plugins" in parsed:
        raw_plugins = parsed["plugins"]
        if not isinstance(raw_plugins, list):
            errors.append("vise.mod.json: 'plugins' must be an array")
        else:
            seen_plugins: set[str] = set()
            for item in raw_plugins:
                if not isinstance(item, str):
                    errors.append("vise.mod.json: 'plugins' entries must be strings")
                    continue
                err_asi = validate_relative_file(item, ".asi")
                err_so = validate_relative_file(item, ".so")
                if err_asi is not None and err_so is not None:
                    errors.append(f"vise.mod.json: invalid plugin '{item}': {err_asi}")
                    continue
                if is_bridge_plugin_name(item):
                    errors.append(
                        f"vise.mod.json: plugin '{item}' uses a reserved bridge name "
                        "(bridges load only from the flat plugins/ directory)"
                    )
                    continue
                norm_p = item.lower() if os.name == "nt" else item
                if norm_p in seen_plugins:
                    errors.append(f"vise.mod.json: duplicate plugin '{item}'")
                    continue
                seen_plugins.add(norm_p)
                plugins_list.append(item)
                ppath = pkg_dir / pathlib.PurePosixPath(item)
                if _is_reparse_or_symlink(ppath):
                    errors.append(f"vise.mod.json: plugin '{item}' must not be a symlink")
                elif not _path_is_within(ppath, pkg_dir):
                    errors.append(f"vise.mod.json: plugin '{item}' escapes package directory")
                elif not ppath.is_file():
                    warnings.append(
                        f"vise.mod.json: declared plugin '{item}' is missing (optional native will be skipped at runtime)"
                    )

    modshop_declared: list[str] = []
    if "modshop" in parsed:
        raw_ms = parsed["modshop"]
        if not isinstance(raw_ms, list):
            errors.append("vise.mod.json: 'modshop' must be an array")
        else:
            if len(raw_ms) > MOD_PACKAGE_MAX_MODSHOP_FILES:
                errors.append(
                    f"vise.mod.json: 'modshop' lists {len(raw_ms)} files (max {MOD_PACKAGE_MAX_MODSHOP_FILES})"
                )
            seen_ms: set[str] = set()
            for item in raw_ms:
                if not isinstance(item, str):
                    errors.append("vise.mod.json: 'modshop' entries must be strings")
                    continue
                ms_err = validate_relative_file(item, ".modshop.json")
                if ms_err is not None:
                    errors.append(f"vise.mod.json: invalid modshop '{item}': {ms_err}")
                    continue
                norm_m = item.lower() if os.name == "nt" else item
                if norm_m in seen_ms:
                    errors.append(f"vise.mod.json: duplicate modshop entry '{item}'")
                    continue
                seen_ms.add(norm_m)
                modshop_declared.append(item)

    load_order = 0
    if "load_order" in parsed:
        raw_lo = parsed["load_order"]
        if (
            not _is_strict_int(raw_lo)
            or raw_lo < MOD_PACKAGE_MIN_LOAD_ORDER
            or raw_lo > MOD_PACKAGE_MAX_LOAD_ORDER
        ):
            errors.append("vise.mod.json: 'load_order' must be an integer in -1000000..1000000")
        else:
            load_order = raw_lo

    out["manifest"] = {
        "schema": schema,
        "id": pkg_id_str,
        "name": name,
        "version": version,
        "entry": entry,
        "plugins": plugins_list,
        "modshop": modshop_declared,
        "load_order": load_order,
    }

    # Package size & count caps (512 MiB / 512 scripts)
    caps = inspect_package_caps(pkg_dir)
    out["caps"] = caps
    errors.extend(caps["errors"])
    warnings.extend(caps["warnings"])

    # Validate .modshop.json files (declared in manifest + fallback modshop/*.modshop.json)
    ms_paths: list[tuple[str, pathlib.Path]] = []
    seen_ms_resolved: set[str] = set()
    for rel in modshop_declared:
        p = pkg_dir / pathlib.PurePosixPath(rel)
        if not _path_is_within(p, pkg_dir):
            errors.append(f"modshop '{rel}' escapes package directory")
            continue
        ms_paths.append((rel, p))
        try:
            seen_ms_resolved.add(str(p.resolve()).lower())
        except OSError:
            pass

    fallback_ms_dir = pkg_dir / "modshop"
    if fallback_ms_dir.is_dir() and not _is_reparse_or_symlink(fallback_ms_dir):
        for fp in sorted(fallback_ms_dir.iterdir(), key=lambda x: x.name.lower()):
            if fp.name.lower().endswith(".modshop.json"):
                key = str(fp.resolve()).lower()
                if key not in seen_ms_resolved:
                    rel = f"modshop/{fp.name}"
                    ms_paths.append((rel, fp))
                    seen_ms_resolved.add(key)

    modshop_results: list[dict[str, Any]] = []
    for rel, mpath in ms_paths:
        mres = validate_modshop_file(mpath, fallback_id=pkg_id_str)
        mres["relative_path"] = rel
        modshop_results.append(mres)
        for e in mres["errors"]:
            errors.append(f"{rel}: {e}")
        for w in mres["warnings"]:
            warnings.append(f"{rel}: {w}")
    out["modshop"] = modshop_results

    # Validate labels/ directory if present
    labels_dir = pkg_dir / "labels"
    if labels_dir.exists():
        lres = validate_labels_dir(labels_dir)
        out["labels"] = lres
        errors.extend(lres["errors"])
        warnings.extend(lres["warnings"])

    out["ok"] = len(errors) == 0 and (not strict or len(warnings) == 0)
    return out


def validate_package_target(
    target: str | pathlib.Path,
    *,
    strict: bool = False,
) -> dict[str, Any]:
    """Validate a package folder, a packages/ root, a .modshop.json file, or a labels/ folder."""
    path = pathlib.Path(target).expanduser()
    if not path.exists():
        return {
            "ok": False,
            "kind": "missing",
            "path": str(path),
            "errors": [f"path does not exist: '{path}'"],
            "warnings": [],
        }

    if path.is_file():
        low = path.name.lower()
        if low.endswith(".modshop.json"):
            res = validate_modshop_file(path)
            res["kind"] = "modshop_file"
            res["ok"] = len(res["errors"]) == 0 and (not strict or len(res["warnings"]) == 0)
            return res
        if low == MOD_PACKAGE_MANIFEST_FILENAME:
            return validate_single_package(path.parent, check_dir_name=False, strict=strict)
        if low.endswith(".json"):
            res = validate_label_file(path)
            res["kind"] = "label_file"
            res["ok"] = len(res["errors"]) == 0 and (not strict or len(res["warnings"]) == 0)
            return res
        return {
            "ok": False,
            "kind": "unsupported_file",
            "path": str(path),
            "errors": [
                f"unsupported file '{path.name}' (expected vise.mod.json, *.modshop.json, or labels/<lang>.json)"
            ],
            "warnings": [],
        }

    # Directory target
    if (path / MOD_PACKAGE_MANIFEST_FILENAME).exists():
        # Check folder name matches id when sitting inside a packages/ parent directory.
        check_name = path.parent.name.lower() == "packages"
        return validate_single_package(path, check_dir_name=check_name, strict=strict)

    if path.name.lower() == "labels" and any(
        p.name.lower().endswith(".json") for p in path.iterdir()
    ):
        lres = validate_labels_dir(path)
        lres["kind"] = "labels_dir"
        lres["ok"] = len(lres["errors"]) == 0 and (not strict or len(lres["warnings"]) == 0)
        return lres

    # Otherwise treat as a packages/ collection root (or runner root containing packages/)
    packages_root = path / "packages" if (path / "packages").is_dir() else path
    pkg_dirs = [
        d
        for d in sorted(packages_root.iterdir(), key=lambda p: p.name.lower())
        if d.is_dir() and d.name.lower() != ".disabled" and not _is_reparse_or_symlink(d)
    ]
    if not pkg_dirs:
        return {
            "ok": True,
            "kind": "packages_dir",
            "path": str(packages_root),
            "package_count": 0,
            "packages": [],
            "conflicts": None,
            "errors": [],
            "warnings": ["no active package folders found"],
        }

    pkg_results: list[dict[str, Any]] = []
    errors: list[str] = []
    warnings: list[str] = []
    total_luau_scripts = 0
    for d in pkg_dirs:
        pres = validate_single_package(d, check_dir_name=True, strict=strict)
        pkg_results.append(pres)
        if pres.get("caps"):
            total_luau_scripts += int(pres["caps"].get("luau_script_count", 0))
        for e in pres["errors"]:
            errors.append(f"[{d.name}] {e}")
        for w in pres["warnings"]:
            warnings.append(f"[{d.name}] {w}")

    if total_luau_scripts > LUAU_MAX_SCRIPTS_CAP:
        errors.append(
            f"total .luau scripts across packages ({total_luau_scripts}) exceed 1.4.0 cap of {LUAU_MAX_SCRIPTS_CAP}"
        )

    mods_dir = packages_root.parent / "mods" if (packages_root.parent / "mods").is_dir() else None
    conflicts = check_package_conflicts(packages_dir=packages_root, mods_dir=mods_dir)
    if conflicts["total_conflicts"] > 0:
        warnings.append(
            f"detected {conflicts['total_conflicts']} cross-package conflict(s) "
            f"(overrides={len(conflicts['override_conflicts'])}, "
            f"labels={len(conflicts['label_conflicts'])}, "
            f"modshop={len(conflicts['modshop_conflicts'])}, "
            f"plugins={len(conflicts['plugin_conflicts'])})"
        )

    return {
        "ok": len(errors) == 0 and (not strict or len(warnings) == 0),
        "kind": "packages_dir",
        "path": str(packages_root),
        "package_count": len(pkg_results),
        "total_luau_scripts": total_luau_scripts,
        "luau_max_scripts_cap": LUAU_MAX_SCRIPTS_CAP,
        "packages": pkg_results,
        "conflicts": conflicts,
        "errors": errors,
        "warnings": warnings,
    }


# ---------------------------------------------------------------------------
# Cross-Package Conflict Checker (overrides/, labels/, .modshop.json, plugins)
# ---------------------------------------------------------------------------


def _scan_override_root(root: pathlib.Path, *, is_loose_mods: bool) -> dict[str, str]:
    """Return {normalized_vfs_key: local_path_str} for a Layer 1 override root."""
    out: dict[str, str] = {}
    if not root.is_dir() or _is_reparse_or_symlink(root):
        return out

    for dirpath, dirnames, filenames in os.walk(root):
        cur = pathlib.Path(dirpath)
        rel_dir = cur.relative_to(root)
        depth = len(rel_dir.parts)

        # Filter out symlinks and reserved top-level dirs.
        kept_dirs: list[str] = []
        for d in sorted(dirnames):
            cand = cur / d
            if _is_reparse_or_symlink(cand):
                continue
            if depth == 0 and d.lower() in VFS_LAYER1_SKIP_ROOT_DIRS:
                continue
            kept_dirs.append(d)
        dirnames[:] = kept_dirs

        # Files placed directly at root (<root>/<file>) are ignored by Layer 1 VFS.
        if depth == 0:
            continue

        for fname in sorted(filenames):
            low = fname.lower()
            if low.endswith(".vpatch.json"):
                continue
            fpath = cur / fname
            if _is_reparse_or_symlink(fpath) or not fpath.is_file():
                continue
            rel = fpath.relative_to(root)
            mount = rel.parts[0].lower()
            subpath = "/".join(p.lower() for p in rel.parts[1:])
            if not subpath:
                continue
            key = f"{mount}:/{subpath}"
            out[key] = str(fpath)
    return out


def check_package_conflicts(
    *,
    game_dir: Optional[str | pathlib.Path] = None,
    packages_dir: Optional[str | pathlib.Path] = None,
    mods_dir: Optional[str | pathlib.Path] = None,
) -> dict[str, Any]:
    """Scan installed packages and loose mods/ for overrides/, labels/, modshop, & plugin conflicts."""
    resolved_packages: Optional[pathlib.Path] = None
    resolved_mods: Optional[pathlib.Path] = None

    if packages_dir is not None:
        resolved_packages = pathlib.Path(packages_dir).expanduser()
    elif game_dir is not None:
        gdir = pathlib.Path(game_dir).expanduser()
        resolved_packages = gdir / "packages"

    if mods_dir is not None:
        resolved_mods = pathlib.Path(mods_dir).expanduser()
    elif game_dir is not None:
        resolved_mods = pathlib.Path(game_dir).expanduser() / "mods"
    elif resolved_packages is not None and (resolved_packages.parent / "mods").is_dir():
        resolved_mods = resolved_packages.parent / "mods"

    # Discover valid active packages sorted by (load_order, id.lower())
    active_packages: list[dict[str, Any]] = []
    skipped_packages: list[dict[str, str]] = []

    if resolved_packages is not None and resolved_packages.is_dir():
        for entry in sorted(resolved_packages.iterdir(), key=lambda p: p.name.lower()):
            if not entry.is_dir() or entry.name.lower() == ".disabled":
                continue
            if _is_reparse_or_symlink(entry):
                skipped_packages.append({"name": entry.name, "reason": "symlink/reparse point"})
                continue
            mf = entry / MOD_PACKAGE_MANIFEST_FILENAME
            if not mf.is_file():
                skipped_packages.append({"name": entry.name, "reason": "missing vise.mod.json"})
                continue
            parsed, perr = _loads_strict_json(mf.read_bytes(), allow_bom=True, max_depth=16)
            if perr is not None or not isinstance(parsed, dict):
                skipped_packages.append({"name": entry.name, "reason": perr or "invalid manifest"})
                continue
            pkg_id = str(parsed.get("id") or entry.name)
            raw_lo = parsed.get("load_order", 0)
            load_order = raw_lo if _is_strict_int(raw_lo) else 0
            active_packages.append(
                {
                    "id": pkg_id,
                    "load_order": load_order,
                    "path": entry,
                    "manifest": parsed,
                }
            )

    active_packages.sort(key=lambda p: (p["load_order"], p["id"].lower()))

    # 1. Layer 1 overrides/ conflicts (loose mods/ wins; among packages earlier (load_order, id) wins)
    override_providers: dict[str, list[dict[str, Any]]] = {}
    if resolved_mods is not None and resolved_mods.is_dir():
        for vfs_key, local_path in _scan_override_root(resolved_mods, is_loose_mods=True).items():
            override_providers.setdefault(vfs_key, []).append(
                {
                    "source": "mods/ (loose)",
                    "kind": "loose_mods",
                    "load_order": None,
                    "path": local_path,
                }
            )

    for pkg in active_packages:
        ov_dir = pkg["path"] / "overrides"
        if ov_dir.is_dir() and not _is_reparse_or_symlink(ov_dir):
            for vfs_key, local_path in _scan_override_root(ov_dir, is_loose_mods=False).items():
                override_providers.setdefault(vfs_key, []).append(
                    {
                        "source": pkg["id"],
                        "kind": "package",
                        "load_order": pkg["load_order"],
                        "path": local_path,
                    }
                )

    override_conflicts: list[dict[str, Any]] = []
    for vfs_key in sorted(override_providers):
        provs = override_providers[vfs_key]
        if len(provs) > 1:
            override_conflicts.append(
                {
                    "vfs_path": vfs_key,
                    "winner": provs[0]["source"],
                    "precedence_rule": "loose mods/ wins; among packages earlier (load_order, id) wins",
                    "providers": provs,
                }
            )

    # 2. labels/<language>.json hash overlaps across packages (later (load_order, id) wins)
    # Keyed by (language, hex_hash)
    label_providers: dict[tuple[str, str], list[dict[str, Any]]] = {}
    for pkg in active_packages:
        ldir = pkg["path"] / "labels"
        if not ldir.is_dir() or _is_reparse_or_symlink(ldir):
            continue
        lres = validate_labels_dir(ldir)
        for fres in lres["files"]:
            lang = fres.get("language")
            if not lang:
                continue
            for hex_h, entry in fres.get("entries", {}).items():
                label_providers.setdefault((lang, hex_h), []).append(
                    {
                        "package": pkg["id"],
                        "load_order": pkg["load_order"],
                        "key": entry["key"],
                        "value": entry["value"],
                    }
                )

    label_conflicts: list[dict[str, Any]] = []
    for (lang, hex_h) in sorted(label_providers):
        provs = label_providers[(lang, hex_h)]
        if len(provs) > 1:
            label_conflicts.append(
                {
                    "language": lang,
                    "hash": hex_h,
                    "winner": provs[-1]["package"],
                    "precedence_rule": "later (load_order, id) package wins per package_labels.hpp",
                    "providers": provs,
                }
            )

    # 3. .modshop.json conflicts (duplicate mod ids & duplicate item/part hashes)
    modshop_id_providers: dict[str, list[dict[str, Any]]] = {}
    modshop_hash_providers: dict[str, list[dict[str, Any]]] = {}

    def _record_modshop(source_label: str, load_order: Optional[int], mpath: pathlib.Path, fallback_id: str) -> None:
        mres = validate_modshop_file(mpath, fallback_id=fallback_id)
        mid = mres.get("id")
        if mid:
            modshop_id_providers.setdefault(mid.lower(), []).append(
                {
                    "source": source_label,
                    "load_order": load_order,
                    "modshop_id": mid,
                    "path": str(mpath),
                }
            )
        for entry in (*mres.get("item_hashes", []), *mres.get("part_hashes", [])):
            modshop_hash_providers.setdefault(entry["hash"], []).append(
                {
                    "source": source_label,
                    "load_order": load_order,
                    "key": entry["key"],
                    "kind": entry["kind"],
                    "path": str(mpath),
                }
            )

    for pkg in active_packages:
        declared = pkg["manifest"].get("modshop")
        seen_paths: set[str] = set()
        if isinstance(declared, list):
            for rel in declared:
                if isinstance(rel, str):
                    p = pkg["path"] / pathlib.PurePosixPath(rel)
                    if p.is_file() and _path_is_within(p, pkg["path"]):
                        seen_paths.add(str(p.resolve()).lower())
                        _record_modshop(pkg["id"], pkg["load_order"], p, pkg["id"])
        ms_dir = pkg["path"] / "modshop"
        if ms_dir.is_dir() and not _is_reparse_or_symlink(ms_dir):
            for fp in sorted(ms_dir.iterdir(), key=lambda x: x.name.lower()):
                if fp.name.lower().endswith(".modshop.json") and fp.is_file():
                    rk = str(fp.resolve()).lower()
                    if rk not in seen_paths:
                        seen_paths.add(rk)
                        _record_modshop(pkg["id"], pkg["load_order"], fp, pkg["id"])

    if resolved_mods is not None:
        loose_ms = resolved_mods / "modshop"
        if loose_ms.is_dir() and not _is_reparse_or_symlink(loose_ms):
            for fp in sorted(loose_ms.iterdir(), key=lambda x: x.name.lower()):
                if fp.name.lower().endswith(".modshop.json") and fp.is_file():
                    _record_modshop("mods/modshop (loose)", None, fp, fp.stem)

    modshop_conflicts: list[dict[str, Any]] = []
    for mid_low in sorted(modshop_id_providers):
        provs = modshop_id_providers[mid_low]
        if len(provs) > 1:
            modshop_conflicts.append(
                {
                    "type": "duplicate_modshop_id",
                    "id": provs[0]["modshop_id"],
                    "winner": provs[0]["source"],
                    "providers": provs,
                }
            )
    for hex_h in sorted(modshop_hash_providers):
        provs = modshop_hash_providers[hex_h]
        if len(provs) > 1:
            modshop_conflicts.append(
                {
                    "type": "duplicate_item_hash",
                    "hash": hex_h,
                    "winner": provs[0]["source"],
                    "providers": provs,
                }
            )

    # 4. Duplicate native plugin filenames (.asi / .so) across packages
    plugin_providers: dict[str, list[dict[str, Any]]] = {}
    for pkg in active_packages:
        declared_p = pkg["manifest"].get("plugins")
        if isinstance(declared_p, list):
            for rel in declared_p:
                if isinstance(rel, str):
                    fname = rel.rsplit("/", 1)[-1]
                    plugin_providers.setdefault(fname.lower(), []).append(
                        {
                            "package": pkg["id"],
                            "load_order": pkg["load_order"],
                            "relative_path": rel,
                        }
                    )

    plugin_conflicts: list[dict[str, Any]] = []
    for fname in sorted(plugin_providers):
        provs = plugin_providers[fname]
        if len(provs) > 1:
            plugin_conflicts.append(
                {
                    "plugin": fname,
                    "winner": provs[0]["package"],
                    "providers": provs,
                }
            )

    total = (
        len(override_conflicts)
        + len(label_conflicts)
        + len(modshop_conflicts)
        + len(plugin_conflicts)
    )
    return {
        "ok": total == 0,
        "packages_dir": str(resolved_packages) if resolved_packages else None,
        "mods_dir": str(resolved_mods) if resolved_mods else None,
        "active_package_count": len(active_packages),
        "active_packages": [
            {"id": p["id"], "load_order": p["load_order"]} for p in active_packages
        ],
        "skipped_packages": skipped_packages,
        "total_conflicts": total,
        "override_conflicts": override_conflicts,
        "label_conflicts": label_conflicts,
        "modshop_conflicts": modshop_conflicts,
        "plugin_conflicts": plugin_conflicts,
    }


# ---------------------------------------------------------------------------
# Structured vise.log Diagnostics Parser (works offline!)
# ---------------------------------------------------------------------------

_RE_LOG_LINE = re.compile(r"^\[(TRACE|DEBUG|INFO|WARN|ERROR|FATAL)\]\s*(.*)$", re.IGNORECASE)
_RE_SUBSYSTEM_TAG = re.compile(r"^\[([A-Za-z0-9_.\-:]+)\]\s*(.*)$")
_RE_BOOTSTRAP = re.compile(r"vise_core bootstrap started;\s*root=(.+)$", re.IGNORECASE)
_RE_MATCHED_IMAGE = re.compile(
    r"matched\s+([^\s]+)\s+image\s+([^\s]+)\s+base=(0x[0-9A-Fa-f]+)"
    r"(?:\s+size=(\d+))?(?:\s+timestamp=(0x[0-9A-Fa-f]+))?",
    re.IGNORECASE,
)
_RE_NATIVE_VERIFY = re.compile(
    r"verified\s+(\d+)\s+natives?,\s*skipped\s+(\d+)", re.IGNORECASE
)
_RE_NATIVE_DISCOVERY = re.compile(
    r"discovered\s+(\d+)\s+verified.*?(\d+)\s+pdata.*?(\d+)\s+total", re.IGNORECASE
)
_RE_LOADED_PLUGIN = re.compile(r"loaded plugin\s+['\"]?([^'\"\s,;]+)['\"]?", re.IGNORECASE)
_RE_PLUGIN_SUMMARY = re.compile(
    r"plugins?:\s*(\d+)\s+loaded,\s*(\d+)\s+failed", re.IGNORECASE
)
_RE_VFS_LABELS = re.compile(
    r"labels?\s*(?:\([^)]*\))?:\s*(\d+)\s+(?:loaded|active|label)", re.IGNORECASE
)
_RE_VFS_OVERRIDES = re.compile(
    r"(?:layer\s*1|overrides?)\s*(?:\([^)]*\))?:\s*(\d+)\s+(?:override|file)", re.IGNORECASE
)
_RE_VFS_STREAM = re.compile(
    r"stream\s*(?:\([^)]*\))?:\s*(\d+)\s+(?:asset|file|entry|entries)", re.IGNORECASE
)
_RE_MODSHOP_SUMMARY = re.compile(
    r"modshop.*?(\d+)\s+loaded(?:.*?(\d+)\s+skipped)?", re.IGNORECASE
)
_RE_LUAU_SCRIPT_ERR = re.compile(
    r"(?:runtime|syntax|load)\s+error\s+in\s+([^\s:]+)(?::(\d+))?", re.IGNORECASE
)
_RE_FAULT = re.compile(
    r"(0x(?:C000|8000|E06D)[0-9A-Fa-f]{4})|(?:module=([^\s,;]+)\s+rva=(0x[0-9A-Fa-f]+))",
    re.IGNORECASE,
)


def _suggest_log_fix(level: str, subsystem: str, message: str) -> Optional[str]:
    low = message.lower()
    if "enable_overlay=false" in low and ("vicehook" in low or "kerosene" in low):
        return "Set enable_overlay = true in vise.ini so ViceHook plugins can render."
    if "over max_scripts" in low or "max_scripts" in low and "exceed" in low:
        return "Raise max_scripts under [luau] in vise.ini (1.4.0 supports up to 512) or disable unused scripts."
    if "over 536870912" in low or "package_too_large" in low or "512 mib" in low:
        return "Move large game assets into asset subsystem dirs (stream/, textures/, overrides/, labels/) which have a 2 GiB cap."
    if "modshop" in subsystem.lower() or ".modshop.json" in low:
        return "Validate your .modshop.json manifest with vise_validate_package / vise-manage package validate."
    if "label" in low and ("invalid" in low or "refused" in low or "skipped" in low):
        return "Validate packages/<id>/labels/<language>.json (flat JSON object, valid keys, 1..511B UTF-8 values)."
    if "vise.ini" in low:
        return "Check vise.ini syntax/keys or regenerate defaults with 'vise-manage install --force-config'."
    if "profile" in low or "native map" in low:
        return "Verify profiles/1.0.2.1.json and profiles/natives.1.0.2.1.json."
    if "fault" in subsystem.lower() or "0xc0000005" in low:
        return "Inspect faulting module+RVA and recent plugin/script log entries right before the exception."
    if level == "error":
        return "Inspect vise.log around this error and verify installed core binaries, packages, and plugins."
    return None


def parse_vise_log_text(
    text: str,
    *,
    source_path: Optional[str] = None,
    min_level: str = "trace",
    subsystem: Optional[str] = None,
    grep: Optional[str] = None,
    max_entries: int = 200,
) -> dict[str, Any]:
    """Parse vise.log content into structured 1.4.0 diagnostics."""
    norm_level = min_level.strip().lower() or "trace"
    if norm_level not in _LOG_LEVEL_RANK:
        raise ValueError(
            f"Invalid log level {min_level!r}; expected one of: {', '.join(VALID_LOG_LEVELS)}"
        )
    min_rank = _LOG_LEVEL_RANK[norm_level]

    rx: Optional[re.Pattern[str]] = None
    if grep:
        try:
            rx = re.compile(grep, re.IGNORECASE)
        except re.error as exc:
            raise ValueError(f"Invalid grep regex {grep!r}: {exc}") from exc

    sub_filter = subsystem.strip().lower() if subsystem else None
    clamped_max = max(1, min(2000, int(max_entries)))

    lines = text.splitlines()
    level_counts: dict[str, int] = {lvl: 0 for lvl in VALID_LOG_LEVELS}
    subsystem_counts: dict[str, int] = {}
    entries_matched: list[dict[str, Any]] = []
    warnings_list: list[dict[str, Any]] = []
    errors_list: list[dict[str, Any]] = []
    faults: list[dict[str, Any]] = []
    luau_errors: list[dict[str, Any]] = []
    loaded_plugins: list[str] = []
    recommendations: list[str] = []
    seen_recs: set[str] = set()

    startup: dict[str, Any] = {
        "bootstrap_root": None,
        "matched_image": None,
        "verified_natives": None,
        "skipped_natives": None,
        "total_registered_natives": None,
        "plugin_load_counts": None,
        "loaded_plugins": loaded_plugins,
    }
    subsystems_summary: dict[str, Any] = {
        "vfs": {"overrides_mentioned": 0, "labels_mentioned": 0, "stream_mentioned": 0, "warnings": 0, "errors": 0},
        "modshop": {"events": 0, "warnings": 0, "errors": 0},
        "luau": {"events": 0, "errors": 0, "script_errors": luau_errors},
        "faults": faults,
    }

    for line_no, raw_line in enumerate(lines, start=1):
        stripped = raw_line.strip()
        if not stripped:
            continue

        lvl = "info"
        body = stripped
        m_lvl = _RE_LOG_LINE.match(stripped)
        if m_lvl:
            raw_lvl = m_lvl.group(1).lower()
            lvl = "error" if raw_lvl == "fatal" else raw_lvl
            body = m_lvl.group(2)

        sub = "core"
        msg = body
        m_sub = _RE_SUBSYSTEM_TAG.match(body)
        if m_sub:
            sub = m_sub.group(1).lower()
            msg = m_sub.group(2)

        level_counts[lvl] = level_counts.get(lvl, 0) + 1
        subsystem_counts[sub] = subsystem_counts.get(sub, 0) + 1

        # Subsystem summary extraction
        if sub.startswith("vise-vfs") or "vfs" in sub:
            if lvl == "warn":
                subsystems_summary["vfs"]["warnings"] += 1
            elif lvl == "error":
                subsystems_summary["vfs"]["errors"] += 1
            if "label" in msg.lower():
                subsystems_summary["vfs"]["labels_mentioned"] += 1
            if "override" in msg.lower():
                subsystems_summary["vfs"]["overrides_mentioned"] += 1
            if "stream" in msg.lower():
                subsystems_summary["vfs"]["stream_mentioned"] += 1
        elif "modshop" in sub or ".modshop.json" in msg.lower():
            subsystems_summary["modshop"]["events"] += 1
            if lvl == "warn":
                subsystems_summary["modshop"]["warnings"] += 1
            elif lvl == "error":
                subsystems_summary["modshop"]["errors"] += 1
        elif sub.startswith("vise-luau") or "luau" in sub:
            subsystems_summary["luau"]["events"] += 1
            if lvl == "error":
                subsystems_summary["luau"]["errors"] += 1
            m_lerr = _RE_LUAU_SCRIPT_ERR.search(msg)
            if m_lerr:
                luau_errors.append(
                    {
                        "line": line_no,
                        "script": m_lerr.group(1),
                        "script_line": int(m_lerr.group(2)) if m_lerr.group(2) else None,
                        "message": msg,
                    }
                )

        # Startup metadata extraction
        m = _RE_BOOTSTRAP.search(body)
        if m:
            startup["bootstrap_root"] = m.group(1).strip()
        m = _RE_MATCHED_IMAGE.search(body)
        if m:
            startup["matched_image"] = {
                "build": m.group(1),
                "executable": m.group(2),
                "base": m.group(3),
                "image_size": int(m.group(4)) if m.group(4) else None,
                "coff_timestamp": m.group(5),
            }
        m = _RE_NATIVE_VERIFY.search(body)
        if m:
            startup["verified_natives"] = int(m.group(1))
            startup["skipped_natives"] = int(m.group(2))
        m = _RE_NATIVE_DISCOVERY.search(body)
        if m:
            startup["total_registered_natives"] = int(m.group(3))
        m = _RE_LOADED_PLUGIN.search(body)
        if m and m.group(1) not in loaded_plugins:
            loaded_plugins.append(m.group(1))
        m = _RE_PLUGIN_SUMMARY.search(body)
        if m:
            startup["plugin_load_counts"] = {
                "loaded": int(m.group(1)),
                "failed": int(m.group(2)),
            }

        # Fault extraction
        m_fault = _RE_FAULT.search(body)
        if m_fault or sub == "fault-guard":
            raw_exc = m_fault.group(1) if m_fault and m_fault.group(1) else None
            raw_rva = m_fault.group(3) if m_fault and m_fault.group(3) else None
            faults.append(
                {
                    "line": line_no,
                    "level": lvl,
                    "subsystem": sub,
                    "exception_code": ("0x" + raw_exc[2:].upper()) if raw_exc else None,
                    "module": m_fault.group(2) if m_fault and m_fault.group(2) else None,
                    "rva": ("0x" + raw_rva[2:].upper()) if raw_rva else None,
                    "message": msg,
                }
            )

        # Warnings / errors + fix suggestions
        if lvl in ("warn", "error"):
            fix = _suggest_log_fix(lvl, sub, msg)
            rec_item = {
                "line": line_no,
                "subsystem": sub,
                "message": msg,
                "fix": fix,
            }
            if lvl == "error":
                errors_list.append(rec_item)
            else:
                warnings_list.append(rec_item)
            if fix and fix not in seen_recs:
                seen_recs.add(fix)
                recommendations.append(fix)

        # Entry filtering
        if _LOG_LEVEL_RANK.get(lvl, 2) < min_rank:
            continue
        if sub_filter and sub_filter not in sub:
            continue
        if rx and not (rx.search(msg) or rx.search(sub) or rx.search(lvl)):
            continue
        if len(entries_matched) < clamped_max:
            entries_matched.append(
                {
                    "line": line_no,
                    "level": lvl,
                    "subsystem": sub,
                    "message": msg,
                }
            )

    return {
        "ok": True,
        "source": source_path,
        "line_count": len(lines),
        "level_counts": level_counts,
        "subsystem_counts": dict(sorted(subsystem_counts.items())),
        "startup": startup,
        "subsystems": subsystems_summary,
        "warning_count": len(warnings_list),
        "error_count": len(errors_list),
        "warnings": warnings_list[:50],
        "errors": errors_list[:50],
        "recommendations": recommendations,
        "matched_count": len(entries_matched),
        "entries": entries_matched,
    }


def parse_vise_log_file(
    path: pathlib.Path,
    *,
    min_level: str = "trace",
    subsystem: Optional[str] = None,
    grep: Optional[str] = None,
    max_entries: int = 200,
) -> dict[str, Any]:
    if not path.is_file():
        return {
            "ok": False,
            "source": str(path),
            "error": f"vise.log not found at '{path}'",
        }
    st = path.stat()
    mtime_iso = datetime.fromtimestamp(st.st_mtime, tz=timezone.utc).strftime(
        "%Y-%m-%dT%H:%M:%SZ"
    )
    text = path.read_text(encoding="utf-8", errors="replace")
    parsed = parse_vise_log_text(
        text,
        source_path=str(path),
        min_level=min_level,
        subsystem=subsystem,
        grep=grep,
        max_entries=max_entries,
    )
    parsed["size_bytes"] = st.st_size
    parsed["modified_utc"] = mtime_iso
    return parsed


# ---------------------------------------------------------------------------
# 1.4.0 Package Scaffolding Templates
# ---------------------------------------------------------------------------


def validate_scaffold_name(raw_name: str) -> str:
    if not isinstance(raw_name, str) or not raw_name:
        raise ValueError("Mod name must not be empty.")
    if raw_name != raw_name.strip():
        raise ValueError(f"Invalid mod name '{raw_name}': leading/trailing whitespace not allowed.")
    if any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in raw_name):
        raise ValueError(f"Invalid mod name '{raw_name}': control characters not allowed.")
    if "/" in raw_name or "\\" in raw_name or ":" in raw_name or ".." in raw_name:
        raise ValueError(f"Invalid mod name '{raw_name}': path separators/traversal not allowed.")
    if not _SCAFFOLD_ID_RE.fullmatch(raw_name):
        raise ValueError(
            f"Invalid mod name '{raw_name}': must match '[a-z0-9][a-z0-9_-]{{0,63}}'."
        )
    if raw_name in RESERVED_PACKAGE_IDS or raw_name in WINDOWS_RESERVED_NAMES:
        raise ValueError(f"Invalid mod name '{raw_name}': reserved identifier.")
    return raw_name


def _default_title(mod_id: str) -> str:
    parts = [p for p in re.split(r"[_-]+", mod_id) if p]
    return " ".join(p.capitalize() for p in parts) or mod_id


def _esc_luau(text: str) -> str:
    return text.replace("\\", "\\\\").replace('"', '\\"')


def _build_luau_package_files(
    mod_id: str,
    title: str,
    author: str,
    *,
    defs_rel_path: str = "sdk/luau/vise.d.luau",
) -> dict[str, str]:
    manifest = {
        "schema": MOD_PACKAGE_SCHEMA,
        "id": mod_id,
        "name": title,
        "version": "0.1.0",
        "author": author,
        "entry": "scripts/main.luau",
        "plugins": [],
        "load_order": 0,
    }
    safe_title = _esc_luau(title)
    safe_author = _esc_luau(author)
    main_luau = (
        f"--!strict\n"
        f"-- {title} (packages/{mod_id}/scripts/main.luau)\n"
        f"-- Author: {author}\n"
        f"-- VISE 1.4.0 Luau mod package with vise.d.luau types and hot-reload state.\n"
        f"\n"
        f'local MOD_TITLE = "{safe_title}"\n'
        f'local MOD_AUTHOR = "{safe_author}"\n'
        f'local mod_id = if vise.mod ~= nil then vise.mod.id else "{mod_id}"\n'
        f"\n"
        f"type ModState = {{\n"
        f"    ticks: number,\n"
        f"    elapsed_seconds: number,\n"
        f"    pings: number,\n"
        f"}}\n"
        f"\n"
        f"local restored = vise.hot.take()\n"
        f'local saved_pings = vise.storage.get("pings")\n'
        f'local state: ModState = if type(restored) == "table"\n'
        f"    then {{\n"
        f'        ticks = if type(restored.ticks) == "number" then restored.ticks else 0,\n'
        f'        elapsed_seconds = if type(restored.elapsed_seconds) == "number" then restored.elapsed_seconds else 0.0,\n'
        f'        pings = if type(restored.pings) == "number" then restored.pings else 0,\n'
        f"    }}\n"
        f"    else {{\n"
        f"        ticks = 0,\n"
        f"        elapsed_seconds = 0.0,\n"
        f'        pings = if type(saved_pings) == "number" then saved_pings else 0,\n'
        f"    }}\n"
        f"\n"
        f"vise.hot.keep(function()\n"
        f"    return state\n"
        f"end)\n"
        f"\n"
        f'vise.events.on(mod_id .. ":ping", function(payload)\n'
        f"    state.pings += 1\n"
        f'    vise.storage.set("pings", state.pings)\n'
        f'    vise.log("[" .. mod_id .. "] ping #" .. tostring(state.pings))\n'
        f'    vise.events.emit(mod_id .. ":pong", {{\n'
        f"        id = mod_id,\n"
        f"        pings = state.pings,\n"
        f"        payload = payload,\n"
        f"    }})\n"
        f"end)\n"
        f"\n"
        f"vise.on_tick(function(dt: number)\n"
        f"    if dt > 0 then\n"
        f"        state.ticks += 1\n"
        f"        state.elapsed_seconds += dt\n"
        f"    end\n"
        f"end)\n"
        f"\n"
        f"vise.on_unload(function(reason)\n"
        f'    vise.storage.set("pings", state.pings)\n'
        f'    vise.log("[" .. mod_id .. "] unloaded (" .. tostring(reason) .. ")")\n'
        f"end)\n"
        f"\n"
        f'vise.log("[" .. mod_id .. "] " .. MOD_TITLE .. " by " .. MOD_AUTHOR .. " ready")\n'
    )
    test_luau = (
        f"--!strict\n"
        f"-- Offline tests for {mod_id} (run with `vise-manage test .`).\n"
        f"\n"
        f'local T = require("vise_test")\n'
        f"\n"
        f'T.test("logs ready message on load", function()\n'
        f'    T.truthy(T.logged("[{mod_id}]"))\n'
        f"end)\n"
        f"\n"
        f'T.test("handles ping event and persists storage", function()\n'
        f"    T.clear_events()\n"
        f'    vise.events.emit("{mod_id}:ping", {{ source = "test" }})\n'
        f'    local pongs = T.events("{mod_id}:pong")\n'
        f"    T.equal(#pongs, 1)\n"
        f"    T.equal(pongs[1].payload.pings, 1)\n"
        f"end)\n"
    )
    vscode_settings = {
        "files.associations": {"*.luau": "luau"},
        "luau-lsp.platform.type": "standard",
        "luau-lsp.types.definitionFiles": [defs_rel_path],
        "luau-lsp.types.disabledGlobals": ["os", "coroutine", "utf8", "debug", "print"],
        "luau-lsp.diagnostics.workspace": True,
        "luau-lsp.completion.enabled": True,
        "luau-lsp.hover.enabled": True,
    }
    readme = (
        f"# {title}\n\n"
        f"VISE 1.4.0 Luau mod package (`{mod_id}`) by {author}.\n\n"
        f"## Layout\n\n"
        f"- `vise.mod.json` — package manifest (`vise.mod.v1`, 512 MiB core cap)\n"
        f"- `scripts/main.luau` — strict hot-reload safe Luau entry script\n"
        f"- `tests/mod.test.luau` — offline unit tests\n"
        f"- `.vscode/settings.json` — Luau-LSP wired to `{defs_rel_path}`\n\n"
        f"## Install\n\n"
        f"Copy this folder to `<runner>/packages/{mod_id}/`.\n"
    )
    return {
        "vise.mod.json": json.dumps(manifest, indent=2) + "\n",
        "scripts/main.luau": main_luau,
        "tests/mod.test.luau": test_luau,
        ".vscode/settings.json": json.dumps(vscode_settings, indent=2) + "\n",
        "README.md": readme,
    }


def _build_vfs_labels_files(mod_id: str, title: str, author: str) -> dict[str, str]:
    manifest = {
        "schema": MOD_PACKAGE_SCHEMA,
        "id": mod_id,
        "name": title,
        "version": "0.1.0",
        "author": author,
        "load_order": 0,
    }
    en_labels = {
        f"{mod_id}_title": title,
        f"{mod_id}_desc": f"{title} custom localized labels and VFS overrides.",
    }
    fr_labels = {
        f"{mod_id}_title": title,
        f"{mod_id}_desc": f"{title} — textes localisés et remplacements VFS.",
    }
    overrides_readme = (
        f"# {title} — Layer 1 VFS Overrides\n\n"
        "Place loose RAGE mount overrides under `overrides/<mount>/<subpath>`.\n"
        "For example:\n"
        "  overrides/common/data/handling.meta -> common:/data/handling.meta\n\n"
        "Note: files placed directly in `overrides/` (like this README) are ignored by vise-vfs.\n"
    )
    readme = (
        f"# {title}\n\n"
        f"VISE 1.4.0 VFS Override + Localized Labels package (`{mod_id}`) by {author}.\n\n"
        f"## Layout\n\n"
        f"- `vise.mod.json` — asset-only package manifest (`vise.mod.v1`)\n"
        f"- `overrides/` — Layer 1 virtual mount overrides (`overrides/<mount>/<subpath>`)\n"
        f"- `labels/american.json` — default English fallback text labels\n"
        f"- `labels/french.json` — localized French text labels\n\n"
        f"## Install\n\n"
        f"Copy this folder to `<runner>/packages/{mod_id}/`.\n"
    )
    return {
        "vise.mod.json": json.dumps(manifest, indent=2) + "\n",
        "labels/american.json": json.dumps(en_labels, indent=2, ensure_ascii=False) + "\n",
        "labels/french.json": json.dumps(fr_labels, indent=2, ensure_ascii=False) + "\n",
        "overrides/README.txt": overrides_readme,
        "README.md": readme,
    }


def _build_modshop_vehicle_files(mod_id: str, title: str, author: str) -> dict[str, str]:
    modshop_rel = f"modshop/{mod_id}.modshop.json"
    manifest = {
        "schema": MOD_PACKAGE_SCHEMA,
        "id": mod_id,
        "name": title,
        "version": "0.1.0",
        "author": author,
        "modshop": [modshop_rel],
        "load_order": 0,
    }
    modshop_doc = {
        "schema": MODSHOP_SCHEMA,
        "id": mod_id,
        "load_order": 0,
        "items": [
            {
                "item": f"{mod_id}_item",
                "copy": "0x6f41c811",
                "prices": "0x89218095",
                "kit": f"{mod_id}_kit",
                "price": 125000,
            }
        ],
        "parts": [
            {
                "id": f"{mod_id}_sport_armor",
                "label": f"{title} Sport Armor",
                "price": 7500,
                "strength": 1.5,
                "share": 0.6,
                "coverage": 0.85,
                "dent_scale": 0.75,
            }
        ],
        "labels": [
            {"id": f"{mod_id}_sport_armor", "text": f"{title} Sport Armor"},
        ],
    }
    en_labels = {
        f"{mod_id}_name": title,
        f"{mod_id}_make": author,
    }
    stream_readme = (
        f"# {title} — Add-On Vehicle Stream Assets\n\n"
        f"Drop add-on RSC8 streaming files here (e.g. `{mod_id}.zft`, `{mod_id}.ztd`,\n"
        f"and optional `{mod_id}.zft.like` / `{mod_id}.zft.needs` sidecars).\n"
    )
    readme = (
        f"# {title}\n\n"
        f"VISE 1.4.0 Add-On Vehicle & ModShop package (`{mod_id}`) by {author}.\n\n"
        f"## Layout\n\n"
        f"- `vise.mod.json` — package manifest declaring `{modshop_rel}`\n"
        f"- `{modshop_rel}` — declarative `vise.modshop.v1` catalogue item & upgrade part\n"
        f"- `labels/american.json` — localized vehicle name (`{mod_id}_name`) & make (`{mod_id}_make`)\n"
        f"- `stream/addon/` — add-on vehicle `.zft` / `.ztd` streaming assets\n\n"
        f"## Install\n\n"
        f"Copy this folder to `<runner>/packages/{mod_id}/`.\n"
    )
    return {
        "vise.mod.json": json.dumps(manifest, indent=2) + "\n",
        modshop_rel: json.dumps(modshop_doc, indent=2, ensure_ascii=False) + "\n",
        "labels/american.json": json.dumps(en_labels, indent=2, ensure_ascii=False) + "\n",
        "stream/addon/README.txt": stream_readme,
        "README.md": readme,
    }


def scaffold_package(
    name: str,
    template: str,
    out_dir: Optional[str | pathlib.Path] = None,
    *,
    author: str = "Author",
    title: Optional[str] = None,
    with_types: bool = False,
    force: bool = False,
    repo_root: Optional[pathlib.Path] = None,
) -> dict[str, Any]:
    """Scaffold a clean 1.4.0 VISE package and immediately validate it."""
    mod_id = validate_scaffold_name(name)
    norm_tpl = template.strip().lower()
    if norm_tpl not in SCAFFOLD_TEMPLATES:
        raise ValueError(
            f"Unsupported template {template!r}; expected one of: {', '.join(SCAFFOLD_TEMPLATES)}"
        )

    clean_author = (author or "Author").strip() or "Author"
    if any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in clean_author):
        raise ValueError("Invalid author: control characters are not allowed.")
    clean_title = (title or "").strip() or _default_title(mod_id)
    if any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in clean_title):
        raise ValueError("Invalid title: control characters are not allowed.")

    target_dir = pathlib.Path(out_dir).expanduser() if out_dir else pathlib.Path.cwd() / mod_id
    if _is_reparse_or_symlink(target_dir):
        raise ValueError(f"Refusing to write into symlinked output path: '{target_dir}'.")
    if target_dir.exists():
        if not target_dir.is_dir():
            raise ValueError(f"Output path exists and is not a directory: '{target_dir}'.")
        if any(target_dir.iterdir()) and not force:
            raise ValueError(
                f"Output directory '{target_dir}' is not empty. Re-run with force=True / --force to overwrite."
            )
    else:
        target_dir.mkdir(parents=True, exist_ok=True)

    root = repo_root or _REPO_ROOT
    types_copied = False
    defs_rel_path = "sdk/luau/vise.d.luau"
    defs_src = root / "sdk" / "luau" / "vise.d.luau"
    if norm_tpl == "luau-package" and with_types and defs_src.is_file():
        defs_rel_path = "types/vise.d.luau"
        types_copied = True

    if norm_tpl == "luau-package":
        files_map = _build_luau_package_files(
            mod_id, clean_title, clean_author, defs_rel_path=defs_rel_path
        )
    elif norm_tpl == "vfs-labels":
        files_map = _build_vfs_labels_files(mod_id, clean_title, clean_author)
    else:
        files_map = _build_modshop_vehicle_files(mod_id, clean_title, clean_author)

    written: list[str] = []
    for rel in sorted(files_map):
        dest = target_dir / pathlib.PurePosixPath(rel)
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_text(files_map[rel], encoding="utf-8", newline="\n")
        written.append(rel)

    if types_copied:
        types_dest = target_dir / "types" / "vise.d.luau"
        types_dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(defs_src, types_dest)
        written.append("types/vise.d.luau")
        written.sort()

    validation = validate_single_package(target_dir, check_dir_name=False, strict=False)
    return {
        "ok": validation["ok"],
        "id": mod_id,
        "title": clean_title,
        "author": clean_author,
        "template": norm_tpl,
        "out_dir": str(target_dir.resolve()),
        "types_bundled": types_copied,
        "files": written,
        "validation": {
            "ok": validation["ok"],
            "errors": validation["errors"],
            "warnings": validation["warnings"],
        },
    }


# ---------------------------------------------------------------------------
# Human-Readable Formatters
# ---------------------------------------------------------------------------


def format_package_validation(report: dict[str, Any]) -> str:
    status = "PASS" if report.get("ok") else "FAIL"
    kind = report.get("kind", "package")
    lines = [f"VISE 1.4.0 Package Validation [{status}] ({kind}): {report.get('path')}"]

    if kind == "package" and isinstance(report.get("manifest"), dict):
        mf = report["manifest"]
        lines.append(
            f"  Package:   id={mf.get('id')} name={mf.get('name')!r} "
            f"version={mf.get('version') or '?'} load_order={mf.get('load_order', 0)}"
        )
        caps = report.get("caps") or {}
        if caps:
            core_mib = caps.get("core_bytes", 0) / (1024 * 1024)
            asset_mib = caps.get("asset_bytes", 0) / (1024 * 1024)
            lines.append(
                f"  Caps:      core={core_mib:.2f}/512 MiB ({caps.get('core_files', 0)}/2048 files) | "
                f"assets={asset_mib:.2f}/2048 MiB ({caps.get('asset_files', 0)}/4096 files) | "
                f"luau={caps.get('luau_script_count', 0)}/512"
            )
        if report.get("modshop"):
            lines.append(f"  ModShop:   {len(report['modshop'])} manifest(s) checked")
        if report.get("labels"):
            lbl = report["labels"]
            lines.append(
                f"  Labels:    {lbl.get('file_count', 0)} language file(s), "
                f"{lbl.get('total_entries', 0)} entries ({', '.join(lbl.get('languages', []))})"
            )
    elif kind == "packages_dir":
        lines.append(
            f"  Packages:  {report.get('package_count', 0)} active | "
            f"total_luau={report.get('total_luau_scripts', 0)}/{LUAU_MAX_SCRIPTS_CAP}"
        )

    errs = report.get("errors") or []
    warns = report.get("warnings") or []
    if errs:
        lines.append(f"Errors ({len(errs)}):")
        for e in errs:
            lines.append(f"  [ERROR] {e}")
    if warns:
        lines.append(f"Warnings ({len(warns)}):")
        for w in warns:
            lines.append(f"  [WARN]  {w}")
    if not errs and not warns:
        lines.append("  No errors or warnings.")
    return "\n".join(lines)


def format_conflict_report(report: dict[str, Any]) -> str:
    total = report.get("total_conflicts", 0)
    lines = [
        f"VISE 1.4.0 Conflict Check: {'CLEAN (0 conflicts)' if total == 0 else f'{total} conflict(s) found'}",
        f"  Packages:  {report.get('active_package_count', 0)} active ({report.get('packages_dir')})",
    ]
    if report.get("mods_dir"):
        lines.append(f"  Loose mods:{report.get('mods_dir')}")

    ov = report.get("override_conflicts") or []
    if ov:
        lines.append(f"Override Conflicts ({len(ov)}):")
        for c in ov[:25]:
            provs = ", ".join(p["source"] for p in c["providers"])
            lines.append(f"  - {c['vfs_path']} -> winner: {c['winner']} (providers: {provs})")

    lbl = report.get("label_conflicts") or []
    if lbl:
        lines.append(f"Label Overlaps ({len(lbl)}):")
        for c in lbl[:25]:
            provs = ", ".join(p["package"] for p in c["providers"])
            lines.append(
                f"  - [{c['language']}] {c['hash']} -> winner: {c['winner']} (providers: {provs})"
            )

    ms = report.get("modshop_conflicts") or []
    if ms:
        lines.append(f"ModShop Conflicts ({len(ms)}):")
        for c in ms[:25]:
            ident = c.get("id") or c.get("hash")
            provs = ", ".join(p["source"] for p in c["providers"])
            lines.append(f"  - [{c['type']}] {ident} -> winner: {c['winner']} (providers: {provs})")

    pl = report.get("plugin_conflicts") or []
    if pl:
        lines.append(f"Duplicate Package Plugins ({len(pl)}):")
        for c in pl[:25]:
            provs = ", ".join(p["package"] for p in c["providers"])
            lines.append(f"  - {c['plugin']} -> winner: {c['winner']} (providers: {provs})")

    return "\n".join(lines)


def format_log_diagnostics(report: dict[str, Any]) -> str:
    if not report.get("ok"):
        return str(report.get("error") or "Failed to parse vise.log.")
    counts = report.get("level_counts") or {}
    lines = [
        f"VISE Structured Log Diagnostics: {report.get('source') or '<inline>'}",
        f"  Lines:     {report.get('line_count', 0)} | "
        f"error={counts.get('error', 0)} warn={counts.get('warn', 0)} "
        f"info={counts.get('info', 0)} debug={counts.get('debug', 0)}",
    ]
    startup = report.get("startup") or {}
    if startup.get("matched_image"):
        mi = startup["matched_image"]
        lines.append(
            f"  Image:     build={mi.get('build')} exe={mi.get('executable')} base={mi.get('base')}"
        )
    if startup.get("verified_natives") is not None:
        lines.append(
            f"  Natives:   verified={startup.get('verified_natives')} skipped={startup.get('skipped_natives')}"
        )
    if startup.get("loaded_plugins"):
        lines.append(f"  Plugins:   {', '.join(startup['loaded_plugins'])}")

    subs = report.get("subsystem_counts") or {}
    if subs:
        top_subs = ", ".join(f"{k}={v}" for k, v in sorted(subs.items(), key=lambda kv: -kv[1])[:8])
        lines.append(f"  Subsystems:{top_subs}")

    errs = report.get("errors") or []
    if errs:
        lines.append(f"Errors ({report.get('error_count', len(errs))}):")
        for e in errs[:15]:
            lines.append(f"  L{e['line']} [{e['subsystem']}] {e['message']}")

    warns = report.get("warnings") or []
    if warns:
        lines.append(f"Warnings ({report.get('warning_count', len(warns))}):")
        for w in warns[:15]:
            lines.append(f"  L{w['line']} [{w['subsystem']}] {w['message']}")

    recs = report.get("recommendations") or []
    if recs:
        lines.append("Recommendations:")
        for r in recs:
            lines.append(f"  - {r}")

    return "\n".join(lines)
