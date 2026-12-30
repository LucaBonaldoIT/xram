xramd - compressed swap in RAM for Windows, without a driver

THIS IS AN EXPERIMENT. It has crashed Windows in stress tests, which loses
unsaved work, and it has never been tried on a physical PC. Do not install it on
a PC you need.

Needs 64-bit Windows 11 and a network adapter (connected or not).

Install      Open Terminal as administrator in this folder:
                 .\xramd.exe install --experimental
             Then restart Windows.
Check        "C:\Program Files\xram\xramd.exe" status
Remove       As administrator:
                 & "C:\Program Files\xram\xramd.exe" uninstall
             Restart Windows. Then delete C:\Program Files\xram.

If Windows no longer starts properly, start it in Safe Mode, where xramd does not
run, and remove it there.

Free software under the GNU GPL, version 3 or later, without any warranty.
Source code: https://github.com/LucaBonaldoIT/xram
