#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline host tests for tools/build-support/prelink.py (inventory, verify-macho, compile-core, prelink)."""
from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import py_compile
import struct
import subprocess
import sys
import tempfile
import tomllib
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
PRELINK_SCRIPT = ROOT / 'tools/build-support/prelink.py'
PRELINK_DOC = ROOT / 'docs/PRELINK.md'
HYGIENE_TEST = ROOT / 'tests/test_pins_and_hygiene.py'


def load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


prelink = load_module('prelink_tool', PRELINK_SCRIPT)
hygiene = load_module('hygiene_tool', HYGIENE_TEST)


# ---------------------------------------------------------------------------
# Synthetic Mach-O / archive / IM4P / LZFSE fixture builders
# ---------------------------------------------------------------------------

def make_segment_64(
    name: str,
    vmaddr: int,
    vmsize: int,
    fileoff: int,
    filesize: int,
    maxprot: int = 5,
    initprot: int = 5,
    sections: list[tuple[str, str, int, int, int, int, int]] | None = None,
) -> bytes:
    secs = sections or []
    cmdsize = 72 + 80 * len(secs)
    hdr = struct.pack(
        '<2I16s4Q4I',
        prelink.LC_SEGMENT_64,
        cmdsize,
        name.encode('ascii').ljust(16, b'\0'),
        vmaddr,
        vmsize,
        fileoff,
        filesize,
        maxprot,
        initprot,
        len(secs),
        0,
    )
    sec_blob = bytearray()
    for s_name, s_seg, s_addr, s_size, s_off, s_align, s_flags in secs:
        sec_blob += struct.pack(
            '<16s16s2Q8I',
            s_name.encode('ascii').ljust(16, b'\0'),
            s_seg.encode('ascii').ljust(16, b'\0'),
            s_addr,
            s_size,
            s_off,
            s_align,
            0,
            0,
            s_flags,
            0,
            0,
            0,
        )
    return hdr + bytes(sec_blob)


def make_macho64(
    *,
    cputype: int = prelink.CPU_TYPE_ARM64,
    cpusubtype: int = 0x80000002,
    filetype: int = prelink.MH_EXECUTE,
    commands: list[bytes],
    payload_size: int = 0x4000,
    magic: int = prelink.MH_MAGIC_64,
) -> bytes:
    cmd_bytes = b''.join(commands)
    header = struct.pack(
        '<8I',
        magic,
        cputype,
        cpusubtype,
        filetype,
        len(commands),
        len(cmd_bytes),
        0,
        0,
    )
    buf = bytearray(max(payload_size, len(header) + len(cmd_bytes)))
    buf[:len(header) + len(cmd_bytes)] = header + cmd_bytes
    return bytes(buf)


def make_valid_standalone_kernel(
    *,
    text_vmsize: int = 0x1D0000,
    data_vmsize: int = 0x280000,
    cpusubtype: int = 0x80000002,
    text_vmaddr: int = 0xFFFFFFF007004000,
) -> bytes:
    text_sec = ('__text', '__TEXT', text_vmaddr + 0x1000, 0x1000, 0x1000, 2, 0x80000400)
    cmds = [
        make_segment_64('__TEXT', text_vmaddr, text_vmsize, 0, 0x2000, 5, 5, [text_sec]),
        make_segment_64('__TEXT_CONST', text_vmaddr + text_vmsize, 0x10000, 0x2000, 0x1000, 1, 1),
        make_segment_64('__DATA', text_vmaddr + text_vmsize + 0x10000, data_vmsize, 0x3000, 0x1000, 3, 3),
    ]
    return make_macho64(cpusubtype=cpusubtype, filetype=prelink.MH_EXECUTE, commands=cmds, payload_size=0x4000)


