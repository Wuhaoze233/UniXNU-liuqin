<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Kernelcache Prelink & Full Upstream Driver Stack Guide (`XnuPrelink`)

This document describes the end-to-end cloud-to-kernelcache build and `MH_FILESET` prelink pipeline for Xiaomi Pad 6 Pro (`liuqin`, SM8475) targeting **macOS 27.3 (`26C5035r`, `Mac17,11` / `k114cap`)**.

All pinned upstream commits, Apple OSS header revisions, and closure rules are driven directly from:

- [`pins/kernel.lock.toml`](../pins/kernel.lock.toml) (`xnu-12377.121.6`, `arm64e`, `XNU_TARGET_OS_OSX`)
- [`pins/apple.lock.toml`](../pins/apple.lock.toml) (`26C5035r` `kernelcache.release.mac17j` SHA-256 + 8 Apple OSS header repos)
- [`pins/drivers.lock.toml`](../pins/drivers.lock.toml) (14 upstream drivers, 7 kits, 1 hardware reference, 3 repo patches)
- [`pins/kernel-build.lock.toml`](../pins/kernel-build.lock.toml) (open-source GHCR `arm64e` cross-build container)
- [`kernel/config/prelink-26C5035r.toml`](../kernel/config/prelink-26C5035r.toml) (69 closure roots, `early_security_init`, standalone layout gates)

---

## 1. Compliance Boundary (Zero Apple Proprietary Binaries in Git)

Apple proprietary binaries (IPSW files, `kernelcache.release.mac17j`, trust caches, APFS OS/Cryptex images) are **never committed to this repository or bundled into cloud CI artifacts**:

1. **Cloud CI (GHCR container)** compiles 100% open-source artifacts:
   - Standalone `kernel.development.arm64e` (`xnu-12377.121.6` + 99 patches in `kernel/patches/xnu-12377.121.6/series`).
   - Board/SoC static archives (`libLiuqinInput.a`, `libLiuqinGpu.a`, `libLiuqinWirelessBoard.a`, `libLiuqinAudio.a`, `libLiuqinPower.a`, `libLiuqinDisplay.a`, `libLiuqinStorage.a`).
   - Upstream core kernel archives (`libArmCpu.a`, `libArmDTPlatform.a`, `libSoftwareAES.a`, `libGopFramebuffer.a`, `libAppleKeyStoreState.a`, `libRamBlock.a`).
2. **Runtime Prelink (local host or user-supplied runner input)** combines the standalone `arm64e` kernel with the user-provided Apple `26C5035r` base kernelcache. `tools/build-support/prelink.py prelink` verifies the decompressed base kernelcache SHA-256 against `pins/apple.lock.toml` before running `XnuPrelink`:

| Field | Pinned Value |
| --- | --- |
| Build / Product / DeviceClass | `26C5035r` / `Mac17,11` / `k114cap` (macOS 27.3) |
| IPSW Member | `kernelcache.release.mac17j` |
| Expected Decompressed SHA-256 | `d1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9` |
| Early Security Initializer | `com.apple.driver.AppleMobileFileIntegrity=0xfffffe0009840dd4` |
| Prelink Closure Roots | 67 included bundles + 2 explicit exclusions (`!AppleOnboardSerial`, `!AppleSMC`) |

If the supplied kernelcache does not match `d1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9`, `prelink.py` fails closed and refuses to emit an output image.

---

## 2. Pipeline Architecture & Archive Stack

```text
  [GHCR Container: xnu_compile.py]
    xnu-12377.121.6 + 99 patches ──► kernel.development.arm64e + bsd_init.o.json / IOPlatformExpert.cpo.json
    local board/SoC drivers      ──► libLiuqinInput.a, libLiuqinGpu.a, libLiuqinWirelessBoard.a,
                                     libLiuqinAudio.a, libLiuqinPower.a
            │
            ▼
  [GHCR Container: prelink.py compile-core]
    drivers/soc/display/dpu + GopFramebuffer ──► libLiuqinDisplay.a
    drivers/soc/storage/ufs + ShengUfs + VerifiedRoot + IOStorageFamily (TARGET_OS_OSX=1) ──► libLiuqinStorage.a
    ArmCpu (+ArmCpu.patch), ArmDTPlatform, SoftwareAES (-DNATIVE_AES_DARWIN26=1 + 22 N_ABS bindings),
    GopFramebuffer, AppleKeyStoreState, RamBlock ──► libArmCpu.a ... libRamBlock.a
    DarwinBoot (UEFI DXE loader staged for tools/build-support/uefi.py)
    XnuPrelink (+XnuPrelink.patch) staged for prelink
            │
            ▼
  [User Runtime Input: Apple 26C5035r kernelcache.release.mac17j]
    prelink.py prelink ──► verify SHA-256 ──► XnuPrelink/emit_prelink.py (--slide=0, 69 --root)
                       ──► kernel.macho (+ optional .lzfse / .im4p) + prelink-report.json + SHA256SUMS.txt
                       ──► prelink.py verify-macho (Mach-O 64-bit arm64e / fileset / IM4P / LZFSE checks)
```

