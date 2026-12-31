use crate::models::{env_value, EnvMap};
use crate::settings;
use serde::{Deserialize, Serialize};
use serde_json::{json, Map, Value};
use std::collections::BTreeMap;
use std::fs;
use std::io::Read;
use std::path::{Path, PathBuf};

include!(concat!(env!("OUT_DIR"), "/builtin_locales.rs"));

pub const DEFAULT_LANGUAGE: &str = "auto";
pub const FALLBACK_LOCALE: &str = "en";
const MAX_EXTERNAL_LOCALE_BYTES: u64 = 1024 * 1024; // 1 MiB cap per external file
const MAX_EXTERNAL_LOCALE_FILES: usize = 64;
const MAX_LOCALE_NAME_CHARS: usize = 64;
const PLURAL_CATEGORIES: &[&str] = &["zero", "one", "two", "few", "many", "other"];

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct LocaleMeta {
    pub code: String,
    pub name: String,
    #[serde(rename = "englishName")]
    pub english_name: String,
    pub direction: String,
    pub source: String, // "builtin" | "external"
}

#[derive(Debug, Clone)]
pub struct LocalePack {
    pub meta: LocaleMeta,
    pub messages: BTreeMap<String, Value>,
}

struct ParsedLocale {
    code: String,
    name: Option<String>,
    english_name: Option<String>,
    direction: Option<String>,
    source: String,
    messages: BTreeMap<String, Value>,
    skipped_entries: usize,
}

#[derive(Debug, Clone, Default)]
pub struct LocaleCatalog {
    packs: BTreeMap<String, LocalePack>, // keyed by lowercase code for case-insensitive lookup
    external_dirs: Vec<PathBuf>,
    warnings: Vec<String>,
}

pub fn is_valid_locale_code(code: &str) -> bool {
    let bytes = code.as_bytes();
    if bytes.len() < 2 || bytes.len() > 20 {
        return false;
    }
    if !bytes[0].is_ascii_alphanumeric() || !bytes[bytes.len() - 1].is_ascii_alphanumeric() {
        return false;
    }
    bytes
        .iter()
        .all(|b| b.is_ascii_alphanumeric() || *b == b'-' || *b == b'_')
}

/// Canonicalize a BCP-47 / POSIX locale tag (e.g. `zh_cn.UTF-8` -> `zh-CN`, `zh-hans-cn` -> `zh-Hans-CN`).
pub fn canonicalize_locale_tag(raw: &str) -> Option<String> {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        return None;
    }
    // Strip POSIX charset / modifier suffixes (e.g. ".UTF-8", "@euro").
    let without_mod = trimmed.split('@').next().unwrap_or(trimmed);
    let base = without_mod.split('.').next().unwrap_or(without_mod).trim();
    if base.eq_ignore_ascii_case("c") || base.eq_ignore_ascii_case("posix") {
        return None;
    }
    let normalized = base.replace('_', "-");
    if !is_valid_locale_code(&normalized) {
        return None;
    }
    let mut parts = Vec::new();
    let mut in_private_use = false;
    for (idx, sub) in normalized.split('-').enumerate() {
        if sub.is_empty() || !sub.bytes().all(|b| b.is_ascii_alphanumeric()) {
            return None;
        }
        if idx == 0 {
            // Primary language subtag must be 2..=8 ASCII letters.
            if !(2..=8).contains(&sub.len()) || !sub.bytes().all(|b| b.is_ascii_alphabetic()) {
                return None;
            }
            parts.push(sub.to_ascii_lowercase());
            continue;
        }
        if in_private_use {
            parts.push(sub.to_ascii_lowercase());
            continue;
        }
        if sub.eq_ignore_ascii_case("x") {
            in_private_use = true;
            parts.push("x".to_string());
        } else if sub.len() == 4 && sub.bytes().all(|b| b.is_ascii_alphabetic()) {
            let mut chars = sub.chars();
            if let Some(first) = chars.next() {
                let mut s = first.to_ascii_uppercase().to_string();
                s.push_str(&chars.as_str().to_ascii_lowercase());
                parts.push(s);
            }
        } else if sub.len() == 2 && sub.bytes().all(|b| b.is_ascii_alphabetic()) {
            parts.push(sub.to_ascii_uppercase());
        } else {
            parts.push(sub.to_ascii_lowercase());
        }
    }
    Some(parts.join("-"))
}