def make_valid_arm64e_object(*, cpusubtype: int = 0x00000002, payload_extra: int = 0) -> bytes:
    fileoff = 32 + 72 + 80
    sec = ('__text', '__TEXT', 0, 16 + payload_extra, fileoff, 2, 0x80000400)
    seg = make_segment_64('', 0, 16 + payload_extra, fileoff, 16 + payload_extra, 7, 7, [sec])
    return make_macho64(
        cpusubtype=cpusubtype,
        filetype=prelink.MH_OBJECT,
        commands=[seg],
        payload_size=fileoff + 16 + payload_extra,
    )


def make_valid_fileset(*, root_subtype: int = 0xC0000002, entry_subtype: int = 0xC0000002) -> bytes:
    entry_fileoff = 0x2000
    entry_id = b'com.apple.kernel\0'
    id_padded = entry_id + b'\0' * ((4 - (len(entry_id) % 4)) % 4)
    entry_cmd = struct.pack(
        '<2I2Q2I',
        prelink.LC_FILESET_ENTRY,
        32 + len(id_padded),
        0xFFFFFFF007004000,
        entry_fileoff,
        32,
        0,
    ) + id_padded
    root_seg = make_segment_64('__TEXT', 0xFFFFFFF007004000, 0x4000, 0, 0x4000, 5, 5)
    raw = bytearray(make_macho64(
        cpusubtype=root_subtype,
        filetype=prelink.MH_FILESET,
        commands=[root_seg, entry_cmd],
        payload_size=0x4000,
    ))
    entry_seg = make_segment_64('__TEXT', 0xFFFFFFF007004000, 0x1000, entry_fileoff, 0x1000, 5, 5)
    entry_hdr = make_macho64(
        cpusubtype=entry_subtype,
        filetype=prelink.MH_EXECUTE,
        commands=[entry_seg],
        payload_size=0x1000,
    )
    raw[entry_fileoff:entry_fileoff + len(entry_hdr)] = entry_hdr
    return bytes(raw)


def make_bsd_archive(members: list[tuple[str, bytes]]) -> bytes:
    out = bytearray(prelink.AR_MAGIC)
    for name, body in members:
        name_bytes = name.encode('utf-8')
        if len(name_bytes) > 16 or ' ' in name:
            # BSD extended name (#1/<len>) padded to 4-byte boundary
            pad_len = len(name_bytes) + ((4 - (len(name_bytes) % 4)) % 4)
            ext_name = name_bytes.ljust(pad_len, b'\0')
            hdr_name = f'#1/{pad_len}'.encode('ascii').ljust(16, b' ')
            payload = ext_name + body
        else:
            hdr_name = name_bytes.ljust(16, b' ')
            payload = body
        hdr = (
            hdr_name
            + b'0'.ljust(12, b' ')
            + b'0'.ljust(6, b' ')
            + b'0'.ljust(6, b' ')
            + b'100644'.ljust(8, b' ')
            + str(len(payload)).encode('ascii').ljust(10, b' ')
            + prelink.AR_FMAG
        )
        assert len(hdr) == 60
        out += hdr + payload
        if len(payload) & 1:
            out += b'\n'
    return bytes(out)


# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------

def test_hygiene_and_py_compile() -> None:
    py_compile.compile(str(PRELINK_SCRIPT), doraise=True)
    for path in (PRELINK_SCRIPT, PRELINK_DOC):
        assert path.is_file(), f'Missing deliverable: {path}'
        text = path.read_text(encoding='utf-8')
        for forbidden in hygiene.FORBIDDEN_PATHS:
            assert forbidden not in text, f'{path.name} contains forbidden legacy path {forbidden!r}'
        assert '/Users/' not in text, f'{path.name} contains hardcoded macOS user path'
    print('  PASS: py_compile and zero hardcoded legacy paths')


