//! Runner profiles and pre-launch health diagnostics for VISE Manager 1.4.0.
//!
//! Recognizes exact runner profiles — including Vesper 1.2.1, Vesper 2.0,
//! Darner, WingVIn, and EngineHook — and runs doctor-grade health checks
//! covering layout conflicts, Frame Generation compatibility, 512 MiB package /
//! 512 script cap validation, and pre-launch mod conflicts.

use super::{
    configured_data_dir, find_launch_target, is_native_mode_dir, layout_warning,
    resolve_game_folder, safe_file, PROXY_ENABLED_NAME,
};
use crate::conflicts::{
    scan_pre_launch_conflicts, ConflictCounts, InstallLimitsReport, PreLaunchConflictReport,
};
use crate::ini_edit::IniDocument;
use crate::models::{format_size, EnvMap, InstalledBundle, RunnerInstall};
use crate::mods::{is_reparse_point, MAX_LUAU_SCRIPTS, MAX_PACKAGE_CORE_BYTES};
use crate::updater;
use serde::{Deserialize, Serialize};
use std::fs;
use std::path::Path;

/// Matches `core/include/vise/frame_gen_compat.hpp` and `scripts/vise-manage.py`.
pub const FRAME_GEN_MODULE_FILES: &[&str] = &[
    "sl.interposer.dll",
    "sl.dlss_g.dll",
    "sl.dlssg.dll",
    "nvngx_dlssg.dll",
    "amd_fidelityfx_dx12.dll",
    "amd_fidelityfx_framegeneration_dx12.dll",
    "ffx_framegeneration_dx12.dll",
    "ffx_frameinterpolation_x64.dll",
    "libxess_fg.dll",
];

pub const FRAME_GEN_SUBDIRS: &[&str] = &[
    "plugins",
    "mods",
    "bin",
    "streamline",
    "nvidia",
    "ngx",
    "_nvngx",
    "xess",
    "dlss",
    "fsr",
    "upscalers",
];

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct RunnerProfileInfo {
    pub id: String,      // "vesper_2_0" | "vesper_1_2_1" | "darner" | "wingvin" | "enginehook" | ...
    pub name: String,    // "Vesper 2.0", "Vesper 1.2.1", "Darner", "WingVIn", "EngineHook", ...
    pub variant: String, // e.g. "Native Engine", "Classic", "Bundled VISE", "Script Hook"
    pub notes: Vec<String>,
    pub config_file: Option<String>,
    pub data_dir: Option<String>,
    pub launch_target: Option<String>,
    pub frame_gen_modules: Vec<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct HealthCheck {
    pub id: String,
    pub status: String, // "ok" | "warn" | "error"
    pub title: String,
    pub detail: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub fix: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default, PartialEq, Eq)]