pub fn normalize_language_setting(raw: &str) -> String {
    let trimmed = raw.trim();
    if trimmed.is_empty()
        || trimmed.eq_ignore_ascii_case("auto")
        || trimmed.eq_ignore_ascii_case("system")
    {
        return DEFAULT_LANGUAGE.to_string();
    }
    canonicalize_locale_tag(trimmed).unwrap_or_else(|| DEFAULT_LANGUAGE.to_string())
}

pub fn manager_locales_dir(env: Option<&EnvMap>) -> PathBuf {
    let settings_path = settings::default_settings_path(env);
    settings_path
        .parent()
        .map(|p| p.join("manager-locales"))
        .unwrap_or_else(|| PathBuf::from("manager-locales"))
}

pub fn default_external_locale_dirs(env: Option<&EnvMap>, exe_dir: Option<&Path>) -> Vec<PathBuf> {
    let mut dirs = Vec::new();
    if let Some(dir) = exe_dir {
        dirs.push(dir.join("locales"));
    } else if env.is_none() {
        if let Ok(exe) = std::env::current_exe() {
            if let Some(parent) = exe.parent() {
                dirs.push(parent.join("locales"));
            }
        }
    }
    let user_dir = manager_locales_dir(env);
    if !dirs.iter().any(|d| d == &user_dir) {
        dirs.push(user_dir);
    }
    dirs
}

fn is_reparse_point(meta: &fs::Metadata) -> bool {
    #[cfg(windows)]
    {
        use std::os::windows::fs::MetadataExt;
        const FILE_ATTRIBUTE_REPARSE_POINT: u32 = 0x0400;
        (meta.file_attributes() & FILE_ATTRIBUTE_REPARSE_POINT) != 0
    }
    #[cfg(not(windows))]
    {
        meta.file_type().is_symlink()
    }
}

fn truncate_meta_str(raw: &str) -> Option<String> {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        return None;
    }
    let clean: String = trimmed.chars().take(MAX_LOCALE_NAME_CHARS).collect();
    Some(clean)
}

fn open_and_read_external_locale(path: &Path) -> Result<String, String> {
    let mut opts = fs::OpenOptions::new();
    opts.read(true);
    #[cfg(windows)]
    {
        use std::os::windows::fs::OpenOptionsExt;
        const FILE_FLAG_OPEN_REPARSE_POINT: u32 = 0x0020_0000;
        opts.custom_flags(FILE_FLAG_OPEN_REPARSE_POINT);
    }
    let file = opts.open(path).map_err(|e| e.to_string())?;
    let meta = file.metadata().map_err(|e| e.to_string())?;
    if !meta.file_type().is_file() || is_reparse_point(&meta) {
        return Err("not a regular file".to_string());
    }
    let mut buf = Vec::new();
    file.take(MAX_EXTERNAL_LOCALE_BYTES + 1)
        .read_to_end(&mut buf)
        .map_err(|e| e.to_string())?;
    if buf.len() as u64 > MAX_EXTERNAL_LOCALE_BYTES {
        return Err("exceeds 1 MiB size limit".to_string());
    }
    String::from_utf8(buf).map_err(|e| format!("invalid UTF-8: {e}"))
}

fn validate_message_value(v: &Value) -> Option<Value> {
    match v {
        Value::String(s) => Some(Value::String(s.clone())),
        Value::Object(obj) => {
            let mut clean = Map::new();
            for (k, fv) in obj {
                let low = k.to_ascii_lowercase();
                if PLURAL_CATEGORIES.contains(&low.as_str()) {
                    if let Some(s) = fv.as_str() {
                        clean.insert(low, Value::String(s.to_string()));
                    }
                }
            }
            if clean.is_empty() {
                None
            } else {
                Some(Value::Object(clean))
            }
        }
        _ => None,
    }
}