def test_inventory_live_repo() -> None:
    with tempfile.TemporaryDirectory(prefix='liuqin-inv-test-') as tmp:
        out1 = Path(tmp) / 'plan1.json'
        out2 = Path(tmp) / 'plan2.json'
        for out in (out1, out2):
            res = subprocess.run(
                [sys.executable, str(PRELINK_SCRIPT), 'inventory', '--strict', '--out', str(out)],
                capture_output=True,
                text=True,
            )
            assert res.returncode == 0, f'inventory failed:\n{res.stdout}\n{res.stderr}'

        # Determinism check
        raw1 = out1.read_text(encoding='utf-8')
        raw2 = out2.read_text(encoding='utf-8')
        assert raw1 == raw2, 'prelink inventory output is not deterministic'

        plan = json.loads(raw1)
        assert plan['summary']['ok'] is True
        assert plan['base_kernel']['version'] == 'xnu-12377.121.6'
        assert plan['base_kernel']['patch_count'] == 99
        assert plan['base_kernel']['missing_patches'] == []
        assert plan['target_os']['kernelcache_decompressed_sha256'] == (
            'd1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9'
        )
        assert plan['target_os']['kernelcache_sha256_consistent_across_locks'] is True
        assert plan['target_os']['proprietary_binaries_embedded'] is False

        # All 7 local archives present
        archive_names = {a['archive'] for a in plan['local_archives']}
        expected_archives = {
            'libLiuqinInput.a',
            'libLiuqinGpu.a',
            'libLiuqinWirelessBoard.a',
            'libLiuqinAudio.a',
            'libLiuqinPower.a',
            'libLiuqinDisplay.a',
            'libLiuqinStorage.a',
        }
        assert archive_names == expected_archives, f'Unexpected local archives: {archive_names}'
        for a in plan['local_archives']:
            assert a['local_sources'], f'{a["archive"]} has no local sources'
            for src in a['local_sources']:
                assert src['exists'] and src['sha256'], f'Missing local source: {src}'

        # All lockfile entries in pins/drivers.lock.toml covered with exact patch mappings
        dlock = tomllib.loads((ROOT / 'pins/drivers.lock.toml').read_text(encoding='utf-8'))
        expected_upstreams = {
            (group, name): entry
            for group in ('drivers', 'kits', 'reference')
            for name, entry in dlock.get(group, {}).items()
        }
        found_upstreams = {(u['group'], u['name']): u for u in plan['upstream_repositories']}
        assert set(found_upstreams) == set(expected_upstreams)
        for key, entry in expected_upstreams.items():
            u = found_upstreams[key]
            assert u['commit'] == entry['commit']
            if 'patch' in entry:
                assert u['patch'] and u['patch']['path'] == entry['patch'] and u['patch']['exists']

        # Check all 3 expected patches explicitly
        patched = {u['name']: u['patch']['path'] for u in plan['upstream_repositories'] if u['patch']}
        assert patched == {
            'ArmCpu': 'drivers/common/patches/ArmCpu.patch',
            'AdrenoMetal': 'drivers/common/patches/AdrenoMetal.patch',
            'XnuPrelink': 'drivers/common/patches/XnuPrelink.patch',
        }

        # Check symbol contracts
        sc = plan['symbol_contracts']
        assert sc['all_contracts_valid'] is True
        by_sym = {c['symbol']: c for c in sc['contracts']}
        for required_sym in (
            'native_owner_root_accepted',
            'native_owner_root_mount_device',
            'native_exit_trace',
            'sheng_keyboard_cover_allocate',
            'liuqin_touch_hid_allocate',
            'sheng_ethernet_wifi_attach',
            'liuqin_audio_start',
            'liuqin_power_manager_start',
            'native_legacy_display_allocate',
            'liuqin_data_open',
            'armcpu_spi_share',
        ):
            assert required_sym in by_sym and by_sym[required_sym]['ok'], f'Contract failed: {required_sym}'
        assert sc['abi_assets']['native_aes_original_bindings']['bindings_count'] == 22
        assert sc['abi_assets']['ioaccelerator_abi_26C5035r']['ok'] is True
        assert sc['abi_assets']['iohiddevice_abi_26C5035r']['ok'] is True
    print('  PASS: inventory live repo determinism, lockfiles, patches, and symbol contracts')


