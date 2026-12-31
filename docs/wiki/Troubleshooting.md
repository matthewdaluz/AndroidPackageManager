# Troubleshooting

## `apm ping` fails

Check:

- `apmd` is running
- Android uses abstract socket `@apmd`, so there is no filesystem socket to inspect
- emulator mode uses `$HOME/APMEmulator/data/apm/apmd.socket`
- `/data/apm/logs/apmd.log` for bind/listen/auth errors

## Privileged commands keep asking for authentication

Check:

- the previous privileged command ran in the same shell session within `180` seconds
- `apmd` has stayed running since authentication
- `apmd` can access its private session file at `/data/apm/.security/session.bin`

If setup was never completed, the first privileged command will ask you to create a password/PIN and exactly 3 security questions.

## Forgot-password flow is locked out

Wrong security answers trigger a 5 minute cooldown.

State file:

- `/data/apm/.security/reset-lockout.txt`

## `apm update` fails

Check:

- `.repo` source files under `/data/apm/sources/`
- trusted keys under `/data/apm/keys`
- `Trusted=` and `Deb-Signatures=` options in the source definition
- `/data/apm/logs/apmd.log` for Release, InRelease, checksum, or Packages download errors
- HTTPS certificate availability; the downloader uses `APM_CAINFO` first, then common system CA bundle files and CA directories

Remember:

- `Packages.gz` and plain `Packages` are supported
- `Packages.xz` is not used in the current Android path

If HTTPS downloads fail with certificate errors, point `APM_CAINFO` at a PEM bundle readable by the daemon environment.

## Signature verification fails

Release verification:

- import the correct public key with `apm key-add`
- inspect `Trusted=` for the affected source

Detached `.deb` verification:

- inspect `Deb-Signatures=` for the source
- inspect `/data/apm/pkgs/sig-cache.json`
- clear stale cache entries if needed:

```bash
apm sig-cache clear
```

## `.deb` control/data extraction fails

APM reads the `.deb` ar container internally and decodes gzip, XZ, bzip2,
legacy LZMA, and Zstandard members before invoking `tar`. Installing an external
`ar` or `xz` command is unnecessary with current builds. Both `apm` and `apmd`
must be rebuilt and deployed to use this extraction path; restart `apmd` after
replacing it.

If extraction still fails, the error includes tar's diagnostic output. Check
that `tar` is available in the daemon's PATH, the download is complete, and
`/data/apm/cache` has enough space for the decompressed member. Temporary tar
files are removed on success and failure. Compressed members have an 8 GiB
output limit and decoders have a 256 MiB memory/window limit. Unsafe archive
paths, links, and device nodes are rejected before payload extraction.

## `package-install` fails

For local `.deb` installs:

- confirm the file exists
- confirm the archive is actually a readable Debian package

For tar-style manual installs (`.tar`, `.tar.gz`, `.tgz`, `.tar.xz`, `.txz`, `.gz`, `.xz`):

- confirm the archive contains exactly one intended package root
- confirm `package-info.json` exists
- confirm `package-info.json` includes `package` and `prefix`

Manual package metadata is stored under:

- `/data/local/tmp/apm/runtime/manual-packages`

## Installed command is not found in a new shell

Check the current runtime paths, not the older `/data/apm/bin` layout:

- generated shims:
  - `/data/local/tmp/apm/bin/<name>`
- generated PATH files:
  - `/data/local/tmp/apm/path/sh-path.sh`
  - `/data/local/tmp/apm/path/bash-path.sh`
- boot fallback hooks:
  - `/system/bin/apm-sh-path`
  - `/system/bin/apm-bash-path`

Also check:

- `/data/apm/logs/apmd.log` for `export_path` warnings
- managed shell startup files for the APM hook block
- a fresh shell session after install/remove operations

Command collision behavior:

- shims that collide with Android system commands are skipped
- collisions between managed packages can produce namespaced shims such as `<package>-<command>`
- install/remove output and `apmd.log` report collision warnings when hotload is rebuilt

