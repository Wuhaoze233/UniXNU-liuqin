#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host test suite for tools/handoff_pack.py and docs/HARDWARE-CHECKLIST-AND-WORKFLOW.md."""
from __future__ import annotations

import base64
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import tomllib

ROOT = Path(__file__).resolve().parents[1]
CLI = ROOT / 'tools/handoff_pack.py'
DOC = ROOT / 'docs/HARDWARE-CHECKLIST-AND-WORKFLOW.md'
APPLE_LOCK = ROOT / 'pins/apple.lock.toml'


def run_cli(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(CLI), *args],
        cwd=ROOT,
        capture_output=True,
        text=True,
        check=False,
    )


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def test_verify_artifacts() -> None:
    with tempfile.TemporaryDirectory(prefix='liuqin-verify-') as td:
        base = Path(td)
        f_kernel = base / 'kernel.development.arm64e'
        f_arc = base / 'libLiuqinInput.a'
        f_uefi = base / 'SILICIUM_UEFI-liuqin-12gb.fd'
        f_dtb = base / 'liuqin.dtb'

        f_kernel.write_bytes(b'fake-arm64e-kernel-payload')
        f_arc.write_bytes(b'fake-archive-payload')
        f_uefi.write_bytes(b'fake-uefi-fd-payload')
        f_dtb.write_bytes(b'fake-dtb-payload')

        # Mix container /workspace/out/kernel/, relative out/uefi/, binary '*', Windows backslash, CRLF & UTF-8 BOM
        sums = base / 'SHA256SUMS.txt'
        sums.write_text(
            '\r\n'.join([
                '# GitHub Actions mixed checksums',
                f'{sha256_bytes(f_kernel.read_bytes())}  /workspace/out/kernel/kernel.development.arm64e',
                f'{sha256_bytes(f_arc.read_bytes())} */workspace/out/kernel/libLiuqinInput.a',
                f'{sha256_bytes(f_uefi.read_bytes())}  out/uefi/SILICIUM_UEFI-liuqin-12gb.fd',
                f'{sha256_bytes(f_dtb.read_bytes())}  out\\uefi\\liuqin.dtb',
            ]) + '\r\n',
            encoding='utf-8-sig',
        )

        # 1. Valid verification (text + JSON)
        res = run_cli('verify-artifacts', '--dir', str(base), '--json')
        assert res.returncode == 0, f'Expected valid verify-artifacts to pass: {res.stdout}\n{res.stderr}'
        parsed = json.loads(res.stdout)
        assert parsed['passed'] is True
        assert parsed['verified_ok'] == 4
        assert parsed['failed'] == 0

        # 2. Tamper 1 byte -> must fail closed with MISMATCH
        f_arc.write_bytes(b'fake-archive-payloae')
        res_bad = run_cli('verify-artifacts', '--dir', str(base), '--json')
        assert res_bad.returncode == 1, f'Expected tampered file to fail, got rc={res_bad.returncode}'
        parsed_bad = json.loads(res_bad.stdout)
        assert parsed_bad['passed'] is False
        statuses = {e['resolved']: e['status'] for e in parsed_bad['entries']}
        assert statuses['libLiuqinInput.a'] == 'MISMATCH'

        # 3. Missing file -> must fail with MISSING
        f_dtb.unlink()
        res_miss = run_cli('verify-artifacts', '--dir', str(base), '--json')
        assert res_miss.returncode == 1
        parsed_miss = json.loads(res_miss.stdout)
        statuses_miss = {e['resolved']: e['status'] for e in parsed_miss['entries']}
        assert statuses_miss['liuqin.dtb'] == 'MISSING'

        # 4. Path traversal attempt -> must fail with INVALID_PATH
        trav_sums = base / 'TRAV.txt'
        trav_sums.write_text(
            f'{"0" * 64}  ../../etc/passwd\n',
            encoding='utf-8',
        )
        res_trav = run_cli('verify-artifacts', '--dir', str(base), '--sums', str(trav_sums), '--json')
        assert res_trav.returncode == 1
        parsed_trav = json.loads(res_trav.stdout)
        assert parsed_trav['passed'] is False
        assert parsed_trav['entries'][0]['status'] == 'INVALID_PATH'

        # 5. Malformed SHA256SUMS line -> must fail closed
        bad_sums = base / 'BAD.txt'
        bad_sums.write_text('not-a-valid-sha-line\n', encoding='utf-8')
        res_parse = run_cli('verify-artifacts', '--dir', str(base), '--sums', str(bad_sums))
        assert res_parse.returncode == 1


