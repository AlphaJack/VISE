//! Pre-launch mod conflict detector and VISE 1.4.0 cap validation.
//!
//! Scans an installation (`runner_dir`) for active conflicts before launch,
//! matching VISE core and `vise-vfs` load-order precedence rules:
//!
//! 1. **`overrides`** — Overlapping VFS override paths across loose `mods/<mount>/**`
//!    and active `packages/<id>/overrides/<mount>/**`.
//!    Winner: loose `mods/` wins over all packages; among packages, the earlier
//!    package in `(load_order, id)` ascending order wins (`vfs_index.hpp`).
//! 2. **`modshop`** — Duplicate `.modshop.json` mod IDs and colliding `items[].item` /
//!    `parts[].item` keys (normalized via lowercased JOAAT32 hash) across active
//!    packages (`vise.mod.json` `modshop` list or fallback `modshop/*.modshop.json`)
//!    and loose `mods/modshop/*.modshop.json`.
//!    Winner: earlier mod in `(load_order, id, source_path)` ascending order wins
//!    (`modshop_tables.cpp`).
//! 3. **`label`** — Overlapping per-language text label keys (`packages/<id>/labels/<lang>.json`,
//!    normalized via lowercased JOAAT32 hash or `0x` + 8 hex digits).
//!    Winner: later package in `(load_order, id)` ascending order wins (`package_labels.hpp`).
//! 4. **`plugin`** — Duplicate `.asi` plugin filenames across package-declared plugins
//!    (`vise.mod.json` `plugins`), standalone `plugins/*.asi`, and legacy `mods/*.asi`.
//!    Winner: package-declared plugins win over `plugins/` and `mods/`; among packages,
//!    the earlier package in `(load_order, id)` order wins (`core_dll.cpp`).
//! 5. **`patch`** — Active `.vpatch.json` field conflicts from `presets::detect_enabled_conflicts`.
//!
//! Also validates VISE 1.4.0 runtime caps (`512 MiB` core package payload, `2 GiB`
//! asset-tier payload, `2048` / `4096` file counts, and `512` Luau script ceiling).

use crate::ini_edit::IniDocument;
use crate::mods::{
    is_reparse_point, MAX_LUAU_SCRIPTS, MAX_PACKAGE_ASSET_BYTES, MAX_PACKAGE_ASSET_FILES,
    MAX_PACKAGE_CORE_BYTES, MAX_PACKAGE_CORE_FILES, PACKAGE_ASSET_DIRS,
};
use crate::presets;
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::collections::{BTreeMap, HashSet};
use std::fs;
use std::path::{Path, PathBuf};
use walkdir::WalkDir;

const BOM: char = '\u{feff}';
const MAX_MODSHOP_JSON_BYTES: u64 = 64 * 1024;
const MAX_LABEL_JSON_BYTES: u64 = 1024 * 1024;
const MAX_LOOSE_MODSHOP_FILES: usize = 64;

const RESERVED_MODS_SUBDIRS: &[&str] = &[
    "stream",
    "textures",
    "patches",
    "modshop",
    ".disabled",
    ".vise_cache",
    "bogdymenu",
];

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct ConflictContender {
    pub source: String,
    pub package_id: Option<String>,
    pub load_order: Option<i64>,
    pub path: String,
    pub is_winner: bool,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub value_preview: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct ModConflict {
    pub kind: String,     // "override" | "modshop" | "label" | "plugin" | "patch"
    pub severity: String, // "warn" | "error"
    pub key: String,
    pub winner: String,
    pub winner_rule: String,
    pub detail: String,
    pub contenders: Vec<ConflictContender>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default, PartialEq, Eq)]
pub struct ConflictCounts {
    pub total: usize,
    pub errors: usize,
    pub warnings: usize,
    pub overrides: usize,
    pub modshop: usize,
    pub labels: usize,
    pub plugins: usize,
    pub patches: usize,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct PackageCapCheck {
    pub id: String,
    pub name: String,
    pub load_order: i64,
    pub core_bytes: u64,
    pub core_files: usize,
    pub asset_bytes: u64,
    pub asset_files: usize,
    pub core_over_cap: bool,
    pub asset_over_cap: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default, PartialEq, Eq)]