### Key Upstream Patches (`pins/drivers.lock.toml`)

| Pinned Repo | Commit | Patch | Role |
| --- | --- | --- | --- |
| `UniXNU/XnuPrelink` | `8f4f38665457` | `drivers/common/patches/XnuPrelink.patch` | Copies root fileset `cpusubtype` (`0xC0000002`) onto `com.apple.kernel` (required by `DarwinBoot`), retargets direct `B`/`BL` to retained `N_ABS` symbols (`native_absolute_branches`), adds unchained PAC vtable pointers to root fixups (`absolute_pointers_added`), and reseals prelinked `com.apple.kec.corecrypto` HMAC |
| `UniXNU/ArmCpu` | `16040839b17e` | `drivers/common/patches/ArmCpu.patch` | SM8475 SMP secondary staggered registration (`IOLock`), dynamic NS Group-1 SGI selection (`selectGroup1Sgi`), cache cleans of `bootstrap_pagetables`/`native_pac_keys`/`CpuDataEntries`, and weak `liuqin_fb_mark` liveness hook |
| `UniXNU/AdrenoMetal` | `c68f9a1db779` | `drivers/common/patches/AdrenoMetal.patch` | Userspace macOS 27.3 (`26C5035r`) `IOGPUMetalDeviceShim.h` return-type and selector encoding fixes (`cmdBufArgsSize`, `setGPUPriority:offset:`) |

### Critical macOS 27.3 (`26C5035r`) Compile Recipes

1. **`libLiuqinDisplay.a` (`drivers/soc/display/dpu/NativeLegacyDisplay.cpp`)**:
   - Reuses XNU's `IOPlatformExpert.cpo.json` compile recipe plus `-I <GopFramebuffer>` and generated `OriginalLegacyFramebufferABI.h`.
   - Defines `NATIVE_LEGACY_MACOS=1`, `NATIVE_LEGACY_DEFAULT_SURFACE=1`, `NATIVE_LEGACY_CANCEL_SWAPS=1`, and `sizeof(IOMobileFramebufferLegacy) == 0x23a0`.
   - When `--display-abi-json <legacy-display-26C5035r.json>` is supplied, `prelink.py compile-core` verifies all 211 Clang SipHash-2-4 `ptrauth_string_discriminator()` PAC diversities, emits `BTI c; B <sym>.original` stubs + `.set <sym>.original` collection addresses, and strips `__DATA,__mod_init_func` with `llvm-objcopy` (globalizing `__GLOBAL__sub_I_NativeLegacyDisplay.cpp` and `__GLOBAL__sub_I_NativeGOPPresenter.cpp`).
2. **`libLiuqinStorage.a` (`drivers/soc/storage/ufs/` + `ShengUfs/NativeUfs.cpp` + `VerifiedRoot`)** and **`libRamBlock.a`**:
   - The kernel builds under triple `arm64e-apple-ios27.0` with `-DXNU_TARGET_OS_OSX`, where `TargetConditionals.h` leaves `TARGET_OS_OSX=0`.
   - Without forcing `TARGET_OS_OSX=1` via `-include <storage-include>/macos-target.h`, `IOBlockStorageDevice` omits macOS-only virtual methods (`doLockUnlockMedia`, `reportLockability`, `reportPollRequirements`), shifting later vtable slots by 3 and failing PAC authentication against macOS `IOBlockStorageDriver`.
   - `ShengUfs/NativeUfs.cpp` additionally compiles with `-DNATIVE_UFS_SOURCE_API=1 -DNATIVE_VERIFIED_BLOCK=1 -DNATIVE_VERIFIED_BLOCK_MULTI_POLICY=1 -DNATIVE_VERIFIED_POLICY_HANDOFF=1 -mgeneral-regs-only`, `-I <VerifiedRoot>/include`, and `VerifiedBlockPolicy.h`.
   - `VerifiedRoot/src/verified_root.c` and `VerifiedRoot/adapters/xnu_crypto.c` compile with XNU's C `bsd_init.o.json` recipe.