def test_verify_macho_executables_and_filesets() -> None:
    with tempfile.TemporaryDirectory(prefix='liuqin-macho-test-') as tmp:
        td = Path(tmp)

        # 1. Valid standalone arm64e kernel within __TEXT / __DATA budget
        valid_kern = td / 'kernel.development.arm64e'
        valid_kern.write_bytes(make_valid_standalone_kernel(text_vmsize=0x1D0000, data_vmsize=0x280000))
        res = subprocess.run(
            [sys.executable, str(PRELINK_SCRIPT), 'verify-macho', '--file', str(valid_kern), '--json'],
            capture_output=True,
            text=True,
        )
        assert res.returncode == 0, f'valid kernel rejected:\n{res.stdout}\n{res.stderr}'
        rep = json.loads(res.stdout)
        assert rep['ok'] is True and rep['arm64e'] is True
        assert rep['layout_gates']['data_ok'] is True and rep['layout_gates']['text_ok'] is True

        # 2. Valid MH_FILESET with matching com.apple.kernel cpusubtype 0xC0000002
        valid_fs = td / 'kernel.fileset.macho'
        valid_fs.write_bytes(make_valid_fileset(root_subtype=0xC0000002, entry_subtype=0xC0000002))
        rep_fs = prelink.verify_macho_path(valid_fs)
        assert rep_fs['ok'] is True and rep_fs['filetype'] == 'MH_FILESET'

        # 3. Malformed: __DATA budget exceeded (0x284000 fails < 0x284000)
        over_data = td / 'over_data.macho'
        over_data.write_bytes(make_valid_standalone_kernel(data_vmsize=0x284000))
        rep_od = prelink.verify_macho_path(over_data)
        assert rep_od['ok'] is False and any('__DATA' in e for e in rep_od['errors'])

        # 4. Malformed: __TEXT cap exceeded (> 0x1D8000)
        over_text = td / 'over_text.macho'
        over_text.write_bytes(make_valid_standalone_kernel(text_vmsize=0x1DC000))
        rep_ot = prelink.verify_macho_path(over_text)
        assert rep_ot['ok'] is False and any('__TEXT' in e for e in rep_ot['errors'])

        # 5. Malformed: plain arm64 subtype 0 rejected unless --allow-plain-arm64
        plain_arm64 = td / 'plain_arm64.macho'
        plain_arm64.write_bytes(make_valid_standalone_kernel(cpusubtype=0x00000000))
        assert prelink.verify_macho_path(plain_arm64)['ok'] is False
        assert prelink.verify_macho_path(plain_arm64, require_arm64e=False)['ok'] is True

        # 6. Malformed: MH_FILESET with mismatched com.apple.kernel cpusubtype (0x80000002 vs 0xC0000002)
        bad_fs = td / 'bad_fileset.macho'
        bad_fs.write_bytes(make_valid_fileset(root_subtype=0xC0000002, entry_subtype=0x80000002))
        rep_bfs = prelink.verify_macho_path(bad_fs)
        assert rep_bfs['ok'] is False and any('cpusubtype' in e for e in rep_bfs['errors'])

        # 7. Malformed: unaligned segment vmaddr, bad cputype, truncated file
        unaligned = make_macho64(
            commands=[make_segment_64('__TEXT', 0xFFFFFFF007004100, 0x1000, 0, 0x1000)],
            payload_size=0x2000,
        )
        assert prelink.verify_macho_bytes(unaligned)['ok'] is False

        bad_cpu = make_macho64(
            cputype=0x01000007,  # x86_64
            commands=[make_segment_64('__TEXT', 0x1000, 0x1000, 0, 0x1000)],
            payload_size=0x2000,
        )
        assert prelink.verify_macho_bytes(bad_cpu)['ok'] is False

        truncated = valid_kern.read_bytes()[:64]
        assert prelink.verify_macho_bytes(truncated)['ok'] is False
    print('  PASS: verify-macho 64-bit arm64e MH_EXECUTE & MH_FILESET valid/malformed checks')