pub struct HealthSummary {
    pub ok: usize,
    pub warn: usize,
    pub error: usize,
    pub total: usize,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct RunnerHealthReport {
    pub status: String, // "healthy" | "warning" | "error"
    pub summary: HealthSummary,
    pub profile: RunnerProfileInfo,
    pub checks: Vec<HealthCheck>,
    pub conflict_counts: ConflictCounts,
    pub limits: InstallLimitsReport,
}

fn has_exe_prefix(runner_dir: &Path, runner_exe: Option<&Path>, prefix: &str) -> bool {
    if let Some(exe) = runner_exe {
        if let Some(name) = exe.file_name().and_then(|s| s.to_str()) {
            if name.to_ascii_lowercase().starts_with(prefix) {
                return true;
            }
        }
    }
    let Ok(rd) = fs::read_dir(runner_dir) else {
        return false;
    };
    for entry in rd.flatten() {
        let p = entry.path();
        if !safe_file(&p) {
            continue;
        }
        if let Some(name) = p.file_name().and_then(|s| s.to_str()) {
            let low = name.to_ascii_lowercase();
            if low.ends_with(".exe") && low.starts_with(prefix) {
                return true;
            }
        }
    }
    false
}

/// Detect DLSS/FSR/XeSS Frame Generation modules in `runner_dir` and known subdirs.
pub fn detect_frame_gen_modules(runner_dir: &Path) -> Vec<String> {
    if !runner_dir.is_dir() || is_reparse_point(runner_dir) {
        return Vec::new();
    }
    let mut found = Vec::new();
    for &dll in FRAME_GEN_MODULE_FILES {
        let direct = runner_dir.join(dll);
        if safe_file(&direct) && !is_reparse_point(&direct) {
            found.push(dll.to_string());
            continue;
        }
        for &sub in FRAME_GEN_SUBDIRS {
            let cand = runner_dir.join(sub).join(dll);
            if safe_file(&cand) && !is_reparse_point(&cand) {
                found.push(format!("{}/{}", sub, dll));
                break;
            }
        }
    }
    found
}

fn find_runner_config_file(runner_dir: &Path, launcher_dir: Option<&Path>) -> Option<String> {
    const CANDIDATES: &[&str] = &[
        "vesper.toml",
        "enginehook.toml",
        "darner.toml",
        "wingvin.toml",
        "config.toml",
        "larp.toml",
        "victory.toml",
    ];
    for dir in [Some(runner_dir), launcher_dir, runner_dir.parent()]
        .into_iter()
        .flatten()
    {
        for &name in CANDIDATES {
            let p = dir.join(name);
            if safe_file(&p) && !is_reparse_point(&p) {
                return Some(name.to_string());
            }
        }
    }
    None
}

/// Identify the runner profile (Vesper 2.0, Vesper 1.2.1, Darner, WingVIn, EngineHook, etc.).
pub fn detect_runner_profile(
    install: &RunnerInstall,
    env: Option<&EnvMap>,
) -> RunnerProfileInfo {
    let dir = &install.runner_dir;
    let launcher_low = install.launcher.to_ascii_lowercase();
    let exe_ref = install.runner_exe.as_deref();
    let frame_gen = detect_frame_gen_modules(dir);
    let config_file = find_runner_config_file(dir, install.launcher_dir.as_deref());
    let data_dir = configured_data_dir(install, env).map(|p| p.to_string_lossy().into_owned());
    let launch_target = find_launch_target(
        dir,
        exe_ref,
        install.launcher_dir.as_deref(),
        env,
    )
    .map(|t| t.path.to_string_lossy().into_owned());

    let mut notes = Vec::new();

    // 1. Vesper 2.0 vs Vesper 1.2.1
    if launcher_low == "vesper" || has_exe_prefix(dir, exe_ref, "vesper") {
        let is_v2 = safe_file(&dir.join("vesper_engine.dll"))
            || exe_ref
                .and_then(|p| p.file_name())
                .and_then(|s| s.to_str())
                .is_some_and(|n| n.to_ascii_lowercase().contains("2.0"));
        if is_v2 {
            notes.push("Vesper 2.0 native engine detected (vesper_engine.dll).".to_string());
            if dir.join("VesperLauncher.exe").is_file()
                || dir
                    .parent()
                    .is_some_and(|p| safe_file(&p.join("VesperLauncher.exe")))
            {
                notes.push("Launches through VesperLauncher.exe while VISE sits beside vesper.exe.".to_string());
            }
            return RunnerProfileInfo {
                id: "vesper_2_0".to_string(),
                name: "Vesper 2.0".to_string(),
                variant: "Native Engine".to_string(),
                notes,
                config_file,
                data_dir,
                launch_target,
                frame_gen_modules: frame_gen,
            };
        } else {
            notes.push("Classic Vesper 1.2.1 runner layout.".to_string());
            return RunnerProfileInfo {
                id: "vesper_1_2_1".to_string(),
                name: "Vesper 1.2.1".to_string(),
                variant: "Classic".to_string(),
                notes,
                config_file,
                data_dir,
                launch_target,
                frame_gen_modules: frame_gen,
            };
        }
    }

    // 2. EngineHook
    if launcher_low == "enginehook" || has_exe_prefix(dir, exe_ref, "enginehook") {
        notes.push(
            "After a crash or force-close, EngineHook disables mods until re-enabled on its Mods page."
                .to_string(),
        );
        notes.push(
            "DirectStorage texture/range hooks are skipped automatically for EngineHook stability."
                .to_string(),
        );
        return RunnerProfileInfo {
            id: "enginehook".to_string(),
            name: "EngineHook".to_string(),
            variant: "Direct GUI".to_string(),
            notes,
            config_file,
            data_dir,
            launch_target,
            frame_gen_modules: frame_gen,
        };
    }

    // 3. WingVIn
    if launcher_low == "wingvin" || has_exe_prefix(dir, exe_ref, "wingvin") {
        let has_bundled = safe_file(&dir.join("mods").join("vise").join("vise.dll"));
        let variant = if has_bundled {
            notes.push(
                "WingVIn bundles VISE in mods\\vise\\vise.dll; keep only one VISE copy active."
                    .to_string(),
            );
            "Bundled VISE".to_string()
        } else {
            notes.push("Portable WingVIn runner layout.".to_string());
            "Standalone".to_string()
        };
        return RunnerProfileInfo {
            id: "wingvin".to_string(),
            name: "WingVIn".to_string(),
            variant,
            notes,
            config_file,
            data_dir,
            launch_target,
            frame_gen_modules: frame_gen,
        };
    }

    // 4. Darner
    if launcher_low == "darner" || has_exe_prefix(dir, exe_ref, "darner") {
        let in_native = dir
            .file_name()
            .and_then(|s| s.to_str())
            .is_some_and(|n| n.eq_ignore_ascii_case("native"));
        let variant = if in_native || is_native_mode_dir(dir) {
            notes.push("Darner native runtime layout (native\\ takes XInput precedence).".to_string());
            "Native Runtime".to_string()
        } else {
            notes.push("Darner root runtime layout.".to_string());
            "Standard".to_string()
        };
        return RunnerProfileInfo {
            id: "darner".to_string(),
            name: "Darner".to_string(),
            variant,
            notes,
            config_file,
            data_dir,
            launch_target,
            frame_gen_modules: frame_gen,
        };
    }

    // 5. Script hook hosts (Kelvaroq / Coroq)
    if updater::is_script_hook_install(install).is_some() {
        notes.push("Uses VISE script-hook DLL instead of xinput1_4.dll proxy.".to_string());
        return RunnerProfileInfo {
            id: format!("hook_{}", launcher_low),
            name: install.launcher.clone(),
            variant: "Script Hook".to_string(),
            notes,
            config_file,
            data_dir,
            launch_target,
            frame_gen_modules: frame_gen,
        };
    }

    // 6. Generic / other supported runners
    let variant = if is_native_mode_dir(dir) {
        "Native Build".to_string()
    } else {
        "Standard".to_string()
    };
    RunnerProfileInfo {
        id: launcher_low.replace(|c: char| !c.is_ascii_alphanumeric(), "_"),
        name: install.launcher.clone(),
        variant,
        notes,
        config_file,
        data_dir,
        launch_target,
        frame_gen_modules: frame_gen,
    }
}

fn read_frame_gen_compat(runner_dir: &Path) -> String {
    let ini_path = runner_dir.join("vise.ini");
    let raw = fs::read_to_string(&ini_path).unwrap_or_default();
    let doc = IniDocument::parse(&raw);
    doc.get("vise", "frame_gen_compat")
        .map(|s| s.trim().to_ascii_lowercase())
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| "auto".to_string())
}

