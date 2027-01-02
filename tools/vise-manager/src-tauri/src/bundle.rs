//! Sanitized diagnostic support bundle export (`vise.report_bundle.v1`).
//!
//! Builds an atomically replaced ZIP archive (or standalone plain-text `.txt`
//! report) containing:
//! - `diagnostics.txt` (clean human-readable summary of runner profile/health,
//!   active packages/plugins/scripts, 512 MiB / 512 cap validation, pre-launch
//!   conflicts with winners, and log errors/warnings)
//! - `report.json` (OS, app, runner profile/health, package/plugin manifests,
//!   log summary, conflict counts, limits)
//! - `conflicts.json` (redacted pre-launch conflict detector report)
//! - redacted `vise.log` (or a short placeholder note if missing)
//! - redacted `vise.ini` (if present — secret values and user paths stripped)
//! - redacted `vise-bundle.json` (if present)
//! - redacted `mods/.vise_presets.json` (if present)
//!
//! Never includes `.asi`/`.dll` binaries, save files, or unredacted user paths/tokens.

use crate::conflicts::{
    redacted_conflict_report_json, scan_pre_launch_conflicts, summarize_active_packages,
    PreLaunchConflictReport,
};
use crate::ini_edit::IniDocument;
use crate::log_tail::{json_secret_key_re, parse_log_line, summarize_log};
use crate::models::{
    format_size, EnvMap, RunnerInstall, ViseError, ViseResult, APP_NAME, PRESET_MANIFEST_SCHEMA,
    REPORT_BUNDLE_SCHEMA,
};
use crate::runners::{self, RunnerHealthReport};
use chrono::{DateTime, Local, Utc};
use serde_json::{json, Map, Value};
use std::collections::{HashMap, HashSet};
use std::fmt::Write as FmtWrite;
use std::fs::{self, File};
use std::io::Write;
use std::path::{Path, PathBuf};
use zip::write::SimpleFileOptions;
use zip::{CompressionMethod, ZipWriter};

pub use crate::log_tail::{redact_sensitive_text, sanitize_text};

pub const DEFAULT_REPORT_SCHEMA: &str = REPORT_BUNDLE_SCHEMA;
const BOM: char = '\u{feff}';
const REDACTED: &str = "REDACTED";

/// Sanitize a single log line (same rules as [`sanitize_text`]).
pub fn sanitize_line(line: &str, home: Option<&Path>, extra_secrets: &[&str]) -> String {
    sanitize_text(line, home, extra_secrets)
}

/// Return the default support bundle ZIP filename for `runner_dir`.
pub fn default_report_name(runner_dir: &Path) -> String {
    default_report_name_at(runner_dir, Local::now())
}

/// Return the default diagnostics filename for the requested format (`"zip"` or `"txt"`).
pub fn default_diagnostics_name(runner_dir: &Path, format: &str) -> String {
    default_diagnostics_name_at(runner_dir, format, Local::now())
}

/// Deterministic filename helper taking an explicit timestamp.
pub fn default_report_name_at<Tz: chrono::TimeZone>(
    runner_dir: &Path,
    now: DateTime<Tz>,
) -> String
where
    Tz::Offset: std::fmt::Display,
{
    default_diagnostics_name_at(runner_dir, "zip", now)
}

pub fn default_diagnostics_name_at<Tz: chrono::TimeZone>(
    runner_dir: &Path,
    format: &str,
    now: DateTime<Tz>,
) -> String
where
    Tz::Offset: std::fmt::Display,
{
    let stamp = now.format("%Y%m%d-%H%M%S");
    let raw_name = runner_dir
        .file_name()
        .and_then(|n| n.to_str())
        .filter(|s| !s.is_empty())
        .unwrap_or("runner");
    let safe_name: String = raw_name
        .chars()
        .map(|c| {
            if c.is_ascii_alphanumeric() || matches!(c, '-' | '_' | '.') {
                c
            } else {
                '_'
            }
        })
        .collect();
    let safe_name = if safe_name.is_empty() {
        "runner".to_string()
    } else {
        safe_name
    };
    let ext = if format.eq_ignore_ascii_case("txt") {
        "txt"
    } else {
        "zip"
    };
    format!("vise-report-{}-{}.{}", safe_name, stamp, ext)
}

fn sanitize_json_value(value: &Value) -> Value {
    match value {
        Value::String(s) => Value::String(redact_sensitive_text(s)),
        Value::Array(items) => Value::Array(items.iter().map(sanitize_json_value).collect()),
        Value::Object(map) => {
            let mut out = Map::with_capacity(map.len());
            for (key, item) in map {
                if json_secret_key_re().is_match(key) {
                    if let Value::String(s) = item {
                        if !s.is_empty() {
                            out.insert(key.clone(), Value::String(REDACTED.to_string()));
                            continue;
                        }
                    }
                }
                out.insert(key.clone(), sanitize_json_value(item));
            }
            Value::Object(out)
        }
        other => other.clone(),
    }
}