def test_verify_macho_archives() -> None:
    with tempfile.TemporaryDirectory(prefix='liuqin-ar-test-') as tmp:
        td = Path(tmp)
        obj1 = make_valid_arm64e_object(payload_extra=0)
        obj2 = make_valid_arm64e_object(payload_extra=3)  # odd size tests 1-byte ar newline padding
        ar_bytes = make_bsd_archive([
            ('__.SYMDEF SORTED', b'\x00' * 16),
            ('short.o', obj1),
            ('LiuqinExtendedMemberObjectName.o', obj2),
        ])
        ar_path = td / 'libLiuqinTest.a'
        ar_path.write_bytes(ar_bytes)
        res = subprocess.run(
            [sys.executable, str(PRELINK_SCRIPT), 'verify-macho', '--file', str(ar_path), '--json'],
            capture_output=True,
            text=True,
        )
        assert res.returncode == 0, f'valid archive rejected:\n{res.stdout}\n{res.stderr}'
        rep = json.loads(res.stdout)
        assert rep['ok'] is True and rep['format'] == 'archive' and rep['member_count'] == 2

        # Malformed: empty archive (only symtab)
        empty_ar = make_bsd_archive([('__.SYMDEF', b'\x00' * 8)])
        assert prelink.verify_macho_bytes(empty_ar)['ok'] is False

        # Malformed: archive containing non-arm64e member
        bad_member_ar = make_bsd_archive([('bad.o', make_valid_arm64e_object(cpusubtype=0))])
        assert prelink.verify_macho_bytes(bad_member_ar)['ok'] is False

        # Malformed: corrupted fmag
        corrupt = bytearray(ar_bytes)
        corrupt[8 + 58] = ord('X')
        assert prelink.verify_macho_bytes(bytes(corrupt))['ok'] is False
    print('  PASS: verify-macho BSD static archive (!<arch>) valid/malformed checks')


def test_verify_macho_im4p_and_lzfse() -> None:
    with tempfile.TemporaryDirectory(prefix='liuqin-im4p-test-') as tmp:
        td = Path(tmp)
        lzfse_valid = b'bvx2' + b'\x11\x22\x33\x44' * 8 + b'bvx$'
        lzfse_path = td / 'kernel.lzfse'
        lzfse_path.write_bytes(lzfse_valid)
        rep_lz = prelink.verify_macho_path(lzfse_path)
        assert rep_lz['ok'] is True and rep_lz['format'] == 'lzfse' and rep_lz['has_eos_marker'] is True

        # Valid IM4P wrapping LZFSE
        im4p_lzfse = prelink.encode_im4p(lzfse_valid, fourcc='krnl', description='UniXNU-liuqin-26C5035r')
        im4p_path = td / 'kernel.im4p'
        im4p_path.write_bytes(im4p_lzfse)
        res = subprocess.run(
            [sys.executable, str(PRELINK_SCRIPT), 'verify-macho', '--file', str(im4p_path), '--json'],
            capture_output=True,
            text=True,
        )
        assert res.returncode == 0, f'valid IM4P/LZFSE rejected:\n{res.stdout}\n{res.stderr}'
        rep_im4p = json.loads(res.stdout)
        assert rep_im4p['ok'] is True and rep_im4p['fourcc'] == 'krnl' and rep_im4p['payload']['format'] == 'lzfse'

        # Valid IM4P wrapping MH_FILESET Mach-O
        im4p_macho = prelink.encode_im4p(make_valid_fileset(), fourcc='krnl', description='raw-fileset')
        rep_im4p_m = prelink.verify_macho_bytes(im4p_macho)
        assert rep_im4p_m['ok'] is True and rep_im4p_m['payload']['format'] == 'macho64'

        # Malformed: LZFSE without bvx$
        assert prelink.verify_macho_bytes(b'bvx2' + b'\x00' * 16)['ok'] is False

        # Malformed: IM4P with trailing garbage byte
        assert prelink.verify_macho_bytes(im4p_lzfse + b'\x00')['ok'] is False

        # Malformed: IM4P with wrong magic string (not IM4P)
        bad_im4p = im4p_lzfse.replace(b'IM4P', b'IMG4', 1)
        assert prelink.verify_macho_bytes(bad_im4p)['ok'] is False

        # Malformed: IM4P wrapping unrecognized payload
        bad_payload_im4p = prelink.encode_im4p(b'NOT_A_VALID_PAYLOAD_1234', fourcc='krnl')
        assert prelink.verify_macho_bytes(bad_payload_im4p)['ok'] is False
    print('  PASS: verify-macho IM4P ASN.1 DER & LZFSE (bvx2) valid/malformed checks')


