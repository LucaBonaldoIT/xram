xramd - compressed swap in RAM for Windows, without a driver

THIS IS AN EXPERIMENT. It can crash Windows, which loses unsaved work, and it
has hardly been tried on physical PCs. Do not install it on a PC you need, or on
one that holds the only copy of anything.

Needs 64-bit Windows 11 and a network adapter (connected or not).

Install      Open Terminal as administrator in this folder:
                 .\xramd.exe install --experimental
             Then restart Windows.
Update       The same as installing. The size goes back to 100% of RAM.
Check        As administrator, a live view (q quits):
                 & "C:\Program Files\xram\xramd.exe" status
Settings     As administrator:
                 & "C:\Program Files\xram\xramd.exe" settings
                 & "C:\Program Files\xram\xramd.exe" set size 200%
             Most of them hold after a restart of Windows.
Remove       As administrator:
                 & "C:\Program Files\xram\xramd.exe" uninstall
             Restart Windows. Then delete C:\Program Files\xram.

If Windows no longer starts properly, start it in Safe Mode, where xramd does not
run, and remove it there.

Free software under the GNU GPL, version 3 or later, without any warranty.
Source code: https://github.com/LucaBonaldoIT/xram