/// Inspect full runner health, combining profile detection, layout guards,
/// Frame-Gen compatibility, 512 MiB / 512 cap validation, and pre-launch conflicts.
pub fn inspect_runner_health_with_conflicts(
    install: &RunnerInstall,
    bundle: &InstalledBundle,
    game_dir_setting: Option<&Path>,
    env: Option<&EnvMap>,
    conflict_report: &PreLaunchConflictReport,
) -> RunnerHealthReport {
    let dir = &install.runner_dir;
    let profile = detect_runner_profile(install, env);
    let is_script_hook = updater::is_script_hook_install(install).is_some();
    let mut checks: Vec<HealthCheck> = Vec::new();

    // 1. Runner profile & launch executable
    if profile.launch_target.is_some() {
        checks.push(HealthCheck {
            id: "runner.profile".to_string(),
            status: "ok".to_string(),
            title: format!("Runner Profile: {} ({})", profile.name, profile.variant),
            detail: profile
                .notes
                .first()
                .cloned()
                .unwrap_or_else(|| format!("Detected {} launch target.", profile.name)),
            fix: String::new(),
        });
    } else {
        checks.push(HealthCheck {
            id: "runner.profile".to_string(),
            status: "warn".to_string(),
            title: format!("Runner Profile: {} — Launch target missing", profile.name),
            detail: "No runnable executable or launch script was found in this runner folder."
                .to_string(),
            fix: "Verify the runner folder path or re-add the runner from Play.".to_string(),
        });
    }

    // 2. VISE installation & proxy status
    let has_hook_dll = safe_file(&dir.join("vise_kelvaroq_hook.dll"));
    let has_proxy_enabled = safe_file(&dir.join(PROXY_ENABLED_NAME));
    let has_proxy_disabled = safe_file(&dir.join("xinput1_4.dll.off"));
    if is_script_hook {
        if has_hook_dll {
            checks.push(HealthCheck {
                id: "vise.install".to_string(),
                status: "ok".to_string(),
                title: "VISE Script Hook installed".to_string(),
                detail: format!(
                    "VISE {} script hook is present.",
                    bundle.version.as_deref().unwrap_or("installed")
                ),
                fix: String::new(),
            });
        } else {
            checks.push(HealthCheck {
                id: "vise.install".to_string(),
                status: "warn".to_string(),
                title: "VISE Script Hook not installed".to_string(),
                detail: "vise_kelvaroq_hook.dll was not found yet.".to_string(),
                fix: "Click Install VISE on the Play page.".to_string(),
            });
        }
    } else if bundle.version.is_some() && has_proxy_enabled {
        checks.push(HealthCheck {
            id: "vise.install".to_string(),
            status: "ok".to_string(),
            title: format!(
                "VISE {} active",
                bundle.version.as_deref().unwrap_or("installed")
            ),
            detail: "xinput1_4.dll proxy is enabled and vise-bundle.json is valid.".to_string(),
            fix: String::new(),
        });
    } else if has_proxy_disabled {
        checks.push(HealthCheck {
            id: "vise.install".to_string(),
            status: "warn".to_string(),
            title: "VISE Proxy disabled".to_string(),
            detail: "xinput1_4.dll is currently parked as xinput1_4.dll.off.".to_string(),
            fix: "Toggle VISE Proxy ON from the Play page before launching.".to_string(),
        });
    } else if bundle.error.is_some() {
        checks.push(HealthCheck {
            id: "vise.install".to_string(),
            status: "error".to_string(),
            title: "VISE bundle manifest issue".to_string(),
            detail: bundle.error.clone().unwrap_or_default(),
            fix: "Click Reinstall on the Play page to repair core VISE files.".to_string(),
        });
    } else {
        checks.push(HealthCheck {
            id: "vise.install".to_string(),
            status: "warn".to_string(),
            title: "VISE not installed".to_string(),
            detail: "No active VISE installation detected in this runner folder.".to_string(),
            fix: "Click Install VISE on the Play page.".to_string(),
        });
    }

    // 3. Runner-specific layout warnings (Darner competing copies, WingVIn bundled+proxy, EngineHook mods/ViceHook.dll, etc.)
    if let Some(warning) = layout_warning(dir) {
        checks.push(HealthCheck {
            id: "runner.layout".to_string(),
            status: "warn".to_string(),
            title: "Runner layout warning".to_string(),
            detail: warning,
            fix: "Resolve competing VISE/ViceHook copies before launching.".to_string(),
        });
    }

    // 4. Game folder resolution (for non-hook runners)
    if !is_script_hook {
        let resolved_game =
            resolve_game_folder(dir, install.launcher_dir.as_deref(), game_dir_setting, env);
        if resolved_game.is_some() {
            checks.push(HealthCheck {
                id: "runner.game_dir".to_string(),
                status: "ok".to_string(),
                title: "GTA VI 1.0.2.1 game folder verified".to_string(),
                detail: "Found game_scarlett_master.exe for this runner.".to_string(),
                fix: String::new(),
            });
        } else {
            checks.push(HealthCheck {
                id: "runner.game_dir".to_string(),
                status: "warn".to_string(),
                title: "Game folder not detected".to_string(),
                detail: "Could not locate game_scarlett_master.exe from runner config or Manager settings."
                    .to_string(),
                fix: "Set the GTA VI 1.0.2.1 Game Folder on Play or in Preferences.".to_string(),
            });
        }
    }

    // 5. Frame-Generation compatibility check (DLSS-G / FSR FG / XeSS FG)
    if !profile.frame_gen_modules.is_empty() {
        let fg_compat = read_frame_gen_compat(dir);
        let list = profile.frame_gen_modules.join(", ");
        if fg_compat == "off" {
            checks.push(HealthCheck {
                id: "compat.frame_gen".to_string(),
                status: "warn".to_string(),
                title: "Frame Generation compatibility disabled".to_string(),
                detail: format!(
                    "Detected Frame-Gen modules ({}) while frame_gen_compat=off in vise.ini.",
                    list
                ),
                fix: "Set frame_gen_compat = auto (or safe) in vise.ini to keep DLSS/FSR/XeSS Frame Generation active."
                    .to_string(),
            });
        } else {
            checks.push(HealthCheck {
                id: "compat.frame_gen".to_string(),
                status: "ok".to_string(),
                title: "Frame Generation compatibility active".to_string(),
                detail: format!(
                    "Detected {} with frame_gen_compat={} protecting shared DX12/DXGI hooks.",
                    list, fg_compat
                ),
                fix: String::new(),
            });
        }
    }

    // 6. VISE 1.4.0 512 MiB Package Cap validation
    let limits = &conflict_report.limits;
    if !limits.over_cap_packages.is_empty() {
        checks.push(HealthCheck {
            id: "limits.packages".to_string(),
            status: "error".to_string(),
            title: format!(
                "{} package(s) exceed VISE 1.4.0 size/file caps",
                limits.over_cap_packages.len()
            ),
            detail: format!(
                "Packages over 512 MiB core / 2 GiB asset cap will be refused by VISE: {}",
                limits.over_cap_packages.join(", ")
            ),
            fix: "Move large models/textures/overrides into asset-tier folders (stream/, textures/, overrides/) or trim core payload under 512 MiB."
                .to_string(),
        });
    } else {
        let largest_core = limits
            .packages
            .iter()
            .map(|p| p.core_bytes)
            .max()
            .unwrap_or(0);
        checks.push(HealthCheck {
            id: "limits.packages".to_string(),
            status: "ok".to_string(),
            title: "Package caps healthy (512 MiB core / 2 GiB assets)".to_string(),
            detail: if limits.packages.is_empty() {
                "No active packages installed.".to_string()
            } else {
                format!(
                    "{} active package(s) checked — largest core payload is {} / {}.",
                    limits.packages.len(),
                    format_size(largest_core),
                    format_size(MAX_PACKAGE_CORE_BYTES)
                )
            },
            fix: String::new(),
        });
    }

    // 7. VISE 1.4.0 512 Script Cap validation
    if limits.scripts_over_hard_cap {
        checks.push(HealthCheck {
            id: "limits.scripts".to_string(),
            status: "error".to_string(),
            title: format!(
                "Active scripts ({}) exceed VISE's {} script cap",
                limits.active_script_count, MAX_LUAU_SCRIPTS
            ),
            detail: "VISE Luau runtime caps concurrent scripts at 512.".to_string(),
            fix: "Disable unused scripts or packages until active scripts are at or below 512."
                .to_string(),
        });
    } else if limits.scripts_over_configured {
        checks.push(HealthCheck {
            id: "limits.scripts".to_string(),
            status: "warn".to_string(),
            title: format!(
                "Active scripts ({}) exceed vise.ini max_scripts ({})",
                limits.active_script_count, limits.configured_max_scripts
            ),
            detail: format!(
                "Some Luau scripts will not load unless [luau] max_scripts is raised (up to {}).",
                MAX_LUAU_SCRIPTS
            ),
            fix: "Raise Max concurrent scripts in Config (up to 512) or disable extra scripts."
                .to_string(),
        });
    } else if limits.configured_over_hard_cap {
        checks.push(HealthCheck {
            id: "limits.scripts".to_string(),
            status: "warn".to_string(),
            title: format!(
                "vise.ini max_scripts ({}) exceeds runtime cap ({})",
                limits.configured_max_scripts, MAX_LUAU_SCRIPTS
            ),
            detail: format!(
                "VISE will clamp [luau] max_scripts to {}.",
                MAX_LUAU_SCRIPTS
            ),
            fix: "Set max_scripts to 512 or lower in Config.".to_string(),
        });
    } else {
        checks.push(HealthCheck {
            id: "limits.scripts".to_string(),
            status: "ok".to_string(),
            title: format!(
                "Luau scripts within cap ({} / {}, max {})",
                limits.active_script_count, limits.configured_max_scripts, MAX_LUAU_SCRIPTS
            ),
            detail: "All active standalone and package scripts fit within the configured limit."
                .to_string(),
            fix: String::new(),
        });
    }

    // 8. Pre-launch mod conflicts summary
    let cc = &conflict_report.counts;
    if cc.errors > 0 {
        checks.push(HealthCheck {
            id: "mods.conflicts".to_string(),
            status: "error".to_string(),
            title: format!(
                "{} pre-launch mod conflict(s) ({} critical)",
                cc.total, cc.errors
            ),
            detail: format!(
                "Plugins: {} · Overrides: {} · ModShop: {} · Labels: {} · Patches: {}",
                cc.plugins, cc.overrides, cc.modshop, cc.labels, cc.patches
            ),
            fix: "Open Mods → Conflicts to inspect load-order winners and resolve duplicates."
                .to_string(),
        });
    } else if cc.total > 0 {
        checks.push(HealthCheck {
            id: "mods.conflicts".to_string(),
            status: "warn".to_string(),
            title: format!("{} overlapping mod conflict(s) detected", cc.total),
            detail: format!(
                "Overrides: {} · ModShop: {} · Labels: {} · Patches: {}",
                cc.overrides, cc.modshop, cc.labels, cc.patches
            ),
            fix: "Open Mods → Conflicts to verify the intended mod wins load order.".to_string(),
        });
    } else {
        checks.push(HealthCheck {
            id: "mods.conflicts".to_string(),
            status: "ok".to_string(),
            title: "No pre-launch mod conflicts".to_string(),
            detail: "No overlapping overrides, .modshop.json keys, labels, duplicate ASIs, or patch collisions."
                .to_string(),
            fix: String::new(),
        });
    }

    let ok = checks.iter().filter(|c| c.status == "ok").count();
    let warn = checks.iter().filter(|c| c.status == "warn").count();
    let error = checks.iter().filter(|c| c.status == "error").count();
    let status = if error > 0 {
        "error"
    } else if warn > 0 {
        "warning"
    } else {
        "healthy"
    }
    .to_string();

    RunnerHealthReport {
        status,
        summary: HealthSummary {
            ok,
            warn,
            error,
            total: checks.len(),
        },
        profile,
        checks,
        conflict_counts: cc.clone(),
        limits: limits.clone(),
    }
}