pub struct InstallLimitsReport {
    pub package_core_cap_bytes: u64,
    pub package_core_cap_files: usize,
    pub package_asset_cap_bytes: u64,
    pub package_asset_cap_files: usize,
    pub max_scripts_cap: usize,
    pub configured_max_scripts: usize,
    pub active_script_count: usize,
    pub scripts_over_configured: bool,
    pub scripts_over_hard_cap: bool,
    pub configured_over_hard_cap: bool,
    pub packages: Vec<PackageCapCheck>,
    pub over_cap_packages: Vec<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct PreLaunchConflictReport {
    pub counts: ConflictCounts,
    pub conflicts: Vec<ModConflict>,
    pub limits: InstallLimitsReport,
}

/// Standard GTA/RAGE lowercased JOAAT32 hash (matches `package_labels.hpp` & `modshop_tables.cpp`).
pub fn joaat32_lower(text: &str) -> u32 {
    let mut hash: u32 = 0;
    for byte in text.bytes() {
        let ch = if byte.is_ascii_uppercase() {
            byte + 32
        } else {
            byte
        };
        hash = hash.wrapping_add(ch as u32);
        hash = hash.wrapping_add(hash << 10);
        hash ^= hash >> 6;
    }
    hash = hash.wrapping_add(hash << 3);
    hash ^= hash >> 11;
    hash = hash.wrapping_add(hash << 15);
    hash
}

fn format_hex32(value: u32) -> String {
    format!("0x{:08x}", value)
}

/// Parse a VISE hash key: either `0x` + 8 hex digits (non-zero) or a printable name hashed with JOAAT32.
fn parse_hash_key(raw: &str) -> Option<(u32, String)> {
    let trimmed = raw.trim();
    if trimmed.is_empty() || trimmed.len() > 128 {
        return None;
    }
    if let Some(hex_part) = trimmed
        .strip_prefix("0x")
        .or_else(|| trimmed.strip_prefix("0X"))
    {
        if hex_part.len() == 8 && hex_part.bytes().all(|b| b.is_ascii_hexdigit()) {
            let val = u32::from_str_radix(hex_part, 16).ok()?;
            if val == 0 {
                return None;
            }
            return Some((val, format_hex32(val)));
        }
    }
    if trimmed.bytes().any(|b| b <= 0x20 || b >= 0x7f) {
        return None;
    }
    let val = joaat32_lower(trimmed);
    if val == 0 {
        return None;
    }
    Some((val, trimmed.to_string()))
}

fn parse_modshop_item_value(val: &Value) -> Option<(u32, String)> {
    match val {
        Value::String(s) => parse_hash_key(s),
        Value::Number(n) => {
            let v = n.as_u64()?;
            if v == 0 || v > u32::MAX as u64 {
                return None;
            }
            let h = v as u32;
            Some((h, format_hex32(h)))
        }
        _ => None,
    }
}

#[derive(Debug, Clone)]
struct ActivePackage {
    id: String,
    name: String,
    load_order: i64,
    dir: PathBuf,
    entry: Option<String>,
    plugins: Vec<String>,
    modshop: Vec<String>,
}

fn read_bounded_utf8(path: &Path, max_bytes: u64) -> Option<String> {
    if is_reparse_point(path) {
        return None;
    }
    let meta = fs::symlink_metadata(path).ok()?;
    if !meta.file_type().is_file() || meta.len() > max_bytes {
        return None;
    }
    let bytes = fs::read(path).ok()?;
    if bytes.len() as u64 > max_bytes {
        return None;
    }
    String::from_utf8(bytes).ok()
}

fn scan_active_packages(runner_dir: &Path) -> Vec<ActivePackage> {
    let pkg_root = runner_dir.join("packages");
    if is_reparse_point(&pkg_root) || !pkg_root.is_dir() {
        return Vec::new();
    }
    let Ok(rd) = fs::read_dir(&pkg_root) else {
        return Vec::new();
    };
    let mut pkgs = Vec::new();
    for entry in rd.flatten() {
        let dir = entry.path();
        let Some(folder_name) = dir.file_name().and_then(|s| s.to_str()) else {
            continue;
        };
        if folder_name.starts_with('.') || is_reparse_point(&dir) || !dir.is_dir() {
            continue;
        }
        let mut id = folder_name.to_string();
        let mut name = folder_name.to_string();
        let mut load_order: i64 = 0;
        let mut entry_rel: Option<String> = None;
        let mut plugins: Vec<String> = Vec::new();
        let mut modshop: Vec<String> = Vec::new();

        let manifest_path = {
            let primary = dir.join("vise.mod.json");
            if primary.is_file() {
                primary
            } else {
                dir.join("vise-package.json")
            }
        };
        if let Some(raw) = read_bounded_utf8(&manifest_path, 64 * 1024) {
            if let Ok(Value::Object(meta)) = serde_json::from_str::<Value>(raw.trim_start_matches(BOM))
            {
                if let Some(s) = meta.get("id").and_then(Value::as_str).map(str::trim) {
                    if !s.is_empty() {
                        id = s.to_string();
                    }
                }
                if let Some(s) = meta.get("name").and_then(Value::as_str).map(str::trim) {
                    if !s.is_empty() {
                        name = s.to_string();
                    } else {
                        name = id.clone();
                    }
                } else {
                    name = id.clone();
                }
                if let Some(v) = meta.get("load_order").and_then(Value::as_i64) {
                    load_order = v;
                }
                if let Some(s) = meta.get("entry").and_then(Value::as_str).map(str::trim) {
                    if !s.is_empty() {
                        entry_rel = Some(s.replace('\\', "/"));
                    }
                }
                if let Some(arr) = meta.get("plugins").and_then(Value::as_array) {
                    plugins = arr
                        .iter()
                        .filter_map(Value::as_str)
                        .map(|s| s.trim().replace('\\', "/"))
                        .filter(|s| !s.is_empty())
                        .collect();
                }
                if let Some(arr) = meta.get("modshop").and_then(Value::as_array) {
                    modshop = arr
                        .iter()
                        .filter_map(Value::as_str)
                        .map(|s| s.trim().replace('\\', "/"))
                        .filter(|s| !s.is_empty())
                        .collect();
                }
            }
        }
        pkgs.push(ActivePackage {
            id,
            name,
            load_order,
            dir,
            entry: entry_rel,
            plugins,
            modshop,
        });
    }

    // Canonical VISE package order: (load_order, id) ascending.
    pkgs.sort_by(|a, b| {
        a.load_order
            .cmp(&b.load_order)
            .then_with(|| a.id.to_ascii_lowercase().cmp(&b.id.to_ascii_lowercase()))
            .then_with(|| a.id.cmp(&b.id))
    });
    pkgs
}

fn safe_relative_member(root: &Path, rel: &str) -> Option<PathBuf> {
    let cleaned = rel.trim().replace('\\', "/");
    if cleaned.is_empty() || cleaned.starts_with('/') || cleaned.contains('\0') {
        return None;
    }
    let mut cur = root.to_path_buf();
    for part in cleaned.split('/') {
        if part.is_empty() || part == "." {
            continue;
        }
        if part == ".." || part.contains(':') {
            return None;
        }
        cur.push(part);
        if is_reparse_point(&cur) {
            return None;
        }
    }
    if !cur.is_file() {
        return None;
    }
    Some(cur)
}

fn walk_override_files(root: &Path, skip_top_dirs: &[&str]) -> Vec<(String, String)> {
    if is_reparse_point(root) || !root.is_dir() {
        return Vec::new();
    }
    let mut out = Vec::new();
    walk_override_inner(root, root, skip_top_dirs, true, &mut out);
    out.sort_by(|a, b| a.0.cmp(&b.0));
    out
}

fn walk_override_inner(
    root: &Path,
    current: &Path,
    skip_top_dirs: &[&str],
    is_root: bool,
    out: &mut Vec<(String, String)>,
) {
    let Ok(rd) = fs::read_dir(current) else {
        return;
    };
    let mut entries: Vec<(String, PathBuf)> = Vec::new();
    for item in rd.flatten() {
        let p = item.path();
        let Some(name) = p.file_name().and_then(|s| s.to_str()) else {
            continue;
        };
        let low = name.to_ascii_lowercase();
        if low.starts_with('.') || is_reparse_point(&p) {
            continue;
        }
        entries.push((low, p));
    }
    entries.sort_by(|a, b| a.0.cmp(&b.0));

    for (low, p) in entries {
        if p.is_dir() {
            if is_root && skip_top_dirs.iter().any(|&s| s == low) {
                continue;
            }
            walk_override_inner(root, &p, skip_top_dirs, false, out);
        } else if p.is_file() {
            if low.ends_with(".vpatch.json") || low.ends_with(".asi") || low == "vicehook.dll" {
                continue;
            }
            if let Ok(rel) = p.strip_prefix(root) {
                let parts: Vec<String> = rel
                    .components()
                    .map(|c| c.as_os_str().to_string_lossy().into_owned())
                    .collect();
                if parts.len() < 2 {
                    continue;
                }
                let display = parts.join("/");
                let norm = display.to_ascii_lowercase();
                out.push((norm, display));
            }
        }
    }
}

/// 1. Detect overlapping `overrides/` file paths across loose `mods/<mount>/**` and active packages.
fn detect_override_conflicts(runner_dir: &Path, packages: &[ActivePackage]) -> Vec<ModConflict> {
    struct OverrideEntry {
        display_key: String,
        contender: ConflictContender,
    }

    let mut by_key: BTreeMap<String, Vec<OverrideEntry>> = BTreeMap::new();

    // Loose mods/<mount>/** always have highest priority (scanned first by vfs_index.hpp).
    let mods_root = runner_dir.join("mods");
    for (norm, display) in walk_override_files(&mods_root, RESERVED_MODS_SUBDIRS) {
        by_key.entry(norm).or_default().push(OverrideEntry {
            display_key: display.clone(),
            contender: ConflictContender {
                source: "mods/ (loose)".to_string(),
                package_id: None,
                load_order: None,
                path: format!("mods/{}", display),
                is_winner: false,
                value_preview: String::new(),
            },
        });
    }

    // Active packages/<id>/overrides/<mount>/** in (load_order, id) ascending order.
    for pkg in packages {
        let ov_root = pkg.dir.join("overrides");
        for (norm, display) in walk_override_files(&ov_root, &[]) {
            by_key.entry(norm).or_default().push(OverrideEntry {
                display_key: display.clone(),
                contender: ConflictContender {
                    source: format!("package:{}", pkg.id),
                    package_id: Some(pkg.id.clone()),
                    load_order: Some(pkg.load_order),
                    path: format!("packages/{}/overrides/{}", pkg.id, display),
                    is_winner: false,
                    value_preview: String::new(),
                },
            });
        }
    }

    let mut conflicts = Vec::new();
    for (_norm, mut entries) in by_key {
        if entries.len() < 2 {
            continue;
        }
        let key = entries[0].display_key.clone();
        // First contender wins (loose mods/ beats packages; earlier (load_order, id) beats later).
        entries[0].contender.is_winner = true;
        let winner = entries[0].contender.source.clone();
        let shadowed: Vec<String> = entries[1..]
            .iter()
            .map(|e| e.contender.source.clone())
            .collect();
        let detail = format!(
            "{} wins VFS override for '{}' (shadows {})",
            winner,
            key,
            shadowed.join(", ")
        );
        conflicts.push(ModConflict {
            kind: "override".to_string(),
            severity: "warn".to_string(),
            key,
            winner,
            winner_rule: "Loose mods/ wins over packages; earlier (load_order, id) package wins"
                .to_string(),
            detail,
            contenders: entries.into_iter().map(|e| e.contender).collect(),
        });
    }
    conflicts
}

/// 2. Detect conflicting `.modshop.json` mod IDs and item keys (`items[].item` / `parts[].item`).
fn detect_modshop_conflicts(runner_dir: &Path, packages: &[ActivePackage]) -> Vec<ModConflict> {
    struct ModshopFile {
        path: PathBuf,
        rel_path: String,
        fallback_id: String,
        package_id: Option<String>,
        package_load_order: i64,
        from_package: bool,
    }

    let mut discovered: Vec<ModshopFile> = Vec::new();

    // 1. Active packages in (load_order, id) order.
    for pkg in packages {
        if !pkg.modshop.is_empty() {
            for rel in &pkg.modshop {
                if let Some(full) = safe_relative_member(&pkg.dir, rel) {
                    discovered.push(ModshopFile {
                        path: full,
                        rel_path: format!("packages/{}/{}", pkg.id, rel),
                        fallback_id: pkg.id.clone(),
                        package_id: Some(pkg.id.clone()),
                        package_load_order: pkg.load_order,
                        from_package: true,
                    });
                }
            }
        } else {
            let ms_dir = pkg.dir.join("modshop");
            if !is_reparse_point(&ms_dir) && ms_dir.is_dir() {
                if let Ok(rd) = fs::read_dir(&ms_dir) {
                    let mut files: Vec<PathBuf> = rd
                        .flatten()
                        .map(|e| e.path())
                        .filter(|p| {
                            !is_reparse_point(p)
                                && p.is_file()
                                && p.file_name()
                                    .and_then(|s| s.to_str())
                                    .is_some_and(|n| {
                                        !n.starts_with('.')
                                            && n.to_ascii_lowercase().ends_with(".modshop.json")
                                    })
                        })
                        .collect();
                    files.sort();
                    for p in files {
                        let fname = p.file_name().and_then(|s| s.to_str()).unwrap_or("");
                        discovered.push(ModshopFile {
                            path: p.clone(),
                            rel_path: format!("packages/{}/modshop/{}", pkg.id, fname),
                            fallback_id: pkg.id.clone(),
                            package_id: Some(pkg.id.clone()),
                            package_load_order: pkg.load_order,
                            from_package: true,
                        });
                    }
                }
            }
        }
    }

    // 2. Loose mods/modshop/*.modshop.json (non-recursive, cap 64 files).
    let loose_dir = runner_dir.join("mods").join("modshop");
    if !is_reparse_point(&loose_dir) && loose_dir.is_dir() {
        if let Ok(rd) = fs::read_dir(&loose_dir) {
            let mut loose_files: Vec<PathBuf> = rd
                .flatten()
                .map(|e| e.path())
                .filter(|p| {
                    !is_reparse_point(p)
                        && p.is_file()
                        && p.file_name().and_then(|s| s.to_str()).is_some_and(|n| {
                            !n.starts_with('.') && n.to_ascii_lowercase().ends_with(".modshop.json")
                        })
                })
                .collect();
            loose_files.sort();
            loose_files.truncate(MAX_LOOSE_MODSHOP_FILES);
            for p in loose_files {
                let fname = p.file_name().and_then(|s| s.to_str()).unwrap_or("");
                let stem = fname
                    .get(..fname.len().saturating_sub(".modshop.json".len()))
                    .unwrap_or(fname)
                    .to_string();
                discovered.push(ModshopFile {
                    path: p.clone(),
                    rel_path: format!("mods/modshop/{}", fname),
                    fallback_id: stem,
                    package_id: None,
                    package_load_order: 0,
                    from_package: false,
                });
            }
        }
    }

    struct ParsedModshop {
        mod_id: String,
        load_order: i64,
        source: String,
        package_id: Option<String>,
        rel_path: String,
        item_keys: Vec<(u32, String, &'static str)>, // (hash, display_name, "items"|"parts")
    }

    let mut parsed_mods: Vec<ParsedModshop> = Vec::new();
    let mut by_mod_id: BTreeMap<String, Vec<ConflictContender>> = BTreeMap::new();
    let mut seen_mod_ids: HashSet<String> = HashSet::new();

    for file in discovered {
        let Some(raw) = read_bounded_utf8(&file.path, MAX_MODSHOP_JSON_BYTES) else {
            continue;
        };
        let Ok(Value::Object(root)) = serde_json::from_str::<Value>(raw.trim_start_matches(BOM))
        else {
            continue;
        };
        let mod_id = root
            .get("id")
            .and_then(Value::as_str)
            .map(str::trim)
            .filter(|s| !s.is_empty())
            .map(|s| s.to_string())
            .unwrap_or_else(|| file.fallback_id.clone());
        let mut load_order = root
            .get("load_order")
            .and_then(Value::as_i64)
            .unwrap_or(0);
        if file.from_package && load_order == 0 {
            load_order = file.package_load_order;
        }
        let source = match &file.package_id {
            Some(pid) => format!("package:{} ({})", pid, mod_id),
            None => format!("mods/modshop ({})", mod_id),
        };

        by_mod_id
            .entry(mod_id.clone())
            .or_default()
            .push(ConflictContender {
                source: source.clone(),
                package_id: file.package_id.clone(),
                load_order: Some(load_order),
                path: file.rel_path.clone(),
                is_winner: false,
                value_preview: String::new(),
            });

        // ModShopRegistry::scan_and_load skips duplicate mod IDs after the first discovered file.
        if !seen_mod_ids.insert(mod_id.clone()) {
            continue;
        }

        let mut item_keys: Vec<(u32, String, &'static str)> = Vec::new();
        let mut seen_in_file: HashSet<u32> = HashSet::new();

        if let Some(Value::Array(items)) = root.get("items") {
            for item in items {
                if let Some(v) = item.get("item") {
                    if let Some((h, label)) = parse_modshop_item_value(v) {
                        if seen_in_file.insert(h) {
                            item_keys.push((h, label, "items"));
                        }
                    }
                }
            }
        }
        if let Some(Value::Array(parts)) = root.get("parts") {
            for part in parts {
                if let Some(v) = part.get("item") {
                    if let Some((h, label)) = parse_modshop_item_value(v) {
                        if seen_in_file.insert(h) {
                            item_keys.push((h, label, "parts"));
                        }
                    }
                }
            }
        }

        parsed_mods.push(ParsedModshop {
            mod_id,
            load_order,
            source,
            package_id: file.package_id,
            rel_path: file.rel_path,
            item_keys,
        });
    }

    let mut conflicts = Vec::new();

    // Report duplicate modshop mod IDs (first discovered wins, later is skipped whole).
    for (mod_id, mut contenders) in by_mod_id {
        if contenders.len() < 2 {
            continue;
        }
        contenders[0].is_winner = true;
        let winner = contenders[0].source.clone();
        let skipped: Vec<String> = contenders[1..].iter().map(|c| c.path.clone()).collect();
        conflicts.push(ModConflict {
            kind: "modshop".to_string(),
            severity: "error".to_string(),
            key: format!("modshop id '{}'", mod_id),
            winner: winner.clone(),
            winner_rule: "First discovered .modshop.json with matching id loads; duplicates are skipped"
                .to_string(),
            detail: format!(
                "Duplicate .modshop.json id '{}': {} loads first; {} is skipped",
                mod_id,
                contenders[0].path,
                skipped.join(", ")
            ),
            contenders,
        });
    }

    // Sort loaded mods in exact ModShopRegistry::add order: (load_order, id, source_path).
    parsed_mods.sort_by(|a, b| {
        a.load_order
            .cmp(&b.load_order)
            .then_with(|| a.mod_id.cmp(&b.mod_id))
            .then_with(|| a.rel_path.cmp(&b.rel_path))
    });

    struct ItemClaim {
        display_label: String,
        contender: ConflictContender,
    }
    let mut by_item_hash: BTreeMap<u32, Vec<ItemClaim>> = BTreeMap::new();
    for m in &parsed_mods {
        for (h, label, section) in &m.item_keys {
            by_item_hash.entry(*h).or_default().push(ItemClaim {
                display_label: label.clone(),
                contender: ConflictContender {
                    source: m.source.clone(),
                    package_id: m.package_id.clone(),
                    load_order: Some(m.load_order),
                    path: m.rel_path.clone(),
                    is_winner: false,
                    value_preview: format!("{}: {}", section, label),
                },
            });
        }
    }

    for (hash, mut claims) in by_item_hash {
        if claims.len() < 2 {
            continue;
        }
        claims[0].contender.is_winner = true;
        let winner = claims[0].contender.source.clone();
        let hex = format_hex32(hash);
        let key = if claims[0].display_label.eq_ignore_ascii_case(&hex) {
            hex.clone()
        } else {
            format!("{} ({})", claims[0].display_label, hex)
        };
        let shadowed: Vec<String> = claims[1..]
            .iter()
            .map(|c| c.contender.source.clone())
            .collect();
        conflicts.push(ModConflict {
            kind: "modshop".to_string(),
            severity: "warn".to_string(),
            key: key.clone(),
            winner: winner.clone(),
            winner_rule: "Earlier (load_order, id) .modshop.json registers item first; later duplicates are skipped"
                .to_string(),
            detail: format!(
                "{} wins .modshop.json item key '{}' (duplicate in {})",
                winner,
                key,
                shadowed.join(", ")
            ),
            contenders: claims.into_iter().map(|c| c.contender).collect(),
        });
    }

    conflicts
}

/// 3. Detect overlapping `packages/<id>/labels/<language>.json` keys across active packages.
fn detect_label_conflicts(packages: &[ActivePackage]) -> Vec<ModConflict> {
    struct LabelClaim {
        display_key: String,
        contender: ConflictContender,
    }

    // Map (language_lower, label_hash) -> claims in (load_order, id) ascending order.
    let mut claims: BTreeMap<(String, u32), Vec<LabelClaim>> = BTreeMap::new();

    for pkg in packages {
        let labels_dir = pkg.dir.join("labels");
        if is_reparse_point(&labels_dir) || !labels_dir.is_dir() {
            continue;
        }
        let Ok(rd) = fs::read_dir(&labels_dir) else {
            continue;
        };
        let mut lang_files: Vec<(String, PathBuf)> = Vec::new();
        for entry in rd.flatten() {
            let p = entry.path();
            let Some(fname) = p.file_name().and_then(|s| s.to_str()) else {
                continue;
            };
            if fname.starts_with('.') || is_reparse_point(&p) || !p.is_file() {
                continue;
            }
            let low = fname.to_ascii_lowercase();
            if !low.ends_with(".json") {
                continue;
            }
            let lang = low.trim_end_matches(".json").to_string();
            if lang.is_empty() || lang.len() > 32 {
                continue;
            }
            lang_files.push((lang, p));
        }
        lang_files.sort_by(|a, b| a.0.cmp(&b.0));

        for (lang, path) in lang_files {
            let Some(raw) = read_bounded_utf8(&path, MAX_LABEL_JSON_BYTES) else {
                continue;
            };
            let Ok(Value::Object(map)) = serde_json::from_str::<Value>(raw.trim_start_matches(BOM))
            else {
                continue;
            };
            let fname = path.file_name().and_then(|s| s.to_str()).unwrap_or("");
            let rel_path = format!("packages/{}/labels/{}", pkg.id, fname);
            let mut seen_in_file: HashSet<u32> = HashSet::new();
            for (raw_key, raw_val) in map {
                let Some(text) = raw_val.as_str() else {
                    continue;
                };
                if text.is_empty() || text.len() > 511 {
                    continue;
                }
                let Some((hash, display_key)) = parse_hash_key(&raw_key) else {
                    continue;
                };
                if !seen_in_file.insert(hash) {
                    continue;
                }
                let preview: String = text.chars().take(48).collect();
                let preview = if text.chars().count() > 48 {
                    format!("\"{}…\"", preview)
                } else {
                    format!("\"{}\"", preview)
                };
                claims.entry((lang.clone(), hash)).or_default().push(LabelClaim {
                    display_key,
                    contender: ConflictContender {
                        source: format!("package:{}", pkg.id),
                        package_id: Some(pkg.id.clone()),
                        load_order: Some(pkg.load_order),
                        path: rel_path.clone(),
                        is_winner: false,
                        value_preview: preview,
                    },
                });
            }
        }
    }

    let mut conflicts = Vec::new();
    for ((lang, hash), mut entries) in claims {
        if entries.len() < 2 {
            continue;
        }
        // Per package_labels.hpp: later package in (load_order, id) order wins!
        if let Some(last) = entries.last_mut() {
            last.contender.is_winner = true;
        }
        let winner = entries.last().unwrap().contender.source.clone();
        let hex = format_hex32(hash);
        let label_name = entries
            .last()
            .map(|e| e.display_key.as_str())
            .unwrap_or(&hex);
        let key = if label_name.eq_ignore_ascii_case(&hex) {
            format!("{}: {}", lang, hex)
        } else {
            format!("{}: {} ({})", lang, label_name, hex)
        };
        let overridden: Vec<String> = entries[..entries.len() - 1]
            .iter()
            .map(|e| e.contender.source.clone())
            .collect();
        conflicts.push(ModConflict {
            kind: "label".to_string(),
            severity: "warn".to_string(),
            key: key.clone(),
            winner: winner.clone(),
            winner_rule: "Later (load_order, id) package wins per language text label".to_string(),
            detail: format!(
                "{} wins text label '{}' (overrides {})",
                winner,
                key,
                overridden.join(", ")
            ),
            contenders: entries.into_iter().map(|e| e.contender).collect(),
        });
    }
    conflicts
}

/// 4. Detect duplicate `.asi` plugin filenames across packages, `plugins/`, and legacy `mods/`.
fn detect_plugin_conflicts(runner_dir: &Path, packages: &[ActivePackage]) -> Vec<ModConflict> {
    struct PluginClaim {
        display_name: String,
        priority: u8, // 0 = active package (highest), 1 = plugins/, 2 = legacy mods/
        contender: ConflictContender,
    }

    let mut by_name: BTreeMap<String, Vec<PluginClaim>> = BTreeMap::new();

    // 1. Package-declared plugins in (load_order, id) ascending order (win over flat plugins/).
    for pkg in packages {
        for rel in &pkg.plugins {
            let Some(full) = safe_relative_member(&pkg.dir, rel) else {
                continue;
            };
            let Some(fname) = full.file_name().and_then(|s| s.to_str()) else {
                continue;
            };
            let low = fname.to_ascii_lowercase();
            if !low.ends_with(".asi") {
                continue;
            }
            by_name.entry(low).or_default().push(PluginClaim {
                display_name: fname.to_string(),
                priority: 0,
                contender: ConflictContender {
                    source: format!("package:{}", pkg.id),
                    package_id: Some(pkg.id.clone()),
                    load_order: Some(pkg.load_order),
                    path: format!("packages/{}/{}", pkg.id, rel),
                    is_winner: false,
                    value_preview: String::new(),
                },
            });
        }
    }

    // 2. Standalone plugins/*.asi
    let plugins_dir = runner_dir.join("plugins");
    if !is_reparse_point(&plugins_dir) && plugins_dir.is_dir() {
        if let Ok(rd) = fs::read_dir(&plugins_dir) {
            let mut names: Vec<String> = rd
                .flatten()
                .filter_map(|e| {
                    let p = e.path();
                    if is_reparse_point(&p) || !p.is_file() {
                        return None;
                    }
                    let n = p.file_name()?.to_str()?.to_string();
                    n.to_ascii_lowercase().ends_with(".asi").then_some(n)
                })
                .collect();
            names.sort_by_key(|n| n.to_ascii_lowercase());
            for fname in names {
                let low = fname.to_ascii_lowercase();
                by_name.entry(low).or_default().push(PluginClaim {
                    display_name: fname.clone(),
                    priority: 1,
                    contender: ConflictContender {
                        source: "plugins/".to_string(),
                        package_id: None,
                        load_order: None,
                        path: format!("plugins/{}", fname),
                        is_winner: false,
                        value_preview: String::new(),
                    },
                });
            }
        }
    }

    // 3. Legacy mods/*.asi
    let mods_dir = runner_dir.join("mods");
    if !is_reparse_point(&mods_dir) && mods_dir.is_dir() {
        if let Ok(rd) = fs::read_dir(&mods_dir) {
            let mut names: Vec<String> = rd
                .flatten()
                .filter_map(|e| {
                    let p = e.path();
                    if is_reparse_point(&p) || !p.is_file() {
                        return None;
                    }
                    let n = p.file_name()?.to_str()?.to_string();
                    n.to_ascii_lowercase().ends_with(".asi").then_some(n)
                })
                .collect();
            names.sort_by_key(|n| n.to_ascii_lowercase());
            for fname in names {
                let low = fname.to_ascii_lowercase();
                by_name.entry(low).or_default().push(PluginClaim {
                    display_name: fname.clone(),
                    priority: 2,
                    contender: ConflictContender {
                        source: "mods/ (legacy)".to_string(),
                        package_id: None,
                        load_order: None,
                        path: format!("mods/{}", fname),
                        is_winner: false,
                        value_preview: String::new(),
                    },
                });
            }
        }
    }

    let mut conflicts = Vec::new();
    for (_low, mut claims) in by_name {
        if claims.len() < 2 {
            continue;
        }
        // Stable sort by priority: package-declared (0) > plugins/ (1) > legacy mods/ (2).
        // Within packages, insertion order is already (load_order, id) ascending.
        claims.sort_by_key(|c| c.priority);
        claims[0].contender.is_winner = true;
        let winner = claims[0].contender.source.clone();
        let display_name = claims[0].display_name.clone();
        let dupes: Vec<String> = claims[1..]
            .iter()
            .map(|c| c.contender.path.clone())
            .collect();
        conflicts.push(ModConflict {
            kind: "plugin".to_string(),
            severity: "error".to_string(),
            key: display_name.clone(),
            winner: winner.clone(),
            winner_rule: "Package-declared plugin wins over plugins/ and mods/; earlier (load_order, id) package wins"
                .to_string(),
            detail: format!(
                "Duplicate ASI '{}': {} loads ({} is shadowed/duplicate)",
                display_name,
                claims[0].contender.path,
                dupes.join(", ")
            ),
            contenders: claims.into_iter().map(|c| c.contender).collect(),
        });
    }
    conflicts
}

/// Measure a single package directory's core vs asset-tier byte & file totals.
pub fn measure_package_tiers(pkg_dir: &Path) -> (u64, usize, u64, usize) {
    if is_reparse_point(pkg_dir) || !pkg_dir.is_dir() {
        return (0, 0, 0, 0);
    }
    let mut core_bytes: u64 = 0;
    let mut core_files: usize = 0;
    let mut asset_bytes: u64 = 0;
    let mut asset_files: usize = 0;

    for entry in WalkDir::new(pkg_dir)
        .follow_links(false)
        .into_iter()
        .filter_entry(|e| !is_reparse_point(e.path()))
    {
        let Ok(entry) = entry else {
            continue;
        };
        if !entry.file_type().is_file() {
            continue;
        }
        let Ok(rel) = entry.path().strip_prefix(pkg_dir) else {
            continue;
        };
        let top = rel
            .components()
            .next()
            .map(|c| c.as_os_str().to_string_lossy().to_ascii_lowercase())
            .unwrap_or_default();
        let size = fs::metadata(entry.path()).map(|m| m.len()).unwrap_or(0);
        if PACKAGE_ASSET_DIRS.iter().any(|&d| d == top) {
            asset_bytes = asset_bytes.saturating_add(size);
            asset_files += 1;
        } else {
            core_bytes = core_bytes.saturating_add(size);
            core_files += 1;
        }
    }
    (core_bytes, core_files, asset_bytes, asset_files)
}

fn count_active_scripts(runner_dir: &Path, packages: &[ActivePackage]) -> usize {
    let mut count = 0usize;
    let scripts_dir = runner_dir.join("scripts");
    if !is_reparse_point(&scripts_dir) && scripts_dir.is_dir() {
        if let Ok(rd) = fs::read_dir(&scripts_dir) {
            for item in rd.flatten() {
                let p = item.path();
                if !is_reparse_point(&p)
                    && p.is_file()
                    && p.file_name()
                        .and_then(|s| s.to_str())
                        .is_some_and(|n| n.to_ascii_lowercase().ends_with(".luau"))
                {
                    count += 1;
                }
            }
        }
    }
    for pkg in packages {
        if let Some(ref entry) = pkg.entry {
            if safe_relative_member(&pkg.dir, entry).is_some() {
                count += 1;
            }
        } else if safe_relative_member(&pkg.dir, "scripts/main.luau").is_some() {
            count += 1;
        }
    }
    count
}

fn read_configured_max_scripts(runner_dir: &Path) -> usize {
    let ini_path = runner_dir.join("vise.ini");
    let raw = fs::read_to_string(&ini_path).unwrap_or_default();
    let doc = IniDocument::parse(&raw);
    doc.get("luau", "max_scripts")
        .and_then(|s| s.trim().parse::<usize>().ok())
        .filter(|&v| v > 0)
        .unwrap_or(64)
}

/// Validate VISE 1.4.0 package 512 MiB core / 2 GiB asset caps and 512 script cap.
pub fn validate_install_limits(runner_dir: &Path) -> InstallLimitsReport {
    let packages = scan_active_packages(runner_dir);
    validate_install_limits_with_packages(runner_dir, &packages)
}

fn validate_install_limits_with_packages(
    runner_dir: &Path,
    packages: &[ActivePackage],
) -> InstallLimitsReport {
    let mut checks = Vec::with_capacity(packages.len());
    let mut over_cap = Vec::new();
    for pkg in packages {
        let (core_bytes, core_files, asset_bytes, asset_files) = measure_package_tiers(&pkg.dir);
        let core_over =
            core_bytes > MAX_PACKAGE_CORE_BYTES || core_files > MAX_PACKAGE_CORE_FILES;
        let asset_over =
            asset_bytes > MAX_PACKAGE_ASSET_BYTES || asset_files > MAX_PACKAGE_ASSET_FILES;
        if core_over || asset_over {
            over_cap.push(pkg.id.clone());
        }
        checks.push(PackageCapCheck {
            id: pkg.id.clone(),
            name: pkg.name.clone(),
            load_order: pkg.load_order,
            core_bytes,
            core_files,
            asset_bytes,
            asset_files,
            core_over_cap: core_over,
            asset_over_cap: asset_over,
        });
    }

    let configured_max = read_configured_max_scripts(runner_dir);
    let active_scripts = count_active_scripts(runner_dir, packages);
    let effective_limit = configured_max.min(MAX_LUAU_SCRIPTS);

    InstallLimitsReport {
        package_core_cap_bytes: MAX_PACKAGE_CORE_BYTES,
        package_core_cap_files: MAX_PACKAGE_CORE_FILES,
        package_asset_cap_bytes: MAX_PACKAGE_ASSET_BYTES,
        package_asset_cap_files: MAX_PACKAGE_ASSET_FILES,
        max_scripts_cap: MAX_LUAU_SCRIPTS,
        configured_max_scripts: configured_max,
        active_script_count: active_scripts,
        scripts_over_configured: active_scripts > effective_limit,
        scripts_over_hard_cap: active_scripts > MAX_LUAU_SCRIPTS,
        configured_over_hard_cap: configured_max > MAX_LUAU_SCRIPTS,
        packages: checks,
        over_cap_packages: over_cap,
    }
}

/// Run the full pre-launch conflict scan + cap validation for `runner_dir`.
pub fn scan_pre_launch_conflicts(runner_dir: &Path) -> PreLaunchConflictReport {
    if !runner_dir.is_dir() {
        return PreLaunchConflictReport {
            counts: ConflictCounts::default(),
            conflicts: Vec::new(),
            limits: InstallLimitsReport {
                package_core_cap_bytes: MAX_PACKAGE_CORE_BYTES,
                package_core_cap_files: MAX_PACKAGE_CORE_FILES,
                package_asset_cap_bytes: MAX_PACKAGE_ASSET_BYTES,
                package_asset_cap_files: MAX_PACKAGE_ASSET_FILES,
                max_scripts_cap: MAX_LUAU_SCRIPTS,
                configured_max_scripts: 64,
                ..InstallLimitsReport::default()
            },
        };
    }

    let packages = scan_active_packages(runner_dir);
    let mut conflicts = Vec::new();

    // Order: high-severity duplicate plugins first, then overrides, modshop, labels, patches.
    let plugin_conflicts = detect_plugin_conflicts(runner_dir, &packages);
    let override_conflicts = detect_override_conflicts(runner_dir, &packages);
    let modshop_conflicts = detect_modshop_conflicts(runner_dir, &packages);
    let label_conflicts = detect_label_conflicts(&packages);

    let patch_conflicts_raw = presets::detect_enabled_conflicts(runner_dir).unwrap_or_default();
    let patch_conflicts: Vec<ModConflict> = patch_conflicts_raw
        .into_iter()
        .map(|pc| {
            let key = if pc.field.is_empty() {
                format!("{} · {}", pc.target, pc.path)
            } else {
                format!("{} · {} ({})", pc.target, pc.path, pc.field)
            };
            ModConflict {
                kind: "patch".to_string(),
                severity: "warn".to_string(),
                key,
                winner: pc.mod_b.clone(),
                winner_rule: "Later applied .vpatch.json overwrites the same XML field".to_string(),
                detail: if pc.detail.is_empty() {
                    format!("{} vs {}", pc.mod_a, pc.mod_b)
                } else {
                    pc.detail.clone()
                },
                contenders: vec![
                    ConflictContender {
                        source: pc.mod_a,
                        package_id: None,
                        load_order: None,
                        path: pc.source_a,
                        is_winner: false,
                        value_preview: String::new(),
                    },
                    ConflictContender {
                        source: pc.mod_b,
                        package_id: None,
                        load_order: None,
                        path: pc.source_b,
                        is_winner: true,
                        value_preview: String::new(),
                    },
                ],
            }
        })
        .collect();

    let counts = ConflictCounts {
        plugins: plugin_conflicts.len(),
        overrides: override_conflicts.len(),
        modshop: modshop_conflicts.len(),
        labels: label_conflicts.len(),
        patches: patch_conflicts.len(),
        total: plugin_conflicts.len()
            + override_conflicts.len()
            + modshop_conflicts.len()
            + label_conflicts.len()
            + patch_conflicts.len(),
        errors: 0,
        warnings: 0,
    };

    conflicts.extend(plugin_conflicts);
    conflicts.extend(override_conflicts);
    conflicts.extend(modshop_conflicts);
    conflicts.extend(label_conflicts);
    conflicts.extend(patch_conflicts);

    let errors = conflicts.iter().filter(|c| c.severity == "error").count();
    let warnings = conflicts.len().saturating_sub(errors);
    let counts = ConflictCounts {
        errors,
        warnings,
        ..counts
    };

    let limits = validate_install_limits_with_packages(runner_dir, &packages);

    PreLaunchConflictReport {
        counts,
        conflicts,
        limits,
    }
}

/// Produce a redacted JSON representation of `report` safe for diagnostic bundle exports.
pub fn redacted_conflict_report_json(
    report: &PreLaunchConflictReport,
    redact: impl Fn(&str) -> String,
) -> Value {
    let conflicts: Vec<Value> = report
        .conflicts
        .iter()
        .map(|c| {
            json!({
                "kind": c.kind,
                "severity": c.severity,
                "key": redact(&c.key),
                "winner": redact(&c.winner),
                "winner_rule": c.winner_rule,
                "detail": redact(&c.detail),
                "contenders": c.contenders.iter().map(|ct| json!({
                    "source": redact(&ct.source),
                    "package_id": ct.package_id.as_deref().map(&redact),
                    "load_order": ct.load_order,
                    "path": redact(&ct.path),
                    "is_winner": ct.is_winner,
                    "value_preview": redact(&ct.value_preview),
                })).collect::<Vec<_>>(),
            })
        })
        .collect();
    let mut val = serde_json::to_value(report).unwrap_or_else(|_| json!({}));
    if let Some(obj) = val.as_object_mut() {
        obj.insert("conflicts".to_string(), Value::Array(conflicts));
    }
    val
}

/// Collect a lightweight manifest summary of active packages for diagnostics export.
pub fn summarize_active_packages(runner_dir: &Path) -> Vec<Value> {
    let pkgs = scan_active_packages(runner_dir);
    pkgs.into_iter()
        .map(|p| {
            let (core_bytes, core_files, asset_bytes, asset_files) = measure_package_tiers(&p.dir);
            let mut version = String::new();
            let mp = p.dir.join("vise.mod.json");
            if let Some(raw) = read_bounded_utf8(&mp, 64 * 1024) {
                if let Ok(Value::Object(meta)) =
                    serde_json::from_str::<Value>(raw.trim_start_matches(BOM))
                {
                    if let Some(v) = meta.get("version").and_then(Value::as_str) {
                        version = v.trim().to_string();
                    }
                }
            }
            json!({
                "id": p.id,
                "name": p.name,
                "version": version,
                "load_order": p.load_order,
                "has_entry": p.entry.is_some(),
                "declared_plugins": p.plugins,
                "core_bytes": core_bytes,
                "core_files": core_files,
                "asset_bytes": asset_bytes,
                "asset_files": asset_files,
                "core_over_cap": core_bytes > MAX_PACKAGE_CORE_BYTES || core_files > MAX_PACKAGE_CORE_FILES,
                "asset_over_cap": asset_bytes > MAX_PACKAGE_ASSET_BYTES || asset_files > MAX_PACKAGE_ASSET_FILES,
            })
        })
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;
    use tempfile::TempDir;

    fn write_file(path: &Path, content: &str) {
        if let Some(parent) = path.parent() {
            fs::create_dir_all(parent).unwrap();
        }
        fs::write(path, content).unwrap();
    }

    #[test]
    fn joaat32_matches_known_values() {
        assert_eq!(joaat32_lower("MYCAR_NAME"), joaat32_lower("mycar_name"));
        assert_ne!(joaat32_lower("mycar_name"), 0);
    }

    #[test]
    fn detects_override_conflicts_with_loose_and_load_order_winners() {
        let dir = TempDir::new().unwrap();
        let r = dir.path();

        write_file(
            &r.join("packages/pkg_b/vise.mod.json"),
            r#"{"schema":"vise.mod.v1","id":"pkg_b","name":"Pkg B","load_order":5}"#,
        );
        write_file(&r.join("packages/pkg_b/overrides/common/data/handling.meta"), "b");
        write_file(&r.join("packages/pkg_b/overrides/common/data/weather.xml"), "b");

        write_file(
            &r.join("packages/pkg_a/vise.mod.json"),
            r#"{"schema":"vise.mod.v1","id":"pkg_a","name":"Pkg A","load_order":-2}"#,
        );
        write_file(&r.join("packages/pkg_a/overrides/common/data/handling.meta"), "a");
        write_file(&r.join("packages/pkg_a/overrides/common/data/weather.xml"), "a");

        // Loose mods/ overrides both packages on handling.meta
        write_file(&r.join("mods/common/data/handling.meta"), "loose");

        let report = scan_pre_launch_conflicts(r);
        assert_eq!(report.counts.overrides, 2);

        let handling = report
            .conflicts
            .iter()
            .find(|c| c.kind == "override" && c.key.eq_ignore_ascii_case("common/data/handling.meta"))
            .expect("handling.meta conflict");
        assert_eq!(handling.winner, "mods/ (loose)");
        assert_eq!(handling.contenders.len(), 3);
        assert!(handling.contenders[0].is_winner);
        assert_eq!(handling.contenders[1].package_id.as_deref(), Some("pkg_a"));
        assert_eq!(handling.contenders[2].package_id.as_deref(), Some("pkg_b"));

        let weather = report
            .conflicts
            .iter()
            .find(|c| c.kind == "override" && c.key.eq_ignore_ascii_case("common/data/weather.xml"))
            .expect("weather.xml conflict");
        assert_eq!(weather.winner, "package:pkg_a");
        assert!(weather.contenders[0].is_winner);
        assert!(!weather.contenders[1].is_winner);
    }

    #[test]
    fn detects_modshop_item_key_and_duplicate_id_conflicts() {
        let dir = TempDir::new().unwrap();
        let r = dir.path();

        let shared_hex = format_hex32(joaat32_lower("mycar_hood"));
        write_file(
            &r.join("packages/alpha/vise.mod.json"),
            r#"{"schema":"vise.mod.v1","id":"alpha","load_order":10}"#,
        );
        write_file(
            &r.join("packages/alpha/modshop/alpha.modshop.json"),
            &format!(
                r#"{{"schema":"vise.modshop.v1","id":"alpha_shop","items":[{{"item":"{}","copy":"0x6f41c811"}}]}}"#,
                shared_hex
            ),
        );

        write_file(
            &r.join("packages/beta/vise.mod.json"),
            r#"{"schema":"vise.mod.v1","id":"beta","load_order":1}"#,
        );
        write_file(
            &r.join("packages/beta/modshop/beta.modshop.json"),
            r#"{"schema":"vise.modshop.v1","id":"beta_shop","items":[{"item":"mycar_hood","copy":"0x6f41c811"}]}"#,
        );

        // Loose duplicate modshop id matching alpha_shop
        write_file(
            &r.join("mods/modshop/dup.modshop.json"),
            r#"{"schema":"vise.modshop.v1","id":"alpha_shop","items":[{"item":"other_item","copy":"0x6f41c811"}]}"#,
        );

        let report = scan_pre_launch_conflicts(r);
        assert_eq!(report.counts.modshop, 2);

        let item_c = report
            .conflicts
            .iter()
            .find(|c| c.kind == "modshop" && c.severity == "warn")
            .expect("item collision");
        // beta has load_order=1 < alpha load_order=10, so beta wins!
        assert!(item_c.winner.contains("beta"));
        assert!(item_c.key.contains(&shared_hex));

        let dup_id = report
            .conflicts
            .iter()
            .find(|c| c.kind == "modshop" && c.severity == "error")
            .expect("duplicate id");
        assert!(dup_id.key.contains("alpha_shop"));
        assert!(dup_id.winner.contains("alpha"));
    }

    #[test]
    fn detects_label_conflicts_with_later_package_winning() {
        let dir = TempDir::new().unwrap();
        let r = dir.path();

        let hash_hex = format_hex32(joaat32_lower("MYCAR_NAME"));
        write_file(
            &r.join("packages/base_pkg/vise.mod.json"),
            r#"{"schema":"vise.mod.v1","id":"base_pkg","load_order":0}"#,
        );
        write_file(
            &r.join("packages/base_pkg/labels/american.json"),
            r#"{"MYCAR_NAME":"Base Car"}"#,
        );

        write_file(
            &r.join("packages/override_pkg/vise.mod.json"),
            r#"{"schema":"vise.mod.v1","id":"override_pkg","load_order":5}"#,
        );
        write_file(
            &r.join("packages/override_pkg/labels/american.json"),
            &format!(r#"{{"{}":"Custom Car"}}"#, hash_hex),
        );

        let report = scan_pre_launch_conflicts(r);
        assert_eq!(report.counts.labels, 1);
        let c = &report.conflicts[0];
        assert_eq!(c.kind, "label");
        assert_eq!(c.winner, "package:override_pkg");
        assert!(!c.contenders[0].is_winner);
        assert!(c.contenders[1].is_winner);
    }

    #[test]
    fn detects_duplicate_asi_plugins_with_package_precedence() {
        let dir = TempDir::new().unwrap();
        let r = dir.path();

        write_file(
            &r.join("packages/cool_pkg/vise.mod.json"),
            r#"{"schema":"vise.mod.v1","id":"cool_pkg","load_order":0,"plugins":["plugins/cool.asi"]}"#,
        );
        write_file(&r.join("packages/cool_pkg/plugins/cool.asi"), "MZ");
        write_file(&r.join("plugins/COOL.asi"), "MZ");
        write_file(&r.join("mods/cool.asi"), "MZ");

        let report = scan_pre_launch_conflicts(r);
        assert_eq!(report.counts.plugins, 1);
        assert_eq!(report.counts.errors, 1);
        let c = &report.conflicts[0];
        assert_eq!(c.kind, "plugin");
        assert_eq!(c.severity, "error");
        assert_eq!(c.winner, "package:cool_pkg");
        assert_eq!(c.contenders.len(), 3);
    }

    #[test]
    fn validates_512_script_cap_and_package_caps() {
        let dir = TempDir::new().unwrap();
        let r = dir.path();
        write_file(&r.join("vise.ini"), "[luau]\nmax_scripts = 2\n");
        write_file(&r.join("scripts/a.luau"), "print(1)");
        write_file(&r.join("scripts/b.luau"), "print(2)");
        write_file(&r.join("scripts/c.luau"), "print(3)");

        let limits = validate_install_limits(r);
        assert_eq!(limits.package_core_cap_bytes, 512 * 1024 * 1024);
        assert_eq!(limits.max_scripts_cap, 512);
        assert_eq!(limits.configured_max_scripts, 2);
        assert_eq!(limits.active_script_count, 3);
        assert!(limits.scripts_over_configured);
        assert!(!limits.scripts_over_hard_cap);
    }
}