3. **`libSoftwareAES.a` (`SoftwareAES/NativeAES.cpp`)**:
   - Requires `-DNATIVE_AES_DARWIN26=1` so `IOCryptoAccelerator::getAlgorithmName()` carries the Darwin 26 (`26C5035r`) PAC discriminator, linked together with the 22 `IOAESAccelerator` absolute symbols in `tools/data/native-aes-original-bindings.S` (post-prelink verified by `tools/aes-fileset-gate.py`).
4. **`DarwinBoot`**:
   - UEFI DXE loader (`DarwinBootPkg/DarwinBoot.dsc`, EDK II `CLANGPDB` `AARCH64`). Staged by `compile-core` and built by `tools/build-support/uefi.py` (never compiled with `-mkernel`).

---

## 3. Cross-Archive Symbol Contracts

`prelink.py inventory --strict` audits all 24 cross-archive / kernel-patch symbol contracts directly against the repository source files and validates the 3 pinned `26C5035r` ABI fixtures (`native-aes-original-bindings.S`, `ioaccelerator-base-abi-26C5035r.json`, `hid-device-26C5035r.json`):

| Symbol(s) | Producer | Consumer(s) | Linkage |
| --- | --- | --- | --- |
| `native_owner_root_accepted`, `native_owner_root_mount_device` | `offline-owner-root-binding-audit.patch` (weak fallback in `xnu_compile.py`) | `macos-owner-root-authenticated-open.patch` | Strong in XNU / weak bootstrap stub |
| `native_exit_trace` | Weak fallback in `xnu_compile.py` (overridden by board diagnostics) | `macos-droidvm-k27-parity.patch` | `weak_import` |
| `sheng_keyboard_cover_allocate`, `liuqin_touch_hid_allocate` | `KeyboardCover.cpp` | `LiuqinKeyboard.cpp` | Strong (`libLiuqinInput.a`) |
| `liuqin_input_start`, `liuqin_touch_start`, `liuqin_backlight_start`, `liuqin_buttons_start` | `LiuqinKeyboard.cpp`, `LiuqinTouch.cpp`, `LiuqinBacklight.cpp`, `LiuqinButtons.cpp` | `LiuqinKeyboard.cpp`, `LiuqinInputBoard.h` | Strong (`libLiuqinInput.a`) |
| `sheng_ethernet_wifi_attach`, `sheng_wifi_net_start`, `liuqin_wcn_power_get` | `LiuqinIdentityEthernet.cpp`, `LiuqinWifiNet.cpp`, `LiuqinWcnPower.cpp` | `LiuqinWifiNet.cpp`, `LiuqinWifiPcie.cpp`, `LiuqinBluetooth.cpp` | Strong (`libLiuqinWirelessBoard.a`) |
| `liuqin_gpu_bringup_start`, `native_ram_block_gpu_addon` | `LiuqinGpuBringup.cpp` / `RamBlock` | `zzy-native-gpu-addon-mount.patch` | Strong / `weak_import` |
| `native_legacy_display_allocate` | `NativeLegacyDisplay.cpp` | Display startup probe | Strong (`libLiuqinDisplay.a`) |
| `liuqin_data_open`, `liuqin_data_io`, `liuqin_data_sync`, `liuqin_data_finish` | `drivers/soc/storage/ufs/LiuqinDataTransport.inc` | `drivers/soc/storage/ufs/PersistentData.inc` | Strong (`libLiuqinStorage.a` / UFS) |
| `liuqin_audio_start` | `LiuqinAudioDriver.cpp` | Board audio startup | Strong (`libLiuqinAudio.a`) |
| `liuqin_power_manager_start` | `LiuqinPowerManager.cpp` | Board power startup | Strong (`libLiuqinPower.a`) |
| `armcpu_spi_share`, `armcpu_spi_attach` | Upstream `ArmCpu/ArmCpu.cpp` (`libArmCpu.a`) | `LiuqinInputBoard.h`, `LiuqinKeyboard.cpp`, `LiuqinTouch.cpp`, `LiuqinButtons.cpp`, `LiuqinWifiPcie.cpp` | `weak_import` |
| `liuqin_fb_mark` | Optional liuqin debug console mirror | `ArmCpu.patch` | `weak` |

---

## 4. Standalone Mach-O Layout Gates

Before fileset prelinking, `XnuPrelink` places native segments into the space vacated by the replaced kernel inside the `26C5035r` collection. `kernel/config/prelink-26C5035r.toml` defines the verified standalone bounds enforced by `prelink.py verify-macho`:

