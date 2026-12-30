Compressed swap in RAM for Windows, without a driver of its own, so Secure Boot can stay on.

> [!WARNING]
> **Experimental.** It can crash Windows, which loses unsaved work. It has been tested in a virtual machine, and only briefly on one physical PC. Do not install it on a PC you need, or one that holds the only copy of anything.

**Update if you have an older version.** Both older versions can write old data over newer data after a reset of the disk, and can stop answering for good after a lost connection. alpha.1 can also throw away memory that is still in use, if Windows has a normal pagefile as well.

To update, run the new `xramd.exe install --experimental`, then restart Windows. The size you have set is now kept.

### Fixed since alpha.2
- A write that arrived just as Windows reset the disk could be carried out later, over newer data.
- Two connections could wait for each other for ever, which stopped the disk.
- Programs were closed because of a short burst of data that does not compress. It now takes clearer evidence.
- Memory of closed programs came back late, or not for half a minute, when little RAM was free.
- Updating set the size back to 100%.

### Faster
- Programs in the background wait far less for memory that was moved out. In a test with 60 browser tabs and a Minecraft server, a read took about 0.14 ms instead of 4 to 6 ms. The processor is now the limit.
- Windows' own memory compression is turned off while xram is installed, and restored when it is removed. With it on, xram got data that was compressed already, and could make it only 1.3 times smaller.
- What xram learns about your data is renewed when that helps, and data that is not used is compressed harder while the PC is idle. Together this saves only a few percent.

### Known problems
- **Memory of closed programs is given back only on Windows build 10.0.26100.9457.** On other builds the log says "the layout of this build of Windows is not known", and xram keeps that memory until Windows restarts. alpha.2 has this problem too.
- The last long test was stopped after 9 rounds, about 50 minutes, without a fault. The long test next to a normal pagefile has not been done for this version, nor have all checks of `only on` and of removing it.
- When memory is really full, xram closes the program that uses the most, and unsaved work in it is lost.
- `swappiness max` makes programs very slow. Sizes above 100% have been tested much less.
- On one PC, Ethernet was reported not to work after installing alpha.1. The cause is not known.

The program is not signed. Windows warns about it, and Smart App Control blocks it. Built by GitHub Actions from the source of this tag; `README.txt` in the archive says how to install, update and remove it.
