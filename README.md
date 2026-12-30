# xram

[![CI](https://github.com/LucaBonaldoIT/xram/actions/workflows/ci.yml/badge.svg)](https://github.com/LucaBonaldoIT/xram/actions/workflows/ci.yml)
[![License: GPL v3](https://img.shields.io/badge/license-GPLv3-blue.svg)](LICENSE)

zram for Windows: swap to zstd-compressed RAM instead of a disk.
Or, as the [website](https://lucabonaldoit.github.io/xram/) puts it: download more RAM.

> **Early development, for test machines only.** xram works in a Windows 11
> virtual machine, but it has not been tested on a physical PC, and it relies on
> Windows internals that differ between builds. See [Known limits](#known-limits).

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
- [x] Control tool: install, status, uninstall (also while swap is in use)
- [x] Swap returns by itself after a reboot
- [x] When memory is completely full, close the largest program instead of crashing
- [x] Give memory back when programs close (on supported Windows builds)
- [ ] A version without a driver of its own, for Secure Boot: runs, but can crash
      Windows under heavy load
- [ ] Sleep and hibernation: not tested yet
- [ ] Testing on physical hardware

First results, in a Windows 11 VM with 6 GB of RAM, a 6 GB xram disk, no other
pagefile and Windows' own memory compression turned off:

| Test | Result |
|---|---|
| Commit limit | 12.2 GB, up from 6.1 GB |
| Program filling and re-checking 7,000 MB for 50 s | 1.19 million page checks, no wrong data |
| Data held by xram at that point | 6,125 MB in 2,382 MB of RAM (2.57:1) |
| RAM held by xram 4 s after a 7,000 MB program closes | 268 to 286 MB (about 1,950 MB without releasing freed pages) |
| 7,000 MB of random, incompressible data, 8 times in a row, with Driver Verifier's standard checks | The program was closed each time, after 0.8 to 4.6 s; Windows and a second program kept running |
| Long mixed test, 100 minutes: 19 restarts, 57 program-switching loads, 38 times completely full memory, 19 data checks | No crash, no freeze, no wrong data |

These are test programs, not daily use, and nothing has run for days yet.

### Compared with Windows' own compression

Switching between programs of 700 MB each, filled with memory taken from real
programs, in the same VM with 6 GB of RAM. Time until a program has gone through
all its memory again, after another one was used:

| Programs | | xram | Windows' memory compression | Pagefile on disk only |
|---|---|---|---|---|
| 8 | mean | 533 ms | **214 ms** | 865 ms |
| | median | 499 to 547 ms | 78 to 112 ms | **66 to 68 ms** |
| | worst | **1,593 ms** | 3,115 ms | 6,332 ms |
| 10 | mean | **897 ms** | 1,025 ms | 3,141 ms |
| | median | 863 to 1,000 ms | **556 to 569 ms** | 2,746 to 4,354 ms |
| | worst | **1,467 ms** | 5,523 ms | 10,197 ms |
| 12 | mean | 1,283 ms | 1,356 ms | 2,082 ms |
| | median | 873 to 1,084 ms | **578 to 899 ms** | 2,451 to 2,702 ms |
| | worst | **3,712 ms** | 6,297 ms | 5,506 ms |

Three runs of each, 30 seconds per load, taking turns. The mean is the average of the
three runs, the median is given as their range, and the worst is the longest single wait.

So xram is not faster in general. A typical switch is quicker with Windows' own
compression, which uses a lighter algorithm and needs no disk in between; at 8
programs it is clearly ahead. xram's longest waits are shorter, because nothing ever
goes to a disk, and that brings its mean level with Windows' or slightly below at 10
and 12 programs. xram also uses more CPU time there (59 to 70% against 34 to 47%).
A VM's virtual disk is not a real SSD, so results on a PC will differ.

## How the engine works

- Memory is handled in 4 KB pages, each compressed on its own with zstd level 1.
- Pages made of one repeated 64-bit value take no storage beyond their table entry.
- Pages that do not compress are stored as they are.
- Compressed pages are packed into 64 KB blocks by size. Compaction merges sparse
  blocks to give memory back.
- About 45 seconds after the start, xram makes a 16 KB zstd dictionary from the
  memory of running programs. It stays in RAM and is never written to a disk of
  its own. On pages of real programs it made compressing 28% faster and reading
  back 31% faster.
- zstd's working memory is allocated up front, and a reserve of free blocks is
  kept ready, because swapping has to work when no memory is left.
- Every page is checked against a checksum when it is read. Damaged data gives an
  error, never a wrong page.

## With Secure Boot on

Windows with Secure Boot on refuses drivers that Microsoft has not signed. `xramd`
therefore needs none: it is a normal service that offers the compressed disk to
Windows' own iSCSI driver, over a connection inside the PC (127.0.0.1).

```bat
xramd install --experimental
```

Then restart Windows. `xramd status` shows a live view of memory, and `xramd uninstall`
removes it after another restart. Use either this or the driver, not both.

`xramd settings` lists the settings, and `xramd set <name> <value>` changes one:

| Setting | Values | Default | |
|---|---|---|---|
| `size` | 1% to 400%, or as `8192MB` | 100% | size of the compressed disk |
| `level` | 1 to 9 | 1 | zstd level: higher takes less memory, but more time |
| `dictionary` | off, on | on | learn from memory in use, to compress better |
| `release` | off, relaxed, normal, eager | normal | how soon memory of closed programs is given back |
| `when-full` | off, late, early | early | when to close the largest program; with `off`, Windows can crash |
| `swappiness` | off, normal, high, max | off | move memory out early; `max` makes programs very slow |
| `message` | off, on | on | say so when a program was closed |
| `protect` | as `"winword.exe;excel.exe"`, none | none | programs never to close |
| `only` | off, on | off | use only xram: no other pagefile |
| `profile` | gentle, balanced, aggressive | | sets several of these |

They hold after a restart of Windows, `swappiness` at once. Uninstalling undoes `only`.

**This version is an experiment, and can crash Windows.** When Windows runs almost
completely out of free memory, an allocation in its own network code can fail. It
then drops a connection to the disk, and connecting again may need data that is on
that same disk. xramd therefore keeps four connections: the others go on while
Windows replaces the lost one. That survives what used to crash within minutes, but
if all of them are lost, Windows still crashes. This has happened in a stress test
that cut a connection every 5 seconds. The driver does not have this problem.

It also differs in other ways:

- Every page passes through Windows' network code, which costs CPU time.
- Programs are closed a little before memory is completely full, because Windows'
  iSCSI driver needs some memory to work.
- The service cannot be stopped while Windows runs. If it were ended by force,
  Windows would lose its pagefile and crash.
- It changes these Windows settings, and restores them when uninstalled:
  `IoTimeoutValue` of the iSCSI driver (6 s) and `DisablePagingExecutive` (on).
  Windows' own memory compression is off while xram is installed, as data it has
  already compressed hardly shrinks any further.
- For its own disk only, it sets `IdlePrioritySupported` to 0. Windows would
  otherwise carry out reads of low priority one at a time, and programs in the
  background would wait 40 times longer for their memory.
- To find freed pages it briefly writes a partial memory dump to its
  folder in Program Files, readable by administrators only, and deletes it after reading.
- With device encryption on, Windows starts to encrypt the new disk. xramd turns
  BitLocker off for that disk only, whose data never leaves RAM.

## Known limits

- **Signing:** Windows only loads signed kernel drivers. Until xram has a
  Microsoft-certified one, the driver needs test signing, with Secure Boot turned
  off. The [version without a driver](#with-secure-boot-on) does not, but it is not
  reliable. Windows may also refuse drivers that Microsoft has not certified with
  Secure Boot off, once its
  [driver policy](https://support.microsoft.com/en-US/Windows/Hardware/Drivers/the-windows-driver-policy)
  is enforced on a PC.
- **Freed memory depends on the Windows build:** Windows does not report when a
  pagefile page is no longer needed. xram looks it up in Windows' own,
  undocumented map, and only when its layout is known. 10.0.26100.9457 is built
  in. For other builds, `xramctl symbols` learns it from Microsoft's public
  debugging symbols; this tells Microsoft the build of Windows, and so only
  happens when you ask for it. Until then, xram holds memory near its peak until
  a reboot. So far this has been tried on that one build only.
- **Programs can be closed:** without another pagefile, there is nowhere for data
  to go once RAM is full. The xram service then closes the program that uses the
  most memory, without saving its work. This can take several seconds.

## Build

Needs Visual Studio 2022 or later with the C++ desktop tools.

```bat
build-tests.cmd
out\rel\core_test.exe
```

The driver also needs the Windows Driver Kit. `build-driver.cmd` and
`build-tools.cmd` build it and the control tool, and `tests\sign-driver.ps1` makes
a test-signed package. In a virtual machine with test signing on, `xramctl install`
sets it up, `xramctl status` shows its state, and `xramctl uninstall` removes it; if
swap is in use, the removal finishes at the next start of Windows. `build-compat.cmd` builds `xramd`, which needs no driver kit.

Smart App Control blocks locally built programs. If it is on, run the tests in a
virtual machine; `tests\vm\create-vm.ps1` creates one with Hyper-V.

| Folder | Contents |
|---|---|
| `core/` | Compression engine, shared by the driver and the tests |
| `driver/` | StorPort virtual disk driver |
| `compat/` | `xramd`, the version without a driver |
| `tools/` | `xramctl`, the control tool and boot service |
| `tests/` | Engine tests and test VM setup |
| `third_party/` | [Zstandard](https://github.com/facebook/zstd) |

## License

[GPL-3.0-or-later](LICENSE). Zstandard is included under its
[BSD license](third_party/zstd/LICENSE).
