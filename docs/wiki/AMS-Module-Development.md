# AMS Module Development

This page describes the module format currently accepted by `ModuleManager`.

## Minimum Archive Structure

Required contents:

```text
module-info.json
overlay/
```

Optional contents:

```text
overlay/system/
overlay/vendor/
overlay/product/
selinux/policy.cil
selinux/file_contexts
install.sh
post-fs-data.sh
service.sh
```

`overlay/` must exist even if only one target subtree is populated.

## Accepted ZIP Layouts

The installer accepts either:

- a flat archive root where `module-info.json` is at archive root
- one nested top-level folder that contains the real module root

Anything more complex is not auto-detected.

## `module-info.json`

Recognized fields:

- `name` required
- `version`
- `author`
- `description`
- `mount` boolean, default `true`
- `post_fs_data` boolean, default `false`
- `service` boolean, default `false`
- `install-sh` boolean, default `false`

Notes:

- booleans can be JSON booleans or `"true"` / `"false"` strings
- `null` is accepted and behaves like an unset/default value for recognized fields
- numbers, arrays, and objects are not accepted by the lightweight parser

### Name Rules

Allowed characters:

- `a-z`
- `A-Z`
- `0-9`
- `.`
- `_`
- `-`

If `name` is missing or contains unsupported characters, install fails.

## Example

`module-info.json`:

```json
{
  "name": "example-fonts",
  "version": "1.0.0",
  "author": "you",
  "description": "Example AMS module",
  "mount": true,
  "post_fs_data": false,
  "service": false,
  "install-sh": false
}
```

Directory tree:

```text
example-fonts/
  module-info.json
  overlay/
    system/
      fonts/
        MyFont.ttf
```

## SELinux at boot

On Android, add a `selinux/` directory beside `module-info.json`. AMS reads
non-hidden `*.cil` files and an optional text `file_contexts` directly in
that directory. Supply at least one of these files. No metadata switch or
Magisk installation is required. A policy-only module can set `"mount": false`
and keep an empty `overlay/` directory.

For example, to label `overlay/system/etc/example.conf`, declare a file type in
`selinux/policy.cil` and add only the access rules the intended reader needs.

```lisp
(type ams_example_file)
(roletype object_r ams_example_file)
(typeattributeset file_type (ams_example_file))
```

Put the mapping in `selinux/file_contexts`.

```text
/system/etc/example\.conf -- u:object_r:ams_example_file:s0
```

Use Android paths under `/system`, `/vendor` or `/product`. AMS uses libselinux
to match paths and file types. A module can label only its own staged entries.
If two modules supply the same entry, the last layer in module name order wins.
Unmatched entries keep AMS's usual base or partition label. You can supply
`file_contexts` alone when the required types already exist. AMS does not edit
the ROM's global context databases.

**Only install trusted policies.** CIL affects the entire device. The ROM must
provide split policy sources and `/system/bin/secilc`, and allow the daemon to
reload SELinux policy. AMS compiles one policy from the ROM sources and all
enabled module fragments. A successful load replaces the live policy, including
any runtime-only changes made by other tools. AMS leaves enforcement mode alone.
Keep the installed module directory, metadata, and SELinux inputs root-owned and
protected from non-root writes. Symlinks are rejected for policy inputs.

If a module adds a Binder service, declare its type in CIL and preserve all
existing entries when staging a copy of the appropriate service table, such
as `overlay/vendor/etc/selinux/vendor_service_contexts`. Make the copy readable
by Android's service manager and preserve its SELinux label. On initial boot
with module CIL, AMS [refreshes Binder labels](AMS-Architecture.md#module-selinux-policy)
after mounting changed service tables. A service that started earlier may
still need to reopen its own configuration.

Reboot after installing or enabling a policy module. Its startup hooks and
overlays wait for successful activation. The install hook still runs at install
time. Disabling or removing a module removes its overlays immediately. Reboot to
drop its loaded rules.

If compilation or loading fails, AMS skips all modules in that CIL batch and
continues with unrelated modules. Check `apm log --ams` and
`apm log --module <name>`, disable the failing module, then reboot. Safe mode
skips the policy phase. The Linux emulator ignores module SELinux inputs.

## Packaging

From inside the module root:

```bash
zip -r ../example-fonts.zip .
```

## Installation and Lifecycle

Install:

```bash
apm module-install /path/to/example-fonts.zip
```

Other lifecycle commands:

```bash
apm module-list
apm module-disable example-fonts
apm module-enable example-fonts
apm module-remove example-fonts
```

Important current behavior:

- install writes `state.json` with `enabled=true`
- overlays are rebuilt as part of install
- for modules without SELinux inputs, successful install runs declared `post-fs-data.sh` and `service.sh` hooks immediately after the overlay rebuild
- enabling a disabled module rebuilds overlays and runs declared hooks once any required policy is active

## Script Hooks

### `install.sh`

- only runs when `install-sh: true`
- must exist when enabled
- runs during install
- failure aborts install and triggers rollback

### `post-fs-data.sh`

- runs synchronously when `post_fs_data: true`
- runs after overlays are rebuilt during install, enable, and daemon startup

### `service.sh`

- runs in the background when `service: true`
- starts after `post-fs-data.sh` during install, enable, and daemon startup

All scripts run through `/system/bin/sh`.

Script output is appended to:

- `/data/ams/logs/<module>.log`

## Generated State

AMS writes `state.json` in the module root with:

- `enabled`
- `installed_at`
- `updated_at`
- `last_error`

It also creates:

- `workdir/system/`
- `workdir/vendor/`
- `workdir/product/`

## Practical Tips

- keep overlays additive and easy to reason about
- test each target subtree independently
- match the target filesystem shape at the top level; the bind backend expects top-level overlay entries to correspond to existing target files or directories
- prefer placing new files under existing directories instead of trying to create brand-new top-level target entries
- if using `install-sh`, make it idempotent and fail loudly
- check `/data/ams/logs/<module>.log` after install or enable
- if boot-time partitions were not ready when you enabled a module, `amsd` may need a reboot or partition-monitor retry window before the overlay fully appears
