# AMS Architecture

## Scope

AMS is the overlay/module runtime used by APM for Android system customization. It is centered on `ModuleManager`, with `amsd` owning the boot lifecycle and `apmd` reusing the same module APIs for explicit module commands.

## Storage Layout

Modules live under:

- `/data/ams/modules/<module_name>`

Per-module logs live under:

- `/data/ams/logs/<module_name>.log`

Shared daemon/runtime paths:

- `/data/ams/logs/amsd.log`
- `/data/ams/.runtime/upper`
- `/data/ams/.runtime/work`
- `/data/ams/.runtime/base`
- `/data/ams/.runtime/bind-mounts-<target>.txt`
- `/data/ams/amsd.sock`

## Overlay Targets

AMS currently targets three trees:

- `system`
- `vendor`
- `product`

For `system`, the manager probes candidates in this order:

1. `/system_root/system`
2. `/system`
3. `/`

The first mounted/usable candidate becomes the overlay target for that boot attempt.

## Overlay Backend

The active backend is the bind-mount-based overlay path implemented through `applyBindMountBackendForTarget(...)`.

High-level behavior:

- ensure runtime scratch/base directories exist
- build overlay layer stacks from enabled modules
- refresh a base mirror for the selected target under `/data/ams/.runtime/base`
- stage merged module content in tmpfs under `/mnt/ams-overlay-<target>/<target>/bind-layer`
- align staged SELinux labels with the target tree where possible
- unmount previously tracked bind mounts before applying the new view
- bind-mount matching regular files read-only
- use small read-only overlay mounts for directories or special files that need overlay semantics
- save mounted paths in `/data/ams/.runtime/bind-mounts-<target>.txt`
- retry later if a partition is not mounted yet

If boot-time overlay application cannot complete because target partitions are not ready, AMS starts a partition monitor and retries for a bounded period.

Practical constraints:

- top-level overlay entries must line up with existing target filesystem objects
- top-level directories can be merged recursively when matching directories already exist
- top-level regular files can be bind-mounted only when matching regular files already exist
- symlinks and special files trigger a read-only overlay fallback for the affected directory

## Module Lifecycle

### Install

`module-install` does the following:

1. unzip the archive into a temporary cache directory
2. accept either a flat archive root or one nested top-level folder
3. require `module-info.json`
4. require `overlay/`
5. move the module to `/data/ams/modules/<name>`
6. create `workdir/` plus target work subdirectories
7. write `state.json` with `enabled=true`
8. run `install.sh` if `install-sh: true`
9. rebuild overlays immediately
10. run declared startup hooks when the module is ready, deferring policy modules until boot

If `install.sh` is required and fails, installation is rolled back:

- the module directory is removed
- the module log is removed
- overlays are rebuilt again best-effort

### Enable / Disable / Remove

- enable:
  - update `state.json`
  - rebuild overlays
  - run declared startup hooks when any required policy is ready
- disable:
  - update `state.json`
  - rebuild overlays
- remove:
  - disable first if needed
  - remove module directory and module log
  - rebuild overlays

## Module Metadata

`module-info.json` currently recognizes:

- `name`
- `version`
- `author`
- `description`
- `mount`
- `post_fs_data`
- `service`
- `install-sh`

`name` is required and must use only:

- `A-Z`
- `a-z`
- `0-9`
- `.`
- `_`
- `-`

## Lifecycle Scripts

Supported script hooks:

- `install.sh`
  - runs during install when `install-sh: true`
  - required when enabled
  - failure aborts and rolls back install
- `post-fs-data.sh`
  - runs synchronously when `post_fs_data: true`
  - runs after a successful overlay rebuild during install, enable, or daemon startup
- `service.sh`
  - runs in the background when `service: true`
  - runs after `post-fs-data.sh` during install, enable, or daemon startup

Scripts run through `/system/bin/sh` and append output to the module log.

## Module SELinux policy

During normal Android startup, `amsd` collects [module CIL and file contexts](AMS-Module-Development.md#selinux-at-boot)
from enabled modules in name order. It invokes the ROM's `secilc` once with the
platform, vendor mappings, applicable partition policies and module fragments.
Each write to selinuxfs supplies the complete compiled binary. With no CIL
fragments AMS leaves the live policy untouched. A compiler failure, timeout
or initial kernel denial leaves the affected modules inactive.

Android's service manager can cache Binder service labels before AMS mounts
the overlays. After a successful policy load, AMS compares the platform,
vendor and product Binder service tables before and after the initial mount
pass. If their contents changed, it reloads the same compiled binary once
to trigger a label refresh before startup hooks run. The daemon releases the
binary after this pass. A failed refresh is logged and prevents the initial
startup hooks from running.

A successful activation writes the kernel boot ID to `.ams-policy-boot` in that
module's directory. Both daemons check it before mounting the module or running
startup hooks. Install discards any marker in the ZIP. Overlay rebuilds, partition
retries and service restarts after `amsd.ready=1` do not compile policy.

When a target has module file contexts, AMS omits the mount-wide `context=`
option on tmpfs and overlayfs so individual labels remain visible. Explicit
matches take precedence over the usual base label on staged paths.

Run `tests/ams_selinux_tests.sh` on Linux with `secilc`, libselinux development
files and unprivileged user namespaces. The test uses a disposable filesystem
with a regular file in place of the kernel policy loader.

## Safe Mode and Boot Tracking

`amsd` tracks boot health with:

- counter: `/data/ams/.amsd_boot_counter`
- threshold: `/data/ams/.amsd_safe_mode_threshold`
- flag: `/data/ams/.amsd_safe_mode`

Current behavior:

- increment the boot counter when `amsd` starts
- if counter >= threshold, or the flag already exists, enter safe mode
- in safe mode, policy loading, overlays and startup scripts are skipped
- when `sys.boot_completed=1`, reset the counter
- if safe mode was active, clear the safe mode flag so modules can retry next boot

Default safe-mode threshold is `3`.

## `amsd` Boot Sequence

At startup, `amsd`:

1. checks that init has prepared `/data/apm` and `/data/ams/.runtime`.
   The synchronous preflight exits immediately if they are unavailable.
   Only the regular daemon waits and retries. Emulator builds use `--emulator`
   and skip these checks.
2. configures logging
3. in `--boot-apply` mode, evaluates safe mode and synchronously applies overlays
   before init continues to start PackageManager
4. mounts policy-free modules before compiling unrelated CIL fragments
5. records `amsd.overlays.ready=1` after the boot preflight
6. starts the normal daemon without rebuilding the completed boot overlays
7. starts the partition monitor if overlay application was incomplete
8. runs enabled module startup scripts when overlays succeeded
9. starts the AMS IPC server
10. publishes `amsd.ready=1`
11. watches `sys.boot_completed` to mark boot success

## AMS IPC

Socket:

- Android: `/data/ams/amsd.sock`
- Emulator: `$HOME/APMEmulator/ams/amsd.socket`

Supported dispatcher operations:

- `Ping`
- `ModuleInstall`
- `ModuleEnable`
- `ModuleDisable`
- `ModuleRemove`
- `ModuleList`

Only `Ping` is available without a valid session token.