fn read_sanitized_json_file(path: &Path) -> Option<(Value, String)> {
    if !path.is_file() {
        return None;
    }
    let bytes = fs::read(path).ok()?;
    let raw_text = String::from_utf8_lossy(&bytes).into_owned();
    let trimmed = raw_text.trim_start_matches(BOM);

    let parsed = serde_json::from_str::<Value>(trimmed).ok();
    let mut sanitized = redact_sensitive_text(&raw_text);

    if let Some(ref val) = parsed {
        let sanitized_valid =
            serde_json::from_str::<Value>(sanitized.trim_start_matches(BOM)).is_ok();
        if !sanitized_valid {
            let clean_val = sanitize_json_value(val);
            if let Ok(pretty) = serde_json::to_string_pretty(&clean_val) {
                sanitized = format!("{}\n", pretty);
            }
        }
        let sanitized_val = sanitize_json_value(val);
        Some((sanitized_val, sanitized))
    } else {
        Some((json!({}), sanitized))
    }
}

fn redact_ini_text(raw_ini: &str) -> String {
    let mut doc = IniDocument::parse(raw_ini);
    let _ = doc.redact_keys(|_section, key| json_secret_key_re().is_match(key), REDACTED);
    redact_sensitive_text(&doc.render())
}

fn scan_inventory_names(dir: &Path, suffix: &str) -> Vec<String> {
    let entries = match fs::read_dir(dir) {
        Ok(rd) => rd,
        Err(_) => return Vec::new(),
    };
    let mut names = Vec::new();
    for entry in entries.flatten() {
        let path = entry.path();
        if path.is_file() {
            if let Some(name) = path.file_name().and_then(|n| n.to_str()) {
                if name.to_ascii_lowercase().ends_with(suffix) {
                    names.push(name.to_string());
                }
            }
        }
    }
    names.sort_by_key(|n| n.to_ascii_lowercase());
    names
}

fn scan_folder_pair(runner_dir: &Path, folder: &str, suffix: &str) -> (Vec<String>, Vec<String>) {
    let active_dir = runner_dir.join(folder);
    let disabled_dir = active_dir.join(".disabled");
    (
        scan_inventory_names(&active_dir, suffix),
        scan_inventory_names(&disabled_dir, suffix),
    )
}

fn count_files_recursive(dir: &Path, suffix: Option<&str>, depth: usize) -> usize {
    if depth > 8 || !dir.is_dir() {
        return 0;
    }
    let entries = match fs::read_dir(dir) {
        Ok(rd) => rd,
        Err(_) => return 0,
    };
    let mut count = 0usize;
    for entry in entries.flatten() {
        let name = entry.file_name();
        let name_str = name.to_string_lossy();
        if name_str.starts_with('.') {
            continue;
        }
        let Ok(file_type) = entry.file_type() else {
            continue;
        };
        if file_type.is_symlink() {
            continue;
        }
        let path = entry.path();
        if file_type.is_dir() {
            count += count_files_recursive(&path, suffix, depth + 1);
        } else if file_type.is_file() {
            match suffix {
                Some(ext) => {
                    if name_str.to_ascii_lowercase().ends_with(ext) {
                        count += 1;
                    }
                }
                None => count += 1,
            }
        }
    }
    count
}

fn count_packages(runner_dir: &Path) -> usize {
    let pkg_root = runner_dir.join("packages");
    let entries = match fs::read_dir(&pkg_root) {
        Ok(rd) => rd,
        Err(_) => return 0,
    };
    let mut count = 0usize;
    for entry in entries.flatten() {
        let name = entry.file_name();
        if name.to_string_lossy().starts_with('.') {
            continue;
        }
        if entry.file_type().map(|t| t.is_dir()).unwrap_or(false) {
            count += 1;
        }
    }
    count
}

fn collect_preset_manifests(dir: &Path, depth: usize, out: &mut Vec<PathBuf>) {
    if depth > 8 || !dir.is_dir() {
        return;
    }
    let entries = match fs::read_dir(dir) {
        Ok(rd) => rd,
        Err(_) => return,
    };
    let mut children: Vec<PathBuf> = Vec::new();
    for entry in entries.flatten() {
        let name = entry.file_name();
        let name_str = name.to_string_lossy();
        let Ok(ft) = entry.file_type() else {
            continue;
        };
        if ft.is_symlink() {
            continue;
        }
        if ft.is_dir() {
            if !name_str.starts_with('.') {
                children.push(entry.path());
            }
        } else if ft.is_file() && name_str.eq_ignore_ascii_case("preset.json") {
            out.push(entry.path());
        }
    }
    children.sort_by_key(|p| p.to_string_lossy().to_ascii_lowercase());
    for child in children {
        collect_preset_manifests(&child, depth + 1, out);
    }
}

