#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Validate SM8475 12 GB and 8 GB memory maps and MemoryMapLib.c generation consistency."""
from __future__ import annotations

import json
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
GEN = ROOT / 'tools/build-support/memory_map.py'
MAP_JSON = ROOT / 'boards/liuqin/memory-map.json'


def main() -> int:
    # 1. Checked-in MemoryMapLib.c must match default 12 GB SKU
    subprocess.run([sys.executable, str(GEN), '--ram-gb', '12', '--check'], check=True)

    # 2. 8 GB SKU must also validate and render cleanly
    with tempfile.TemporaryDirectory(prefix='liuqin-memmap-') as tmp:
        out8 = Path(tmp) / 'MemoryMapLib-8gb.c'
        subprocess.run([sys.executable, str(GEN), '--ram-gb', '8', '--output', str(out8)], check=True)
        txt = out8.read_text(encoding='utf-8')
        assert '0x868000000' in txt and '0x118000000' in txt, '8 GB high DRAM region missing'
        assert '0xA7100000' in txt and '0xB8000000' in txt, 'Critical low DDR reservations missing'

    # 3. Cross-check high DRAM boundaries against boards/liuqin/board.toml
    import tomllib
    board = tomllib.loads((ROOT / 'boards/liuqin/board.toml').read_text(encoding='utf-8'))
    mdata = json.loads(MAP_JSON.read_text(encoding='utf-8'))
    for sku_name, sku in board['skus'].items():
        ram_key = str(sku['ram_gb'])
        variant = mdata['high_dram_variants'][ram_key]
        assert int(variant['owned_memory_size'], 16) == sku['owned_memory_size'], (
            f'{sku_name}: owned_memory_size mismatch between board.toml and memory-map.json'
        )
        main_reg = next(r for r in variant['regions'] if r['name'] == 'DRAM High Main')
        assert int(main_reg['address'], 16) == sku['darwin_main_base']
        assert int(main_reg['length'], 16) == sku['darwin_main_size']
        assert int(main_reg['address'], 16) + int(main_reg['length'], 16) == sku['high_dram_end']

    print('PASS: SM8475 12 GB & 8 GB memory maps validated and synchronized with board.toml & MemoryMapLib.c')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
