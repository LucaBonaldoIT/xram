# xram

[![CI](https://github.com/LucaBonaldoIT/xram/actions/workflows/ci.yml/badge.svg)](https://github.com/LucaBonaldoIT/xram/actions/workflows/ci.yml)
[![License: GPL v3](https://img.shields.io/badge/license-GPLv3-blue.svg)](LICENSE)

zram for Windows: swap to zstd-compressed RAM instead of a disk.

> **Early development, for test machines only.** xram works in a Windows 11
> virtual machine, but it can crash Windows when RAM fills with data that does not
> compress. It has not been tested on a physical PC. See [Status](#status).

## Goal

The equivalent of this Linux setup, on 64-bit Windows:

```ini
zram-size = ram
compression-algorithm = zstd
```

xram adds a virtual disk, as large as your RAM, whose contents are kept
compressed in RAM. Windows then puts its pagefile on that disk. When memory runs
short, pages are compressed instead of being written to an SSD.

As with zram, this does not compress all of RAM at once: pages in active use stay
uncompressed. The gain depends on how well your data compresses. If it compressed
3:1, for example, a full 16 GB disk would take about 5.3 GB of RAM.

## Status

- [x] Compression engine
- [x] StorPort virtual disk driver
- [x] Control tool: install, status
- [x] Swap returns by itself after a reboot
- [ ] Survive running completely out of memory (currently a blue screen)
- [ ] Uninstall, sleep and hibernation: not tested yet
- [ ] Testing on physical hardware

First results, in a Windows 11 VM with 6 GB of RAM, a 6 GB xram disk, no other
pagefile and Windows' own memory compression turned off:

| Test | Result |
|---|---|
| Commit limit | 12.2 GB, up from 6.1 GB |
| Program filling and re-checking 7,000 MB for 50 s | 1.19 million page checks, no wrong data |
| Data held by xram at that point | 6,125 MB in 2,382 MB of RAM (2.57:1) |
| 6,500 MB with Driver Verifier's standard checks | Passed |
| 7,000 MB of random, incompressible data | **Windows crashes** (`0x4D`, no pages available) |

The test data is synthetic, so real programs will compress differently.

## How the engine works

- Memory is handled in 4 KB pages, each compressed on its own with zstd level 1.
- Pages made of one repeated 64-bit value take no storage beyond their table entry.
- Pages that do not compress are stored as they are.
- Compressed pages are packed into 64 KB blocks by size. Compaction merges sparse
  blocks to give memory back.
- zstd's working memory is allocated up front, and a reserve of free blocks is
  kept ready, because swapping has to work when no memory is left.
- Every page is checked against a checksum when it is read. Damaged data gives an
  error, never a wrong page.

## Known limits

- **Signing:** Windows only loads signed kernel drivers. Development builds will
  need test signing, with Secure Boot turned off.
- **Freed memory:** Windows is not known to report when a pagefile page is no
  longer needed, so compressed memory may stay near its peak until a reboot.
- **Incompressible data:** without another pagefile, there is nowhere for data to
  go once RAM is full. Windows has no equivalent of Linux's OOM killer, and stops
  with a blue screen.

## Build

Needs Visual Studio 2022 or later with the C++ desktop tools.

```bat
build-tests.cmd
out\rel\core_test.exe
```

The driver also needs the Windows Driver Kit. `build-driver.cmd` and
`build-tools.cmd` build it and the control tool, and `tests\sign-driver.ps1` makes
a test-signed package.

Smart App Control blocks locally built programs. If it is on, run the tests in a
virtual machine; `tests\vm\create-vm.ps1` creates one with Hyper-V.

| Folder | Contents |
|---|---|
| `core/` | Compression engine, shared by the driver and the tests |
| `driver/` | StorPort virtual disk driver |
| `tools/` | `xramctl`, the control tool and boot service |
| `tests/` | Engine tests and test VM setup |
| `third_party/` | [Zstandard](https://github.com/facebook/zstd) |

## License

[GPL-3.0-or-later](LICENSE). Zstandard is included under its
[BSD license](third_party/zstd/LICENSE).
