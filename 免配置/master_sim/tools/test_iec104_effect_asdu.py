#!/usr/bin/env python3
"""Smoke: ASDU 0xCA INF=2 组帧应符合规范（双命令=0，RII 在 Cpu 头）。"""
from __future__ import annotations

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from iec104_client import Iec104MaintainClient, Maintain104Config  # noqa: E402


def build_effect_asdu(inf: int = 2, rii: int = 7) -> bytes:
    client = Iec104MaintainClient(Maintain104Config())
    client._rii = rii
    # 与 effect_configure 相同组帧，但不发网
    got_rii = client._next_rii()
    assert got_rii == rii
    return client._build_asdu(0xCA, inf, b"\x00", cot=0x14, rii=got_rii)


def main() -> int:
    asdu = build_effect_asdu(2, 7)
    # Type VSQ COT Addr CPU FUN INF RII | 双命令
    assert asdu[0] == 0xCA, asdu.hex()
    assert asdu[1] == 0x81, asdu.hex()
    assert asdu[2] == 0x14, asdu.hex()
    assert asdu[3] == 0x01, asdu.hex()
    assert asdu[4] == 0x00, asdu.hex()
    assert asdu[5] == 0xFF, asdu.hex()
    assert asdu[6] == 0x02, asdu.hex()
    assert asdu[7] == 0x07, asdu.hex()  # RII in header
    assert asdu[8] == 0x00, asdu.hex()  # 双命令 must be 0
    assert len(asdu) == 9, asdu.hex()

    # 回归：旧错误组帧把 RII 放进 payload（双命令非 0）
    bad = Iec104MaintainClient(Maintain104Config())._build_asdu(
        0xCA, 2, bytes([7]), cot=0x14, rii=7
    )
    assert bad[8] == 7 and bad[8] != 0

    cfg = Maintain104Config()
    assert cfg.effect_61850_timeout >= 600.0

    print("PASS test_iec104_effect_asdu")
    print(f"  INF=2 ASDU hex={asdu.hex()}")
    print(f"  effect_61850_timeout={cfg.effect_61850_timeout}s")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