fn parse_locale_json(
    fallback_stem: &str,
    raw: &str,
    source: &str,
) -> Result<ParsedLocale, String> {
    let stripped = raw.trim_start_matches('\u{FEFF}');
    let root: Value = serde_json::from_str(stripped).map_err(|e| format!("invalid JSON: {e}"))?;
    let obj = root
        .as_object()
        .ok_or_else(|| "root JSON value must be an object".to_string())?;

    let stem_code = canonicalize_locale_tag(fallback_stem)
        .ok_or_else(|| format!("invalid locale filename code '{fallback_stem}'"))?;

    let meta_obj = match obj.get("_meta") {
        None => None,
        Some(Value::Object(m)) => Some(m),
        Some(_) => return Err("_meta field must be an object".to_string()),
    };

    if let Some(declared) = meta_obj
        .and_then(|m| m.get("code"))
        .and_then(Value::as_str)
        .filter(|s| !s.trim().is_empty())
    {
        let declared_code = canonicalize_locale_tag(declared)
            .ok_or_else(|| format!("invalid _meta.code '{declared}'"))?;
        if !declared_code.eq_ignore_ascii_case(&stem_code) {
            return Err(format!(
                "_meta.code '{declared_code}' does not match filename '{stem_code}'"
            ));
        }
    }

    let name = meta_obj
        .and_then(|m| m.get("name"))
        .and_then(Value::as_str)
        .and_then(truncate_meta_str);
    let english_name = meta_obj
        .and_then(|m| m.get("englishName"))
        .and_then(Value::as_str)
        .and_then(truncate_meta_str);
    let direction = meta_obj
        .and_then(|m| m.get("direction"))
        .and_then(Value::as_str)
        .map(|s| s.trim().to_ascii_lowercase())
        .and_then(|d| match d.as_str() {
            "rtl" => Some("rtl".to_string()),
            "ltr" => Some("ltr".to_string()),
            _ => None,
        });

    let msg_obj = match obj.get("messages") {
        Some(Value::Object(m)) => m,
        Some(_) => return Err("messages field must be an object".to_string()),
        None => obj,
    };

    let mut messages = BTreeMap::new();
    let mut skipped_entries = 0usize;
    for (k, v) in msg_obj {
        if obj.get("messages").is_none() && k == "_meta" {
            continue;
        }
        if let Some(clean_v) = validate_message_value(v) {
            messages.insert(k.clone(), clean_v);
        } else {
            skipped_entries += 1;
        }
    }

    Ok(ParsedLocale {
        code: stem_code,
        name,
        english_name,
        direction,
        source: source.to_string(),
        messages,
        skipped_entries,
    })
}

fn insert_or_merge_pack(catalog: &mut LocaleCatalog, incoming: ParsedLocale) {
    let key = incoming.code.to_ascii_lowercase();
    if let Some(existing) = catalog.packs.get_mut(&key) {
        // Layer external overrides on top while preserving unspecified metadata fields.
        if let Some(name) = incoming.name {
            existing.meta.name = name;
        }
        if let Some(english_name) = incoming.english_name {
            existing.meta.english_name = english_name;
        }
        if let Some(direction) = incoming.direction {
            existing.meta.direction = direction;
        }
        if incoming.source == "external" {
            existing.meta.source = "external".to_string();
        }
        for (k, v) in incoming.messages {
            existing.messages.insert(k, v);
        }
    } else {
        let name = incoming.name.unwrap_or_else(|| incoming.code.clone());
        let english_name = incoming.english_name.unwrap_or_else(|| name.clone());
        let direction = incoming.direction.unwrap_or_else(|| "ltr".to_string());
        catalog.packs.insert(
            key,
            LocalePack {
                meta: LocaleMeta {
                    code: incoming.code,
                    name,
                    english_name,
                    direction,
                    source: incoming.source,
                },
                messages: incoming.messages,
            },
        );
    }
}

