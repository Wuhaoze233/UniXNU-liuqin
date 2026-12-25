#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Validate canonical macOS 27.3 boot-args budget (<1022 bytes) and unixnu.toml rendering."""
from __future__ import annotations

from pathlib import Path
import tomllib

ROOT = Path(__file__).resolve().parents[1]


def main() -> int:
    board = tomllib.loads((ROOT / 'boards/liuqin/board.toml').read_text(encoding='utf-8'))
    args_list = board['boot']['kernel_args']
    max_bytes = board['boot']['max_boot_args_bytes']

    seen_keys: set[str] = set()
    for token in args_list:
        assert ' ' not in token and '\n' not in token, f'Invalid whitespace in boot arg token: {token!r}'
        key = token.split('=', 1)[0]
        assert key not in seen_keys, f'Duplicate boot argument key: {key!r}'
        seen_keys.add(key)

    joined = ' '.join(args_list)
    byte_len = len(joined.encode('ascii'))
    assert byte_len <= max_bytes, f'kernel_args length {byte_len} exceeds UEFI limit {max_bytes}'
    assert 'data-reset=1' not in args_list, 'Destructive data-reset=1 must never be enabled in default boot args'

    tpl = (ROOT / 'boot/config/unixnu.toml.in').read_text(encoding='utf-8')
    rendered = tpl.replace('@KERNEL_ARGS@', joined)
    parsed = tomllib.loads(rendered)
    assert parsed['entry'][0]['args'] == joined

    print(f'PASS: boot-args valid ({byte_len}/{max_bytes} bytes, {len(args_list)} tokens) and unixnu.toml template parses cleanly')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