def _write_blob(root: Path, rel: str, payload: bytes) -> Path:
    p = root / rel
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_bytes(payload)
    return p


def test_check_blobs() -> None:
    sentinel = b'SECRET_XIAOMI_CALIBRATION_BYTES_DO_NOT_EMBED_99887766'
    sentinel_b64 = base64.b64encode(sentinel).decode('ascii')

    with tempfile.TemporaryDirectory(prefix='liuqin-blobs-') as td:
        blobs = Path(td) / 'my-local-blobs'
        blobs.mkdir()
        manifest_partial = Path(td) / 'partial-manifest.json'
        manifest_full = Path(td) / 'full-manifest.json'

        # Partial directory: Wi-Fi + CSOT touch + empty 0-byte adsp.mbn; missing CS35L41 cal, BT, SLPI, Iris2
        _write_blob(blobs, 'wifi/bd_m81gf.elf', b'\x7fELF' + sentinel)
        _write_blob(blobs, 'wifi/wlan_mac.bin', b'Intf0MacAddress=A45046112233\n')
        _write_blob(blobs, 'wifi/amss.bin', b'WCN6855_AMSS_PAYLOAD')
        _write_blob(blobs, 'wifi/m3.bin', b'WCN6855_M3_PAYLOAD')
        _write_blob(blobs, 'touch/novatek_nt36532_m81_fw_csot.bin', b'NT36532_CSOT_FW')
        _write_blob(blobs, 'adsp/adsp.mbn', b'')  # zero-byte invalid file!

        res_part = run_cli(
            'check-blobs',
            '--blobs-dir', str(blobs),
            '--panel', 'auto',
            '--out', str(manifest_partial),
        )
        assert res_part.returncode == 1, f'Expected partial blobs dir to exit 1, got {res_part.returncode}'
        assert '-6.0 dB' in res_part.stderr, f'Missing CS35L41 -6.0 dB warning in stderr:\n{res_part.stderr}'
        assert manifest_partial.is_file()

        part_text = manifest_partial.read_text(encoding='utf-8')
        assert sentinel.decode('ascii') not in part_text, 'Binary content leaked into manifest!'
        assert sentinel_b64 not in part_text, 'Base64 binary content leaked into manifest!'
        assert str(blobs) not in part_text, 'Raw host directory path leaked into manifest!'

        part_obj = json.loads(part_text)
        assert part_obj['complete'] is False
        assert part_obj['cs35l41_calibrated'] is False
        assert any('-6.0 dB' in w for w in part_obj['warnings'])
        assert 'cs35l41_cal' in part_obj['missing_required']
        assert 'adsp_fw' in part_obj['missing_required']  # 0-byte adsp.mbn must NOT count as present!
        assert part_obj['summary']['empty_files_count'] == 1

        # Complete directory: replace empty adsp.mbn with split adsp.mdt + adsp.b00, add BT (hpnv21.b8c), CS35L41 cal, SLPI, Iris2
        (blobs / 'adsp/adsp.mbn').unlink()
        _write_blob(blobs, 'adsp/adsp.mdt', b'ADSP_MDT_HDR')
        _write_blob(blobs, 'adsp/adsp.b00', b'ADSP_SEG_00')
        _write_blob(blobs, 'bt/bt_mac.bin', b'BT_MAC_RAW_6B')
        _write_blob(blobs, 'bt/hpbtfw21.tlv', b'BT_RAMPATCH_TLV')
        _write_blob(blobs, 'bt/hpnv21.b8c', b'BT_NVM_DATA')
        _write_blob(blobs, 'audio_cal/cs35l41_cal.bin', b'C35L' + sentinel)
        _write_blob(blobs, 'slpi/slpi.mbn', b'SLPI_FW_DATA')
        _write_blob(blobs, 'video/vpu20_4v.mbn', b'IRIS2_VPU20_FW')

        res_full = run_cli(
            'check-blobs',
            '--blobs-dir', str(blobs),
            '--panel', 'csot',
            '--out', str(manifest_full),
        )
        assert res_full.returncode == 0, f'Expected complete CSOT blobs dir to exit 0:\n{res_full.stdout}\n{res_full.stderr}'
        full_text = manifest_full.read_text(encoding='utf-8')
        assert sentinel.decode('ascii') not in full_text
        assert sentinel_b64 not in full_text
        assert str(blobs) not in full_text

        full_obj = json.loads(full_text)
        assert full_obj['complete'] is True
        assert full_obj['cs35l41_calibrated'] is True
        assert full_obj['missing_required'] == []
        assert full_obj['detected_panels'] == ['csot']
        assert not any('-6.0 dB' in w for w in full_obj['warnings'])

        # Truncated split PIL segment (0-byte adsp.b01) must fail completeness
        empty_seg = _write_blob(blobs, 'adsp/adsp.b01', b'')
        res_trunc = run_cli('check-blobs', '--blobs-dir', str(blobs), '--panel', 'csot')
        assert res_trunc.returncode == 1
        assert 'adsp_fw' in res_trunc.stderr
        empty_seg.unlink()

        # Panel mismatch: CSOT-only dir checked with --panel tianma must fail
        res_tm = run_cli('check-blobs', '--blobs-dir', str(blobs), '--panel', 'tianma')
        assert res_tm.returncode == 1
        assert 'touch_fw_tianma' in res_tm.stderr


