# EFI64-DOS installer

This component builds into the kernel so the installer can access the disk drivers. The menu and the shell command `install` both start the same PDCursesMod interface. See the [system guide](https://github.com/EFI64-DOS/system#install-efi64-dos) for drive selection and partitioning. Back up the target before confirming any write.

## Blank disks

Boot the installation medium in the firmware mode you want to use on the
installed disk. The installer detects the EFI runtime handoff even on CD.
The partition planner and final review display the selected table format.

| Boot mode | Layout on a blank disk |
| --- | --- |
| UEFI | GPT with a protective MBR, primary and backup tables, a 16 MiB ESP and EFS |
| Legacy BIOS or CSM | MBR with a BIOS loader, an active 16 MiB ESP and EFS |

Use **W** for the whole disk or **C** followed by **I** for a smaller
installation region. Both paths reserve the last 33 sectors on GPT media.
A blank disk has a zeroed first sector or an empty MBR without boot code.
Existing populated MBR disks keep the primary partition planner. Extended
partitions are unsupported.

## Existing GPT disks

Back up the disk first. Boot the installed system in UEFI mode. The installer
accepts 512-byte logical sectors, a protective MBR and two matching GPT copies
with 128 entries of 128 bytes each. The tables must start at LBA 2 and 33
sectors from the end. Hybrid MBRs, bad checksums and overlaps stop installation.

1. Use **J/K** or the arrow keys to select a slot. **N/P** moves four slots.
2. For free space, select an unused slot and press **C**. Enter the size in
   MiB for one installation region in the largest aligned gap. **D** removes
   a slot from the plan and makes its space available for reuse.
3. Press **I** on the new region or an existing partition you can erase.
   This replaces its contents with a dedicated 16 MiB ESP and an EFS volume.
   Allow at least 24 MiB and one additional free slot. Selecting a recognized
   EFI64-DOS EFS pair reformats both volumes. Other ESPs are left alone unless
   explicitly deleted. Whole-disk replacement is disabled on existing GPT.
4. Review the disk, slot numbers, LBAs and removals. **Q** discards the plan.
   Edits take effect only when you confirm installation. The installer checks
   the original table again before writing and updates the backup GPT first.
   Keep power connected throughout the install.

## Customize installation media

Edit [INSTALL.LST](INSTALL.LST) or pass a separate profile to CMake. Each line selects one absolute EFS path. Omit a file to leave it on the source medium only. Place a space between the marker and path.

| Entry | Result |
| --- | --- |
| `! /AUTOEXEC.BAT` | Required on every installation |
| `+ /TCC.EXE` | Selected by default |
| `- /DEMO.C` | Offered but initially unchecked |
| `?+ /DOOM.EXE` | Selected when present on the source medium |

A leading `?` allows the image builder to skip a missing input. All other missing files fail the build. Use `#` for comment lines. The builder inserts the kernel from `blcfg.plist` first. It also creates the on-disk `/INSTALL.LST`. Leave both entries out of the source profile.

For example, from the configured workspace, include your own program by adding `+ /TOOLS.EXE` to your profile and building with

```sh
cmake -S system -B cmake-build-debug \
  -DINSTALLER_MANIFEST="$PWD/my-profile.lst" \
  -DINSTALLER_EXTRA_FILES="$PWD/TOOLS.EXE"
cmake --build cmake-build-debug --target bootdisk bootiso -j4
```

Extra inputs use their basenames on EFS. Use a quoted semicolon-separated list for multiple files. The generated manifest allows 31 files including the kernel, up to 4096 bytes in total. Paths use printable ASCII and are limited to 253 bytes with at most 55 bytes per component.

## At installation time

After planning partitions, use J/K or the arrow keys and Space to change optional selections. Enter opens the final disk review. Q cancels before writing. The installer snapshots selected inputs from C and checks target capacity and identity before formatting. It writes a filtered manifest so future installations from that disk only offer files that were copied. Older unmarked paths remain required. The bootloader and configuration are installed with the ESP independently of the file list.

## Installer-only ISO

Build the workspace target `installer-iso` for [NETWORK.LST](NETWORK.LST).
Each `@ /NAME.EXE` is initially unchecked. Only supported recipes in
[src/packages.inc](src/packages.inc) can be built. The CD carries guest
TinyCC, its runtime, curses.h and libpdcurses.a so the target disk does
not need an installed SDK. TCC and DEMO.C can also be copied locally.
Leave GitHub entries unchecked for an offline install.

With a selection, the guest obtains a DHCP lease, resolves names, sets UTC
from pool.ntp.org and connects to codeload.github.com over TLS 1.2 using
ISRG X1/X2 trust anchors. Provide RDRAND, DNS, UDP 123 and HTTPS access.
The installer checks the ordered source paths, lengths and bytes against
pinned SHA-256 hashes before compiling in RAM. Download or build failure
stops preparation before disk writes. Review the final disk selection.
The installed manifest lists local copies. Games require separate data.

To update recipes, review the relevant component and upstream HEADs, run
`python3 installer/tools/lock.py` from the workspace, review the generated
diff and ensure every revision is public before rebuilding. Set TLS_ROOTS
to a Mozilla PEM bundle containing both anchors if the Homebrew default
is unavailable. Treat the media and the pinned code as trusted. The installer runs in the kernel. Guest TinyCC runs in Ring 3 with a private RAM file interface.