def test_prelink_validation_and_dry_run() -> None:
    with tempfile.TemporaryDirectory(prefix='liuqin-prelink-test-') as tmp:
        td = Path(tmp)
        kern = td / 'kernel.development.arm64e'
        kern.write_bytes(make_valid_standalone_kernel())
        wrong_kc = td / 'wrong-apple-kc.macho'
        wrong_kc.write_bytes(make_valid_fileset())
        archives_dir = td / 'archives'
        archives_dir.mkdir()
        (archives_dir / 'libLiuqinSample.a').write_bytes(
            make_bsd_archive([('sample.o', make_valid_arm64e_object())])
        )
        out_kc = td / 'out/kernel.macho'

        # 1. CLI MUST reject wrong Apple kernelcache SHA-256 (fail-closed)
        res = subprocess.run(
            [
                sys.executable, str(PRELINK_SCRIPT), 'prelink',
                '--kernel', str(kern),
                '--apple-kernelcache', str(wrong_kc),
                '--archives-dir', str(archives_dir),
                '--work-dir', str(td / 'work'),
                '--out', str(out_kc),
                '--dry-run',
            ],
            capture_output=True,
            text=True,
        )
        assert res.returncode != 0, 'prelink unexpectedly accepted wrong Apple kernelcache SHA-256'
        assert 'SHA-256 mismatch' in res.stderr, f'Missing SHA-256 mismatch error:\n{res.stderr}'
        assert not (out_kc.parent / 'prelink-report.json').exists()

        # 2. Verify exact emit_prelink.py command construction
        plcfg = tomllib.loads((ROOT / 'kernel/config/prelink-26C5035r.toml').read_text(encoding='utf-8'))['prelink']
        cmd = prelink.build_emit_prelink_command(
            td / 'work/upstream/XnuPrelink',
            kern,
            wrong_kc,
            out_kc,
            allow_missing=True,
            fileset_map=td / 'cached.map.json',
            fileset_reference=td / 'ref.macho',
        )
        assert cmd[1].endswith('emit_prelink.py')
        assert '--kernel' in cmd and str(kern) in cmd
        assert '--prelinked' in cmd and str(wrong_kc) in cmd
        assert '--slide=0' in cmd
        assert '--early-security-init' in cmd and plcfg['early_security_init'] in cmd
        assert '--allow-missing' in cmd
        assert '--fileset-map' in cmd and '--fileset-reference' in cmd
        assert cmd[-2:] == ['--output', str(out_kc)]
        root_flags = [cmd[i + 1] for i in range(len(cmd) - 1) if cmd[i] == '--root']
        assert root_flags == plcfg['roots']
        assert '!com.apple.driver.AppleOnboardSerial' in root_flags
        assert '!com.apple.driver.AppleSMC' in root_flags

        # 3. In-process dry-run success path (with mocked matching Apple KC SHA-256)
        pinned_sha = plcfg['kernelcache_sha256']
        real_sha = prelink.sha256_file

        def fake_sha(path: Path) -> str:
            if path.resolve() == wrong_kc.resolve():
                return pinned_sha
            return real_sha(path)

        with mock.patch.object(prelink, 'sha256_file', side_effect=fake_sha):
            report = prelink.run_prelink(
                kern,
                wrong_kc,
                td / 'work',
                out_kc,
                archives_dir=archives_dir,
                compress_lzfse=True,
                package_im4p=True,
                enforce_layout_gates=True,
                dry_run=True,
            )
        assert report['dry_run'] is True
        assert report['apple_kernelcache']['pin_verified'] is True
        assert report['kernel']['verify_macho_ok'] is True
        assert len(report['archives']) == 1 and report['archives'][0]['archive'] == 'libLiuqinSample.a'
        assert (out_kc.parent / 'prelink-report.json').is_file()
        assert (out_kc.parent / 'SHA256SUMS.txt').is_file()
    print('  PASS: prelink fail-closed SHA-256 rejection, emit_prelink command construction, and dry-run report')