def test_pack_report_redaction_and_refusals() -> None:
    with tempfile.TemporaryDirectory(prefix='liuqin-pack-') as td:
        base = Path(td)

        pre_unlock = base / 'liuqin-pre-unlock.json'
        pre_unlock.write_text(json.dumps({
            'host_os': 'Linux-6.8.0 (/home/alice/work)',
            'ro.product.device': 'liuqin',
            'ro.product.model': '23046RP50C',
            'ro.mi.os.version.incremental': 'OS3.0.7.0.VMYCNXM',
            'ram_detected': '11.42 GiB (~12 GB SKU)',
            'panel_vendor_guess': 'CSOT (m81_42_02_0b / pid=0x5973 -> touch-fw=0)',
            'ro.serialno': '9A8B7C6D5E4F',
            'wifi_mac': 'a45046112233',
        }, indent=2), encoding='utf-8')

        fastboot = base / 'liuqin-fastboot.json'
        fastboot.write_text(json.dumps({
            'product': 'liuqin',
            'socid': '531',
            'unlocked': 'yes',
            'current-slot': 'a',
            'userdata_gib': '448.12 GiB',
            'serialno': 'FB_SECRET_SERIAL_999',
        }, indent=2), encoding='utf-8')

        blob_manifest = base / 'liuqin-blobs-manifest.json'
        blob_manifest.write_text(json.dumps({
            'schema': 'unixnu-liuqin-blob-manifest/v1',
            'complete': False,
            'cs35l41_calibrated': False,
            'detected_panels': ['csot'],
            'summary': {'required_present': 9, 'required_total': 10},
            'warnings': ['CS35L41 factory calibration missing (-6.0 dB clamp active).'],
            'checks': [
                {
                    'id': 'wifi_board_data',
                    'required': True,
                    'status': 'PRESENT',
                    'files': [{'rel_path': 'wifi/bd_m81gf.elf', 'size_bytes': 4096, 'sha256': 'a' * 64}],
                },
            ],
        }, indent=2), encoding='utf-8')

        boot_log = base / 'serial-boot.log'
        boot_log.write_text('\n'.join([
            '[0.010] DarwinBoot kernel XNU 12377.121.6 HyperOS baseline OS3.0.7.0.VMYCNXM',
            '[0.220] LQ103 TOUCH ready spi=0x990000 irq=21 pen=1 panel=0x5973',
            '[0.450] LQ103 WIFI_READY mac=a4:50:46:12:34:56 chans=38',
            '[0.460] LQ103 BT addr=AA-BB-CC-DD-EE-FF src=bt_mac.bin',
            '[0.470] Intf0MacAddress=001122334455',
            '[0.500] imei=861234567890123 backup_imei 869876543210987',
            '[0.510] LQ103 AUTH_STORE ready model=Mac17,11 serial=C02XYZ123456 rom_src=unique-chip-id',
            '[0.520] unique-chip-id=0x1122334455667788',
            '[0.530] wpa_supplicant: psk="MySuperSecretWifiPass!" passphrase=HomeNet2026!',
            '[0.540] Key Content : WindowsWifiSecret99',
            '[0.550] dhcp assigned ip=203.0.113.42 gateway=192.168.1.1 client 10.20.30.40',
            '[0.560] host path /home/alice/liuqin-local-blobs and C:\\Users\\Bob\\Desktop\\boot.log',
            '[0.570] operator contact user.private@example.com',
        ]) + '\n', encoding='utf-8')

        out_md = base / 'REPORT.md'
        out_json = base / 'REPORT.json'
        res = run_cli(
            'pack-report',
            '--pre-unlock', str(pre_unlock),
            '--fastboot', str(fastboot),
            '--blob-manifest', str(blob_manifest),
            '--boot-log', str(boot_log),
            '--out', str(out_md),
            '--json-out', str(out_json),
        )
        assert res.returncode == 0, f'pack-report failed: {res.stdout}\n{res.stderr}'
        assert out_md.is_file() and out_json.is_file()

        md_text = out_md.read_text(encoding='utf-8')
        json_text = out_json.read_text(encoding='utf-8')
        combined = md_text + '\n' + json_text

        # Every sensitive secret MUST be completely absent from both Markdown and JSON outputs
        forbidden_secrets = (
            'a4:50:46:12:34:56',
            'AA-BB-CC-DD-EE-FF',
            '001122334455',
            'a45046112233',
            '861234567890123',
            '869876543210987',
            '9A8B7C6D5E4F',
            'FB_SECRET_SERIAL_999',
            'C02XYZ123456',
            '0x1122334455667788',
            'MySuperSecretWifiPass!',
            'HomeNet2026!',
            'WindowsWifiSecret99',
            '203.0.113.42',
            '192.168.1.1',
            '10.20.30.40',
            '/home/alice/',
            'Users\\Bob\\',
            'user.private@example.com',
        )
        for secret in forbidden_secrets:
            assert secret not in combined, f'Sensitive secret leaked into handoff report: {secret!r}'

        # Essential technical diagnostics MUST be preserved
        expected_preserved = (
            'OS3.0.7.0.VMYCNXM',
            '12377.121.6',
            'LQ103 TOUCH ready spi=0x990000 irq=21 pen=1',
            'XX:XX:XX:XX:XX:XX',
            '<REDACTED_IMEI>',
            '<REDACTED_SERIAL>',
            '<REDACTED_SECRET>',
            '<REDACTED_IPV4>',
            'touch-fw=0',
            'liuqin-audio=0',
        )
        for token in expected_preserved:
            assert token in md_text, f'Expected technical token missing from Markdown report: {token!r}'

        report_obj = json.loads(json_text)
        assert report_obj['privacy']['sanitized'] is True
        assert report_obj['privacy']['total_redactions'] >= 15
        assert report_obj['fastboot']['product'] == 'liuqin'
        assert report_obj['fastboot']['socid'] == '531'

        # Refusal tests: every binary / private / persist / poisoned input MUST fail and NOT write output
        refusal_cases: list[tuple[str, bytes, str]] = [
            ('bad_ext.bin', b'plain ascii disguised as bin', '--boot-log'),
            ('boot_backup.img', b'plain ascii disguised as img', '--boot-log'),
            ('bd_m81gf.elf', b'plain ascii disguised as elf', '--boot-log'),
            ('adsp.mbn', b'plain ascii disguised as mbn', '--boot-log'),
            ('persist_dump.log', b'plain text dump of persist', '--boot-log'),
            ('wlan_mac.txt', b'Intf0MacAddress=AABBCCDDEEFF', '--boot-log'),
            ('fsg_backup.txt', b'modem fsg dump', '--boot-log'),
            ('renamed_elf.log', b'\x7fELF\x02\x01\x01\x00binary-elf', '--boot-log'),
            ('renamed_nul.log', b'hello\x00world\x00binary', '--boot-log'),
            ('persist/notes.txt', b'inside persist folder', '--boot-log'),
        ]
        for idx, (rel, data, flag) in enumerate(refusal_cases):
            bad_file = base / 'refusals' / rel
            bad_file.parent.mkdir(parents=True, exist_ok=True)
            bad_file.write_bytes(data)
            refused_out = base / f'should-not-exist-{idx}.md'
            res_ref = run_cli('pack-report', flag, str(bad_file), '--out', str(refused_out))
            assert res_ref.returncode != 0, f'Expected pack-report to refuse {rel!r}, got rc=0'
            assert 'REFUSED' in res_ref.stderr, f'Expected REFUSED message for {rel!r}, stderr={res_ref.stderr!r}'
            assert not refused_out.exists(), f'Output file must not be written when refusing {rel!r}'

        # Poisoned blob-manifest containing raw payload key -> must refuse
        poisoned_manifest = base / 'poisoned-manifest.json'
        poisoned_manifest.write_text(json.dumps({
            'schema': 'unixnu-liuqin-blob-manifest/v1',
            'checks': [{'id': 'wifi_mac', 'content': 'raw-secret-bytes'}],
        }), encoding='utf-8')
        refused_manifest_out = base / 'should-not-exist-manifest.md'
        res_pm = run_cli('pack-report', '--blob-manifest', str(poisoned_manifest), '--out', str(refused_manifest_out))
        assert res_pm.returncode != 0
        assert 'REFUSED' in res_pm.stderr
        assert not refused_manifest_out.exists()


