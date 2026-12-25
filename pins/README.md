<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Dependency Lockfiles (`pins/`)

Every external repository, Apple IPSW input, firmware tree, and build container used by `UniXNU-liuqin` is pinned in this directory by exact commit SHA or SHA-256 digest.

- [kernel.lock.toml](kernel.lock.toml) — Apple open-source XNU (`xnu-12377.121.6`) and Darwin header/support tags.
- [apple.lock.toml](apple.lock.toml) — macOS 27.3 (`26C5035r`, `Mac17,11`) IPSW URL, kernelcache SHA-256, volume UUIDs, and required components (never stored in this repo; fetched locally/on-device).
- [firmware.lock.toml](firmware.lock.toml) — Mu-Silicium UEFI (`UniXNU/uefi-sheng`), EDK II / Mu base trees, `Ext4Dxe`, and Xiaomi Pad 6 Pro (`liuqin`) FD / ramoops geometry.
- [drivers.lock.toml](drivers.lock.toml) — Pinned upstream UniXNU driver/kit repositories and `yzddmr6/linux-sm8450-liuqin` hardware reference commit.
- [kernel-build.lock.toml](kernel-build.lock.toml) — Pinned GHCR Linux cross-build container (`tools/build-support/Dockerfile` SHA-256 prefix) and Apple OSS reference headers.

Run `python3 tools/check-repo.py` to validate all lockfiles and container tag consistency.
