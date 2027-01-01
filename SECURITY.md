# Security Policy

**VISE** (*VI Script Extender*) is an MIT-licensed open-source mod loader, scripting runtime, and companion toolkit for offline single-player GTA VI (`1.0.2.1`). Because VISE loads native code into a host game process and distributes desktop tooling (`VISE Manager`, `VISE Studio`), we treat build provenance, binary integrity, and vulnerability handling seriously.

---

## Supported Versions

Security fixes and release integrity updates are provided for the latest minor release line only. Always download official binaries from [GitHub Releases](https://github.com/letilav0/VISE/releases).

| Version | Supported | Notes |
| :--- | :---: | :--- |
| `1.2.x` (latest) | Yes | Active security, compatibility, and release updates |
| `< 1.2.0` | No | Please upgrade to the latest `1.2.x` release |

---

## Reporting a Vulnerability

**Please do not report security vulnerabilities in public GitHub issues, pull requests, or community chat channels.**

Instead, report vulnerabilities privately through GitHub's built-in Private Vulnerability Reporting:

- **Preferred channel:** [Open a private GitHub Security Advisory](https://github.com/letilav0/VISE/security/advisories/new) on `letilav0/VISE`.

When submitting a report, please include:

- The affected component and exact version (for example, `vise_core.dll` `v1.2.6`, `VISE-Manager.exe` `v1.2.6`, `vise-luau.asi`, or a specific workflow file).
- Clear reproduction steps or a minimal proof of concept.
- Potential impact (such as sandbox escape, arbitrary file write / path traversal, signature bypass, memory corruption, or supply-chain impact).
- Any suggested fix or mitigation if known.

### Response & Disclosure Timeline

- **Acknowledgement:** Within **72 hours** of receiving a report.
- **Triage & Fix Plan:** Within **7 days**, we confirm scope, severity, and a target remediation release.
- **Coordinated Disclosure:** We coordinate public disclosure once a patched release has been published and users have had a reasonable window to update. Reporters who wish to be credited will be acknowledged in the security advisory and release notes.

---

## Scope & Threat Model

### In Scope

- **Core Runtime & Loaders:** `vise_core.dll`, `libvise_core.so`, `xinput1_4.dll` proxy adapter, `vise_kelvaroq_hook.dll`, and `ViceHook.dll` compatibility bridge.
- **First-Party Plugins:** `vise-luau.asi` (including Luau VM sandboxing and script path confinement), `vise-menu.asi`, `vise-vfs.asi`, `vise-textures.asi`, `vise-mnk.asi`, and `vise_table_merge.dll`.
- **Desktop Companion Tools:** `VISE Manager` (`tools/vise-manager`, including update signature verification, archive extraction, and Mod Hub HTTP handling) and `VISE Studio` (`tools/vise-studio`).
- **Installers & CI/CD Pipeline:** `Install-VISE.cmd`, `Install-VISE.sh`, packaging scripts under `scripts/`, and release workflows under `.github/workflows/`.

### Out of Scope

- **Third-Party Native Mods:** Native `.asi` / `.dll` / `.so` plugins authored by third parties execute with full host-process privileges once a user chooses to install them. Only install native plugins from sources you trust.
- **Single-Player Game Modification:** In-memory game state editing, native invocation, and local offline trainer features are the intended functionality of a single-player script extender.
- **Unofficial Builds & Mirrors:** Binaries compiled or repackaged outside `letilav0/VISE` GitHub Actions are not verified or supported by this project.

---

## Security Architecture & Hardening

VISE is built with defense-in-depth controls verified continuously in CI:

1. **Zero Telemetry, Zero Obfuscation, Offline Core:**
   - The core runtime (`vise_core.dll`, `libvise_core.so`) and all shipped first-party `.asi` plugins make **no outbound network connections**, collect **no telemetry**, and use **no packers or obfuscation**.
   - All shipped Windows `.asi` plugins are verified in CI to statically import only `KERNEL32.dll`.
   - Network access is confined strictly to explicit, user-initiated operations in `VISE Manager` (update checks and Mod Hub downloads).
2. **Luau Script Sandboxing (`vise-luau.asi`):**
   - Community `.luau` scripts run inside a sandboxed Luau VM with execution/memory watchdogs, no arbitrary OS shell or network access, and strict path confinement for script data and save-blob storage.
3. **Fault Isolation:**
   - Plugin lifecycle entry points (`init`, `tick`, `ui`, `shutdown`) and native call trampolines are guarded with structured exception handling (SEH on Windows, signal guards on Linux) so faulting plugins are contained and logged rather than corrupting peer plugins or the host process.
4. **Hardened Archive Extraction & Auto-Update Verification (`VISE Manager`):**
   - `VISE Manager` embeds the official Ed25519 release public key at compile time and verifies the Minisign signature, signed tag comment (`VISE release v<version>`), product/platform/filename, and SHA-256 digest before extracting any Manager, Windows runner, or Kelvaroq/Coroq update. Missing or invalid proofs block installation, including forced reinstalls, and downgrade protection is enforced.
   - All ZIP extractions enforce zip-slip path containment, reject symlinks and traversal segments, and bound both entry counts and total uncompressed size.
5. **Memory Safety & Continuous Fuzzing in CI:**
   - Every push and pull request is built with warnings-as-errors (`-DCMAKE_COMPILE_WARNING_AS_ERROR=ON`) across MSVC, GCC, and Clang (`libc++`).
   - `.github/workflows/linux-sanitizers-clang.yml` runs the full offline test suite under **AddressSanitizer (ASan)**, **UndefinedBehaviorSanitizer (UBSan)**, and **LeakSanitizer (LSan)** alongside a **50,000-iteration parser fuzz pass** (`vise_parser_fuzz_tests`).

---

## Build Provenance & Release Signing Policy

All official VISE release artifacts are built transparently from source on GitHub-hosted runners and are never uploaded from developer workstations:

- **Trusted CI Builds Only:** Official releases are produced exclusively by [`.github/workflows/release.yml`](.github/workflows/release.yml) triggered from version tags (`v*`) on `letilav0/VISE`.
- **Least-Privilege & Pinned Workflows:** Workflows declare minimal `permissions`, disable git credential persistence (`persist-credentials: false`), pin third-party GitHub Actions to full immutable commit SHAs, build Rust binaries with `--locked` against committed `Cargo.lock` files, and verify SHA-256 hashes of pinned optional inputs (`packaging/kerosene.json`) prior to packaging.
- **Isolated Signing Environment:** Cryptographic release signing executes in a dedicated, tag-restricted GitHub Environment (`release-signing`) inaccessible to pull requests or untrusted workflow runs. Signing keys are never committed to source control or exposed in build logs.
- **Code Signing Scope & Review Policy:** Only unmodified release binaries compiled directly inside the repository's verified GitHub Actions release pipeline from maintainer-approved commits (`@letilav0`) are eligible for cryptographic signing (Minisign checksum signatures and, when enabled, Windows Authenticode code signing). Third-party binaries and unreviewed pull-request artifacts are never signed.

### Verifying Official Releases

Official releases include `SHA256SUMS.txt` and its Minisign Ed25519 signature `SHA256SUMS.txt.minisig`.

- **Official Minisign Ed25519 Public Key:**
  ```text
  RWQoFIylBEuwfoV37G1wCAoikk04TaMTY/gDsJ5B3RpomEAVrfy+nsSL
  ```
- **Verify the signature and checksums:**
  ```sh
  minisign -V -P RWQoFIylBEuwfoV37G1wCAoikk04TaMTY/gDsJ5B3RpomEAVrfy+nsSL -m SHA256SUMS.txt -x SHA256SUMS.txt.minisig
  ```
  Confirm the trusted comment reads `VISE release v<version>`, then verify the archive hash:
  - **Windows (PowerShell):**
    ```powershell
    Get-FileHash -Algorithm SHA256 .\VISE-Runner-Bundle-<version>-windows-x64.zip
    ```
  - **Linux / macOS:**
    ```sh
    sha256sum -c SHA256SUMS.txt
    ```

For full signing and key-rotation procedures, see [docs/release-signing.md](docs/release-signing.md).

---

## Antivirus False Positives

Because script extenders use DLL proxying and in-memory hooking, heuristic or machine-learning antivirus engines may occasionally flag newly published builds. Never whitelist an unverified download — always verify `SHA256SUMS.txt.minisig` and SHA-256 digests first. See [docs/antivirus-faq.md](docs/antivirus-faq.md) for verification and reporting steps.