fn scan_presets_summary(runner_dir: &Path) -> Vec<Value> {
    let mods_root = runner_dir.join("mods");
    let patches_root = mods_root.join("patches");
    if !patches_root.is_dir() {
        return Vec::new();
    }

    let mut state_enabled: HashMap<String, bool> = HashMap::new();
    let state_path = mods_root.join(".vise_presets.json");
    if let Ok(bytes) = fs::read(&state_path) {
        let text = String::from_utf8_lossy(&bytes);
        if let Ok(Value::Object(root)) = serde_json::from_str::<Value>(text.trim_start_matches(BOM))
        {
            if let Some(Value::Object(map)) = root.get("enabled") {
                for (k, v) in map {
                    if let Some(b) = v.as_bool() {
                        state_enabled.insert(k.clone(), b);
                    }
                }
            }
        }
    }

    let mut manifests = Vec::new();
    collect_preset_manifests(&patches_root, 0, &mut manifests);
    manifests.sort_by_key(|p| p.to_string_lossy().to_ascii_lowercase());

    let mut seen: HashSet<String> = HashSet::new();
    let mut entries = Vec::new();
    for manifest_path in manifests {
        let Ok(bytes) = fs::read(&manifest_path) else {
            continue;
        };
        let text = String::from_utf8_lossy(&bytes);
        let Ok(Value::Object(data)) = serde_json::from_str::<Value>(text.trim_start_matches(BOM))
        else {
            continue;
        };
        if data.get("schema").and_then(Value::as_str) != Some(PRESET_MANIFEST_SCHEMA) {
            continue;
        }
        let Some(preset_id) = data
            .get("id")
            .and_then(Value::as_str)
            .map(str::trim)
            .filter(|s| !s.is_empty())
        else {
            continue;
        };
        if !seen.insert(preset_id.to_string()) {
            continue;
        }
        let default_enabled = data
            .get("default_enabled")
            .and_then(Value::as_bool)
            .unwrap_or(true);
        let enabled = state_enabled
            .get(preset_id)
            .copied()
            .unwrap_or(default_enabled);
        let title = data
            .get("title")
            .and_then(Value::as_str)
            .filter(|s| !s.is_empty())
            .unwrap_or(preset_id);
        let group = data.get("group").and_then(Value::as_str).unwrap_or("");

        entries.push(json!({
            "id": preset_id,
            "title": redact_sensitive_text(title),
            "enabled": enabled,
            "group": redact_sensitive_text(group),
        }));
    }
    entries
}

fn temp_sibling_path(path: &Path) -> PathBuf {
    let mut os = path.as_os_str().to_os_string();
    os.push(".tmp");
    PathBuf::from(os)
}

fn synthetic_install(runner_dir: &Path, runner_label: &str) -> RunnerInstall {
    runners::add_custom_runner(runner_dir).unwrap_or_else(|_| RunnerInstall {
        id: "runner".to_string(),
        launcher: runner_label.to_string(),
        label: runner_label.to_string(),
        runner_dir: runner_dir.to_path_buf(),
        launcher_dir: None,
        runner_exe: runners::find_runner_exe(runner_dir),
        detected_by: "diagnostics".to_string(),
        source_path: None,
        is_custom: true,
    })
}

