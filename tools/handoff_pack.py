#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Cloud-to-local hardware handoff, artifact verifier, blob checker, and log sanitizer CLI.

Designed for Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475, 12+512 GB / 8 GB SKUs)
working in a split Cloud CI + Local Linux/Windows PC collaboration loop:

  - verify-artifacts: Verifies SHA-256 checksums of downloaded GitHub Actions
                      artifacts (normalizing container/CI path prefixes cleanly
                      across Linux and Windows).
  - check-blobs:      Audits a local-only firmware & calibration directory for
                      required Xiaomi Pad 6 Pro blobs and emits a strictly
                      metadata-only manifest (filenames, sizes, SHA-256 — NEVER
                      embeds binary contents or raw host paths).
  - pack-report:      Builds a ready-to-paste Markdown + JSON handoff report
                      from local device-info JSONs, blob manifests, and serial /
                      ramoops boot logs while aggressively redacting sensitive
                      device identifiers & credentials and refusing any binary /
                      private partition inputs.

SAFETY & PRIVACY GUARANTEES:
  - Python 3.12+ standard library only; zero network calls; never uploads data.
  - Strictly read-only on all input directories and files.
  - Refuses binary files, firmware blobs, and private partition dumps.
"""
from __future__ import annotations

import argparse
from dataclasses import dataclass
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path, PurePosixPath
import re
import sys
from typing import Any

TOOL_VERSION = '1.0.0'
EMPTY_SHA256 = 'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855'
MAX_TEXT_INPUT_BYTES = 16 * 1024 * 1024  # 16 MiB cap per text/JSON input

# Known CI container / workflow path prefixes that appear in GitHub Actions SHA256SUMS.txt
CI_PATH_PREFIXES = (
    '/workspace/out/kernel/',
    '/workspace/out/uefi/',
    '/workspace/out/prelink/',
    '/workspace/out/',
    '/workspace/',
    'out/kernel/',
    'out/uefi/',
    'out/prelink/',
    'out/',
)

SHA256_LINE_RE = re.compile(r'^([0-9a-fA-F]{64})[ \t]+(\*?)(\S.*)$')

# Forbidden extensions & filename stems for pack-report (private blobs / binary images)
FORBIDDEN_EXTENSIONS = frozenset({
    '.img', '.bin', '.elf', '.mbn', '.mdt', '.ipsw', '.dmg', '.im4p', '.macho',
    '.fw', '.wmfw', '.tlv', '.pem', '.key', '.p12', '.pfx', '.der', '.crt',
    '.raw', '.efi', '.fd', '.dtb', '.a', '.o', '.dylib', '.so', '.dll', '.exe',
    '.zip', '.tar', '.tgz', '.gz', '.bz2', '.xz', '.7z', '.rar', '.lzfse',
    '.nv', '.acdb', '.cal', '.bak',
})
SPLIT_SEGMENT_EXT_RE = re.compile(r'^\.b[0-9a-f]{2,4}$', re.IGNORECASE)

FORBIDDEN_NAME_KEYWORDS = (
    'persist',
    'fsg',
    'fsc',
    'modemst1',
    'modemst2',
    'wlan_mac',
    'bt_mac',
    'bd_addr',
    'bd_m81gf',
    'crus_cal',
    'cs35l41_cal',
    'keystore',
    'frp',
    'ssd',
    'kernelcache.release',
)

BINARY_MAGICS = (
    b'\x7fELF',                # ELF
    b'\xcf\xfa\xed\xfe',       # Mach-O 64-bit LE
    b'\xfe\xed\xfa\xcf',       # Mach-O 64-bit BE
    b'\xce\xfa\xed\xfe',       # Mach-O 32-bit LE
    b'\xca\xfe\xba\xbe',       # Universal FAT Mach-O / Java class
    b'ANDROID!',               # Android boot image
    b'\x3a\xff\x26\xed',       # Android sparse image
    b'PK\x03\x04',             # ZIP / IPSW
    b'\x1f\x8b',               # GZIP
    b'\xfd7zXZ\x00',           # XZ
    b'\xd0\x0d\xfe\xed',       # Flattened Device Tree (DTB)
    b'SQLite format 3\x00',    # SQLite DB
    b'!<arch>\n',              # Static archive
    b'bvx2',                   # LZFSE
    b'C35L',                   # CS35L41 binary calibration
    b'L53C',                   # CS35L41 binary calibration (LE)
)

# Log highlight markers relevant to Xiaomi Pad 6 Pro bring-up
LOG_HIGHLIGHT_RE = re.compile(
    r'(LQ103\b|DarwinBoot|UniXNU|LiuqinBootGuard|LQBG|LQAS|'
    r'panic\(|Kernel Panic|BUG|ASSERT|fatal|ramoops|touch-fw|'
    r'liuqin-audio|platform-sleep|CS35L41|WCN6855|NT36532|WN8030|'
    r'Adreno|Turnip|Iris2|SLPI|AuthStore|BATTMGR|USB_DP)',
    re.IGNORECASE,
)

# Redaction patterns
RE_MAC_COLON_DASH = re.compile(
    r'(?<![0-9A-Fa-f:-])(?:[0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}(?![0-9A-Fa-f:-])'
)
RE_MAC_KEYED_HEX = re.compile(
    r'(?i)\b(Intf\d+MacAddress|wlan_mac|bt_mac|bd_addr|mac_addr|mac_address|ethaddr|wifi_mac)\s*([:=])\s*["\']?([0-9A-Fa-f]{12})["\']?'
)
RE_IMEI_KEYED = re.compile(
    r'(?i)\b(imei\d*|meid)\s*([:=])\s*["\']?([0-9A-Fa-f]{14,17})["\']?'
)
RE_IMEI_STANDALONE = re.compile(
    r'(?<![0-9A-Za-z._-])\d{15}(?![0-9A-Za-z._-])'
)
RE_SERIAL_KEYED = re.compile(
    r'(?i)\b(ro\.boot\.serialno|ro\.serialno|ro\.ril\.oem\.p?sno|ro\.boot\.cpuid|'
    r'serialno|serial_no|serial_number|device_serial|hardware_serial|serial|'
    r'mlb|unique[-_]chip[-_]id|chip[-_]serial|cpuid|ecid|udid|android_id)\s*([:=])\s*'
    r'(["\']?)([0-9A-Za-z._-]{4,64})\3'
)
RE_WIFI_SECRET_KEYED = re.compile(
    r'(?i)\b(wpa_psk|wifi_psk|wifi_pass(?:word)?|pre_shared_key|passphrase|'
    r'psk|password|passwd|shared_secret|secret_key|auth_token|access_token|'
    r'refresh_token|api_key|wep_key\d?)\s*([:=])\s*'
    r'("[^"\r\n]*"|\'[^\'\r\n]*\'|[^\s,;\]})]+)'
)
RE_NETSH_KEY_CONTENT = re.compile(
    r'(?i)(\bKey\s+Content\s*:\s*)([^\r\n]+)'
)
_IPV4_OCTET = r'(?:25[0-5]|2[0-4]\d|1?\d?\d)'
_IPV4_CORE = rf'{_IPV4_OCTET}\.{_IPV4_OCTET}\.{_IPV4_OCTET}\.{_IPV4_OCTET}'
RE_IPV4_MARKED = re.compile(
    rf'(?i)\b(ip|ipv4|inet|addr|address|gateway|gw|dns|nameserver|server|'
    rf'client|host|dhcp|router|src|dst|peer|remote|local|assigned)\b'
    rf'(\s*[:=]\s*|\s+)({_IPV4_CORE})(?![0-9A-Za-z._-])'
)
RE_IPV4_PRIVATE_STANDALONE = re.compile(
    r'(?<![0-9A-Za-z._-])'
    r'(?:192\.168\.(?:25[0-5]|2[0-4]\d|1?\d?\d)\.(?:25[0-5]|2[0-4]\d|1?\d?\d)|'
    r'10\.(?:25[0-5]|2[0-4]\d|1?\d?\d)\.(?:25[0-5]|2[0-4]\d|1?\d?\d)\.(?:25[0-5]|2[0-4]\d|1?\d?\d)|'
    r'172\.(?:1[6-9]|2\d|3[01])\.(?:25[0-5]|2[0-4]\d|1?\d?\d)\.(?:25[0-5]|2[0-4]\d|1?\d?\d))'
    r'(?![0-9A-Za-z._-])'
)
RE_IPV4_ANY = re.compile(
    rf'(?<![0-9A-Za-z._-])({_IPV4_CORE})(?![0-9A-Za-z._-])'
)
RE_HOME_UNIX = re.compile(r'(/(?:home|Users)/)([^/\s"\'<>|]+)')
RE_HOME_WIN = re.compile(r'([A-Za-z]:[/\\]Users[/\\])([^/\\\s"\'<>|]+)')
RE_EMAIL = re.compile(
    r'(?<![0-9A-Za-z._%+-])[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,12}(?![0-9A-Za-z._%+-])'
)

SENSITIVE_JSON_KEY_RE = re.compile(
    r'(?i)(serial|imei|meid|cpuid|unique[-_]?chip[-_]?id|ecid|udid|'
    r'mac_addr|wlan_mac|bt_mac|wifi_mac|bd_addr|^mac$|psk|passphrase|password|passwd|'
    r'secret|token|cookie|credential|email|phone|account)'
)

# Keys that are explicitly safe hardware/metadata fields even if substrings overlap
SAFE_JSON_KEYS = frozenset({
    'sha256', 'size_bytes', 'rel_path', 'name', 'schema', 'panel_vendor_guess',
    'panel_mode', 'detected_panels', 'ro.product.device', 'ro.product.model',
    'ro.product.odm.model', 'ro.mi.os.version.incremental',
    'ro.build.version.incremental', 'ro.build.fingerprint',
    'ro.boot.flash.locked', 'ro.boot.verifiedbootstate', 'ro.boot.slot_suffix',
    'ro.boot.hardware.sku', 'ro.boot.dp', 'vendor.panel.info', 'sys.panel.info',
    'ram_detected', 'data_df', 'host_os', 'product', 'unlocked', 'current-slot',
    'socid', 'hw-revision', 'userdata_gib', 'mac_model', 'macos_gib',
})


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open('rb') as fh:
        while True:
            chunk = fh.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


# ---------------------------------------------------------------------------
# Subcommand 1: verify-artifacts
# ---------------------------------------------------------------------------

def normalize_ci_artifact_path(raw_path: str) -> str:
    """Normalize a path entry from SHA256SUMS.txt across Linux/Windows & CI prefixes."""
    norm = raw_path.strip().replace('\\', '/')
    if norm.startswith('./'):
        norm = norm[2:]
    for prefix in CI_PATH_PREFIXES:
        if norm.startswith(prefix):
            return norm[len(prefix):]
    return norm


def resolve_artifact_file(base_dir: Path, raw_path: str) -> tuple[Path | None, str, str | None]:
    """Resolve an artifact path safely inside base_dir.

    Returns (resolved_path_or_None, normalized_label, error_reason_or_None).
    """
    base_resolved = base_dir.resolve()
    cleaned_raw = raw_path.strip().replace('\\', '/')
    if not cleaned_raw:
        return None, raw_path, 'empty path'

    # Reject explicit parent-directory traversal anywhere in the raw entry.
    raw_parts = PurePosixPath(cleaned_raw).parts
    if '..' in raw_parts:
        return None, cleaned_raw, 'path traversal rejected'

    norm = normalize_ci_artifact_path(cleaned_raw)
    if not norm or norm.startswith('/'):
        # Arbitrary absolute CI runner prefix (e.g. /home/runner/.../file):
        # fall back strictly to basename inside base_dir.
        candidate_rel = PurePosixPath(cleaned_raw).name
        if not candidate_rel or candidate_rel in ('.', '..'):
            return None, cleaned_raw, 'invalid absolute path'
        cand = (base_resolved / candidate_rel).resolve()
        if cand.parent != base_resolved:
            return None, candidate_rel, 'resolved outside artifact directory'
        return (cand if cand.is_file() else None), candidate_rel, None

    norm_parts = PurePosixPath(norm).parts
    if '..' in norm_parts:
        return None, norm, 'path traversal rejected'

    # 1. Try normalized relative path inside base_dir
    cand = (base_resolved / Path(*norm_parts)).resolve()
    try:
        cand.relative_to(base_resolved)
    except ValueError:
        return None, norm, 'resolved outside artifact directory'
    if cand.is_file():
        return cand, norm, None

    # 2. Fallback to basename directly inside base_dir (for flat unzipped artifacts)
    basename = PurePosixPath(norm).name
    if basename and basename not in ('.', '..'):
        flat = (base_resolved / basename).resolve()
        try:
            flat.relative_to(base_resolved)
        except ValueError:
            return None, norm, 'resolved outside artifact directory'
        if flat.is_file():
            return flat, basename, None

    return None, norm, None


def verify_artifacts(artifact_dir: Path, sums_path: Path | None = None) -> dict[str, Any]:
    """Verify every SHA-256 entry in SHA256SUMS.txt against files in artifact_dir."""
    if not artifact_dir.is_dir():
        raise FileNotFoundError(f'Artifact directory not found: {artifact_dir}')

    sums_file = sums_path if sums_path is not None else (artifact_dir / 'SHA256SUMS.txt')
    if not sums_file.is_file():
        raise FileNotFoundError(f'Checksum manifest not found: {sums_file}')

    text = sums_file.read_text(encoding='utf-8-sig')
    results: list[dict[str, Any]] = []
    parse_errors: list[str] = []

    for lineno, raw_line in enumerate(text.splitlines(), start=1):
        line = raw_line.strip()
        if not line or line.startswith('#'):
            continue
        m = SHA256_LINE_RE.match(line)
        if not m:
            parse_errors.append(f'line {lineno}: malformed SHA256SUMS entry')
            continue

        expected = m.group(1).lower()
        raw_entry = m.group(3).strip()

        # Skip benign self-entry if SHA256SUMS.txt was truncated during redirection
        if PurePosixPath(raw_entry.replace('\\', '/')).name == sums_file.name and expected == EMPTY_SHA256:
            continue

        resolved, label, err = resolve_artifact_file(artifact_dir, raw_entry)
        if err is not None:
            results.append({
                'entry': raw_entry,
                'resolved': label,
                'expected_sha256': expected,
                'actual_sha256': None,
                'status': 'INVALID_PATH',
                'detail': err,
            })
            continue
        if resolved is None:
            results.append({
                'entry': raw_entry,
                'resolved': label,
                'expected_sha256': expected,
                'actual_sha256': None,
                'status': 'MISSING',
                'detail': 'file not found in artifact directory',
            })
            continue

        actual = sha256_file(resolved)
        status = 'OK' if actual == expected else 'MISMATCH'
        results.append({
            'entry': raw_entry,
            'resolved': resolved.relative_to(artifact_dir.resolve()).as_posix(),
            'size_bytes': resolved.stat().st_size,
            'expected_sha256': expected,
            'actual_sha256': actual,
            'status': status,
            'detail': 'verified' if status == 'OK' else 'SHA-256 digest mismatch',
        })

    ok_count = sum(1 for r in results if r['status'] == 'OK')
    fail_count = len(results) - ok_count
    passed = (len(results) > 0) and (fail_count == 0) and (len(parse_errors) == 0)

    return {
        'schema': 'unixnu-liuqin-artifact-verify/v1',
        'sums_file': sums_file.name,
        'total_entries': len(results),
        'verified_ok': ok_count,
        'failed': fail_count,
        'parse_errors': parse_errors,
        'passed': passed,
        'entries': results,
    }


def cmd_verify_artifacts(args: argparse.Namespace) -> int:
    try:
        report = verify_artifacts(Path(args.dir), Path(args.sums) if args.sums else None)
    except (FileNotFoundError, OSError, UnicodeDecodeError) as exc:
        print(f'ERROR: {exc}', file=sys.stderr)
        return 2

    if args.json:
        print(json.dumps(report, indent=2, ensure_ascii=False))
    else:
        for err in report['parse_errors']:
            print(f'ERROR: {err}', file=sys.stderr)
        for item in report['entries']:
            tag = item['status']
            if tag == 'OK':
                print(f'  [OK]       {item["resolved"]} ({item["size_bytes"]} bytes)')
            elif tag == 'MISMATCH':
                print(
                    f'  [MISMATCH] {item["resolved"]}\n'
                    f'             expected: {item["expected_sha256"]}\n'
                    f'             actual:   {item["actual_sha256"]}',
                    file=sys.stderr,
                )
            else:
                print(f'  [{tag}] {item["resolved"]}: {item["detail"]}', file=sys.stderr)
        summary = (
            f'Artifact verification: {report["verified_ok"]}/{report["total_entries"]} OK'
            + (f', {len(report["parse_errors"])} parse errors' if report['parse_errors'] else '')
        )
        if report['passed']:
            print(f'PASS: {summary}')
        else:
            if report['total_entries'] == 0 and not report['parse_errors']:
                print('FAIL: SHA256SUMS.txt contained zero checksum entries', file=sys.stderr)
            else:
                print(f'FAIL: {summary}', file=sys.stderr)

    return 0 if report['passed'] else 1


# ---------------------------------------------------------------------------
# Subcommand 2: check-blobs
# ---------------------------------------------------------------------------

@dataclass(frozen=True)
class ScannedFile:
    rel_path: str
    name: str
    name_lower: str
    size_bytes: int
    sha256: str


def scan_local_blobs(blobs_dir: Path) -> list[ScannedFile]:
    """Recursively scan blobs_dir and collect metadata ONLY (never file contents)."""
    root = blobs_dir.resolve()
    files: list[ScannedFile] = []
    for path in sorted(root.rglob('*')):
        if path.is_symlink():
            # Never follow symlinks outside blobs_dir
            try:
                target = path.resolve(strict=True)
                target.relative_to(root)
            except (OSError, ValueError):
                continue
        if not path.is_file():
            continue
        rel = path.relative_to(root).as_posix()
        size = path.stat().st_size
        digest = sha256_file(path) if size > 0 else EMPTY_SHA256
        files.append(ScannedFile(
            rel_path=rel,
            name=path.name,
            name_lower=path.name.lower(),
            size_bytes=size,
            sha256=digest,
        ))
    return files


def _file_meta(sf: ScannedFile) -> dict[str, Any]:
    return {
        'rel_path': sf.rel_path,
        'name': sf.name,
        'size_bytes': sf.size_bytes,
        'sha256': sf.sha256,
    }


def _match_files(files: list[ScannedFile], predicate) -> tuple[list[ScannedFile], list[ScannedFile]]:
    """Return (non_empty_matches, empty_matches)."""
    non_empty: list[ScannedFile] = []
    empty: list[ScannedFile] = []
    for f in files:
        if predicate(f):
            if f.size_bytes > 0:
                non_empty.append(f)
            else:
                empty.append(f)
    return non_empty, empty


def check_blobs(blobs_dir: Path, panel: str = 'auto') -> dict[str, Any]:
    """Validate required Xiaomi Pad 6 Pro local firmware/calibration blobs (metadata-only)."""
    if not blobs_dir.is_dir():
        raise FileNotFoundError(f'Local blobs directory not found: {blobs_dir}')

    scanned = scan_local_blobs(blobs_dir)
    warnings: list[str] = []
    notes: list[str] = []
    checks: list[dict[str, Any]] = []
    empty_files: list[dict[str, Any]] = [_file_meta(f) for f in scanned if f.size_bytes == 0]

    def record_check(
        check_id: str,
        subsystem: str,
        description: str,
        required: bool,
        matched: list[ScannedFile],
        empty_matched: list[ScannedFile],
        extra_note: str = '',
    ) -> bool:
        if matched:
            status = 'PRESENT'
        elif empty_matched:
            status = 'EMPTY'
        else:
            status = 'MISSING'
        entry: dict[str, Any] = {
            'id': check_id,
            'subsystem': subsystem,
            'description': description,
            'required': required,
            'status': status,
            'files': [_file_meta(f) for f in matched],
        }
        if empty_matched:
            entry['empty_files'] = [_file_meta(f) for f in empty_matched]
        if extra_note:
            entry['note'] = extra_note
        checks.append(entry)
        return status == 'PRESENT'

    # 1. Wi-Fi / BT (WCN6855 / QCA6490)
    m, e = _match_files(scanned, lambda f: f.name_lower == 'bd_m81gf.elf')
    record_check('wifi_board_data', 'wifi_bt', 'WCN6855 Xiaomi board calibration (bd_m81gf.elf)', True, m, e)

    m, e = _match_files(scanned, lambda f: f.name_lower == 'wlan_mac.bin')
    has_wlan_mac = record_check(
        'wifi_mac', 'wifi_bt', 'Per-unit Wi-Fi MAC from persist (wlan_mac.bin)', True, m, e
    )

    m, e = _match_files(scanned, lambda f: f.name_lower in ('bt_mac.bin', 'bd_addr.bin'))
    has_bt_mac = record_check(
        'bt_mac',
        'wifi_bt',
        'Per-unit Bluetooth MAC (bt_mac.bin or bd_addr.bin; falls back to wlan_mac.bin + 1)',
        False,
        m,
        e,
        extra_note=(
            'Using wlan_mac.bin + 1 permanent BD_ADDR fallback'
            if (not m and has_wlan_mac) else ''
        ),
    )
    if not has_bt_mac and has_wlan_mac:
        notes.append('bt_mac.bin not present; LiuqinBluetooth will deterministically derive BD_ADDR = wlan_mac.bin + 1.')

    m, e = _match_files(scanned, lambda f: f.name_lower == 'amss.bin')
    record_check('wifi_fw_amss', 'wifi_bt', 'WCN6855/QCA6490 WLAN AMSS firmware (amss.bin)', True, m, e)

    m, e = _match_files(scanned, lambda f: f.name_lower == 'm3.bin')
    record_check('wifi_fw_m3', 'wifi_bt', 'WCN6855/QCA6490 WLAN M3 firmware (m3.bin)', True, m, e)

    m, e = _match_files(scanned, lambda f: f.name_lower == 'regdb.bin')
    record_check('wifi_fw_regdb', 'wifi_bt', 'WCN6855 regulatory DB (regdb.bin, optional)', False, m, e)

    m, e = _match_files(
        scanned,
        lambda f: f.name_lower.startswith('hpbtfw') and f.name_lower.endswith('.tlv'),
    )
    record_check('bt_fw', 'wifi_bt', 'WCN6855/QCA6490 Bluetooth rampatch (hpbtfw*.tlv)', True, m, e)

    m, e = _match_files(
        scanned,
        lambda f: f.name_lower.startswith('hpnv') and (
            f.name_lower.endswith('.bin') or SPLIT_SEGMENT_EXT_RE.match(Path(f.name_lower).suffix) is not None
        ),
    )
    record_check('bt_nvm', 'wifi_bt', 'WCN6855/QCA6490 Bluetooth NVM (hpnv*.bin / hpnv*.b*)', True, m, e)

    # 2. NT36532 Touch & Stylus firmware (CSOT 0x5973 vs Tianma 0x5974)
    csot_m, csot_e = _match_files(
        scanned,
        lambda f: (
            f.name_lower == 'novatek_nt36532_m81_fw_csot.bin'
            or ('nt36532' in f.name_lower and 'csot' in f.name_lower and f.name_lower.endswith('.bin'))
        ),
    )
    tm_m, tm_e = _match_files(
        scanned,
        lambda f: (
            f.name_lower == 'novatek_nt36532_m81_fw_tm.bin'
            or (
                'nt36532' in f.name_lower
                and ('_tm' in f.name_lower or 'tianma' in f.name_lower)
                and f.name_lower.endswith('.bin')
            )
        ),
    )
    detected_panels: list[str] = []
    if csot_m:
        detected_panels.append('csot')
    if tm_m:
        detected_panels.append('tianma')

    if panel == 'csot':
        record_check(
            'touch_fw_csot', 'touch',
            'NT36532 CSOT panel firmware (novatek_nt36532_m81_fw_csot.bin -> touch-fw=0)',
            True, csot_m, csot_e,
        )
    elif panel == 'tianma':
        record_check(
            'touch_fw_tianma', 'touch',
            'NT36532 Tianma panel firmware (novatek_nt36532_m81_fw_tm.bin -> touch-fw=1)',
            True, tm_m, tm_e,
        )
    else:
        combined_m = csot_m + tm_m
        combined_e = csot_e + tm_e
        panel_hint = (
            'Detected CSOT (touch-fw=0) and Tianma (touch-fw=1)' if (csot_m and tm_m)
            else 'Detected CSOT (use touch-fw=0)' if csot_m
            else 'Detected Tianma (use touch-fw=1)' if tm_m
            else 'Need CSOT (novatek_nt36532_m81_fw_csot.bin) or Tianma (novatek_nt36532_m81_fw_tm.bin)'
        )
        record_check(
            'touch_fw', 'touch',
            'NT36532 touch & Smart Pen 2 firmware (CSOT and/or Tianma .bin)',
            True, combined_m, combined_e,
            extra_note=panel_hint,
        )

    # 3. SM8475 ADSP firmware (adsp.mbn OR adsp.mdt + adsp.b*)
    adsp_mbn_m, adsp_mbn_e = _match_files(scanned, lambda f: f.name_lower == 'adsp.mbn')
    adsp_mdt_m, adsp_mdt_e = _match_files(scanned, lambda f: f.name_lower == 'adsp.mdt')
    adsp_seg_m, adsp_seg_e = _match_files(
        scanned,
        lambda f: f.name_lower.startswith('adsp.b') and SPLIT_SEGMENT_EXT_RE.match(Path(f.name_lower).suffix) is not None,
    )
    if adsp_mbn_m:
        adsp_matched = adsp_mbn_m + adsp_mdt_m + adsp_seg_m
        adsp_empty = adsp_mbn_e + adsp_mdt_e + adsp_seg_e
        adsp_note = 'Monolithic adsp.mbn detected'
    elif adsp_mdt_m and adsp_seg_m and not (adsp_mdt_e or adsp_seg_e):
        adsp_matched = adsp_mdt_m + adsp_seg_m
        adsp_empty = []
        adsp_note = f'Split ADSP PIL image ({len(adsp_seg_m)} segment(s))'
    else:
        adsp_matched = []
        adsp_empty = adsp_mbn_e + adsp_mdt_e + adsp_seg_e
        if adsp_mdt_m and (adsp_mdt_e or adsp_seg_e):
            adsp_note = 'Split ADSP PIL image contains zero-byte segment(s)'
            warnings.append('ADSP split PIL image contains one or more zero-byte segments.')
        elif adsp_mdt_m and not adsp_seg_m:
            adsp_note = 'adsp.mdt found without adsp.b* segments'
            warnings.append('ADSP split metadata adsp.mdt found without companion adsp.b* segments.')
        else:
            adsp_note = 'Need adsp.mbn or split adsp.mdt + adsp.b00..'
    record_check(
        'adsp_fw', 'audio_adsp',
        'SM8475 ADSP AudioReach / PMIC GLINK firmware (adsp.mbn or adsp.mdt + adsp.b*)',
        True, adsp_matched, adsp_empty, extra_note=adsp_note,
    )

    # 4. 4x CS35L41 Per-Unit Factory Calibration (/mnt/vendor/persist/audio/)
    cal_m, cal_e = _match_files(
        scanned,
        lambda f: (
            ('cs35l41' in f.name_lower and 'cal' in f.name_lower)
            or f.name_lower.startswith('crus_cal')
            or ('persist' in f.rel_path.lower() and 'audio' in f.rel_path.lower() and 'cal' in f.name_lower)
        ),
    )
    has_cs35l41_cal = record_check(
        'cs35l41_cal', 'audio_cal',
        'Per-unit 4x CS35L41 factory speaker calibration from /mnt/vendor/persist/audio/ (cs35l41_cal* / crus_cal*)',
        True, cal_m, cal_e,
    )
    if not has_cs35l41_cal:
        warnings.append(
            'CS35L41 factory calibration missing: driver will enforce -6.0 dB digital gain safety clamp '
            '(+14.5 dB analog cap). Keep boot-arg liuqin-audio=0 until /mnt/vendor/persist/audio/ '
            'calibration is extracted from this exact tablet (never copy from another device).'
        )

    dsp_m, dsp_e = _match_files(
        scanned,
        lambda f: 'cs35l41' in f.name_lower and f.name_lower.endswith('.wmfw'),
    )
    record_check(
        'cs35l41_dsp_fw', 'audio_cal',
        'CS35L41 HALO speaker-protection firmware (cs35l41-dsp1-spk-prot*.wmfw, optional)',
        False, dsp_m, dsp_e,
    )

    # 5. SLPI Sensors firmware (slpi.mbn or slpi.mdt + slpi.b*)
    slpi_mbn_m, slpi_mbn_e = _match_files(scanned, lambda f: f.name_lower == 'slpi.mbn')
    slpi_mdt_m, slpi_mdt_e = _match_files(scanned, lambda f: f.name_lower == 'slpi.mdt')
    slpi_seg_m, slpi_seg_e = _match_files(
        scanned,
        lambda f: f.name_lower.startswith('slpi.b') and SPLIT_SEGMENT_EXT_RE.match(Path(f.name_lower).suffix) is not None,
    )
    if slpi_mbn_m:
        slpi_matched = slpi_mbn_m + slpi_mdt_m + slpi_seg_m
        slpi_empty = slpi_mbn_e + slpi_mdt_e + slpi_seg_e
    elif slpi_mdt_m and slpi_seg_m and not (slpi_mdt_e or slpi_seg_e):
        slpi_matched = slpi_mdt_m + slpi_seg_m
        slpi_empty = []
    else:
        slpi_matched = []
        slpi_empty = slpi_mbn_e + slpi_mdt_e + slpi_seg_e
    record_check(
        'slpi_fw', 'sensors_slpi',
        'SM8475 SLPI sensor hub firmware (slpi.mbn or slpi.mdt + slpi.b*)',
        True, slpi_matched, slpi_empty,
    )

    # 6. Iris2 / VPU2 Hardware Video Codec firmware (vpu20_4v.mbn or split)
    vpu_mbn_m, vpu_mbn_e = _match_files(scanned, lambda f: f.name_lower == 'vpu20_4v.mbn')
    vpu_mdt_m, vpu_mdt_e = _match_files(scanned, lambda f: f.name_lower == 'vpu20_4v.mdt')
    vpu_seg_m, vpu_seg_e = _match_files(
        scanned,
        lambda f: f.name_lower.startswith('vpu20_4v.b') and SPLIT_SEGMENT_EXT_RE.match(Path(f.name_lower).suffix) is not None,
    )
    if vpu_mbn_m:
        vpu_matched = vpu_mbn_m + vpu_mdt_m + vpu_seg_m
        vpu_empty = vpu_mbn_e + vpu_mdt_e + vpu_seg_e
    elif vpu_mdt_m and vpu_seg_m and not (vpu_mdt_e or vpu_seg_e):
        vpu_matched = vpu_mdt_m + vpu_seg_m
        vpu_empty = []
    else:
        vpu_matched = []
        vpu_empty = vpu_mbn_e + vpu_mdt_e + vpu_seg_e
    record_check(
        'iris2_fw', 'video_iris2',
        'SM8475 Iris2 / VPU2 hardware video codec firmware (vpu20_4v.mbn)',
        True, vpu_matched, vpu_empty,
    )

    if empty_files:
        warnings.append(
            f'Found {len(empty_files)} zero-byte file(s) in local blobs directory; '
            'empty files are rejected and must be re-extracted.'
        )

    missing_required = [c['id'] for c in checks if c['required'] and c['status'] != 'PRESENT']
    required_total = sum(1 for c in checks if c['required'])
    required_present = required_total - len(missing_required)
    complete = len(missing_required) == 0

    return {
        'schema': 'unixnu-liuqin-blob-manifest/v1',
        'generated_utc': datetime.now(timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ'),
        'tool_version': TOOL_VERSION,
        'privacy_notice': (
            'Metadata-only manifest (relative filenames, byte sizes, SHA-256 digests). '
            'Zero firmware bytes, calibration payloads, or host user paths embedded.'
        ),
        'panel_mode': panel,
        'detected_panels': detected_panels,
        'complete': complete,
        'cs35l41_calibrated': has_cs35l41_cal,
        'summary': {
            'total_files_scanned': len(scanned),
            'empty_files_count': len(empty_files),
            'required_present': required_present,
            'required_total': required_total,
            'missing_required_count': len(missing_required),
        },
        'missing_required': missing_required,
        'warnings': warnings,
        'notes': notes,
        'empty_files': empty_files,
        'checks': checks,
    }


def cmd_check_blobs(args: argparse.Namespace) -> int:
    try:
        manifest = check_blobs(Path(args.blobs_dir), panel=args.panel)
    except (FileNotFoundError, OSError) as exc:
        print(f'ERROR: {exc}', file=sys.stderr)
        return 2

    if args.out:
        out_path = Path(args.out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')

    print('=== Xiaomi Pad 6 Pro (liuqin) Local Blob Audit (Metadata Only) ===')
    for c in manifest['checks']:
        req_tag = 'REQ' if c['required'] else 'OPT'
        status = c['status']
        files_desc = ', '.join(f'{f["rel_path"]} ({f["size_bytes"]} B)' for f in c['files']) or '-'
        print(f'  [{status:<7}] ({req_tag}) {c["id"]:<16} {files_desc}')
        if c.get('note'):
            print(f'                     note: {c["note"]}')

    for w in manifest['warnings']:
        print(f'WARNING: {w}', file=sys.stderr)
    for n in manifest['notes']:
        print(f'NOTE: {n}')

    s = manifest['summary']
    if args.out:
        print(f'Wrote metadata-only manifest to {args.out}')
    if manifest['complete']:
        print(f'PASS: All {s["required_present"]}/{s["required_total"]} required local blobs present and non-empty.')
        return 0
    print(
        f'INCOMPLETE: {s["required_present"]}/{s["required_total"]} required blobs present '
        f'(missing: {", ".join(manifest["missing_required"])}).',
        file=sys.stderr,
    )
    return 1


# ---------------------------------------------------------------------------
# Subcommand 3: pack-report (strict binary refusal + aggressive redaction)
# ---------------------------------------------------------------------------

class UnsafeInputError(ValueError):
    """Raised when a binary, firmware, or private partition dump is passed to pack-report."""


def validate_safe_text_input(path: Path, role: str) -> str:
    """Validate that path is a safe, regular UTF-8 text/JSON file and NOT a private/binary blob."""
    if not path.is_file():
        raise FileNotFoundError(f'{role} file not found: {path}')

    # 1. Extension check (including multi-suffix like .img.gz or split .b00)
    lower_name = path.name.lower()
    for suffix in path.suffixes:
        s = suffix.lower()
        if s in FORBIDDEN_EXTENSIONS or SPLIT_SEGMENT_EXT_RE.match(s):
            raise UnsafeInputError(
                f'REFUSED {role} {path.name!r}: forbidden binary/firmware extension {s!r}. '
                'Private firmware, partition images, and Apple binaries must NEVER be packed for cloud upload.'
            )

    # 2. Private partition / calibration filename or directory keyword check
    for part in path.parts[:-1]:
        if part.lower() in ('persist', 'persistbak'):
            raise UnsafeInputError(
                f'REFUSED {role} {path.name!r}: located inside private partition directory {part!r}. '
                'Keep persist/modem/MAC/calibration files 100% local.'
            )
    for kw in FORBIDDEN_NAME_KEYWORDS:
        if kw in lower_name:
            raise UnsafeInputError(
                f'REFUSED {role} {path.name!r}: filename matches private partition/calibration keyword {kw!r}. '
                'Keep persist/modem/MAC/calibration files 100% local.'
            )

    # 3. File size cap
    size = path.stat().st_size
    if size > MAX_TEXT_INPUT_BYTES:
        raise UnsafeInputError(
            f'REFUSED {role} {path.name!r}: size {size} bytes exceeds {MAX_TEXT_INPUT_BYTES}-byte text limit.'
        )

    raw = path.read_bytes()

    # 4. Magic header check
    for magic in BINARY_MAGICS:
        if raw.startswith(magic):
            raise UnsafeInputError(
                f'REFUSED {role} {path.name!r}: detected binary file header ({magic!r}).'
            )
    # ASN.1 DER IM4P container check
    if len(raw) >= 16 and raw[0] == 0x30 and b'IM4P' in raw[:32]:
        raise UnsafeInputError(
            f'REFUSED {role} {path.name!r}: detected Apple IM4P binary container.'
        )

    # 5. NUL byte & UTF-8 / control-character check
    if b'\x00' in raw:
        raise UnsafeInputError(
            f'REFUSED {role} {path.name!r}: contains NUL bytes (binary file rejected).'
        )

    try:
        text = raw.decode('utf-8-sig')
    except UnicodeDecodeError as exc:
        raise UnsafeInputError(
            f'REFUSED {role} {path.name!r}: not valid UTF-8 text ({exc}).'
        ) from exc

    if text:
        ctrl = sum(1 for ch in text if ord(ch) < 0x20 and ch not in ('\t', '\n', '\r'))
        if (ctrl / len(text)) > 0.02:
            raise UnsafeInputError(
                f'REFUSED {role} {path.name!r}: excessive non-printable control characters (binary file rejected).'
            )

    return text


def validate_blob_manifest_structure(data: Any, source_name: str) -> dict[str, Any]:
    """Ensure a --blob-manifest JSON contains only metadata and zero embedded binary payloads."""
    if not isinstance(data, dict):
        raise UnsafeInputError(f'REFUSED blob-manifest {source_name!r}: expected top-level JSON object.')

    forbidden_payload_keys = {'content', 'contents', 'bytes', 'raw', 'raw_bytes', 'payload', 'blob', 'base64', 'data_b64'}

    def walk(obj: Any, path: str) -> None:
        if isinstance(obj, dict):
            for k, v in obj.items():
                if str(k).lower() in forbidden_payload_keys:
                    raise UnsafeInputError(
                        f'REFUSED blob-manifest {source_name!r}: forbidden payload key {k!r} at {path}.'
                    )
                walk(v, f'{path}.{k}')
        elif isinstance(obj, list):
            for idx, item in enumerate(obj):
                walk(item, f'{path}[{idx}]')
        elif isinstance(obj, str):
            if len(obj) > 2048:
                raise UnsafeInputError(
                    f'REFUSED blob-manifest {source_name!r}: suspiciously large string ({len(obj)} chars) at {path}.'
                )

    walk(data, '$')
    return data


class Redactor:
    """Stateful sensitive-data scrubber with per-category accounting."""

    def __init__(self, redact_all_ips: bool = False) -> None:
        self.redact_all_ips = redact_all_ips
        self.counts: dict[str, int] = {
            'mac_addresses': 0,
            'imeis': 0,
            'serial_numbers': 0,
            'wifi_credentials': 0,
            'ipv4_addresses': 0,
            'user_paths': 0,
            'emails': 0,
            'sensitive_json_fields': 0,
        }

    def scrub_text(self, text: str) -> str:
        # 1. Wi-Fi PSK / passphrases / tokens / netsh Key Content
        def _sub_wifi(m: re.Match[str]) -> str:
            self.counts['wifi_credentials'] += 1
            return f'{m.group(1)}{m.group(2)}<REDACTED_SECRET>'

        text = RE_WIFI_SECRET_KEYED.sub(_sub_wifi, text)

        def _sub_netsh(m: re.Match[str]) -> str:
            self.counts['wifi_credentials'] += 1
            return f'{m.group(1)}<REDACTED_SECRET>'

        text = RE_NETSH_KEY_CONTENT.sub(_sub_netsh, text)

        # 2. MAC addresses (colon/dash and keyed 12-hex)
        def _sub_mac(m: re.Match[str]) -> str:
            self.counts['mac_addresses'] += 1
            return 'XX:XX:XX:XX:XX:XX'

        text = RE_MAC_COLON_DASH.sub(_sub_mac, text)

        def _sub_mac_keyed(m: re.Match[str]) -> str:
            self.counts['mac_addresses'] += 1
            return f'{m.group(1)}{m.group(2)}XX:XX:XX:XX:XX:XX'

        text = RE_MAC_KEYED_HEX.sub(_sub_mac_keyed, text)

        # 3. IMEI / MEID (keyed first, then standalone 15-digit numbers)
        def _sub_imei_keyed(m: re.Match[str]) -> str:
            self.counts['imeis'] += 1
            return f'{m.group(1)}{m.group(2)}<REDACTED_IMEI>'

        text = RE_IMEI_KEYED.sub(_sub_imei_keyed, text)

        def _sub_imei_standalone(m: re.Match[str]) -> str:
            self.counts['imeis'] += 1
            return '<REDACTED_IMEI>'

        text = RE_IMEI_STANDALONE.sub(_sub_imei_standalone, text)

        # 4. Keyed serial numbers / chip IDs / MLB / ECID
        def _sub_serial(m: re.Match[str]) -> str:
            val = m.group(4)
            # Do not double-count already redacted placeholders
            if val.startswith('REDACTED'):
                return m.group(0)
            self.counts['serial_numbers'] += 1
            q = m.group(3)
            return f'{m.group(1)}{m.group(2)}{q}<REDACTED_SERIAL>{q}'

        text = RE_SERIAL_KEYED.sub(_sub_serial, text)

        # 5. IPv4 addresses (context-marked always, RFC1918 standalone always, or all with --redact-ips)
        def _sub_ip_marked(m: re.Match[str]) -> str:
            self.counts['ipv4_addresses'] += 1
            return f'{m.group(1)}{m.group(2)}<REDACTED_IPV4>'

        text = RE_IPV4_MARKED.sub(_sub_ip_marked, text)

        def _sub_ip_plain(m: re.Match[str]) -> str:
            self.counts['ipv4_addresses'] += 1
            return '<REDACTED_IPV4>'

        if self.redact_all_ips:
            text = RE_IPV4_ANY.sub(_sub_ip_plain, text)
        else:
            text = RE_IPV4_PRIVATE_STANDALONE.sub(_sub_ip_plain, text)

        # 6. Host OS user home paths (Unix & Windows)
        def _sub_user_path(m: re.Match[str]) -> str:
            if m.group(2) == '<REDACTED_USER>':
                return m.group(0)
            self.counts['user_paths'] += 1
            return f'{m.group(1)}<REDACTED_USER>'

        text = RE_HOME_UNIX.sub(_sub_user_path, text)
        text = RE_HOME_WIN.sub(_sub_user_path, text)

        # 7. Personal email addresses
        def _sub_email(m: re.Match[str]) -> str:
            self.counts['emails'] += 1
            return '<REDACTED_EMAIL>'

        text = RE_EMAIL.sub(_sub_email, text)

        return text

    def scrub_json(self, obj: Any) -> Any:
        if isinstance(obj, dict):
            cleaned: dict[str, Any] = {}
            for k, v in obj.items():
                ks = str(k)
                if ks not in SAFE_JSON_KEYS and SENSITIVE_JSON_KEY_RE.search(ks):
                    if isinstance(v, (str, int, float)):
                        self.counts['sensitive_json_fields'] += 1
                        kl = ks.lower()
                        if 'mac' in kl or 'bd_addr' in kl:
                            cleaned[ks] = 'XX:XX:XX:XX:XX:XX'
                        elif 'imei' in kl or 'meid' in kl:
                            cleaned[ks] = '<REDACTED_IMEI>'
                        elif any(w in kl for w in ('psk', 'pass', 'secret', 'token', 'cred', 'cookie')):
                            cleaned[ks] = '<REDACTED_SECRET>'
                        else:
                            cleaned[ks] = '<REDACTED_SERIAL>'
                        continue
                cleaned[ks] = self.scrub_json(v)
            return cleaned
        if isinstance(obj, list):
            return [self.scrub_json(item) for item in obj]
        if isinstance(obj, str):
            return self.scrub_text(obj)
        return obj

    @property
    def total_redactions(self) -> int:
        return sum(self.counts.values())


def _infer_touch_fw(pre_unlock: dict[str, Any] | None, blob_manifest: dict[str, Any] | None) -> str:
    if pre_unlock:
        guess = str(pre_unlock.get('panel_vendor_guess', '')).lower()
        if 'csot' in guess or '5973' in guess or 'touch-fw=0' in guess:
            return 'touch-fw=0 (CSOT 0x5973)'
        if 'tianma' in guess or '5974' in guess or 'touch-fw=1' in guess:
            return 'touch-fw=1 (Tianma 0x5974)'
    if blob_manifest:
        panels = blob_manifest.get('detected_panels') or []
        if panels == ['csot']:
            return 'touch-fw=0 (CSOT from local blobs)'
        if panels == ['tianma']:
            return 'touch-fw=1 (Tianma from local blobs)'
    return 'touch-fw=0 (default CSOT; confirm via /proc/cmdline once unlocked)'


def _summarize_boot_log(name: str, scrubbed_text: str, max_excerpt_lines: int = 120) -> dict[str, Any]:
    lines = scrubbed_text.splitlines()
    highlights = [ln for ln in lines if LOG_HIGHLIGHT_RE.search(ln)]
    if len(lines) <= max_excerpt_lines:
        excerpt = lines
        truncated = False
    else:
        head = lines[:40]
        tail = lines[-60:]
        excerpt = head + [f'... ({len(lines) - 100} middle lines omitted) ...'] + tail
        truncated = True
    return {
        'filename': name,
        'total_lines': len(lines),
        'highlight_count': len(highlights),
        'highlights': highlights[:120],
        'truncated': truncated,
        'excerpt': excerpt,
    }


def build_handoff_report(
    pre_unlock_path: Path | None = None,
    fastboot_path: Path | None = None,
    blob_manifest_path: Path | None = None,
    boot_log_paths: list[Path] | None = None,
    redact_all_ips: bool = False,
) -> tuple[str, dict[str, Any]]:
    """Build sanitized Markdown + structured JSON handoff report."""
    if not any((pre_unlock_path, fastboot_path, blob_manifest_path, boot_log_paths)):
        raise ValueError('Provide at least one input (--pre-unlock, --fastboot, --blob-manifest, or --boot-log).')

    redactor = Redactor(redact_all_ips=redact_all_ips)

    pre_unlock_data: dict[str, Any] | None = None
    if pre_unlock_path is not None:
        raw_text = validate_safe_text_input(pre_unlock_path, 'pre-unlock')
        parsed = json.loads(raw_text)
        if not isinstance(parsed, dict):
            raise UnsafeInputError('pre-unlock JSON must be an object')
        pre_unlock_data = redactor.scrub_json(parsed)

    fastboot_data: dict[str, Any] | None = None
    if fastboot_path is not None:
        raw_text = validate_safe_text_input(fastboot_path, 'fastboot')
        parsed = json.loads(raw_text)
        if not isinstance(parsed, dict):
            raise UnsafeInputError('fastboot JSON must be an object')
        fastboot_data = redactor.scrub_json(parsed)

    blob_manifest_data: dict[str, Any] | None = None
    if blob_manifest_path is not None:
        raw_text = validate_safe_text_input(blob_manifest_path, 'blob-manifest')
        parsed = validate_blob_manifest_structure(json.loads(raw_text), blob_manifest_path.name)
        blob_manifest_data = redactor.scrub_json(parsed)

    log_summaries: list[dict[str, Any]] = []
    for lp in (boot_log_paths or []):
        raw_text = validate_safe_text_input(lp, 'boot-log')
        scrubbed = redactor.scrub_text(raw_text)
        log_summaries.append(_summarize_boot_log(lp.name, scrubbed))

    touch_rec = _infer_touch_fw(pre_unlock_data, blob_manifest_data)
    audio_cal_ready = bool(blob_manifest_data and blob_manifest_data.get('cs35l41_calibrated'))
    audio_rec = 'liuqin-audio=1 (CS35L41 calibration verified)' if audio_cal_ready else 'liuqin-audio=0 (CS35L41 calibration pending; -6.0 dB clamp active)'
    sleep_rec = 'platform-sleep=0 (keep 0 until Phase 2 ADSP/PMIC GLINK verified, then 1)'

    generated_utc = datetime.now(timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ')
    report_obj: dict[str, Any] = {
        'schema': 'unixnu-liuqin-handoff-report/v1',
        'generated_utc': generated_utc,
        'tool_version': TOOL_VERSION,
        'privacy': {
            'sanitized': True,
            'binary_inputs_refused': True,
            'total_redactions': redactor.total_redactions,
            'redaction_counts': dict(redactor.counts),
        },
        'recommended_boot_args_overrides': {
            'touch_fw': touch_rec,
            'audio': audio_rec,
            'sleep': sleep_rec,
        },
        'pre_unlock': pre_unlock_data,
        'fastboot': fastboot_data,
        'blob_manifest': blob_manifest_data,
        'boot_logs': log_summaries,
    }

    # Render clean, ready-to-paste Markdown
    md: list[str] = [
        '# Xiaomi Pad 6 Pro (`liuqin`) Cloud Collaboration Handoff Report',
        '',
        f'- **Generated (UTC)**: `{generated_utc}`',
        f'- **Sanitizer**: `tools/handoff_pack.py` v{TOOL_VERSION} '
        f'(`total_redactions={redactor.total_redactions}`, binary/private blob refusal enabled)',
        f'- **Recommended Safety Boot-Args**: `{touch_rec}` | `{audio_rec}` | `{sleep_rec}`',
        '',
        '## Redaction Summary',
        '',
        '| Category | Count |',
        '| --- | ---: |',
    ]
    for cat, cnt in redactor.counts.items():
        md.append(f'| `{cat}` | {cnt} |')
    md.append('')

    if pre_unlock_data is not None:
        md.extend([
            '## 1. Pre-Unlock Device Profile (ADB Read-Only)',
            '',
            '| Field | Value |',
            '| --- | --- |',
            f'| `ro.product.device` | `{pre_unlock_data.get("ro.product.device", "unknown")}` |',
            f'| `ro.product.model` | `{pre_unlock_data.get("ro.product.model", "unknown")}` |',
            f'| `ro.mi.os.version.incremental` | `{pre_unlock_data.get("ro.mi.os.version.incremental", "unknown")}` |',
            f'| `ram_detected` | `{pre_unlock_data.get("ram_detected", "unknown")}` |',
            f'| `panel_vendor_guess` | `{pre_unlock_data.get("panel_vendor_guess", "unknown")}` |',
            f'| `ro.boot.slot_suffix` | `{pre_unlock_data.get("ro.boot.slot_suffix", "unknown")}` |',
            '',
            '```json',
            json.dumps(pre_unlock_data, indent=2, ensure_ascii=False),
            '```',
            '',
        ])

    if fastboot_data is not None:
        prod_ok = fastboot_data.get('product') == 'liuqin'
        soc_val = str(fastboot_data.get('socid', ''))
        soc_ok = soc_val in ('531', '0x213', '0x0213')
        unl_ok = fastboot_data.get('unlocked') == 'yes'
        md.extend([
            '## 2. Fastboot Hardware Probe (Post-Unlock Read-Only)',
            '',
            '| Check | Value | Status |',
            '| --- | --- | --- |',
            f'| `product` | `{fastboot_data.get("product", "unknown")}` | {"PASS" if prod_ok else "CHECK"} |',
            f'| `socid` | `{soc_val or "unknown"}` | {"PASS" if soc_ok else "CHECK"} |',
            f'| `unlocked` | `{fastboot_data.get("unlocked", "unknown")}` | {"PASS" if unl_ok else "LOCKED"} |',
            f'| `current-slot` | `{fastboot_data.get("current-slot", "unknown")}` | INFO |',
            f'| `userdata_gib` | `{fastboot_data.get("userdata_gib", "unknown")}` | INFO |',
            '',
            '```json',
            json.dumps(fastboot_data, indent=2, ensure_ascii=False),
            '```',
            '',
        ])

    if blob_manifest_data is not None:
        summary = blob_manifest_data.get('summary') or {}
        md.extend([
            '## 3. Local Firmware & Calibration Manifest (Metadata Only)',
            '',
            f'- **Complete**: `{blob_manifest_data.get("complete")}` '
            f'(`{summary.get("required_present", "?")}/{summary.get("required_total", "?")}` required blobs present)',
            f'- **CS35L41 Factory Calibration**: `{blob_manifest_data.get("cs35l41_calibrated")}`',
            f'- **Detected Panels**: `{blob_manifest_data.get("detected_panels")}`',
            '',
        ])
        for w in (blob_manifest_data.get('warnings') or []):
            md.append(f'> **WARNING**: {w}')
        if blob_manifest_data.get('warnings'):
            md.append('')
        checks = blob_manifest_data.get('checks') or []
        if checks:
            md.extend([
                '| Check ID | Required | Status | Files (Size / SHA-256 Prefix) |',
                '| --- | --- | --- | --- |',
            ])
            for c in checks:
                req = 'Yes' if c.get('required') else 'No'
                files_str = ', '.join(
                    f'`{f["rel_path"]}` ({f["size_bytes"]} B, `{str(f["sha256"])[:12]}`)'
                    for f in (c.get('files') or [])
                ) or '-'
                md.append(f'| `{c.get("id")}` | {req} | `{c.get("status")}` | {files_str} |')
            md.append('')

    if log_summaries:
        md.extend([
            '## 4. Scrubbed Boot / Serial / Ramoops Logs',
            '',
        ])
        for item in log_summaries:
            md.append(
                f'### `{item["filename"]}` ({item["total_lines"]} lines, '
                f'{item["highlight_count"]} key marker hits)'
            )
            md.append('')
            if item['highlights']:
                md.append('**Key `LQ103` / Kernel / Panic Markers:**')
                md.append('')
                md.append('```text')
                md.extend(item['highlights'])
                md.append('```')
                md.append('')
            md.append('**Sanitized Log Excerpt:**')
            md.append('')
            md.append('```text')
            md.extend(item['excerpt'])
            md.append('```')
            md.append('')

    return '\n'.join(md).rstrip() + '\n', report_obj


def cmd_pack_report(args: argparse.Namespace) -> int:
    try:
        md_text, json_obj = build_handoff_report(
            pre_unlock_path=Path(args.pre_unlock) if args.pre_unlock else None,
            fastboot_path=Path(args.fastboot) if args.fastboot else None,
            blob_manifest_path=Path(args.blob_manifest) if args.blob_manifest else None,
            boot_log_paths=[Path(p) for p in (args.boot_log or [])],
            redact_all_ips=bool(args.redact_ips),
        )
    except (UnsafeInputError, ValueError, FileNotFoundError, json.JSONDecodeError, OSError) as exc:
        print(f'ERROR: {exc}', file=sys.stderr)
        return 2

    out_md = Path(args.out)
    out_md.parent.mkdir(parents=True, exist_ok=True)
    out_md.write_text(md_text, encoding='utf-8')
    print(f'Wrote scrubbed Markdown handoff report to {out_md}')

    if args.json_out:
        out_json = Path(args.json_out)
        out_json.parent.mkdir(parents=True, exist_ok=True)
        out_json.write_text(json.dumps(json_obj, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
        print(f'Wrote scrubbed JSON handoff report to {out_json}')

    p = json_obj['privacy']
    print(f'Sanitization complete: {p["total_redactions"]} sensitive token(s) redacted.')
    return 0


# ---------------------------------------------------------------------------
# CLI Entrypoint
# ---------------------------------------------------------------------------

def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        prog='handoff_pack.py',
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    sub = ap.add_subparsers(dest='cmd', required=True)

    p = sub.add_parser(
        'verify-artifacts',
        help='Verify SHA-256 checksums of downloaded GitHub Actions artifacts',
    )
    p.add_argument('--dir', required=True, help='Directory containing downloaded CI artifact files')
    p.add_argument('--sums', default=None, help='Path to SHA256SUMS.txt (default: <dir>/SHA256SUMS.txt)')
    p.add_argument('--json', action='store_true', help='Print JSON verification result')
    p.set_defaults(func=cmd_verify_artifacts)

    p = sub.add_parser(
        'check-blobs',
        help='Audit local-only Xiaomi Pad 6 Pro firmware/calibration blobs and emit metadata-only manifest',
    )
    p.add_argument('--blobs-dir', required=True, help='Local directory holding extracted Xiaomi firmware/calibration blobs')
    p.add_argument(
        '--panel',
        choices=('csot', 'tianma', 'auto'),
        default='auto',
        help='Target LCD/touch panel vendor (default: auto)',
    )
    p.add_argument('--out', default=None, help='Optional output path for metadata-only JSON manifest')
    p.set_defaults(func=cmd_check_blobs)

    p = sub.add_parser(
        'pack-report',
        help='Build a scrubbed, cloud-safe Markdown + JSON handoff report from local logs and JSON profiles',
    )
    p.add_argument('--pre-unlock', default=None, help='Path to liuqin-pre-unlock.json from tools/device-info.py')
    p.add_argument('--fastboot', default=None, help='Path to liuqin-fastboot.json from tools/device-info.py')
    p.add_argument('--blob-manifest', default=None, help='Path to metadata-only manifest.json from check-blobs')
    p.add_argument(
        '--boot-log',
        action='extend',
        nargs='+',
        default=[],
        help='One or more USB-CDC serial / ramoops / dmesg text log files (binary/private files refused)',
    )
    p.add_argument('--out', required=True, help='Output path for scrubbed Markdown handoff report (REPORT.md)')
    p.add_argument('--json-out', default=None, help='Optional output path for scrubbed JSON report (REPORT.json)')
    p.add_argument(
        '--redact-ips',
        action='store_true',
        help='Also redact unmarked public IPv4 literals (in addition to marked and private IPv4 addresses)',
    )
    p.set_defaults(func=cmd_pack_report)

    return ap


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    return args.func(args)


if __name__ == '__main__':
    raise SystemExit(main())
