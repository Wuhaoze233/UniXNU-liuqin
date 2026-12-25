#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile boards/liuqin/liuqin.dts with dtc and assert critical SM8475/liuqin FDT nodes."""
from __future__ import annotations

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def fdtget(dtb: Path, node: str, prop: str, fmt: str | None = None) -> str:
    cmd = ['fdtget']
    if fmt:
        cmd += ['-t', fmt]
    cmd += [str(dtb), node, prop]
    return subprocess.check_output(cmd, text=True).strip()


def main() -> int:
    with tempfile.TemporaryDirectory(prefix='liuqin-dtb-') as tmp:
        dtb = Path(tmp) / 'liuqin.dtb'
        subprocess.run(
            [
                'dtc', '-I', 'dts', '-O', 'dtb', '-W', 'no-unit_address_vs_reg',
                '-i', str(ROOT / 'boards/liuqin'),
                '-o', str(dtb),
                str(ROOT / 'boards/liuqin/liuqin.dts'),
            ],
            check=True,
        )

        assert fdtget(dtb, '/', 'model') == 'Xiaomi Pad 6 Pro'
        msm_ids = fdtget(dtb, '/', 'qcom,msm-id', 'x').split()
        assert '213' in msm_ids and '212' in msm_ids and '21c' in msm_ids, f'Unexpected qcom,msm-id: {msm_ids}'
        assert fdtget(dtb, '/', 'qcom,board-id', 'x') == '10008 0'
        assert fdtget(dtb, '/', 'xiaomi,miboard-id', 'x') == '10 0'

        # Verify SM8475 19.2 MHz arch timer and 8-core MPIDR Affinity1 topology (4E + 4P)
        assert fdtget(dtb, '/cpus', 'timebase-frequency', 'u') == '19200000'
        expected_clusters = {
            'cpu@0': ('0 0', 'E'),
            'cpu@100': ('0 100', 'E'),
            'cpu@200': ('0 200', 'E'),
            'cpu@300': ('0 300', 'E'),
            'cpu@400': ('0 400', 'P'),
            'cpu@500': ('0 500', 'P'),
            'cpu@600': ('0 600', 'P'),
            'cpu@700': ('0 700', 'P'),
        }
        for cpu, (reg_hex, cluster) in expected_clusters.items():
            assert fdtget(dtb, f'/cpus/{cpu}', 'reg', 'x') == reg_hex
            assert fdtget(dtb, f'/cpus/{cpu}', 'unixnu,cluster-type') == cluster

        # Verify GICv3, UFS, continuous splash, ramoops, ADSP, WLAN, and BT
        assert fdtget(dtb, '/soc/interrupt-controller@17100000', 'reg', 'x') == '0 17100000 0 10000 0 17180000 0 200000'
        assert fdtget(dtb, '/soc/ufshc@1d84000', 'status') == 'okay'
        assert fdtget(dtb, '/soc/phy@1d80000', 'status') == 'okay'
        assert fdtget(dtb, '/reserved-memory/framebuffer@b8000000', 'reg', 'x') == '0 b8000000 0 2b00000'
        assert fdtget(dtb, '/reserved-memory/ramoops@a7000000', 'reg', 'x') == '0 a7000000 0 400000'
        assert fdtget(dtb, '/reserved-memory/adsp@9fd00000', 'reg', 'x') == '0 9fd00000 0 3100000'
        assert fdtget(dtb, '/wlan', 'status') == 'okay'
        assert fdtget(dtb, '/bluetooth', 'transport-speed', 'u') == '3200000'

    print('PASS: boards/liuqin/liuqin.dts compiled cleanly and passed all FDT node assertions')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
