#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Strictly read-only / dry-run GPT partition planner for Xiaomi Pad 6 Pro (liuqin).

Plans carving independent Phase 4 macOS partitions (`macos_esp`, `macos_nvram`, `macos`)
from the tail of UFS 3.1 LUN0 `userdata` (4096-byte logical sectors, 1 MiB alignment)
while preserving Android HyperOS 3 and NEVER touching any protected Qualcomm/Xiaomi
firmware or system partition.

SAFETY GUARANTEE:
  This tool is strictly read-only / dry-run. It NEVER opens block devices for writing
  and NEVER executes sgdisk, parted, dd, or any partitioning command.
"""
from __future__ import annotations

import argparse
from dataclasses import asdict, dataclass
import json
from pathlib import Path
import re
import stat
import sys
from typing import Any

SECTOR_SIZE = 4096
MIB_BYTES = 1024 * 1024
GIB_BYTES = 1024 * MIB_BYTES
ALIGN_BYTES = MIB_BYTES
ALIGN_SECTORS = ALIGN_BYTES // SECTOR_SIZE  # 256 x 4 KiB sectors = 1 MiB
SECTORS_PER_MIB = MIB_BYTES // SECTOR_SIZE  # 256
SECTORS_PER_GIB = GIB_BYTES // SECTOR_SIZE  # 262,144

DEFAULT_ESP_MIB = 512
DEFAULT_NVRAM_MIB = 16
DEFAULT_MIN_ANDROID_GIB = 32
MIN_ESP_MIB = 256
MIN_NVRAM_MIB = 4
MIN_MACOS_GIB = 32
MIN_ANDROID_FLOOR_GIB = 16

# Canonical GPT Type GUIDs and sgdisk short type codes
GUID_EFI_SYSTEM = 'C12A7328-F81F-11D2-BA4B-00A0C93EC93B'
SGDISK_CODE_EFI_SYSTEM = 'EF00'
# Dedicated raw partition GUID for UniXNU macos_nvram boot-guard record ('LQBG')
GUID_UNIXNU_NVRAM = '4C514247-4E56-5241-4D00-554E49584E55'
SGDISK_CODE_NVRAM = '8300'
# Official Apple APFS Container GPT Type GUID
GUID_APPLE_APFS = '7C3457EF-0000-11AA-AA11-00306543ECAC'
SGDISK_CODE_APFS = 'AF0A'
GUID_LINUX_FS = '0FC63DAF-8483-4772-8E79-3D69D8477DE4'
GUID_ANDROID_USERDATA = '1B81E7E6-F50D-419B-A739-2AEEF8DA3335'

# Protected Qualcomm SM8475 / Xiaomi HyperOS 3 partitions that MUST NEVER be modified
PROTECTED_EXACT_BASES: frozenset[str] = frozenset({
    'xbl',
    'xbl_config',
    'xbl_ramdump',
    'abl',
    'aop',
    'aop_config',
    'tz',
    'hyp',
    'devcfg',
    'modem',
    'persist',
    'persistbak',
    'fsg',
    'fsc',
    'modemst1',
    'modemst2',
    'super',
    'boot',
    'vendor_boot',
    'init_boot',
    'dtbo',
    'misc',
    'metadata',
    'frp',
    'ssd',
    'keystore',
    'ddr',
    'cdt',
    'uefisecapp',
    'keymaster',
    'qupfw',
    'imagefv',
    'shrm',
    'cpucp',
    'dsp',
    'bluetooth',
    'featenabler',
    'vm-bootsys',
    'cust',
    'rescue',
    'recovery',
    'minidump',
    'rawdump',
})

PROTECTED_PREFIXES: tuple[str, ...] = (
    'vbmeta',
)

# Xiaomi Pad 6 Pro (liuqin) UFS 3.1 LUN0 SKU presets aligned with boards/liuqin/board.toml
SKU_PRESETS: dict[str, dict[str, int]] = {
    '512gb': {
        'storage_gb': 512,
        'userdata_start_lba': 0x2A1600,  # Matches boards/liuqin/board.toml (10,774 MiB offset)
        'userdata_gib': 440,
        'default_macos_gib': 192,
    },
    '256gb': {
        'storage_gb': 256,
        'userdata_start_lba': 0x2A1600,
        'userdata_gib': 199,
        'default_macos_gib': 96,
    },
    '128gb': {
        'storage_gb': 128,
        'userdata_start_lba': 0x2A1600,
        'userdata_gib': 95,
        'default_macos_gib': 48,
    },
}

NEW_PARTITION_NAMES: frozenset[str] = frozenset({'macos_esp', 'macos_nvram', 'macos'})


class PartitionPlanError(ValueError):
    """Raised when a partition plan violates alignment, safety, or headroom constraints."""


@dataclass(frozen=True)
class GptPartition:
    number: int
    name: str
    start_lba: int
    end_lba: int
    type_guid: str = GUID_LINUX_FS
    unique_guid: str = ''
    sgdisk_code: str = '8300'

    @property
    def sectors(self) -> int:
        return self.end_lba - self.start_lba + 1

    @property
    def size_bytes(self) -> int:
        return self.sectors * SECTOR_SIZE

    @property
    def size_mib(self) -> float:
        return self.size_bytes / MIB_BYTES

    @property
    def size_gib(self) -> float:
        return self.size_bytes / GIB_BYTES

    @property
    def aligned_1mib(self) -> bool:
        return (self.start_lba % ALIGN_SECTORS == 0) and (self.sectors % ALIGN_SECTORS == 0)


@dataclass(frozen=True)
class GptDisk:
    sku: str
    device_hint: str
    sector_size: int
    first_usable_lba: int
    last_usable_lba: int
    total_sectors: int
    max_entries: int
    partitions: tuple[GptPartition, ...]


@dataclass(frozen=True)
class PartitionPlan:
    dry_run: bool
    sku: str
    device_hint: str
    sector_size: int
    alignment_sectors: int
    source_partition: str
    min_android_gib: int
    userdata_before: GptPartition
    userdata_after: GptPartition
    created_partitions: tuple[GptPartition, ...]
    partitions_before: tuple[GptPartition, ...]
    partitions_after: tuple[GptPartition, ...]
    protected_partitions: tuple[str, ...]
    backup_checklist: tuple[str, ...]
    sgdisk_commands: tuple[str, ...]


def is_protected_partition(name: str) -> bool:
    """Return True if partition name is a critical Qualcomm/Xiaomi protected partition."""
    low = name.strip().lower()
    if not low:
        return True
    for prefix in PROTECTED_PREFIXES:
        if low.startswith(prefix):
            return True
    base = low
    if base.endswith('_a') or base.endswith('_b'):
        base = base[:-2]
    return low in PROTECTED_EXACT_BASES or base in PROTECTED_EXACT_BASES


def build_simulated_gpt(sku: str = '512gb', device_hint: str = '/dev/block/sda') -> GptDisk:
    """Build a realistic Xiaomi Pad 6 Pro SM8475 UFS 3.1 LUN0 (4 KiB sector) GPT layout."""
    key = sku.strip().lower()
    if key not in SKU_PRESETS:
        raise PartitionPlanError(f'Unsupported SKU {sku!r}; expected one of: {", ".join(sorted(SKU_PRESETS))}')

    preset = SKU_PRESETS[key]
    userdata_start = preset['userdata_start_lba']
    userdata_sectors = preset['userdata_gib'] * SECTORS_PER_GIB

    # Realistic SM8475 / Xiaomi Pad 6 Pro protected partitions preceding userdata @ 0x2A1600.
    # Sizes are in MiB (each MiB = 256 x 4 KiB sectors); total fits cleanly below 10,774 MiB.
    pre_specs: list[tuple[str, int]] = [
        ('ssd', 1),
        ('persist', 64),
        ('misc', 4),
        ('keystore', 1),
        ('frp', 1),
        ('metadata', 32),
        ('fsc', 1),
        ('fsg', 4),
        ('modemst1', 4),
        ('modemst2', 4),
        ('xbl_a', 4),
        ('xbl_b', 4),
        ('xbl_config_a', 1),
        ('xbl_config_b', 1),
        ('abl_a', 2),
        ('abl_b', 2),
        ('aop_a', 1),
        ('aop_b', 1),
        ('tz_a', 4),
        ('tz_b', 4),
        ('hyp_a', 8),
        ('hyp_b', 8),
        ('devcfg_a', 1),
        ('devcfg_b', 1),
        ('modem_a', 256),
        ('modem_b', 256),
        ('boot_a', 96),
        ('boot_b', 96),
        ('vendor_boot_a', 96),
        ('vendor_boot_b', 96),
        ('init_boot_a', 8),
        ('init_boot_b', 8),
        ('dtbo_a', 24),
        ('dtbo_b', 24),
        ('vbmeta_a', 1),
        ('vbmeta_b', 1),
        ('vbmeta_system_a', 1),
        ('vbmeta_system_b', 1),
        ('super', 9216),
    ]

    parts: list[GptPartition] = []
    cursor = ALIGN_SECTORS  # LBA 256 (1 MiB) — safely past primary GPT header & table (LBA 0..5)
    part_no = 1
    for name, size_mib in pre_specs:
        sectors = size_mib * SECTORS_PER_MIB
        start = cursor
        end = start + sectors - 1
        parts.append(GptPartition(
            number=part_no,
            name=name,
            start_lba=start,
            end_lba=end,
            type_guid=GUID_LINUX_FS,
            unique_guid=f'00000000-0000-4000-8000-{part_no:012X}',
            sgdisk_code='8300',
        ))
        cursor = end + 1
        part_no += 1

    assert cursor <= userdata_start, f'Pre-userdata layout overflowed 0x{userdata_start:x}'

    userdata_end = userdata_start + userdata_sectors - 1
    parts.append(GptPartition(
        number=part_no,
        name='userdata',
        start_lba=userdata_start,
        end_lba=userdata_end,
        type_guid=GUID_ANDROID_USERDATA,
        unique_guid='11111111-2222-4333-8444-555555555555',
        sgdisk_code='8300',
    ))

    # 6 trailing 4 KiB sectors reserved for backup GPT partition table + header
    return GptDisk(
        sku=key,
        device_hint=device_hint,
        sector_size=SECTOR_SIZE,
        first_usable_lba=6,
        last_usable_lba=userdata_end,
        total_sectors=userdata_end + 7,
        max_entries=128,
        partitions=tuple(parts),
    )


def load_gpt_json(path: Path) -> GptDisk:
    """Load a GPT description from a read-only JSON dump."""
    data = json.loads(path.read_text(encoding='utf-8'))
    sector_size = int(data.get('sector_size', SECTOR_SIZE))
    if sector_size != SECTOR_SIZE:
        raise PartitionPlanError(
            f'Unsupported logical sector size {sector_size}; Xiaomi Pad 6 Pro UFS 3.1 requires {SECTOR_SIZE}'
        )
    parts = tuple(
        GptPartition(
            number=int(p['number']),
            name=str(p['name']),
            start_lba=int(p['start_lba']),
            end_lba=int(p['end_lba']),
            type_guid=str(p.get('type_guid', GUID_LINUX_FS)),
            unique_guid=str(p.get('unique_guid', '')),
            sgdisk_code=str(p.get('sgdisk_code', '8300')),
        )
        for p in data['partitions']
    )
    return GptDisk(
        sku=str(data.get('sku', 'custom')),
        device_hint=str(data.get('device_hint', '/dev/block/sda')),
        sector_size=sector_size,
        first_usable_lba=int(data['first_usable_lba']),
        last_usable_lba=int(data['last_usable_lba']),
        total_sectors=int(data['total_sectors']),
        max_entries=int(data.get('max_entries', 128)),
        partitions=parts,
    )


def parse_sgdisk_dump(text: str, sku: str = 'custom', device_hint: str = '/dev/block/sda') -> GptDisk:
    """Parse read-only `sgdisk -p` output for a 4096-byte UFS disk."""
    sec_match = re.search(r'Sector size \(logical(?:/physical)?\):\s*(\d+)', text)
    sector_size = int(sec_match.group(1)) if sec_match else SECTOR_SIZE
    if sector_size != SECTOR_SIZE:
        raise PartitionPlanError(f'Expected 4096-byte logical sectors, found {sector_size}')

    total_match = re.search(r'Disk\s+\S+:\s*(\d+)\s+sectors', text)
    total_sectors = int(total_match.group(1)) if total_match else 0

    usable_match = re.search(r'First usable sector is\s+(\d+),\s+last usable sector is\s+(\d+)', text)
    if not usable_match:
        raise PartitionPlanError('Could not parse first/last usable sectors from sgdisk dump')
    first_usable = int(usable_match.group(1))
    last_usable = int(usable_match.group(2))
    if total_sectors == 0:
        total_sectors = last_usable + 7

    parts: list[GptPartition] = []
    row_re = re.compile(
        r'^\s*(\d+)\s+(\d+)\s+(\d+)\s+\S+\s+\S+\s+([0-9A-Fa-f]{4})\s+(.*?)\s*$'
    )
    for line in text.splitlines():
        m = row_re.match(line)
        if not m:
            continue
        parts.append(GptPartition(
            number=int(m.group(1)),
            start_lba=int(m.group(2)),
            end_lba=int(m.group(3)),
            sgdisk_code=m.group(4).upper(),
            name=m.group(5).strip(),
        ))

    if not parts:
        raise PartitionPlanError('No GPT partition rows parsed from sgdisk dump')

    return GptDisk(
        sku=sku,
        device_hint=device_hint,
        sector_size=sector_size,
        first_usable_lba=first_usable,
        last_usable_lba=last_usable,
        total_sectors=total_sectors,
        max_entries=128,
        partitions=tuple(parts),
    )


def validate_gpt_table(disk: GptDisk) -> None:
    """Verify GPT disk sanity: 4 KiB sector size, valid bounds, unique numbers, zero overlap."""
    if disk.sector_size != SECTOR_SIZE:
        raise PartitionPlanError(f'Unsupported sector size {disk.sector_size}; required {SECTOR_SIZE}')
    if disk.first_usable_lba < 1 or disk.last_usable_lba <= disk.first_usable_lba:
        raise PartitionPlanError('Invalid GPT usable LBA bounds')
    if disk.total_sectors <= disk.last_usable_lba:
        raise PartitionPlanError('GPT total_sectors must exceed last_usable_lba (backup GPT space)')

    seen_numbers: set[int] = set()
    ordered = sorted(disk.partitions, key=lambda p: (p.start_lba, p.end_lba))
    prev: GptPartition | None = None
    for part in ordered:
        if part.number < 1 or part.number > disk.max_entries:
            raise PartitionPlanError(f'Partition {part.name!r} has out-of-range number {part.number}')
        if part.number in seen_numbers:
            raise PartitionPlanError(f'Duplicate GPT partition number {part.number}')
        seen_numbers.add(part.number)
        if part.start_lba > part.end_lba:
            raise PartitionPlanError(f'Partition {part.name!r} has start_lba > end_lba')
        if part.start_lba < disk.first_usable_lba or part.end_lba > disk.last_usable_lba:
            raise PartitionPlanError(
                f'Partition {part.name!r} [{part.start_lba}..{part.end_lba}] outside usable '
                f'[{disk.first_usable_lba}..{disk.last_usable_lba}]'
            )
        if prev is not None and part.start_lba <= prev.end_lba:
            raise PartitionPlanError(
                f'Overlapping GPT partitions: {prev.name!r} [{prev.start_lba}..{prev.end_lba}] '
                f'and {part.name!r} [{part.start_lba}..{part.end_lba}]'
            )
        prev = part


def plan_partitions(
    disk: GptDisk,
    *,
    macos_gib: int | None = None,
    esp_mib: int = DEFAULT_ESP_MIB,
    nvram_mib: int = DEFAULT_NVRAM_MIB,
    min_android_gib: int = DEFAULT_MIN_ANDROID_GIB,
    source_partition: str = 'userdata',
) -> PartitionPlan:
    """Compute a dry-run partition plan carving macos_esp, macos_nvram, and macos from userdata."""
    validate_gpt_table(disk)

    src_name = source_partition.strip()
    if is_protected_partition(src_name):
        raise PartitionPlanError(
            f'REFUSED: partition {src_name!r} is a protected Qualcomm/Xiaomi partition and MUST NOT be modified'
        )
    if src_name.lower() != 'userdata':
        raise PartitionPlanError(
            f'REFUSED: only Android "userdata" may be shrunk for dual-boot carving (got {src_name!r})'
        )

    if esp_mib < MIN_ESP_MIB:
        raise PartitionPlanError(f'macos_esp must be at least {MIN_ESP_MIB} MiB (got {esp_mib} MiB)')
    if nvram_mib < MIN_NVRAM_MIB:
        raise PartitionPlanError(f'macos_nvram must be at least {MIN_NVRAM_MIB} MiB (got {nvram_mib} MiB)')
    if min_android_gib < MIN_ANDROID_FLOOR_GIB:
        raise PartitionPlanError(
            f'Minimum Android userdata headroom cannot be below {MIN_ANDROID_FLOOR_GIB} GiB '
            f'(got {min_android_gib} GiB)'
        )

    if macos_gib is None:
        preset = SKU_PRESETS.get(disk.sku)
        macos_gib = preset['default_macos_gib'] if preset else 128
    if macos_gib < MIN_MACOS_GIB:
        raise PartitionPlanError(f'macos APFS container must be at least {MIN_MACOS_GIB} GiB (got {macos_gib} GiB)')

    existing_lower = {p.name.lower(): p for p in disk.partitions}
    for reserved_new in sorted(NEW_PARTITION_NAMES):
        if reserved_new in existing_lower:
            raise PartitionPlanError(
                f'REFUSED: partition {reserved_new!r} already exists in GPT; '
                'will not overwrite existing macOS dual-boot layout'
            )

    userdata = existing_lower.get('userdata')
    if userdata is None:
        raise PartitionPlanError('Input GPT table does not contain a "userdata" partition')

    # Allocate 3 free GPT partition numbers sequentially after highest existing number
    used_nums = {p.number for p in disk.partitions}
    next_num = max(used_nums) + 1
    new_nums: list[int] = []
    for _ in range(3):
        while next_num in used_nums:
            next_num += 1
        if next_num > disk.max_entries:
            raise PartitionPlanError(f'Insufficient GPT entries (exceeds max_entries={disk.max_entries})')
        new_nums.append(next_num)
        used_nums.add(next_num)

    esp_sectors = esp_mib * SECTORS_PER_MIB
    nvram_sectors = nvram_mib * SECTORS_PER_MIB
    macos_sectors = macos_gib * SECTORS_PER_GIB
    total_carve_sectors = esp_sectors + nvram_sectors + macos_sectors

    # Align the end of carved region down to a 1 MiB (256 x 4 KiB sector) boundary inside userdata
    usable_tail_end = min(userdata.end_lba, disk.last_usable_lba)
    aligned_tail_excl = ((usable_tail_end + 1) // ALIGN_SECTORS) * ALIGN_SECTORS
    if aligned_tail_excl <= userdata.start_lba:
        raise PartitionPlanError('userdata is too small to align a 1 MiB carving boundary')

    macos_end = aligned_tail_excl - 1
    macos_start = aligned_tail_excl - macos_sectors
    nvram_end = macos_start - 1
    nvram_start = macos_start - nvram_sectors
    esp_end = nvram_start - 1
    esp_start = nvram_start - esp_sectors
    new_userdata_end = esp_start - 1

    if esp_start <= userdata.start_lba or new_userdata_end < userdata.start_lba:
        raise PartitionPlanError(
            f'Insufficient space in userdata ({userdata.size_gib:.2f} GiB) to carve '
            f'{total_carve_sectors / SECTORS_PER_GIB:.2f} GiB for macOS partitions'
        )

    remaining_userdata_sectors = new_userdata_end - userdata.start_lba + 1
    min_android_sectors = min_android_gib * SECTORS_PER_GIB
    if remaining_userdata_sectors < min_android_sectors:
        raise PartitionPlanError(
            f'REFUSED: insufficient Android userdata headroom after carving '
            f'({remaining_userdata_sectors / SECTORS_PER_GIB:.2f} GiB remaining < '
            f'{min_android_gib} GiB minimum required; reduce --macos-gib)'
        )

    userdata_after = GptPartition(
        number=userdata.number,
        name=userdata.name,
        start_lba=userdata.start_lba,
        end_lba=new_userdata_end,
        type_guid=userdata.type_guid,
        unique_guid=userdata.unique_guid,
        sgdisk_code=userdata.sgdisk_code,
    )
    part_esp = GptPartition(
        number=new_nums[0],
        name='macos_esp',
        start_lba=esp_start,
        end_lba=esp_end,
        type_guid=GUID_EFI_SYSTEM,
        unique_guid='4C514553-5000-4000-8000-000000000001',
        sgdisk_code=SGDISK_CODE_EFI_SYSTEM,
    )
    part_nvram = GptPartition(
        number=new_nums[1],
        name='macos_nvram',
        start_lba=nvram_start,
        end_lba=nvram_end,
        type_guid=GUID_UNIXNU_NVRAM,
        unique_guid='4C514E56-5241-4D00-8000-000000000002',
        sgdisk_code=SGDISK_CODE_NVRAM,
    )
    part_macos = GptPartition(
        number=new_nums[2],
        name='macos',
        start_lba=macos_start,
        end_lba=macos_end,
        type_guid=GUID_APPLE_APFS,
        unique_guid='4C514150-4653-4000-8000-000000000003',
        sgdisk_code=SGDISK_CODE_APFS,
    )

    created = (part_esp, part_nvram, part_macos)
    for p in created:
        if not p.aligned_1mib:
            raise PartitionPlanError(f'Internal alignment error: {p.name} is not 1 MiB aligned')
        if p.start_lba < userdata.start_lba or p.end_lba > userdata.end_lba:
            raise PartitionPlanError(f'Internal range error: {p.name} escaped original userdata bounds')

    if (userdata_after.end_lba + 1) % ALIGN_SECTORS != 0:
        raise PartitionPlanError('Shrunk userdata end boundary is not 1 MiB aligned')

    # Construct full post-plan GPT and run strict post-condition checks
    after_list: list[GptPartition] = []
    protected_names: list[str] = []
    for orig in disk.partitions:
        if orig.number == userdata.number:
            after_list.append(userdata_after)
        else:
            after_list.append(orig)
            if is_protected_partition(orig.name):
                protected_names.append(orig.name)
    after_list.extend(created)
    after_disk = GptDisk(
        sku=disk.sku,
        device_hint=disk.device_hint,
        sector_size=disk.sector_size,
        first_usable_lba=disk.first_usable_lba,
        last_usable_lba=disk.last_usable_lba,
        total_sectors=disk.total_sectors,
        max_entries=disk.max_entries,
        partitions=tuple(after_list),
    )
    validate_gpt_table(after_disk)

    # Double-check every protected partition is byte-for-byte identical before & after
    before_by_name = {p.name: p for p in disk.partitions}
    after_by_name = {p.name: p for p in after_disk.partitions}
    for pname in protected_names:
        if before_by_name[pname] != after_by_name.get(pname):
            raise PartitionPlanError(f'SAFETY VIOLATION: protected partition {pname!r} changed')

    dev = disk.device_hint
    sgdisk_cmds = _build_sgdisk_commands(dev, userdata, userdata_after, part_esp, part_nvram, part_macos)
    checklist = _build_backup_checklist(dev, disk.sku, userdata, userdata_after)

    return PartitionPlan(
        dry_run=True,
        sku=disk.sku,
        device_hint=dev,
        sector_size=SECTOR_SIZE,
        alignment_sectors=ALIGN_SECTORS,
        source_partition=userdata.name,
        min_android_gib=min_android_gib,
        userdata_before=userdata,
        userdata_after=userdata_after,
        created_partitions=created,
        partitions_before=disk.partitions,
        partitions_after=after_disk.partitions,
        protected_partitions=tuple(protected_names),
        backup_checklist=checklist,
        sgdisk_commands=sgdisk_cmds,
    )


def _build_sgdisk_commands(
    dev: str,
    ud_before: GptPartition,
    ud_after: GptPartition,
    esp: GptPartition,
    nvram: GptPartition,
    macos: GptPartition,
) -> tuple[str, ...]:
    cmds = [
        f'sgdisk --backup=liuqin-lun0-gpt-backup.bin {dev}',
        f'sgdisk --print {dev} > liuqin-lun0-gpt-before.txt',
        # Shrink userdata in place: preserve exact partition number, start_lba, name, type/unique GUID
        f'sgdisk --delete={ud_before.number} {dev}',
        (
            f'sgdisk --new={ud_after.number}:{ud_after.start_lba}:{ud_after.end_lba} '
            f'--change-name={ud_after.number}:userdata '
            f'--typecode={ud_after.number}:{ud_after.type_guid} '
            + (f'--partition-guid={ud_after.number}:{ud_after.unique_guid} ' if ud_after.unique_guid else '')
            + f'{dev}'
        ),
        # Carve independent Phase 4 macOS partitions from freed tail
        (
            f'sgdisk --new={esp.number}:{esp.start_lba}:{esp.end_lba} '
            f'--change-name={esp.number}:macos_esp '
            f'--typecode={esp.number}:{esp.sgdisk_code} {dev}'
        ),
        (
            f'sgdisk --new={nvram.number}:{nvram.start_lba}:{nvram.end_lba} '
            f'--change-name={nvram.number}:macos_nvram '
            f'--typecode={nvram.number}:{nvram.type_guid} {dev}'
        ),
        (
            f'sgdisk --new={macos.number}:{macos.start_lba}:{macos.end_lba} '
            f'--change-name={macos.number}:macos '
            f'--typecode={macos.number}:{macos.type_guid} {dev}'
        ),
        f'sgdisk --verify {dev}',
        f'sgdisk --print {dev}',
    ]
    return tuple(cmds)


def _build_backup_checklist(
    dev: str,
    sku: str,
    ud_before: GptPartition,
    ud_after: GptPartition,
) -> tuple[str, ...]:
    return (
        f'1. Confirm exact device (product=liuqin, socid=531, SKU={sku}, sector_size=4096) via tools/device-info.py.',
        '2. Back up personal Android files off-device (shrinking encrypted f2fs/ext4 userdata requires formatting/re-sizing userdata safely in Recovery).',
        f'3. Save original GPT binary backup off-device: `sgdisk --backup=liuqin-lun0-gpt-backup.bin {dev}` and record SHA-256.',
        '4. Back up device-unique partitions (`persist`, `modemst1`, `modemst2`, `fsg`, `fsc`) + stock HyperOS 3 images (`boot_a/b`, `vendor_boot_a/b`, `init_boot_a/b`, `dtbo_a/b`, `vbmeta*`).',
        f'5. Confirm `userdata` shrinks from {ud_before.size_gib:.2f} GiB -> {ud_after.size_gib:.2f} GiB without touching any protected partition.',
        f'6. Reversible rollback procedure if needed: boot Recovery and run `sgdisk --load-backup=liuqin-lun0-gpt-backup.bin {dev}` then verify with `sgdisk --verify {dev}`.',
    )


def format_table(plan: PartitionPlan) -> str:
    """Format a human-readable layout table and backup checklist."""
    lines: list[str] = []
    lines.append('=== Xiaomi Pad 6 Pro (liuqin) Phase 4 Dual-Boot Partition Plan (DRY-RUN ONLY) ===')
    lines.append(
        f'SKU: {plan.sku} | Device hint: {plan.device_hint} | '
        f'Logical sector: {plan.sector_size} B | Alignment: 1 MiB ({plan.alignment_sectors} sectors)'
    )
    lines.append(
        f'Protected Qualcomm/Xiaomi partitions verified untouched: {len(plan.protected_partitions)} '
        f'(e.g. persist, xbl_a/b, abl_a/b, super, boot_a/b, vbmeta*, modemst1/2, fsg)'
    )
    lines.append('')
    lines.append(f'{"#":>3}  {"Name":<14} {"Action":<10} {"Start LBA":>12} {"End LBA":>12} {"Size":>12} {"1MiB":>5}  {"Type GUID / Code"}')
    lines.append('-' * 100)

    ud_b = plan.userdata_before
    ud_a = plan.userdata_after
    lines.append(
        f'{ud_b.number:>3}  {ud_b.name:<14} {"BEFORE":<10} {ud_b.start_lba:>12} {ud_b.end_lba:>12} '
        f'{ud_b.size_gib:>9.2f} GiB {"YES" if ud_b.aligned_1mib else "NO":>5}  {ud_b.type_guid}'
    )
    lines.append(
        f'{ud_a.number:>3}  {ud_a.name:<14} {"SHRINK":<10} {ud_a.start_lba:>12} {ud_a.end_lba:>12} '
        f'{ud_a.size_gib:>9.2f} GiB {"YES" if ud_a.aligned_1mib else "NO":>5}  {ud_a.type_guid}'
    )
    for p in plan.created_partitions:
        size_str = f'{p.size_gib:>9.2f} GiB' if p.size_mib >= 1024 else f'{p.size_mib:>9.0f} MiB'
        lines.append(
            f'{p.number:>3}  {p.name:<14} {"CREATE":<10} {p.start_lba:>12} {p.end_lba:>12} '
            f'{size_str} {"YES" if p.aligned_1mib else "NO":>5}  {p.type_guid} ({p.sgdisk_code})'
        )

    lines.append('')
    lines.append('Reversible Backup & Safety Checklist:')
    for item in plan.backup_checklist:
        lines.append(f'  {item}')
    return '\n'.join(lines)


def format_sgdisk_script(plan: PartitionPlan) -> str:
    """Emit a safe, non-destructive dry-run shell script showing exact sgdisk commands."""
    lines = [
        '#!/usr/bin/env bash',
        '# SPDX-License-Identifier: BSD-2-Clause-Patent',
        '# DRY-RUN sgdisk plan generated by tools/partition_plan.py for Xiaomi Pad 6 Pro (liuqin).',
        '# SAFETY: DRY_RUN=1 by default — prints commands without touching any block device.',
        '# Only execute inside Recovery AFTER completing every item in the backup checklist.',
        'set -euo pipefail',
        '',
        'DRY_RUN="${DRY_RUN:-1}"',
        'run_cmd() {',
        '  if [ "${DRY_RUN}" != "0" ]; then',
        '    printf "[DRY-RUN] %s\\n" "$*"',
        '  else',
        '    printf "[EXEC] %s\\n" "$*"',
        '    "$@"',
        '  fi',
        '}',
        '',
        f'# SKU={plan.sku}, sector_size={plan.sector_size}, alignment={plan.alignment_sectors} sectors (1 MiB)',
        f'# Protected partitions untouched ({len(plan.protected_partitions)}): {", ".join(plan.protected_partitions[:12])} ...',
    ]
    for cmd in plan.sgdisk_commands:
        if ' > ' in cmd:
            lines.append(f'if [ "${{DRY_RUN}}" != "0" ]; then printf "[DRY-RUN] %s\\n" {json.dumps(cmd)}; else {cmd}; fi')
        else:
            lines.append(f'run_cmd {cmd}')
    lines.append('')
    lines.append('# Post-partition filesystem initialization (also dry-run guarded):')
    esp, nvram, macos = plan.created_partitions
    lines.append(f'#   macos_esp   (#{esp.number}, {int(esp.size_mib)} MiB):   mkfs.fat -F 32 -s 1 -n MACOS_ESP {plan.device_hint}{esp.number}')
    lines.append(f'#   macos_nvram (#{nvram.number}, {int(nvram.size_mib)} MiB):    dd if=/dev/zero of={plan.device_hint}{nvram.number} bs=4096 count=16 conv=fsync')
    lines.append(f'#   macos       (#{macos.number}, {macos.size_gib:.0f} GiB): format APFS inside macOS installer / diskutil apfs create')
    return '\n'.join(lines) + '\n'


def plan_to_dict(plan: PartitionPlan) -> dict[str, Any]:
    """Convert PartitionPlan to a JSON-serializable dictionary."""
    def ser_part(p: GptPartition) -> dict[str, Any]:
        d = asdict(p)
        d['sectors'] = p.sectors
        d['size_bytes'] = p.size_bytes
        d['size_mib'] = round(p.size_mib, 3)
        d['size_gib'] = round(p.size_gib, 3)
        d['aligned_1mib'] = p.aligned_1mib
        d['protected'] = is_protected_partition(p.name)
        return d

    return {
        'dry_run': plan.dry_run,
        'sku': plan.sku,
        'device_hint': plan.device_hint,
        'sector_size': plan.sector_size,
        'alignment_sectors': plan.alignment_sectors,
        'alignment_bytes': ALIGN_BYTES,
        'source_partition': plan.source_partition,
        'min_android_gib': plan.min_android_gib,
        'userdata_before': ser_part(plan.userdata_before),
        'userdata_after': ser_part(plan.userdata_after),
        'created_partitions': [ser_part(p) for p in plan.created_partitions],
        'protected_partitions_untouched': list(plan.protected_partitions),
        'total_partitions_before': len(plan.partitions_before),
        'total_partitions_after': len(plan.partitions_after),
        'backup_checklist': list(plan.backup_checklist),
        'sgdisk_commands': list(plan.sgdisk_commands),
    }


def _safe_write_text(dest: Path, content: str) -> None:
    """Write a report file only to a non-device regular filesystem path."""
    resolved = dest.resolve()
    if str(resolved).startswith('/dev/') or str(dest).startswith('/dev/'):
        raise PartitionPlanError(f'REFUSED: will never write to device path {dest}')
    if dest.exists():
        st = dest.stat()
        if stat.S_ISBLK(st.st_mode) or stat.S_ISCHR(st.st_mode):
            raise PartitionPlanError(f'REFUSED: target {dest} is a block/char device')
    dest.parent.mkdir(parents=True, exist_ok=True)
    dest.write_text(content, encoding='utf-8')


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description=(
            'Read-only dry-run GPT partition planner for Xiaomi Pad 6 Pro (liuqin) '
            'UFS 3.1 4 KiB LUN0 dual-boot carving (macos_esp + macos_nvram + macos).'
        )
    )
    p.add_argument(
        '--sku',
        choices=sorted(SKU_PRESETS.keys()),
        default='512gb',
        help='Simulated Xiaomi Pad 6 Pro UFS SKU when no GPT dump is provided (default: 512gb)',
    )
    p.add_argument(
        '--gpt-json',
        type=Path,
        default=None,
        help='Read-only path to a JSON GPT dump instead of built-in SKU simulation',
    )
    p.add_argument(
        '--sgdisk-dump',
        type=Path,
        default=None,
        help='Read-only path to `sgdisk -p` text output instead of built-in SKU simulation',
    )
    p.add_argument(
        '--device-hint',
        default='/dev/block/sda',
        help='Device node string printed in dry-run sgdisk commands (never opened; default: /dev/block/sda)',
    )
    p.add_argument(
        '--source-partition',
        default='userdata',
        help='Source partition to shrink from tail (only "userdata" is permitted)',
    )
    p.add_argument(
        '--macos-gib',
        type=int,
        default=None,
        help='Size of macOS APFS container in GiB (defaults: 192 on 512gb, 96 on 256gb, 48 on 128gb)',
    )
    p.add_argument(
        '--esp-mib',
        type=int,
        default=DEFAULT_ESP_MIB,
        help=f'Size of macos_esp FAT32 partition in MiB (default: {DEFAULT_ESP_MIB})',
    )
    p.add_argument(
        '--nvram-mib',
        type=int,
        default=DEFAULT_NVRAM_MIB,
        help=f'Size of macos_nvram raw boot-guard partition in MiB (default: {DEFAULT_NVRAM_MIB})',
    )
    p.add_argument(
        '--min-android-gib',
        type=int,
        default=DEFAULT_MIN_ANDROID_GIB,
        help=f'Minimum Android userdata headroom to preserve in GiB (default: {DEFAULT_MIN_ANDROID_GIB})',
    )
    p.add_argument(
        '--format',
        choices=('table', 'json', 'sgdisk', 'all'),
        default='table',
        help='Stdout output format (default: table)',
    )
    p.add_argument(
        '--out-json',
        type=Path,
        default=None,
        help='Optional regular file path to save the JSON plan',
    )
    p.add_argument(
        '--out-script',
        type=Path,
        default=None,
        help='Optional regular file path to save the dry-run sgdisk shell script',
    )
    return p


def main(argv: list[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    try:
        if args.gpt_json and args.sgdisk_dump:
            raise PartitionPlanError('Specify at most one of --gpt-json or --sgdisk-dump')
        if args.gpt_json:
            disk = load_gpt_json(args.gpt_json)
        elif args.sgdisk_dump:
            disk = parse_sgdisk_dump(
                args.sgdisk_dump.read_text(encoding='utf-8'),
                sku=args.sku,
                device_hint=args.device_hint,
            )
        else:
            disk = build_simulated_gpt(args.sku, device_hint=args.device_hint)

        plan = plan_partitions(
            disk,
            macos_gib=args.macos_gib,
            esp_mib=args.esp_mib,
            nvram_mib=args.nvram_mib,
            min_android_gib=args.min_android_gib,
            source_partition=args.source_partition,
        )

        json_text = json.dumps(plan_to_dict(plan), indent=2) + '\n'
        script_text = format_sgdisk_script(plan)
        table_text = format_table(plan)

        if args.out_json:
            _safe_write_text(args.out_json, json_text)
        if args.out_script:
            _safe_write_text(args.out_script, script_text)

        if args.format == 'json':
            sys.stdout.write(json_text)
        elif args.format == 'sgdisk':
            sys.stdout.write(script_text)
        elif args.format == 'all':
            sys.stdout.write(table_text + '\n\n' + script_text)
        else:
            sys.stdout.write(table_text + '\n')
        return 0
    except (PartitionPlanError, OSError, KeyError, json.JSONDecodeError) as exc:
        print(f'ERROR: {exc}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    raise SystemExit(main())