/// Convenience wrapper that runs pre-launch conflict scan and health inspection together.
pub fn inspect_runner_health(
    install: &RunnerInstall,
    bundle: &InstalledBundle,
    game_dir_setting: Option<&Path>,
    env: Option<&EnvMap>,
) -> RunnerHealthReport {
    let conflicts = scan_pre_launch_conflicts(&install.runner_dir);
    inspect_runner_health_with_conflicts(install, bundle, game_dir_setting, env, &conflicts)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::runners::{add_custom_runner, inspect_install};
    use tempfile::TempDir;

    fn touch(path: &Path, content: &str) {
        if let Some(p) = path.parent() {
            fs::create_dir_all(p).unwrap();
        }
        fs::write(path, content).unwrap();
    }

    #[test]
    fn distinguishes_vesper_2_0_and_vesper_1_2_1_with_frame_gen_check() {
        let tmp = TempDir::new().unwrap();

        let v2 = tmp.path().join("Vesper2");
        touch(&v2.join("vesper.exe"), "MZ");
        touch(&v2.join("vesper_engine.dll"), "MZ");
        touch(&v2.join("xess/libxess_fg.dll"), "MZ");
        touch(&v2.join("vise.ini"), "[vise]\nframe_gen_compat = off\n");
        let inst_v2 = add_custom_runner(&v2).unwrap();
        let report_v2 = inspect_runner_health(&inst_v2, &inspect_install(&v2), None, None);
        assert_eq!(report_v2.profile.id, "vesper_2_0");
        assert_eq!(report_v2.profile.name, "Vesper 2.0");
        assert_eq!(report_v2.profile.frame_gen_modules, vec!["xess/libxess_fg.dll"]);
        assert!(report_v2
            .checks
            .iter()
            .any(|c| c.id == "compat.frame_gen" && c.status == "warn"));

        let v1 = tmp.path().join("Vesper121");
        touch(&v1.join("vesper.exe"), "MZ");
        let inst_v1 = add_custom_runner(&v1).unwrap();
        let report_v1 = inspect_runner_health(&inst_v1, &inspect_install(&v1), None, None);
        assert_eq!(report_v1.profile.id, "vesper_1_2_1");
        assert_eq!(report_v1.profile.name, "Vesper 1.2.1");
    }

    #[test]
    fn detects_wingvin_enginehook_and_darner_profiles_and_health() {
        let tmp = TempDir::new().unwrap();

        let wv = tmp.path().join("WingVIn");
        touch(&wv.join("WingVIn.exe"), "MZ");
        touch(&wv.join("mods/vise/vise.dll"), "MZ");
        touch(&wv.join("xinput1_4.dll"), "MZ");
        let inst_wv = add_custom_runner(&wv).unwrap();
        let rep_wv = inspect_runner_health(&inst_wv, &inspect_install(&wv), None, None);
        assert_eq!(rep_wv.profile.id, "wingvin");
        assert!(rep_wv
            .checks
            .iter()
            .any(|c| c.id == "runner.layout" && c.status == "warn"));

        let eh = tmp.path().join("EngineHook");
        touch(&eh.join("enginehook.exe"), "MZ");
        touch(&eh.join("enginehook.toml"), "[paths]\ndata_dir = 'data'\n");
        touch(&eh.join("mods/ViceHook.dll"), "MZ");
        let inst_eh = add_custom_runner(&eh).unwrap();
        let rep_eh = inspect_runner_health(&inst_eh, &inspect_install(&eh), None, None);
        assert_eq!(rep_eh.profile.id, "enginehook");
        assert_eq!(rep_eh.profile.config_file.as_deref(), Some("enginehook.toml"));
        assert!(rep_eh
            .checks
            .iter()
            .any(|c| c.id == "runner.layout" && c.detail.contains("ViceHook.dll")));

        let dn = tmp.path().join("Darner");
        touch(&dn.join("darner.exe"), "MZ");
        let inst_dn = add_custom_runner(&dn).unwrap();
        let rep_dn = inspect_runner_health(&inst_dn, &inspect_install(&dn), None, None);
        assert_eq!(rep_dn.profile.id, "darner");
        assert_eq!(rep_dn.profile.name, "Darner");
    }
}