pub fn load_locale_catalog(env: Option<&EnvMap>, exe_dir: Option<&Path>) -> LocaleCatalog {
    let mut catalog = LocaleCatalog {
        external_dirs: default_external_locale_dirs(env, exe_dir),
        ..Default::default()
    };

    for (stem, raw) in BUILTIN_LOCALES {
        match parse_locale_json(stem, raw, "builtin") {
            Ok(pack) => {
                if pack.skipped_entries > 0 {
                    catalog.warnings.push(format!(
                        "Built-in locale '{stem}' skipped {} invalid message entr{}.",
                        pack.skipped_entries,
                        if pack.skipped_entries == 1 { "y" } else { "ies" }
                    ));
                }
                insert_or_merge_pack(&mut catalog, pack);
            }
            Err(err) => catalog
                .warnings
                .push(format!("Built-in locale '{stem}' skipped: {err}")),
        }
    }

    for dir in catalog.external_dirs.clone() {
        let Ok(dir_meta) = fs::symlink_metadata(&dir) else {
            continue;
        };
        if !dir_meta.is_dir() || is_reparse_point(&dir_meta) {
            catalog.warnings.push(format!(
                "External locales directory '{}' was skipped because it is a symlink or reparse point.",
                dir.display()
            ));
            continue;
        }
        let Ok(read_dir) = fs::read_dir(&dir) else {
            continue;
        };
        let mut candidates: Vec<(String, PathBuf)> = Vec::new();
        for entry in read_dir.flatten() {
            let path = entry.path();
            let is_json = path
                .extension()
                .and_then(|s| s.to_str())
                .is_some_and(|ext| ext.eq_ignore_ascii_case("json"));
            if !is_json {
                continue;
            }
            let Ok(meta) = fs::symlink_metadata(&path) else {
                continue;
            };
            if !meta.file_type().is_file() || is_reparse_point(&meta) {
                continue;
            }
            let Some(stem) = path.file_stem().and_then(|s| s.to_str()) else {
                continue;
            };
            if !is_valid_locale_code(stem) {
                catalog.warnings.push(format!(
                    "External locale filename '{stem}.json' is not a valid locale code."
                ));
                continue;
            }
            candidates.push((stem.to_string(), path));
        }
        candidates.sort_by(|a, b| a.1.cmp(&b.1));
        if candidates.len() > MAX_EXTERNAL_LOCALE_FILES {
            catalog.warnings.push(format!(
                "External locales directory '{}' has more than {} valid files; extra files were skipped.",
                dir.display(),
                MAX_EXTERNAL_LOCALE_FILES
            ));
            candidates.truncate(MAX_EXTERNAL_LOCALE_FILES);
        }
        for (stem, path) in candidates {
            let raw = match open_and_read_external_locale(&path) {
                Ok(s) => s,
                Err(e) => {
                    catalog
                        .warnings
                        .push(format!("External locale '{stem}.json' skipped: {e}"));
                    continue;
                }
            };
            match parse_locale_json(&stem, &raw, "external") {
                Ok(pack) => {
                    if pack.skipped_entries > 0 {
                        catalog.warnings.push(format!(
                            "External locale '{stem}.json' skipped {} invalid message entr{}.",
                            pack.skipped_entries,
                            if pack.skipped_entries == 1 { "y" } else { "ies" }
                        ));
                    }
                    insert_or_merge_pack(&mut catalog, pack);
                }
                Err(err) => catalog
                    .warnings
                    .push(format!("External locale '{stem}.json' skipped: {err}")),
            }
        }
    }

    catalog
}

impl LocaleCatalog {
    pub fn list_meta(&self) -> Vec<LocaleMeta> {
        let mut list: Vec<LocaleMeta> = self.packs.values().map(|p| p.meta.clone()).collect();
        list.sort_by(|a, b| {
            // Keep English first, then sort alphabetically by canonical code.
            let a_en = a.code.eq_ignore_ascii_case(FALLBACK_LOCALE);
            let b_en = b.code.eq_ignore_ascii_case(FALLBACK_LOCALE);
            b_en.cmp(&a_en)
                .then_with(|| a.code.to_ascii_lowercase().cmp(&b.code.to_ascii_lowercase()))
        });
        list
    }

    pub fn available_codes(&self) -> Vec<String> {
        self.list_meta().into_iter().map(|m| m.code).collect()
    }

    pub fn get(&self, code: &str) -> Option<&LocalePack> {
        self.packs.get(&code.to_ascii_lowercase())
    }

    pub fn external_dirs(&self) -> &[PathBuf] {
        &self.external_dirs
    }

    pub fn warnings(&self) -> &[String] {
        &self.warnings
    }

    pub fn fallback_messages(&self) -> &BTreeMap<String, Value> {
        static EMPTY: std::sync::OnceLock<BTreeMap<String, Value>> = std::sync::OnceLock::new();
        self.get(FALLBACK_LOCALE)
            .map(|p| &p.messages)
            .unwrap_or_else(|| EMPTY.get_or_init(BTreeMap::new))
    }

    pub fn text(&self, locale: &str, key: &str) -> String {
        if let Some(Value::String(s)) = self.get(locale).and_then(|p| p.messages.get(key)) {
            return s.clone();
        }
        if let Some(Value::String(s)) = self.get(FALLBACK_LOCALE).and_then(|p| p.messages.get(key))
        {
            return s.clone();
        }
        key.to_string()
    }

    pub fn serialize_summary(&self, setting: &str, system_locales: &[String]) -> Value {
        let available = self.available_codes();
        let auto_matched = match_locale(system_locales, &available);
        let active = resolve_active_locale(setting, self, system_locales);
        let direction = self
            .get(&active)
            .map(|p| p.meta.direction.as_str())
            .unwrap_or("ltr");
        json!({
            "setting": normalize_language_setting(setting),
            "active": active,
            "auto_matched": auto_matched,
            "direction": direction,
            "system_locales": system_locales,
            "locales": self.list_meta(),
        })
    }