| Gate | Limit | Verified `liuqin` Baseline |
| --- | --- | --- |
| `__TEXT` `vmsize` | `<= 0x1D8000` (1,933,312 bytes) | `0x1D0000` (32 KiB slack) |
| `__DATA` `vmsize` | `< 0x284000` (2,637,824 bytes) | `0x280000` (16 KiB slack) |
| `__TEXT_CONST` `vmaddr` | `>= 0xFFFFFFF007004000` | Link address `0xFFFFFFF007004000` |
| `com.apple.kernel` `cpusubtype` (post-prelink fileset) | Must equal root `MH_FILESET` `cpusubtype` (`0xC0000002`) | Rewritten by `XnuPrelink.patch` |

---

## 5. Supplying the Apple macOS 27.3 (`26C5035r`) Kernelcache at Runtime

Obtain `UniversalMac_27.3_26C5035r_Restore.ipsw` from Apple's public update CDN recorded in `pins/apple.lock.toml`, then extract `kernelcache.release.mac17j`:

```sh
# Option A: Extract raw IM4P kernelcache directly from the IPSW zip (prelink.py unwraps IM4P + LZFSE automatically)
unzip -j UniversalMac_27.3_26C5035r_Restore.ipsw kernelcache.release.mac17j -d /tmp/apple-26C5035r

# Option B: Pre-verify an already-decompressed kernelcache Mach-O
sha256sum /tmp/apple-26C5035r/kernelcache.decompressed
# Must print:
# d1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9  kernelcache.decompressed
```

---

## 6. CLI Reference (`tools/build-support/prelink.py`)

### 6.1 Generate Deterministic Prelink Plan & Audit Symbol Contracts

```sh
python3 tools/build-support/prelink.py inventory --strict --out out/prelink/prelink-plan.json
```

### 6.2 Compile Display, Storage, and Upstream Core Archives (Inside GHCR Container)

Run immediately after `tools/build-support/xnu_compile.py all` so `/work/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/{bsd/DEVELOPMENT/bsd_init.o.json,iokit/DEVELOPMENT/IOPlatformExpert.cpo.json}` are present:

```sh
python3 tools/build-support/prelink.py compile-core \
  --work-dir /work \
  --out-dir /workspace/out/kernel \
  --toolchain /opt/apple-toolchain \
  -j "$(nproc)"
```

To generate full `26C5035r` `IOMobileFramebufferLegacy` PAC-verified vtable bindings alongside `libLiuqinDisplay.a`, pass `--display-abi-json /path/to/legacy-display-26C5035r.json`. For offline inspection without compiling, pass `--dry-run`.

### 6.3 Run `XnuPrelink` & Optional LZFSE/IM4P Packaging

```sh
python3 tools/build-support/prelink.py prelink \
  --kernel out/kernel/kernel.development.arm64e \
  --apple-kernelcache /tmp/apple-26C5035r/kernelcache.release.mac17j \
  --archives-dir out/kernel \
  --work-dir /tmp/liuqin-prelink-work \
  --out out/prelink/kernel.macho \
  --compress-lzfse \
  --package-im4p
```

Outputs written beside `--out`:
- `kernel.macho` (prelinked `MH_FILESET` `arm64e` kernelcache for `DarwinBoot`)
- `kernel.macho.lzfse` / `kernel.macho.im4p` (when `--compress-lzfse` / `--package-im4p` are enabled)
- `prelink-report.json` (input SHA-256 verification, layout gates, `emit_prelink.py` command & report, archive audit)
- `SHA256SUMS.txt`

For offline command-construction & input verification without executing `XnuPrelink`, add `--dry-run`.

### 6.4 Structural Binary / Container Verification (`verify-macho`)

```sh
python3 tools/build-support/prelink.py verify-macho --file out/kernel/kernel.development.arm64e --json
python3 tools/build-support/prelink.py verify-macho --file out/kernel/libLiuqinInput.a --json
python3 tools/build-support/prelink.py verify-macho --file out/prelink/kernel.macho.im4p --json
```

Validates:
- 64-bit Mach-O (`MH_MAGIC_64`, `CPU_TYPE_ARM64`, `CPU_SUBTYPE_ARM64E`, load-command bounds, 4 KiB segment alignment, section containment, `MH_FILESET` `com.apple.kernel` `cpusubtype` parity, and standalone `__TEXT <= 0x1D8000` / `__DATA < 0x284000` budget gates).
- BSD static archives (`!<arch>\n`, extended `#1/<len>` names, every member validated as `arm64e` `MH_OBJECT`).
- Universal FAT binaries (`0xCAFEBABE`, `CPU_TYPE_ARM64` slice check).
- Apple IM4P ASN.1 DER containers (`SEQUENCE { "IM4P", fourcc, desc, OCTET STRING }`) and LZFSE (`bvx2`...`bvx$`) payloads.