def test_compile_core_dry_run_and_display_abi() -> None:
    with tempfile.TemporaryDirectory(prefix='liuqin-cc-test-') as tmp:
        td = Path(tmp)
        out_dir = td / 'out'
        res = subprocess.run(
            [
                sys.executable, str(PRELINK_SCRIPT), 'compile-core',
                '--work-dir', str(td / 'work'),
                '--out-dir', str(out_dir),
                '--toolchain', str(td / 'toolchain'),
                '--dry-run',
            ],
            capture_output=True,
            text=True,
        )
        assert res.returncode == 0, f'compile-core --dry-run failed:\n{res.stdout}\n{res.stderr}'
        manifest = json.loads((out_dir / 'core-drivers-manifest.json').read_text(encoding='utf-8'))
        assert manifest['mode'] == 'dry-run'
        staged_names = {r['name'] for r in manifest['staged_repositories']}
        assert staged_names == {
            'XnuPrelink', 'VerifiedRoot', 'ArmCpu', 'ArmDTPlatform', 'DarwinBoot',
            'SoftwareAES', 'GopFramebuffer', 'AppleKeyStoreState', 'RamBlock', 'ShengUfs',
        }
        planned = {a['archive']: a for a in manifest['planned_archives']}
        assert {
            'libLiuqinDisplay.a', 'libLiuqinStorage.a', 'libArmCpu.a', 'libArmDTPlatform.a',
            'libSoftwareAES.a', 'libGopFramebuffer.a', 'libAppleKeyStoreState.a', 'libRamBlock.a',
        } <= set(planned)
        assert '-DNATIVE_AES_DARWIN26=1' in planned['libSoftwareAES.a']['defines']
        assert '-mgeneral-regs-only' in planned['libLiuqinStorage.a']['defines']

        # Verify compile-only display ABI header generator & SipHash-2-4 discriminator
        abi = prelink.generate_legacy_display_abi(td / 'abi')
        hdr = abi['header'].read_text(encoding='utf-8')
        assert '#define NATIVE_LEGACY_MACOS 1' in hdr
        assert 'static_assert(sizeof(IOMobileFramebufferLegacy)==0x23a0' in hdr
        assert hdr.count('{') == hdr.count('}')
        d1 = prelink.ptrauth_string_discriminator('_ZN25IOMobileFramebufferLegacy13isMainDisplayEv')
        assert 1 <= d1 <= 0xFFFF
        assert d1 == prelink.ptrauth_string_discriminator('_ZN25IOMobileFramebufferLegacy13isMainDisplayEv')
    print('  PASS: compile-core dry-run plan and display ABI header/PAC discriminator generator')


def main() -> int:
    print('Running prelink pipeline host tests...')
    test_hygiene_and_py_compile()
    test_inventory_live_repo()
    test_verify_macho_executables_and_filesets()
    test_verify_macho_archives()
    test_verify_macho_im4p_and_lzfse()
    test_prelink_validation_and_dry_run()
    test_compile_core_dry_run_and_display_abi()
    print('PASS: all prelink pipeline host tests succeeded')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