    pub fn serialize_bundle(&self, setting: &str, system_locales: &[String]) -> Value {
        let available = self.available_codes();
        let auto_matched = match_locale(system_locales, &available);
        let active = resolve_active_locale(setting, self, system_locales);
        let active_pack = self.get(&active);
        let direction = active_pack
            .map(|p| p.meta.direction.as_str())
            .unwrap_or("ltr");
        let messages = active_pack
            .map(|p| p.messages.clone())
            .unwrap_or_default();
        let ext_dirs: Vec<String> = self
            .external_dirs
            .iter()
            .map(|p| p.to_string_lossy().into_owned())
            .collect();
        json!({
            "setting": normalize_language_setting(setting),
            "active": active,
            "auto_matched": auto_matched,
            "direction": direction,
            "system_locales": system_locales,
            "locales": self.list_meta(),
            "fallback_locale": FALLBACK_LOCALE,
            "fallback_messages": self.fallback_messages(),
            "messages": messages,
            "external_dirs": ext_dirs,
            "warnings": self.warnings,
        })
    }
}

fn chinese_script(tag_lower: &str) -> Option<&'static str> {
    if !tag_lower.starts_with("zh") {
        return None;
    }
    let parts: Vec<&str> = tag_lower.split('-').collect();
    if parts[0] != "zh" {
        return None;
    }
    // Exclude private-use (-x-...) and extension (-u-..., -t-...) subtags from script/region checks.
    let core: Vec<&str> = parts
        .iter()
        .copied()
        .take_while(|&p| !matches!(p, "x" | "u" | "t"))
        .collect();
    if core.iter().any(|&p| p == "hant") {
        return Some("hant");
    }
    if core.iter().any(|&p| p == "hans") {
        return Some("hans");
    }
    if core.iter().any(|&p| matches!(p, "tw" | "hk" | "mo")) {
        return Some("hant");
    }
    if core.iter().any(|&p| matches!(p, "cn" | "sg" | "my")) {
        return Some("hans");
    }
    if core.len() == 1 {
        return Some("hans");
    }
    None
}

pub fn match_locale_opt(preferences: &[String], available: &[String]) -> Option<String> {
    if available.is_empty() {
        return None;
    }

    let find_ci = |target: &str| -> Option<String> {
        available
            .iter()
            .find(|c| c.eq_ignore_ascii_case(target))
            .cloned()
    };

    for raw_pref in preferences {
        let Some(pref) = canonicalize_locale_tag(raw_pref) else {
            continue;
        };
        let pref_low = pref.to_ascii_lowercase();

        // 1. Exact case-insensitive match.
        if let Some(hit) = find_ci(&pref) {
            return Some(hit);
        }

        // 2. Chinese script-aware match (never cross-match Hans <-> Hant).
        if let Some(script) = chinese_script(&pref_low) {
            let candidates: &[&str] = if script == "hans" {
                &["zh-CN", "zh-SG", "zh-Hans-CN", "zh-Hans"]
            } else {
                &["zh-TW", "zh-HK", "zh-MO", "zh-Hant-TW", "zh-Hant"]
            };
            for cand in candidates {
                if let Some(hit) = find_ci(cand) {
                    return Some(hit);
                }
            }
            if let Some(hit) = available
                .iter()
                .find(|c| chinese_script(&c.to_ascii_lowercase()) == Some(script))
            {
                return Some(hit.clone());
            }
            continue;
        }

        // 3. Exact base language subtag match (e.g. en-US -> en).
        let base = pref_low.split('-').next().unwrap_or(&pref_low);
        if let Some(hit) = find_ci(base) {
            return Some(hit);
        }

        // 4. Sibling fallback for non-Chinese languages (e.g. pt-PT -> pt-BR).
        if base != "zh" {
            let prefix = format!("{base}-");
            if let Some(hit) = available
                .iter()
                .find(|c| c.to_ascii_lowercase().starts_with(&prefix))
            {
                return Some(hit.clone());
            }
        }
    }

    None
}

pub fn match_locale(preferences: &[String], available: &[String]) -> String {
    if let Some(hit) = match_locale_opt(preferences, available) {
        return hit;
    }
    available
        .iter()
        .find(|c| c.eq_ignore_ascii_case(FALLBACK_LOCALE))
        .cloned()
        .or_else(|| available.first().cloned())
        .unwrap_or_else(|| FALLBACK_LOCALE.to_string())
}

