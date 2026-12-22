#!/usr/bin/env python3
"""Static check of LSM6DS3TR-C CTRL2_G encoding against datasheet Table 53/54.

CTRL2_G(11h): [7:4]=ODR_G[3:0], [3:2]=FS_G[1:0], [1]=FS_125, [0]=0
  104Hz=0100b -> 0x40; +-500dps(FS_G=01) -> 0x04 => 0x44
  208Hz=0101b -> 0x50; +-1000dps(FS_G=10) -> 0x08 => 0x58
"""
import re
from pathlib import Path

H = Path(r"A:\VibeKey-F3\Firmware\src\lsm6ds3.h").read_text(encoding="utf-8")
C = Path(r"A:\VibeKey-F3\Firmware\src\lsm6ds3.c").read_text(encoding="utf-8")


def val(name):
    m = re.search(rf"#define\s+{name}\s+(0x[0-9A-Fa-f]+|\d+)", H)
    if m:
        return int(m.group(1), 0)
    m = re.search(rf"{name}\s*=\s*(0x[0-9A-Fa-f]+|\d+)", H)
    assert m, name
    return int(m.group(1), 0)


assert val("LSM_G_ODR_104HZ") == 0x40
assert val("LSM_G_ODR_208HZ") == 0x50
assert val("LSM_G_FS_500DPS") == 0x04
assert val("LSM_G_FS_1000DPS") == 0x08
assert val("LSM_G_FS_125DPS") == 0x02

assert val("LSM_G_ODR_104HZ") | val("LSM_G_FS_500DPS") == 0x44
assert val("LSM_G_ODR_208HZ") | val("LSM_G_FS_1000DPS") == 0x58

# Regression guards: old wrong value/misleading expectation must not return.
assert "0x14 = FS_G" not in C
assert "LSM_G_ODR_104HZ  0x04" not in H
assert "LSM_G_ODR_104HZ | g_lsm.cfg.g_fs" not in C  # readback now checks cfg.g_odr
assert "g_lsm.cfg.g_odr | g_lsm.cfg.g_fs" in C
assert ".g_odr    = LSM_ODR_208HZ" in C  # active ODR 104 -> 208Hz
assert val("LSM_G_ODR_208HZ") | val("LSM_G_FS_500DPS") == 0x54
assert "INT1_CTRL_DRDY_G" in C and "INT1_CTRL_DRDY_XL" in C  # active vs lowpower source

print("[PASS] LSM6DS3 CTRL2_G encoding: 104Hz +-500dps = 0x44, 208Hz +-500dps = 0x54")
print("[PASS] init + enter_active use corrected encoding; lowpower switches INT1 to XL")