def test_workflow_documentation() -> None:
    assert DOC.is_file(), f'Missing documentation file: {DOC}'
    text = DOC.read_text(encoding='utf-8')
    first_line = text.splitlines()[0] if text else ''
    assert first_line == '<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->', (
        f'Expected SPDX header on line 1, got {first_line!r}'
    )

    # Verify required sections & Mermaid closed-loop diagram
    required_markers = (
        '```mermaid',
        'flowchart LR',
        '## 1. 云端与本地双环境协同架构',
        '## 2. 硬件与本地电脑环境准备清单',
        '## 3. 阶段 1：解锁 BL 前只读准备',
        '## 4. 阶段 2：HyperOS 3 解锁 Bootloader 要点',
        '## 5. 阶段 3：解锁后保命备份与本机私有固件/校准提取',
        '## 6. 阶段 4：云端制品下载、本地组装与纯内存 `fastboot boot` 分级联调',
        '## 7. 阶段 5：独立双系统分区',
        'LiuqinBootGuardDxe',
        '-6.0 dB',
        'touch-fw=0',
        'touch-fw=1',
        'liuqin-audio=0',
        'platform-sleep=0',
        'LQ103',
    )
    for marker in required_markers:
        assert marker in text, f'Expected documentation marker missing: {marker!r}'

    # Verify pinned Apple 26C5035r SHA-256 matches pins/apple.lock.toml
    apple_lock = tomllib.loads(APPLE_LOCK.read_text(encoding='utf-8'))
    expected_kc_sha = apple_lock['source']['26C5035r']['kernelcache_decompressed_sha256']
    assert expected_kc_sha in text, f'Pinned Apple 26C5035r SHA-256 {expected_kc_sha} missing from {DOC.name}'

    # Verify all referenced repo tool paths are mentioned AND actually exist in the repository
    referenced_tools = (
        'tools/device-info.py',
        'tools/handoff_pack.py',
        'tools/partition_plan.py',
        'tools/build-support/prelink.py',
    )
    for rel in referenced_tools:
        assert rel in text, f'Expected tool path {rel!r} referenced in {DOC.name}'
        assert (ROOT / rel).is_file(), f'Referenced tool path does not exist in repo: {rel}'


def main() -> int:
    test_verify_artifacts()
    test_check_blobs()
    test_pack_report_redaction_and_refusals()
    test_workflow_documentation()
    print(
        'PASS: handoff_pack verify-artifacts, check-blobs, pack-report redaction/refusal, '
        'and HARDWARE-CHECKLIST-AND-WORKFLOW.md all verified'
    )
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
