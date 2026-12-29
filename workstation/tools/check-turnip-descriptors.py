#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build and run the CPU-only descriptor test in a Turnip Meson build."""
import json
import os
import shlex
import subprocess
import tempfile
from pathlib import Path

TEST = r"""
#include "tu_descriptor_set.h"
#include <cstdio>

#define CHECK(expr) do { \
   if (!(expr)) { \
      std::fprintf(stderr, "chip %d hi %#x line %d: %s\n", \
                   (int)CHIP, hi, __LINE__, #expr); \
      return false; \
   } \
} while (0)

template <chip CHIP>
static bool check_addresses()
{
   constexpr unsigned base = CHIP >= A8XX ? 0 : 4;
   constexpr unsigned flag = CHIP >= A8XX ? 4 : 7;
   constexpr unsigned enable = CHIP >= A8XX ? 4 : 3;
   constexpr uint32_t bit = CHIP >= A8XX ? A8XX_TEX_MEMOBJ_4_FLAG
                                         : A6XX_TEX_MEMOBJ_3_FLAG;
   // Include every possible bit 48 transition even on a device with low VAs.
   for (uint32_t hi = 0; hi < (1u << 17); ++hi) {
      uint32_t d[16] = {};
      const uint32_t meta = (hi * 0x9e3779b9u) & 0xfffe0000u;
      const uint32_t low = CHIP >= A8XX ? (hi & 63u) & ~bit : 0;
      d[base + 1] = ~meta & 0xfffe0000u;
      d[flag + 1] = meta;
      d[flag] = low;
      CHECK(!tu_desc_get_ubwc<CHIP>(d));
      for (unsigned step = 0; step < 2; ++step) {
         const uint32_t high = hi ^ (step ? 0x1ffffu : 0);
         const uint64_t addr = (uint64_t(high) << 32) |
                               (step ? 0xffffffc0u : 0x40u);
         tu_desc_set_addr<CHIP>(d, addr);
         tu_desc_set_ubwc<CHIP>(d, addr);
         CHECK(tu_desc_get_addr<CHIP>(d) == addr);
         CHECK(tu_desc_get_ubwc<CHIP>(d) == addr);
         CHECK(d[base + 1] == ((~meta & 0xfffe0000u) | high));
         CHECK(d[flag + 1] == (meta | high));
         if (CHIP >= A8XX)
            CHECK((d[flag] & 63u) == (low | bit));
      }
      tu_desc_set_ubwc<CHIP>(d, 0);
      CHECK(!tu_desc_get_ubwc<CHIP>(d));
      CHECK(!(d[enable] & bit));
      CHECK((d[flag + 1] & 0xfffe0000u) == meta);
      if (CHIP >= A8XX)
         CHECK((d[flag] & 63u) == low);
   }
   return true;
}

int main()
{
   return check_addresses<A6XX>() && check_addresses<A7XX>() &&
          check_addresses<A8XX>() ? 0 : 1;
}
"""


def main():
    build = Path.cwd()
    commands = json.loads((build / 'compile_commands.json').read_text())
    entry, = [item for item in commands if item['file'].endswith('/tu_descriptor_set.cc')]
    if Path(entry['directory']).resolve() != build:
        raise ValueError("Mismatched Turnip build directory")
    # Reuse the real generated headers and compile definitions. Do not replay
    # the compilation command, which would overwrite the driver object.
    flags = [arg for arg in shlex.split(entry['command']) if arg.startswith(('-I', '-D', '-std='))]
    with tempfile.TemporaryDirectory(dir=build) as tmp:
        out = Path(tmp) / 'check-addresses'
        subprocess.run(['c++', *flags, '-O2', '-x', 'c++', '-', '-o', out],
                       input=TEST, text=True, check=True)
        if os.getuid() == 0:
            Path(tmp).chmod(0o711)
            out.chmod(0o755)
            subprocess.run([out], check=True, user='droid', group='users', extra_groups=[])
        else:
            subprocess.run([out], check=True)
    print('PASS A6xx, A7xx and A8xx descriptor round trips, 3 x 131072 address pairs')


if __name__ == '__main__':
    main()