fn format_diagnostics_summary_txt(
    app_version: &str,
    runner_label: &str,
    runner_dir_redacted: &str,
    health: &RunnerHealthReport,
    packages: &[Value],
    active_plugins: &[String],
    disabled_plugins: &[String],
    active_scripts: &[String],
    conflicts: &PreLaunchConflictReport,
    log_summary: &Value,
    sanitized_log: &str,
) -> String {
    let mut out = String::with_capacity(4096);
    let _ = writeln!(out, "================================================================");
    let _ = writeln!(out, "VISE Diagnostics Summary ({} v{})", APP_NAME, app_version);
    let _ = writeln!(out, "Generated: {}", Utc::now().format("%Y-%m-%dT%H:%M:%SZ"));
    let _ = writeln!(
        out,
        "OS: {} ({})",
        std::env::consts::OS,
        std::env::consts::ARCH
    );
    let _ = writeln!(out, "================================================================\n");

    let _ = writeln!(out, "[Runner Detection & Health]");
    let _ = writeln!(out, "Label:   {}", redact_sensitive_text(runner_label));
    let _ = writeln!(
        out,
        "Profile: {} ({})",
        health.profile.name, health.profile.variant
    );
    let _ = writeln!(out, "Path:    {}", runner_dir_redacted);
    if let Some(ref cfg) = health.profile.config_file {
        let _ = writeln!(out, "Config:  {}", redact_sensitive_text(cfg));
    }
    if !health.profile.frame_gen_modules.is_empty() {
        let _ = writeln!(
            out,
            "FrameGen: {}",
            health.profile.frame_gen_modules.join(", ")
        );
    }
    let _ = writeln!(
        out,
        "Health:  {} ({} ok, {} warn, {} error)",
        health.status.to_uppercase(),
        health.summary.ok,
        health.summary.warn,
        health.summary.error
    );
    for check in &health.checks {
        let _ = writeln!(
            out,
            "  - [{}] {}: {}",
            check.status.to_uppercase(),
            redact_sensitive_text(&check.title),
            redact_sensitive_text(&check.detail)
        );
        if !check.fix.is_empty() {
            let _ = writeln!(out, "    Fix: {}", redact_sensitive_text(&check.fix));
        }
    }

    let _ = writeln!(out, "\n[VISE 1.4.0 Limits]");
    let _ = writeln!(
        out,
        "Scripts:  {} active / {} configured (hard cap: {})",
        conflicts.limits.active_script_count,
        conflicts.limits.configured_max_scripts,
        conflicts.limits.max_scripts_cap
    );
    let _ = writeln!(
        out,
        "Packages: {} active (core cap: {}, asset cap: {})",
        packages.len(),
        format_size(conflicts.limits.package_core_cap_bytes),
        format_size(conflicts.limits.package_asset_cap_bytes)
    );
    if !conflicts.limits.over_cap_packages.is_empty() {
        let _ = writeln!(
            out,
            "Over-cap packages: {}",
            conflicts.limits.over_cap_packages.join(", ")
        );
    }

    let _ = writeln!(out, "\n[Installed Packages ({})]", packages.len());
    if packages.is_empty() {
        let _ = writeln!(out, "  (none)");
    } else {
        for pkg in packages {
            let id = pkg.get("id").and_then(Value::as_str).unwrap_or("?");
            let ver = pkg.get("version").and_then(Value::as_str).unwrap_or("");
            let order = pkg.get("load_order").and_then(Value::as_i64).unwrap_or(0);
            let core_b = pkg.get("core_bytes").and_then(Value::as_u64).unwrap_or(0);
            let asset_b = pkg.get("asset_bytes").and_then(Value::as_u64).unwrap_or(0);
            let over = pkg
                .get("core_over_cap")
                .and_then(Value::as_bool)
                .unwrap_or(false)
                || pkg
                    .get("asset_over_cap")
                    .and_then(Value::as_bool)
                    .unwrap_or(false);
            let _ = writeln!(
                out,
                "  - {} {} (load_order={}, core={}, assets={}){}",
                redact_sensitive_text(id),
                if ver.is_empty() {
                    String::new()
                } else {
                    format!("v{}", redact_sensitive_text(ver))
                },
                order,
                format_size(core_b),
                format_size(asset_b),
                if over { " [OVER CAP]" } else { "" }
            );
        }
    }

    let _ = writeln!(
        out,
        "\n[Plugins & Scripts] active_plugins={}, disabled_plugins={}, active_scripts={}",
        active_plugins.len(),
        disabled_plugins.len(),
        active_scripts.len()
    );
    if !active_plugins.is_empty() {
        let _ = writeln!(out, "  Active plugins: {}", active_plugins.join(", "));
    }
    if !active_scripts.is_empty() {
        let _ = writeln!(out, "  Active scripts: {}", active_scripts.join(", "));
    }

    let _ = writeln!(
        out,
        "\n[Pre-Launch Mod Conflicts ({} total: {} error, {} warn)]",
        conflicts.counts.total, conflicts.counts.errors, conflicts.counts.warnings
    );
    if conflicts.conflicts.is_empty() {
        let _ = writeln!(out, "  No conflicts detected.");
    } else {
        for c in &conflicts.conflicts {
            let _ = writeln!(
                out,
                "  - [{} / {}] {} -> Winner: {}",
                c.kind.to_uppercase(),
                c.severity.to_uppercase(),
                redact_sensitive_text(&c.key),
                redact_sensitive_text(&c.winner)
            );
            let _ = writeln!(out, "    {}", redact_sensitive_text(&c.detail));
        }
    }

    let _ = writeln!(
        out,
        "\n[vise.log Summary] total={}, errors={}, warnings={}",
        log_summary["total"].as_u64().unwrap_or(0),
        log_summary["errors"].as_u64().unwrap_or(0),
        log_summary["warnings"].as_u64().unwrap_or(0)
    );
    let tail_lines: Vec<&str> = sanitized_log.lines().collect();
    let tail_start = tail_lines.len().saturating_sub(60);
    if !tail_lines.is_empty() {
        let _ = writeln!(out, "\n[Recent vise.log Tail (scrubbed)]");
        for line in &tail_lines[tail_start..] {
            let _ = writeln!(out, "{}", line);
        }
    }

    redact_sensitive_text(&out)
}

/// Collected sanitized payload shared by both `.zip` and `.txt` diagnostics exports.
struct DiagnosticsPayload {
    sanitized_log: String,
    sanitized_ini: Option<String>,
    sanitized_manifest: Option<String>,
    sanitized_presets_state: Option<String>,
    conflicts_text: String,
    diagnostics_txt: String,
    report_text: String,
    zip_files: Vec<String>,
}

