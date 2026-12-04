# APM Security Review

Static security review of the Android Package Manager (APM) repository. The findings below are based on code inspection; no Android device, enforcing-SELinux, or recovery runtime testing was performed.

## Findings

| # | Severity | Location | Vulnerability | Confidence |
|---|---|---|---|---|
| 1 | High | `src/core/security.cpp:125-137, 275-304` | Shell-readable session token bypasses PIN authentication | 9/10 |
| 2 | Medium | `src/core/repo_index.cpp:1448-1469` | Repository Release signatures are not required by default | 9/10 |
| 3 | High | `src/apmd/install_manager.cpp:1270-1299` | Untrusted package version traversal can delete security state during cleanup | 9/10 |

### 1. Shell-readable session token bypasses PIN authentication

The active bearer token is stored in `/data/apm/.security/session.bin` with mode `0660`, owned by `root:shell`, under a `0750 root:shell` directory. The shell domain can read APM data and connect to `apmd`; the CLI also reads this token. A shell process can therefore obtain a valid session and make authenticated requests without knowing the configured PIN. Since a valid session authorizes mutating `apmd` requests and AMS module operations, this can enable privileged package or module changes.

**Recommendation:** Keep session state daemon-private. Avoid storing a reusable bearer token in shell-readable storage; bind authorization to a validated caller identity or a separately protected client credential.

### 2. Repository Release signatures are not required by default

Missing or invalid Release signatures are fatal only when `Trusted=required`. The default repository trust policy proceeds without a verified Release signature, and detached package signatures are disabled by default. Package hashes are consequently checked against metadata that may itself be attacker-controlled. A compromised configured repository—or an on-path attacker where a source uses HTTP—can alter both metadata and packages.

**Recommendation:** Fail closed on missing or invalid Release signatures by default, require trusted keys, and make any unsigned-source exception explicit and narrowly scoped.

### 3. Untrusted package version traversal can delete security state during cleanup

Repository-supplied package versions are not validated before being concatenated into an install temporary path. A version containing traversal segments can make the path resolve to `/data/apm/.security`. If extraction fails, recursive cleanup can then delete that security directory. With the pass/PIN file removed, the security setup flow can accept a new secret, potentially enabling account takeover.

**Recommendation:** Create a private temporary directory with a safe temporary-directory helper and clean up only that exact directory. Do not use repository metadata in filesystem paths; validate version syntax as a separate defense.

## Other review notes

- Mutating `apmd` requests require a valid session, and AMSD validates the same shared token. The token's shell accessibility undermines that boundary.
- The reviewed `.deb` tar extraction path validates entry paths and link targets before extraction; no confirmed tar-entry escape was found there.
- App-repository downloads use HTTPS and require SHA-256 metadata. Android's package manager handles APK signature validity, but APM does not pin a publisher identity for direct APK installs.
- Both daemons run as root in the `su` SELinux domain with broad capabilities, limiting runtime isolation and increasing the impact of a daemon compromise.
- Recovery packaging and installation run with recovery-level privilege; the review found no remote attacker-controlled route to the installer in this checkout.

## Scope and limitations

This was a static review of the current checkout. No Android device, enforcing-SELinux, or recovery runtime testing was available, and no build or test suite was run.