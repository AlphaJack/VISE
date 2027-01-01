use crate::models::{APP_VERSION, ViseError, ViseResult};
use reqwest::blocking::Client;
use sha2::{Digest, Sha256};
use std::fs::{self, File};
use std::io::{Read, Write};
use std::path::Path;
use std::time::Duration;

/// Build a blocking HTTP client backed by Windows Schannel (`native-tls`),
/// automatically respecting the Windows system trusted root certificate store
/// and user proxy configuration without bundled OpenSSL CA mismatches.
pub fn build_client(timeout_secs: u64) -> ViseResult<Client> {
    client_builder(timeout_secs).build()
        .map_err(|e| ViseError::new("http", format_reqwest_error(&e)))
}

fn client_builder(timeout_secs: u64) -> reqwest::blocking::ClientBuilder {
    Client::builder()
        .user_agent(format!("VISE-Manager/{}", APP_VERSION))
        .connect_timeout(Duration::from_secs(15))
        .timeout(Duration::from_secs(timeout_secs))
}

fn causes(mut err: &dyn std::error::Error) -> String {
    let mut message = err.to_string();
    while let Some(source) = err.source() {
        message.push_str(": ");
        message.push_str(&source.to_string());
        err = source;
    }
    message
}

fn reset(message: &str) -> bool {
    let lower = message.to_ascii_lowercase();
    ["connection reset", "forcibly closed", "10054", "os error 104", "handshake reset"]
        .iter().any(|pattern| lower.contains(pattern))
}

pub fn format_reqwest_error(err: &reqwest::Error) -> String {
    let mut message = causes(err);
    if reset(&message) {
        message.push_str(" (possible ISP/router filtering; try a VPN or DNS over HTTPS)");
    }
    message
}

// Only replay GETs. Keep the original hostname for SNI and certificate validation.
pub fn send_get(req: reqwest::blocking::RequestBuilder, timeout: u64)
    -> reqwest::Result<reqwest::blocking::Response>
{
    let retry = req.try_clone();
    let first = match req.send() {
        Ok(response) => return Ok(response),
        Err(error) => error,
    };
    let Some(retry) = retry else { return Err(first) };
    let reason = causes(&first);
    if !reset(&reason) && !(first.is_connect() && !first.is_timeout()) {
        return Err(first);
    }
    std::thread::sleep(Duration::from_millis(250));
    if first.url().and_then(|url| url.host_str()) == Some("vise.website") {
        if let Some(client) = resolved_client(timeout) {
            return client.execute(retry.build()?);
        }
    }
    retry.send()
}

fn resolved_client(timeout: u64) -> Option<Client> {
    let response = build_client(5).ok()?
        .get("https://1.1.1.1/dns-query?name=vise.website&type=A")
        .header("Accept", "application/dns-json")
        .send().ok()?.error_for_status().ok()?;
    let record: serde_json::Value = serde_json::from_reader(response.take(65536)).ok()?;
    let addresses: Vec<_> = record["Answer"].as_array()?.iter()
        .filter(|answer| answer["type"] == 1)
        .filter_map(|answer| answer["data"].as_str()?.parse::<std::net::Ipv4Addr>().ok())
        .map(|ip| std::net::SocketAddr::from((ip, 443)))
        .collect();
    if addresses.is_empty() { return None; }
    client_builder(timeout).resolve_to_addrs("vise.website", &addresses).build().ok()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn formats_chain_and_classifies_resets() {
        let err = build_client(1).unwrap().get("https://[").send().unwrap_err();
        assert!(format_reqwest_error(&err).contains(": "));
        assert!(reset("Connection reset by peer"));
        assert!(reset("os error 10054"));
        assert!(!reset("certificate expired"));
        assert!(!reset("HTTP 403"));
    }
}
pub fn download_to_file_verified(
    url: &str,
    dest: &Path,
    expected_sha256: Option<&str>,
    max_bytes: u64,
    timeout_secs: u64,
) -> ViseResult<(u64, String)> {
    let client = build_client(timeout_secs)?;
    let mut resp = send_get(client.get(url), timeout_secs).map_err(|e| {
        let raw = format_reqwest_error(&e);
        let low = raw.to_ascii_lowercase();
        let hint = if low.contains("cert") || low.contains("expired") || low.contains("tls") {
            " (check your Windows date/time clock and Windows Update root certificates)"
        } else {
            ""
        };
        ViseError::new("http", format!("Download failed: {}{}", raw, hint))
    })?;
    if !resp.status().is_success() {
        return Err(ViseError::new(
            "http",
            format!("HTTP {} while downloading {}", resp.status().as_u16(), url),
        ));
    }
    if let Some(len) = resp.content_length() {
        if len > max_bytes {
            return Err(ViseError::new(
                "http",
                format!("Download exceeds maximum allowed size ({} bytes).", max_bytes),
            ));
        }
    }
    if let Some(parent) = dest.parent() {
        fs::create_dir_all(parent)?;
    }
    let tmp = dest.with_file_name(format!(
        "{}.part",
        dest.file_name().and_then(|s| s.to_str()).unwrap_or("download")
    ));
    let mut file = File::create(&tmp)?;
    let mut hasher = Sha256::new();
    let mut total: u64 = 0;
    let mut buf = [0u8; 64 * 1024];
    loop {
        let n = resp
            .read(&mut buf)
            .map_err(|e| ViseError::new("http", format!("Network read error: {}", e)))?;
        if n == 0 {
            break;
        }
        total += n as u64;
        if total > max_bytes {
            drop(file);
            let _ = fs::remove_file(&tmp);
            return Err(ViseError::new(
                "http",
                format!("Download exceeded {} byte safety limit.", max_bytes),
            ));
        }
        file.write_all(&buf[..n])?;
        hasher.update(&buf[..n]);
    }
    file.sync_all()?;
    drop(file);

    let actual_hex = hex::encode(hasher.finalize());
    if let Some(expected) = expected_sha256 {
        let norm = expected.trim().to_ascii_lowercase();
        if !norm.is_empty() && norm != actual_hex {
            let _ = fs::remove_file(&tmp);
            return Err(ViseError::new(
                "sha256",
                format!(
                    "SHA-256 verification failed (expected {}, got {}).",
                    norm, actual_hex
                ),
            ));
        }
    }
    if let Err(e) = fs::rename(&tmp, dest).and_then(|_| File::open(dest)) {
        let _ = fs::remove_file(&tmp);
        let name = dest.file_name().and_then(|s| s.to_str()).unwrap_or("The download");
        return Err(ViseError::blocked_file(name, e));
    }
    Ok((total, actual_hex))
}

pub fn sha256_file(path: &Path) -> ViseResult<String> {
    let mut f = File::open(path)?;
    let mut hasher = Sha256::new();
    let mut buf = [0u8; 64 * 1024];
    loop {
        let n = f.read(&mut buf)?;
        if n == 0 {
            break;
        }
        hasher.update(&buf[..n]);
    }
    Ok(hex::encode(hasher.finalize()))
}