pub fn resolve_active_locale(
    setting: &str,
    catalog: &LocaleCatalog,
    system_locales: &[String],
) -> String {
    let available = catalog.available_codes();
    let normalized = normalize_language_setting(setting);
    if normalized != DEFAULT_LANGUAGE {
        if let Some(hit) = match_locale_opt(&[normalized], &available) {
            return hit;
        }
    }
    match_locale(system_locales, &available)
}

#[cfg(windows)]
fn detect_windows_ui_languages() -> Vec<String> {
    const MUI_LANGUAGE_NAME: u32 = 0x8;
    const LOCALE_NAME_MAX_LENGTH: usize = 85;
    const MAX_BUF_CHARS: u32 = 16384;

    #[link(name = "kernel32")]
    extern "system" {
        fn GetUserPreferredUILanguages(
            dw_flags: u32,
            pul_num_languages: *mut u32,
            pwsz_languages_buffer: *mut u16,
            pcch_languages_buffer: *mut u32,
        ) -> i32;
        fn GetUserDefaultLocaleName(lp_locale_name: *mut u16, cch_locale_name: i32) -> i32;
    }

    let mut out = Vec::new();
    let mut num_langs: u32 = 0;
    let mut cch_buf: u32 = 0;
    unsafe {
        let ok = GetUserPreferredUILanguages(
            MUI_LANGUAGE_NAME,
            &mut num_langs,
            std::ptr::null_mut(),
            &mut cch_buf,
        );
        if ok != 0 && cch_buf > 0 && cch_buf <= MAX_BUF_CHARS {
            let mut buf = vec![0u16; cch_buf as usize];
            let ok2 = GetUserPreferredUILanguages(
                MUI_LANGUAGE_NAME,
                &mut num_langs,
                buf.as_mut_ptr(),
                &mut cch_buf,
            );
            if ok2 != 0 {
                let valid = &buf[..(cch_buf as usize).min(buf.len())];
                let mut start = 0usize;
                for (idx, &unit) in valid.iter().enumerate() {
                    if unit == 0 {
                        if idx == start {
                            break;
                        }
                        let raw = String::from_utf16_lossy(&valid[start..idx]);
                        if let Some(tag) = canonicalize_locale_tag(&raw) {
                            if !out.iter().any(|x: &String| x.eq_ignore_ascii_case(&tag)) {
                                out.push(tag);
                            }
                        }
                        start = idx + 1;
                    }
                }
            }
        }

        if out.is_empty() {
            let mut buf = [0u16; LOCALE_NAME_MAX_LENGTH];
            let written = GetUserDefaultLocaleName(buf.as_mut_ptr(), buf.len() as i32);
            if written > 1 {
                let len = (written as usize).min(buf.len()) - 1;
                let raw = String::from_utf16_lossy(&buf[..len]);
                if let Some(tag) = canonicalize_locale_tag(&raw) {
                    out.push(tag);
                }
            }
        }
    }
    out
}