fn build_diagnostics_payload(
    runner_dir: &Path,
    app_version: &str,
    runner_label: &str,
    install_opt: Option<&RunnerInstall>,
    game_dir_opt: Option<&Path>,
    env_opt: Option<&EnvMap>,
) -> ViseResult<DiagnosticsPayload> {
    if !runner_dir.is_dir() {
        return Err(ViseError::log_err(format!(
            "runner directory not found: {}",
            runner_dir.display()
        )));
    }

    // 1. Read and redact vise.log (or write a placeholder note if missing).
    let log_path = runner_dir.join("vise.log");
    let (sanitized_log, log_summary) = match fs::read(&log_path) {
        Ok(bytes) => {
            let log_text = String::from_utf8_lossy(&bytes).into_owned();
            let parsed_lines: Vec<_> = log_text
                .lines()
                .enumerate()
                .map(|(idx, line)| parse_log_line(line, idx + 1))
                .collect();
            let summary = summarize_log(&parsed_lines);
            (redact_sensitive_text(&log_text), summary)
        }
        Err(_) => (
            format!(
                "{}: vise.log was not found in the runner directory.\n",
                APP_NAME
            ),
            summarize_log(&[]),
        ),
    };

    // 2. Read and redact vise.ini if present.
    let ini_path = runner_dir.join("vise.ini");
    let sanitized_ini = if ini_path.is_file() {
        fs::read(&ini_path)
            .ok()
            .map(|b| redact_ini_text(&String::from_utf8_lossy(&b)))
    } else {
        None
    };

    // 3. Read and redact vise-bundle.json if present.
    let manifest_path = runner_dir.join("vise-bundle.json");
    let (bundled_manifest, sanitized_manifest) = match read_sanitized_json_file(&manifest_path) {
        Some((val, text)) => (val, Some(text)),
        None => (json!({}), None),
    };

    // 4. Read and redact mods/.vise_presets.json if present.
    let presets_state_path = runner_dir.join("mods").join(".vise_presets.json");
    let sanitized_presets_state =
        read_sanitized_json_file(&presets_state_path).map(|(_, text)| text);

    // 5. Collect safe metadata inventories, conflicts, package manifests, and runner health.
    let (active_plugins, disabled_plugins) = scan_folder_pair(runner_dir, "plugins", ".asi");
    let (active_scripts, disabled_scripts) = scan_folder_pair(runner_dir, "scripts", ".luau");
    let presets = scan_presets_summary(runner_dir);
    let packages_summary: Vec<Value> = summarize_active_packages(runner_dir)
        .into_iter()
        .map(|v| sanitize_json_value(&v))
        .collect();

    let conflict_report = scan_pre_launch_conflicts(runner_dir);
    let conflicts_json = redacted_conflict_report_json(&conflict_report, redact_sensitive_text);
    let conflicts_text = format!(
        "{}\n",
        serde_json::to_string_pretty(&conflicts_json).map_err(|e| {
            ViseError::log_err(format!("Could not serialize conflicts.json: {}", e))
        })?
    );

    let owned_install;
    let install_ref = match install_opt {
        Some(i) => i,
        None => {
            owned_install = synthetic_install(runner_dir, runner_label);
            &owned_install
        }
    };
    let installed_bundle = runners::inspect_install(runner_dir);
    let health = runners::inspect_runner_health_with_conflicts(
        install_ref,
        &installed_bundle,
        game_dir_opt,
        env_opt,
        &conflict_report,
    );
    let health_json = sanitize_json_value(&serde_json::to_value(&health).unwrap_or(json!({})));

    let mods_root = runner_dir.join("mods");
    let models_count = count_files_recursive(&mods_root.join("models"), None, 0);
    let textures_count = count_files_recursive(&mods_root.join("textures"), None, 0);
    let anims_count = count_files_recursive(&mods_root.join("anims"), None, 0);
    let stream_count = count_files_recursive(&mods_root.join("stream"), None, 0);
    let overrides_count = count_files_recursive(&mods_root.join("overrides"), None, 0);
    let patches_count = count_files_recursive(&mods_root.join("patches"), Some(".vpatch.json"), 0);
    let packages_count = count_packages(runner_dir);
    let total_assets = models_count
        + textures_count
        + anims_count
        + stream_count
        + overrides_count
        + patches_count
        + packages_count;

    let mut zip_files: Vec<String> = vec!["vise.log".to_string()];
    if sanitized_ini.is_some() {
        zip_files.push("vise.ini".to_string());
    }
    if sanitized_manifest.is_some() {
        zip_files.push("vise-bundle.json".to_string());
    }
    if sanitized_presets_state.is_some() {
        zip_files.push("mods/.vise_presets.json".to_string());
    }
    zip_files.push("conflicts.json".to_string());
    zip_files.push("diagnostics.txt".to_string());
    zip_files.push("report.json".to_string());

    let resolved_runner = runner_dir
        .canonicalize()
        .unwrap_or_else(|_| runner_dir.to_path_buf());
    let resolved_display = resolved_runner.to_string_lossy();
    let cleaned_runner_display = resolved_display
        .strip_prefix(r"\\?\")
        .unwrap_or(&resolved_display);
    let runner_dir_redacted = redact_sensitive_text(cleaned_runner_display);

    let diagnostics_txt = format_diagnostics_summary_txt(
        app_version,
        runner_label,
        &runner_dir_redacted,
        &health,
        &packages_summary,
        &active_plugins,
        &disabled_plugins,
        &active_scripts,
        &conflict_report,
        &log_summary,
        &sanitized_log,
    );

    let report = json!({
        "schema": DEFAULT_REPORT_SCHEMA,
        "generated_at": Utc::now().format("%Y-%m-%dT%H:%M:%SZ").to_string(),
        "app_name": APP_NAME,
        "app_version": app_version,
        "runner_label": redact_sensitive_text(runner_label),
        "runner_dir": runner_dir_redacted,
        "runner_health": health_json,
        "os": {
            "os": std::env::consts::OS,
            "arch": std::env::consts::ARCH,
            "family": std::env::consts::FAMILY,
        },
        "log_summary": log_summary,
        "bundled_manifest": bundled_manifest,
        "packages": packages_summary,
        "active_plugins": active_plugins,
        "disabled_plugins": disabled_plugins,
        "active_scripts": active_scripts,
        "disabled_scripts": disabled_scripts,
        "presets": presets,
        "conflicts": conflicts_json,
        "counts": {
            "active_plugins": active_plugins.len(),
            "disabled_plugins": disabled_plugins.len(),
            "active_scripts": active_scripts.len(),
            "disabled_scripts": disabled_scripts.len(),
            "presets": presets.len(),
            "conflicts": conflict_report.counts.total,
            "assets": {
                "models": models_count,
                "textures": textures_count,
                "anims": anims_count,
                "stream": stream_count,
                "overrides": overrides_count,
                "patches": patches_count,
                "packages": packages_count,
                "total": total_assets,
            },
        },
        "files": zip_files,
    });
    let report_text = format!(
        "{}\n",
        serde_json::to_string_pretty(&report)
            .map_err(|e| ViseError::log_err(format!("Could not serialize report.json: {}", e)))?
    );

    Ok(DiagnosticsPayload {
        sanitized_log,
        sanitized_ini,
        sanitized_manifest,
        sanitized_presets_state,
        conflicts_text,
        diagnostics_txt,
        report_text,
        zip_files,
    })
}

/// Export a clean, redacted diagnostic support ZIP bundle.
///
/// Returns `{ "path": ..., "size": ..., "files": [...] }`.
pub fn export_support_bundle(
    runner_dir: &Path,
    dest_zip: &Path,
    app_version: &str,
    runner_label: &str,
) -> ViseResult<Value> {
    export_support_bundle_with_context(runner_dir, dest_zip, app_version, runner_label, None, None, None)
}

/// Export a clean, redacted diagnostic support ZIP bundle with full runner/env context.
pub fn export_support_bundle_with_context(
    runner_dir: &Path,
    dest_zip: &Path,
    app_version: &str,
    runner_label: &str,
    install_opt: Option<&RunnerInstall>,
    game_dir_opt: Option<&Path>,
    env_opt: Option<&EnvMap>,
) -> ViseResult<Value> {
    let payload = build_diagnostics_payload(
        runner_dir,
        app_version,
        runner_label,
        install_opt,
        game_dir_opt,
        env_opt,
    )?;

    let tmp_path = temp_sibling_path(dest_zip);
    if let Some(parent) = dest_zip.parent() {
        if !parent.as_os_str().is_empty() {
            fs::create_dir_all(parent)?;
        }
    }
    if tmp_path.exists() {
        let _ = fs::remove_file(&tmp_path);
    }

    let write_res = (|| -> ViseResult<()> {
        let file = File::create(&tmp_path)?;
        let mut archive = ZipWriter::new(file);
        let options = SimpleFileOptions::default().compression_method(CompressionMethod::Deflated);

        let mut add_entry = |name: &str, content: &str| -> ViseResult<()> {
            archive
                .start_file(name, options)
                .map_err(|e| ViseError::log_err(format!("ZIP write error ({}): {}", name, e)))?;
            archive.write_all(content.as_bytes())?;
            Ok(())
        };

        add_entry("vise.log", &payload.sanitized_log)?;
        if let Some(ref ini_text) = payload.sanitized_ini {
            add_entry("vise.ini", ini_text)?;
        }
        if let Some(ref manifest_text) = payload.sanitized_manifest {
            add_entry("vise-bundle.json", manifest_text)?;
        }
        if let Some(ref presets_state_text) = payload.sanitized_presets_state {
            add_entry("mods/.vise_presets.json", presets_state_text)?;
        }
        add_entry("conflicts.json", &payload.conflicts_text)?;
        add_entry("diagnostics.txt", &payload.diagnostics_txt)?;
        add_entry("report.json", &payload.report_text)?;

        let mut finished = archive
            .finish()
            .map_err(|e| ViseError::log_err(format!("ZIP finalize error: {}", e)))?;
        finished.flush()?;
        finished.sync_all()?;
        drop(finished);

        fs::rename(&tmp_path, dest_zip)?;
        Ok(())
    })();

    if let Err(err) = write_res {
        let _ = fs::remove_file(&tmp_path);
        return Err(err);
    }

    let size = fs::metadata(dest_zip).map(|m| m.len()).unwrap_or(0);
    Ok(json!({
        "path": dest_zip.to_string_lossy().to_string(),
        "size": size,
        "format": "zip",
        "files": payload.zip_files,
    }))
}

/// Export a standalone scrubbed plain-text diagnostics summary (`.txt`), ideal for
/// quick one-click sharing in Fluxer or GitHub issues.
pub fn export_diagnostics_text(
    runner_dir: &Path,
    dest_txt: &Path,
    app_version: &str,
    runner_label: &str,
    install_opt: Option<&RunnerInstall>,
    game_dir_opt: Option<&Path>,
    env_opt: Option<&EnvMap>,
) -> ViseResult<Value> {
    let payload = build_diagnostics_payload(
        runner_dir,
        app_version,
        runner_label,
        install_opt,
        game_dir_opt,
        env_opt,
    )?;

    let tmp_path = temp_sibling_path(dest_txt);
    if let Some(parent) = dest_txt.parent() {
        if !parent.as_os_str().is_empty() {
            fs::create_dir_all(parent)?;
        }
    }
    if tmp_path.exists() {
        let _ = fs::remove_file(&tmp_path);
    }

    let write_res = (|| -> ViseResult<()> {
        let mut file = File::create(&tmp_path)?;
        file.write_all(payload.diagnostics_txt.as_bytes())?;
        file.flush()?;
        file.sync_all()?;
        drop(file);
        fs::rename(&tmp_path, dest_txt)?;
        Ok(())
    })();

    if let Err(err) = write_res {
        let _ = fs::remove_file(&tmp_path);
        return Err(err);
    }

    let size = fs::metadata(dest_txt).map(|m| m.len()).unwrap_or(0);
    Ok(json!({
        "path": dest_txt.to_string_lossy().to_string(),
        "size": size,
        "format": "txt",
        "files": ["diagnostics.txt"],
    }))
}

#[cfg(test)]
mod tests {
    use super::*;
    use chrono::TimeZone;
    use std::io::Read;
    use tempfile::TempDir;
    use zip::ZipArchive;

    fn read_zip_entries(path: &Path) -> HashMap<String, String> {
        let file = File::open(path).unwrap();
        let mut archive = ZipArchive::new(file).unwrap();
        let mut map = HashMap::new();
        for i in 0..archive.len() {
            let mut entry = archive.by_index(i).unwrap();
            let mut buf = String::new();
            entry.read_to_string(&mut buf).unwrap();
            map.insert(entry.name().to_string(), buf);
        }
        map
    }

    #[test]
    fn default_report_name_format() {
        let dt = Utc.with_ymd_and_hms(2026, 1, 2, 3, 4, 5).unwrap();
        assert_eq!(
            default_report_name_at(Path::new(r"C:\some\runner"), dt),
            "vise-report-runner-20260102-030405.zip"
        );
        assert_eq!(
            default_diagnostics_name_at(Path::new(r"C:\some\runner"), "txt", dt),
            "vise-report-runner-20260102-030405.txt"
        );
    }

    #[test]
    fn export_support_bundle_redacts_secrets_and_includes_conflicts_and_health() {
        let dir = TempDir::new().unwrap();
        let runner = dir.path().join("myrunner");
        fs::create_dir_all(runner.join("plugins").join(".disabled")).unwrap();
        fs::create_dir_all(runner.join("scripts").join(".disabled")).unwrap();
        fs::create_dir_all(runner.join("mods").join("patches").join("demo")).unwrap();
        fs::create_dir_all(runner.join("mods").join("textures")).unwrap();
        fs::create_dir_all(runner.join("saves")).unwrap();
        fs::create_dir_all(runner.join("packages").join("pkg_a").join("overrides").join("common")).unwrap();
        fs::create_dir_all(runner.join("packages").join("pkg_b").join("overrides").join("common")).unwrap();

        fs::write(runner.join("vesper.exe"), b"MZ").unwrap();
        fs::write(runner.join("vesper_engine.dll"), b"MZ").unwrap();
        fs::write(
            runner.join("packages/pkg_a/vise.mod.json"),
            r#"{"schema":"vise.mod.v1","id":"pkg_a","name":"Pkg A","version":"1.0","load_order":0}"#,
        )
        .unwrap();
        fs::write(runner.join("packages/pkg_a/overrides/common/a.meta"), "a").unwrap();
        fs::write(
            runner.join("packages/pkg_b/vise.mod.json"),
            r#"{"schema":"vise.mod.v1","id":"pkg_b","name":"Pkg B","version":"2.0","load_order":2}"#,
        )
        .unwrap();
        fs::write(runner.join("packages/pkg_b/overrides/common/a.meta"), "b").unwrap();

        fs::write(
            runner.join("vise.log"),
            concat!(
                "[INFO] VISE 1.4.0 starting\n",
                "[DEBUG] config loaded from C:\\Users\\Aryan\\AppData\\Local\\VISE\\vise.ini\n",
                "[ERROR] [vise-luau] Authorization: Bearer topsecret123\n",
                "[WARN] [vise-vfs] token = \"ab#cd;ef\"\n",
            ),
        )
        .unwrap();
        fs::write(
            runner.join("vise.ini"),
            concat!(
                "[vise]\n",
                "tick_hz = 60\n",
                "custom_dir = C:\\Users\\Aryan\\Games\\GTAVI\n",
                "[dev_bridge]\n",
                "token = old spaced secret\n",
                "token = \"super-secret-ini-token\" # keep comment\n",
                "password = my spaced secret # trailing\n",
            ),
        )
        .unwrap();
        fs::write(
            runner.join("vise-bundle.json"),
            r#"{"schema":"vise.bundle_manifest.v1","version":"1.4.0","note":"Authorization: Bearer leak999"}"#,
        )
        .unwrap();
        fs::write(
            runner.join("mods").join(".vise_presets.json"),
            r#"{"schema":"vise.xml_preset_state.v1","enabled":{"demo":true}}"#,
        )
        .unwrap();
        fs::write(
            runner.join("mods").join("patches").join("demo").join("preset.json"),
            r#"{"schema":"vise.xml_preset.v1","id":"demo","title":"Demo Preset","group":"gfx","patches":["a.vpatch.json"]}"#,
        )
        .unwrap();
        fs::write(
            runner.join("mods").join("patches").join("demo").join("a.vpatch.json"),
            "{}",
        )
        .unwrap();
        fs::write(runner.join("mods").join("textures").join("skin.dgtex"), b"DGTX").unwrap();
        fs::write(runner.join("plugins").join("vise-menu.asi"), b"MZ-BINARY").unwrap();
        fs::write(runner.join("plugins").join(".disabled").join("old.asi"), b"MZ-OLD").unwrap();
        fs::write(runner.join("scripts").join("hello.luau"), "print('hi')\n").unwrap();
        fs::write(runner.join("scripts").join(".disabled").join("off.luau"), "print('off')\n").unwrap();
        fs::write(runner.join("saves").join("slot1.sav"), b"PRIVATE-SAVE-DATA").unwrap();

        let dest = dir.path().join("out").join("support.zip");
        let meta = export_support_bundle(&runner, &dest, "1.4.0", "Vesper 2.0").unwrap();
        assert!(dest.is_file());
        assert!(!temp_sibling_path(&dest).exists());
        assert!(meta["size"].as_u64().unwrap() > 0);
        assert_eq!(
            meta["files"],
            json!([
                "vise.log",
                "vise.ini",
                "vise-bundle.json",
                "mods/.vise_presets.json",
                "conflicts.json",
                "diagnostics.txt",
                "report.json"
            ])
        );

        let entries = read_zip_entries(&dest);
        assert_eq!(entries.len(), 7);
        assert!(!entries.keys().any(|k| k.ends_with(".asi") || k.contains("saves")));

        for (name, content) in &entries {
            for secret in [
                "Aryan",
                "topsecret123",
                "ab#cd;ef",
                "old spaced secret",
                "super-secret-ini-token",
                "my spaced secret",
                "leak999",
                "PRIVATE-SAVE-DATA",
                "MZ-BINARY",
            ] {
                assert!(
                    !content.contains(secret),
                    "secret {secret:?} leaked into {name}:\n{content}"
                );
            }
        }

        // conflicts.json & diagnostics.txt include the override conflict and Vesper 2.0 profile!
        let conflicts_json: Value = serde_json::from_str(&entries["conflicts.json"]).unwrap();
        assert_eq!(conflicts_json["counts"]["overrides"], 1);
        assert_eq!(conflicts_json["conflicts"][0]["winner"], "package:pkg_a");
        assert!(entries["diagnostics.txt"].contains("Vesper 2.0"));
        assert!(entries["diagnostics.txt"].contains("package:pkg_a"));

        // Plain-text export works cleanly too and scrubs secrets.
        let dest_txt = dir.path().join("out").join("diag.txt");
        let txt_meta =
            export_diagnostics_text(&runner, &dest_txt, "1.4.0", "Vesper 2.0", None, None, None)
                .unwrap();
        assert_eq!(txt_meta["format"], "txt");
        let txt = fs::read_to_string(&dest_txt).unwrap();
        assert!(txt.contains("Vesper 2.0"));
        assert!(!txt.contains("Aryan"));
        assert!(!txt.contains("topsecret123"));

        // report.json checks.
        let report: Value = serde_json::from_str(&entries["report.json"]).unwrap();
        assert_eq!(report["schema"], REPORT_BUNDLE_SCHEMA);
        assert_eq!(report["app_version"], "1.4.0");
        assert_eq!(report["runner_health"]["profile"]["id"], "vesper_2_0");
        assert_eq!(report["packages"].as_array().unwrap().len(), 2);
        assert_eq!(report["counts"]["conflicts"], 1);
    }

    #[test]
    fn export_handles_missing_optional_files_and_missing_runner() {
        let dir = TempDir::new().unwrap();
        let missing_runner = dir.path().join("does-not-exist");
        let dest = dir.path().join("nope.zip");
        assert!(export_support_bundle(&missing_runner, &dest, "1.4.0", "Test").is_err());
        assert!(!dest.exists());

        let empty_runner = dir.path().join("empty_runner");
        fs::create_dir_all(&empty_runner).unwrap();
        let dest2 = dir.path().join("minimal.zip");
        let meta = export_support_bundle(&empty_runner, &dest2, "1.4.0", "Minimal").unwrap();
        assert_eq!(
            meta["files"],
            json!(["vise.log", "conflicts.json", "diagnostics.txt", "report.json"])
        );

        let entries = read_zip_entries(&dest2);
        assert!(entries["vise.log"].contains("not found"));
        let report: Value = serde_json::from_str(&entries["report.json"]).unwrap();
        assert_eq!(report["log_summary"]["total"], 0);
        assert_eq!(report["bundled_manifest"], json!({}));
    }
}
