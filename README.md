# xram

[![CI](https://github.com/LucaBonaldoIT/xram/actions/workflows/ci.yml/badge.svg)](https://github.com/LucaBonaldoIT/xram/actions/workflows/ci.yml)
[![License: GPL v3](https://img.shields.io/badge/license-GPLv3-blue.svg)](LICENSE)

zram for Windows: swap to zstd-compressed RAM instead of a disk.

> **Early development. There is nothing to install yet.** The compression engine
> exists; the Windows driver and the control tool do not. See [Status](#status).

## Goal

The equivalent of this Linux setup, on 64-bit Windows:

```ini
zram-size = ram
compression-algorithm = zstd
```

xram will add a virtual disk, as large as your RAM, whose contents are kept
compressed in RAM. Windows then puts its pagefile on that disk. When memory runs
short, pages are compressed instead of being written to an SSD.

As with zram, this does not compress all of RAM at once: pages in active use stay
uncompressed. The gain depends on how well your data compresses. If it compressed
3:1, for example, a full 16 GB disk would take about 5.3 GB of RAM.

## Status

- [x] Compression engine
- [ ] StorPort virtual disk driver
- [ ] Control tool: install, uninstall, status
- [ ] Virtual machine tests: memory exhaustion, reboots, Driver Verifier
- [ ] Testing on physical hardware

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
  go once RAM is full.

## Build

Needs Visual Studio 2022 or later with the C++ desktop tools.

```bat
build-tests.cmd
out\rel\core_test.exe
```

Smart App Control blocks locally built programs. If it is on, run the tests in a
virtual machine; `tests\vm\create-vm.ps1` creates one with Hyper-V.

| Folder | Contents |
|---|---|
| `core/` | Compression engine, shared by the driver and the tests |
| `tests/` | Engine tests and test VM setup |
| `third_party/` | [Zstandard](https://github.com/facebook/zstd) |

## License

[GPL-3.0-or-later](LICENSE). Zstandard is included under its
[BSD license](third_party/zstd/LICENSE).