pub fn detect_system_locales(env: Option<&EnvMap>) -> Vec<String> {
    let mut out = Vec::new();
    let push_tag = |out: &mut Vec<String>, raw: &str| {
        for part in raw.split(':') {
            if let Some(tag) = canonicalize_locale_tag(part) {
                if !out.iter().any(|x| x.eq_ignore_ascii_case(&tag)) {
                    out.push(tag);
                }
            }
        }
    };

    if let Some(v) = env_value(env, "VISE_MANAGER_LOCALE") {
        push_tag(&mut out, &v);
    }

    #[cfg(windows)]
    if env.is_none() {
        for tag in detect_windows_ui_languages() {
            if !out.iter().any(|x| x.eq_ignore_ascii_case(&tag)) {
                out.push(tag);
            }
        }
    }

    for key in ["LC_ALL", "LC_MESSAGES", "LANGUAGE", "LANG"] {
        if let Some(v) = env_value(env, key) {
            push_tag(&mut out, &v);
        }
    }

    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn canonicalizes_and_validates_tags() {
        assert_eq!(canonicalize_locale_tag("zh_cn.UTF-8").as_deref(), Some("zh-CN"));
        assert_eq!(canonicalize_locale_tag("zh-hans-cn").as_deref(), Some("zh-Hans-CN"));
        assert_eq!(canonicalize_locale_tag("EN_us").as_deref(), Some("en-US"));
        assert_eq!(canonicalize_locale_tag("en-x-ab").as_deref(), Some("en-x-ab"));
        assert_eq!(canonicalize_locale_tag("12-34"), None);
        assert_eq!(canonicalize_locale_tag("C.UTF-8"), None);
        assert_eq!(canonicalize_locale_tag("../en"), None);
        assert_eq!(normalize_language_setting("system"), "auto");
        assert_eq!(normalize_language_setting("zh_CN"), "zh-CN");
    }

    #[test]
    fn matches_chinese_scripts_without_cross_fallback() {
        let avail = vec!["en".into(), "zh-CN".into()];
        assert_eq!(match_locale(&["zh-Hans-CN".into()], &avail), "zh-CN");
        assert_eq!(match_locale(&["zh-Hans-TW".into()], &avail), "zh-CN");
        assert_eq!(match_locale(&["zh-SG".into()], &avail), "zh-CN");
        assert_eq!(match_locale(&["zh".into()], &avail), "zh-CN");
        assert_eq!(match_locale(&["zh-Hant-TW".into()], &avail), "en");
        assert_eq!(match_locale(&["zh-HK".into()], &avail), "en");
        assert_eq!(match_locale(&["en-GB".into()], &avail), "en");
        assert_eq!(match_locale(&["fr-FR".into()], &avail), "en");
        assert_eq!(match_locale_opt(&["fr-FR".into()], &avail), None);

        let with_tw = vec!["en".into(), "zh-CN".into(), "zh-TW".into()];
        assert_eq!(match_locale(&["zh-Hant-HK".into()], &with_tw), "zh-TW");
        assert_eq!(match_locale(&["zh-Hans-SG".into()], &with_tw), "zh-CN");
        assert_eq!(match_locale(&["zh-Hans-CN-x-hant".into()], &with_tw), "zh-CN");
        assert_eq!(match_locale(&["zh-Hant-TW-x-hans".into()], &with_tw), "zh-TW");
        assert_eq!(match_locale(&["zh-x-hant".into()], &with_tw), "zh-CN");
    }

    #[test]
    fn loads_external_drop_in_locale_and_preserves_metadata_on_partial_override() {
        let tmp = tempfile::tempdir().unwrap();
        let mut env = EnvMap::new();
        env.insert(
            "LOCALAPPDATA".into(),
            tmp.path().to_string_lossy().into_owned(),
        );
        let ext_dir = manager_locales_dir(Some(&env));
        fs::create_dir_all(&ext_dir).unwrap();
        fs::write(
            ext_dir.join("ja.json"),
            r#"{"_meta":{"name":"日本語","englishName":"Japanese"},"messages":{"nav.play":"プレイ"}}"#,
        )
        .unwrap();
        // Partial override for en.json without _meta must keep "English" display name.
        fs::write(
            ext_dir.join("en.json"),
            r#"{"messages":{"nav.play":"Launch"}}"#,
        )
        .unwrap();
        // Mismatched _meta.code must be rejected with warning and never hijack "en".
        fs::write(
            ext_dir.join("evil.json"),
            r#"{"_meta":{"code":"en","name":"Evil"},"messages":{"nav.play":"Hijack"}}"#,
        )
        .unwrap();
        // Malformed "messages" type must error with warning.
        fs::write(ext_dir.join("badmsg.json"), r#"{"messages":[]}"#).unwrap();
        // Invalid filename must be skipped cleanly.
        fs::write(ext_dir.join("bad..name.json"), r#"{"nav.play":"x"}"#).unwrap();
        // Oversized file (> 1 MiB) must be rejected cleanly.
        let big = format!(r#"{{"messages":{{"nav.play":"{}"}}}}"#, "x".repeat(1024 * 1024 + 32));
        fs::write(ext_dir.join("huge.json"), big).unwrap();

        let catalog = load_locale_catalog(Some(&env), None);
        assert_eq!(catalog.get("en").unwrap().meta.name, "English");
        assert_eq!(
            catalog.get("en").unwrap().messages.get("nav.play"),
            Some(&Value::String("Launch".into()))
        );
        assert!(catalog.get("evil").is_none());
        assert!(catalog.get("badmsg").is_none());
        assert!(catalog.get("huge").is_none());
        assert!(catalog.warnings().len() >= 4);
        assert_eq!(catalog.get("ja").unwrap().meta.name, "日本語");
        assert_eq!(catalog.get("ja").unwrap().meta.source, "external");
        assert_eq!(
            resolve_active_locale("auto", &catalog, &["ja-JP".into()]),
            "ja"
        );
    }

    #[test]
    fn resolve_explicit_missing_locale_falls_through_when_en_absent() {
        let mut catalog = LocaleCatalog::default();
        insert_or_merge_pack(
            &mut catalog,
            parse_locale_json("de", r#"{"messages":{"nav.play":"Spielen"}}"#, "builtin").unwrap(),
        );
        insert_or_merge_pack(
            &mut catalog,
            parse_locale_json("fr", r#"{"messages":{"nav.play":"Jouer"}}"#, "builtin").unwrap(),
        );
        assert_eq!(
            resolve_active_locale("eo", &catalog, &["fr-FR".into()]),
            "fr"
        );
    }

    #[test]
    fn all_builtin_locales_have_full_key_parity_and_matching_placeholders() {
        let tmp = tempfile::tempdir().unwrap();
        let mut env = EnvMap::new();
        env.insert(
            "LOCALAPPDATA".into(),
            tmp.path().to_string_lossy().into_owned(),
        );
        let catalog = load_locale_catalog(Some(&env), None);
        assert!(
            catalog.warnings().is_empty(),
            "unexpected warnings loading built-in locales: {:?}",
            catalog.warnings()
        );
        assert_eq!(
            catalog.packs.len(),
            BUILTIN_LOCALES.len(),
            "every built-in locale file must load cleanly (loaded={}, expected={})",
            catalog.packs.len(),
            BUILTIN_LOCALES.len()
        );
        for (stem, _) in BUILTIN_LOCALES {
            let pack = catalog
                .get(stem)
                .unwrap_or_else(|| panic!("built-in locale '{stem}' failed to load"));
            assert_eq!(pack.meta.source, "builtin", "unexpected source for '{stem}'");
        }
        let en = catalog.get("en").expect("en.json must exist");
        let en_keys: std::collections::BTreeSet<&String> = en.messages.keys().collect();

        let extract_placeholders = |s: &str| -> std::collections::BTreeSet<String> {
            let mut out = std::collections::BTreeSet::new();
            let mut rest = s;
            while let Some(open) = rest.find('{') {
                let after = &rest[open + 1..];
                if let Some(close) = after.find('}') {
                    let name = &after[..close];
                    if !name.is_empty()
                        && name
                            .bytes()
                            .all(|b| b.is_ascii_alphanumeric() || b == b'_')
                    {
                        out.insert(name.to_string());
                    }
                    rest = &after[close + 1..];
                } else {
                    break;
                }
            }
            out
        };

        for meta in catalog.list_meta() {
            if meta.code.eq_ignore_ascii_case("en") {
                continue;
            }
            let pack = catalog.get(&meta.code).unwrap();
            assert_eq!(meta.source, "builtin", "unexpected source for {}", meta.code);
            let keys: std::collections::BTreeSet<&String> = pack.messages.keys().collect();
            assert_eq!(
                en_keys, keys,
                "locale '{}' keys differ from en.json: missing={:?} extra={:?}",
                meta.code,
                en_keys.difference(&keys).collect::<Vec<_>>(),
                keys.difference(&en_keys).collect::<Vec<_>>(),
            );

            for (key, en_val) in &en.messages {
                let loc_val = pack.messages.get(key).unwrap();
                match (en_val, loc_val) {
                    (Value::String(es), Value::String(ls)) => {
                        assert_eq!(
                            extract_placeholders(es),
                            extract_placeholders(ls),
                            "locale '{}' placeholder mismatch for key '{}'",
                            meta.code,
                            key
                        );
                    }
                    (Value::Object(eo), Value::Object(lo)) => {
                        let expected_ph =
                            extract_placeholders(eo.get("other").and_then(Value::as_str).unwrap_or(""));
                        assert!(
                            lo.get("other").and_then(Value::as_str).is_some(),
                            "locale '{}' plural key '{}' missing 'other' form",
                            meta.code,
                            key
                        );
                        for (cat, form_val) in lo {
                            let form_str = form_val.as_str().unwrap_or("");
                            assert_eq!(
                                expected_ph,
                                extract_placeholders(form_str),
                                "locale '{}' plural '{}' form '{}' placeholder mismatch",
                                meta.code,
                                key,
                                cat
                            );
                        }
                    }
                    _ => panic!("locale '{}' value type mismatch for key '{}'", meta.code, key),
                }
            }
        }
    }

    #[test]
    fn env_detection_honors_isolated_env() {
        let mut env = EnvMap::new();
        env.insert("LC_ALL".into(), "zh_CN.UTF-8".into());
        assert_eq!(detect_system_locales(Some(&env)), vec!["zh-CN"]);
    }
}
