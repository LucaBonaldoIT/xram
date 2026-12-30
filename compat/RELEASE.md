Compressed swap in RAM for Windows, without a driver of its own, so Secure Boot can stay on.

> [!WARNING]
> **Experimental.** It can crash Windows, which loses unsaved work. It has been tested in a virtual machine, hardly on physical PCs. Do not install it on a PC you need, or one that holds the only copy of anything.

**If you have alpha.1, replace it or remove it.** Next to a normal Windows pagefile, alpha.1 could throw away memory that was still in use, which can crash Windows or damage data.

### Fixed since alpha.1
- Memory in use was thrown away if Windows also had a normal pagefile.
- After a lost connection, requests could get lost, or old data could overwrite new data.
- Swap was turned on even if Windows had opened only one of the four connections, which ended in a crash.
- Looking for freed memory while RAM was filling up could make Windows lose the disk and crash.
- xram did not start if Windows' iSCSI service failed once at startup.
- Several causes of programs being closed too early.

### New
- `xramd status` is a live view with memory pressure, compression ratio, and what each program has in RAM. `xramd status --plain` prints one line.
- `xramd settings` and `xramd set <name> <value>`: size, compression level, swappiness, programs never to close, using only xram, and more.
- The log says why a program was closed.

### Known problems
- xram can still close a program although memory is not really full. This happened in one of eleven rounds of a long test.
- The crash fixes have only passed short tests in their final form.
- Going back to a program whose memory was moved out took 1 to 2 seconds on average in tests with heavy load, and sometimes over 3.
- `swappiness max` makes programs very slow. Most of the other settings have hardly been tested.
- On one PC, Ethernet was reported not to work after installing alpha.1. The cause is not known.

The program is not signed. Windows warns about it, and Smart App Control blocks it. Built by GitHub Actions from the source of this tag; `README.txt` in the archive says how to install, update and remove it.