## Recovery after a fresh ZIP install

Look in the recovery log or `/sys/fs/pstore/console-ramoops*` for
`set_policy_failed:/data/apm`. On devices with file-based encryption, Android
init must set the encryption policy on a new top-level directory while it is
empty. Older ZIPs ran `amsd --boot-apply` first, which could leave `debug.txt`
and an empty `.security` directory there. A replacement ZIP preserves that state.

If this was a fresh install and recovery has mounted the real userdata partition
at `/data`, inspect it from a recovery shell before retrying.

```sh
ls -la /data/apm /data/apm/.security
```

Only if you confirm the failed install left just those two entries, with
an empty `.security`, move the directory aside so init can create a fresh one.
Keep the backup and install the corrected ZIP before booting Android.

```sh
test ! -e /data/apm.failed-boot && mv /data/apm /data/apm.failed-boot
```

If the files are inaccessible, the backup path exists, or there is any previous
APM state, leave it in place and investigate the logs first. Avoid a factory
reset or weakening encryption to work around this failure.

## `module-install` fails

Check:

- the ZIP contains `module-info.json`
- the ZIP contains `overlay/`
- module name uses only `[A-Za-z0-9._-]`
- if `install-sh: true`, `install.sh` exists
- `install.sh` exits with status `0`
- `unzip` is available on the device

Logs:

- `/data/ams/logs/<module>.log`
- `/data/ams/logs/amsd.log`

Remember:

- if `install.sh` fails, AMS rolls the install back automatically

## Overlays are not applied

Check:

- `/data/ams/.amsd_boot_counter`
- `/data/ams/.amsd_safe_mode_threshold`
- `/data/ams/.amsd_safe_mode`
- the module `state.json` file
- `/data/ams/.runtime/bind-mounts-system.txt`
- `/data/ams/.runtime/bind-mounts-vendor.txt`
- `/data/ams/.runtime/bind-mounts-product.txt`
- `/data/ams/logs/amsd.log`

If a target partition was not mounted when `amsd` started, the partition monitor may retry later in the same boot. If safe mode is active, overlays are intentionally skipped.

The current backend uses read-only bind mounts plus small read-only overlay mounts. Make sure top-level entries under `overlay/system`, `overlay/vendor`, and `overlay/product` match existing files or directories on the target partition.

## `apk-install --install-as-system` fails

Check:

- `apmd` is running as root
- the AMS module skeleton `apm-system-apps` can be created under `/data/ams/modules/`
- `/data/ams/modules/apm-system-apps/overlay/system/app/` is writable
- `/data/ams/modules/apm-system-apps/module-info.json`
- `/data/ams/modules/apm-system-apps/state.json`
- `/data/ams/modules/apm-system-apps/workdir/system/`

Also remember:

- successful staging still requires a reboot before Android recognizes the APK as a system app

## `apk-uninstall` did not fully remove a staged system app

The uninstall flow:

- tries `pm uninstall <package>`
- falls back to `pm uninstall --user 0 <package>`
- then does best-effort overlay cleanup

Check:

- `/data/ams/modules/apm-system-apps/overlay/system/app/<package>`
- `/data/apm/logs/apmd.log`

## Legacy module path block on startup

`apmd` refuses to continue if legacy modules still exist under:

- `/data/apm/modules`

Current AMS uses:

- `/data/ams/modules`

The supported cleanup path is a factory reset.

## Factory reset left some data behind

Current factory reset targets:

- installed runtime content
- generated shim binaries
- manual package metadata
- security data
- package status DB
- AMS modules
- repository lists
- system apps staged through `--install-as-system`

It may leave behind:

- source definitions
- trusted keys
- package download cache
- general cache directories

Check the resulting daemon message and `/data/apm/logs/apmd.log` for partial-failure details.

For cache-only cleanup after a reset, run:

```bash
apm wipe-cache all
```
