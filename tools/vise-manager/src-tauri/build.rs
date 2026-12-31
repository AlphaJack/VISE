use std::collections::BTreeMap;
use std::env;
use std::fs;
use std::path::{Path, PathBuf};

fn is_valid_locale_stem(stem: &str) -> bool {
    let bytes = stem.as_bytes();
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

fn generate_builtin_locales() {
    let manifest_dir = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap());
    let locales_dir = manifest_dir.join("..").join("web").join("locales");
    println!("cargo:rerun-if-changed={}", locales_dir.display());

    let read_dir = fs::read_dir(&locales_dir).unwrap_or_else(|e| {
        panic!(
            "Failed to read built-in locales directory '{}': {e}",
            locales_dir.display()
        )
    });

    let mut by_key: BTreeMap<String, (String, PathBuf)> = BTreeMap::new();
    for item in read_dir {
        let entry = item.unwrap_or_else(|e| {
            panic!(
                "Failed to read entry in built-in locales directory '{}': {e}",
                locales_dir.display()
            )
        });
        let path = entry.path();
        let meta = fs::symlink_metadata(&path).unwrap_or_else(|e| {
            panic!("Failed to inspect built-in locale entry '{}': {e}", path.display())
        });
        if !meta.file_type().is_file() || is_reparse_point(&meta) {
            continue;
        }
        let is_json = path
            .extension()
            .and_then(|s| s.to_str())
            .is_some_and(|ext| ext.eq_ignore_ascii_case("json"));
        if !is_json {
            continue;
        }
        let Some(stem) = path.file_stem().and_then(|s| s.to_str()) else {
            continue;
        };
        if !is_valid_locale_stem(stem) {
            continue;
        }
        let code_stem = stem.replace('_', "-");
        let dedup_key = code_stem.to_ascii_lowercase();
        if let Some((_, existing)) = by_key.get(&dedup_key) {
            panic!(
                "Duplicate built-in locale stem '{}' ({} and {})",
                code_stem,
                existing.display(),
                path.display()
            );
        }
        println!("cargo:rerun-if-changed={}", path.display());
        let canonical = fs::canonicalize(&path).unwrap_or(path);
        by_key.insert(dedup_key, (code_stem, canonical));
    }

    if !by_key.contains_key("en") {
        panic!(
            "Required fallback locale 'en.json' not found in '{}'",
            locales_dir.display()
        );
    }

    let out_dir = PathBuf::from(env::var("OUT_DIR").unwrap());
    let dest = out_dir.join("builtin_locales.rs");
    let mut code = String::from("pub const BUILTIN_LOCALES: &[(&str, &str)] = &[\n");
    for (_, (stem, path)) in by_key {
        code.push_str(&format!(
            "    ({:?}, include_str!({:?})),\n",
            stem,
            path_to_literal(&path)
        ));
    }
    code.push_str("];\n");
    fs::write(&dest, code).expect("failed to write builtin_locales.rs");
}

fn path_to_literal(path: &Path) -> String {
    let raw = path.to_string_lossy();
    if let Some(unc) = raw.strip_prefix(r"\\?\UNC\") {
        return format!(r"\\{unc}");
    }
    if let Some(stripped) = raw.strip_prefix(r"\\?\") {
        // Keep the extended-length prefix for paths exceeding Windows MAX_PATH.
        if stripped.len() >= 260 {
            return raw.into_owned();
        }
        return stripped.to_string();
    }
    raw.into_owned()
}

fn main() {
    generate_builtin_locales();
    tauri_build::build()
}
