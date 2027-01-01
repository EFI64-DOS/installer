# EFI64-DOS installer

This component builds into the kernel so the installer can access the disk drivers. Choose **Install EFI64-DOS** on the installation medium to start the ncurses disk installer. Setup removes both installer entries from the target ESP while preserving the other menu entries and the original medium. See the [system guide](https://github.com/EFI64-DOS/system#install-efi64-dos) for drive selection and partitioning. Back up the target before confirming any write.

Custom Setup and Add Features offer MPV as an optional epkg package. Setup
downloads the same pinned ustar archive listed by epkg, verifies its catalog
digest, and installs MPV, Fontconfig configuration, Noto Sans and license
notices. Express Setup and the ISO contain no MPV executable.

## Account and hostname

Fresh installs and full reinstalls ask for a full name, login name, hostname
and a password entered twice before the disk review. Both text and graphical
Setup display all five fields at once. Use Tab and Shift+Tab to move between
fields in either direction, or click a field. Enter advances to the next
field. Enter on Repeat password or the graphical Continue button validates
the whole form. Setup focuses the first invalid field and keeps the other
entries. Both password fields are masked.

Use a lowercase login beginning
with a letter, up to 31 characters. Digits, hyphens and underscores may follow.
Use a single hostname label of up to 63 letters, digits or interior hyphens.
Passwords accept 8–127 printable ASCII characters. Esc cancels the form.

Setup creates the first user with UID 1000, primary group admin (GID 1000),
and a private home directory. Use your password with `sudo -i` to administer
the system. Fresh installations include `Defaults pwfeedback` and `Defaults lecture = once` in
`/etc/sudoers` so sudo shows asterisks while you type. This reveals the
length of the password. The sudo reminder stops after each user’s first
successful sudo authentication. Root password login starts locked. Updates and additional
components skip the form and leave existing account files in place.

## Graphical Setup (experimental)

Choose **Graphical Setup (experimental)** on the installation medium. It draws
directly to a 640x480 or larger linear framebuffer and falls back to text
when one is unavailable. Choose a setup type by clicking it or using its key.

- **Express (E)** installs the required and default components from the media
  manifest and skips file selection.
- **Custom (C)** opens the component list after partition planning. Click a
  row to toggle an optional component. Drag the scrollbar thumb, click its
  arrows or click the track to move by a page. Required files are marked **\***.

Both paths ask you to select a disk and review the partition plan. Choose
**Q** at disk selection to return to the setup types. On an existing system,
**Add components** always opens the list and **Update** retains installed
components. The setup type applies to a full reinstall.

## Using Setup

Text Setup uses a blue screen with a centered dialog and a keyboard guide along
the bottom. It needs at least 80 columns and 25 rows. The five steps are
**Disk**, **Partitions**, **Files**, **Review** and **Install**.

Use the arrow keys or **J/K** to move. Choose a disk with **Enter**, plan the
partitions, then select optional files with **Space**. The partition screen
shows the largest aligned free region. At review, check the disk number,
partitions to format and any entries marked for removal. Press **Enter** to
review two warnings. First verify the target disk and operation. Then
acknowledge the risk of data loss or system damage and the lack of warranty.
Both dialogs default to **No**. Click **Yes** or press **Y** then **Enter**
in each dialog to proceed. Click **No** or press **N** or **Q** at either
warning to cancel without writing the plan.

The progress bar tracks each operation separately, including files copied
and MiB verified. Wait for **Setup Complete** before removing the installation
medium and pressing **R** to restart.

## Existing installations

Boot **Install EFI64-DOS** from the new medium and select the disk. Setup
looks for the EFI64-DOS boot signature, a matching ESP/EFS pair, a readable
installation manifest, kernel and shell. It shows the installed and media
builds before opening the partition editor. **N** cycles through detected
installations on the same GPT disk. Check the disk number and EFS slot.

| Key | Operation | Effect |
| --- | --- | --- |
| **U** | Update | Refresh the kernel, required system files, installed media components and download catalog from this medium. |
| **A** | Add components | Select missing media files or GitHub downloads with **Space**. Existing files are kept. |
| **R** | Full reinstall | This formats both partitions of the selected pair and erases all user data there. |
| **P** | Partitions | Open the partition planner. |
| **Q** | Back | Leave the selection without writing. |

On legacy BusyBox installations, Update replaces the shell with Bash.
It removes root-owned, mutable copies of `busybox.exe` and `hush.exe` from
`/bin` only if they match the previous shell and the installed manifest
identifies the BusyBox bundle.

Setup groups the display server, Explorer and Preferences together. On a
system with the desktop installed, Update restores a missing `/bin/PREFS.EXE`
when the installation media includes it.

Update leaves the ESP, partition tables, home directories, account databases,
existing runit and service scripts, DEMO.C and separately downloaded programs
in place. It installs the required OpenSSL service and creates missing system
directories and library links. It can also reapply the same build. The media
determines the target version, so check it before confirming. Media updates work offline.

Back up first. Setup needs enough free EFS blocks and inodes to stage changed
files alongside the old copies. It verifies writes and publishes replacements
by rename, finishing with the manifest, kernel and version marker. A power
failure during replacement can leave a partially updated installation.
Restart from the installation medium if recovery is necessary.

New installations and updates record the media build in
`/etc/efi64dos-release`. The tag comes from the sibling `system/VERSION` file.
Release media use `installer-0.1.0` or a release candidate such as
`installer-0.1.0-rc.1`. Local builds append `-dev`. The release builder sets
`EFI64DOS_RELEASE_MEDIA=ON` and retains exact source revisions in SOURCES.txt.
Setup recognizes selected older releases by exact kernel SHA-256 and labels
other installations without a marker as unversioned. Boot the medium for offline components, partition editing and full reinstalls.

## Online system updates

Run `setup` as root on the installed system and press **U** or **Enter**.
Setup queries GitHub's latest stable release for EFI64-DOS/system. Setup
compares major, minor and patch numbers and skips equal or older stable
versions. A stable release supersedes a development build or release candidate
with the same numbers. Existing hash markers remain readable. Press **D** to download, or any other key to go back.
Use **A** from the maintenance menu to add features without checking for updates.

Setup needs working DNS, HTTPS, a trusted clock or NTP, and enough free RAM
to hold the boot volume and selected files. In QEMU use `-cpu max` and
`-nic user,model=e1000`. Setup streams the whole installer ISO, verifies
its exact byte count and SHA-256 against GitHub's HTTPS metadata, then
mounts the embedded EFS image read-only in RAM. This trusts GitHub and the
release publisher. There is no independent release signature.

Back up first and close other programs. Type `update` and press **Enter**
to apply the verified files to C: using the same staging and preservation
rules as a media update. Press **R** to restart after success. Keep recovery
media handy in case a write or power failure interrupts replacement.
The installed kernel provides Setup, so older installations without this
menu need a one-time media update to a build containing it.

The reader supports `installer-MAJOR.MINOR.PATCH` tags and the legacy
`installer-<commit>` format. Older hash-only clients need a one-time
in-place update from numbered media. The first release asset must be
`EFI64DOS-Installer.iso` with the current El Torito boot layout.
An incompatible release or a changed bundle layout may require media.

## System directories

Every fresh installation creates `/usr/bin`, the `include`, `lib` and `lib64` directories under both `/usr` and `/usr/local`, `/bin` and an empty `/tmp` mount point on EFS. The kernel mounts a fresh RAM-only filesystem at `/tmp` on each boot. The image builder always includes the kernel, the required Userland and runit groups and `/usr/bin/SETUP.EXE`. Setup installs Bash as sh.exe and bash.exe, the commands from gnu/coreutils/commands.txt and system/utils/tools/commands.txt in `/bin`. TinyCC and optional application downloads also go in `/bin`. Omit these system entries from custom profiles. Existing installations need the matching kernel, shell, runit executables and /etc scripts before booting this version.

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

## Installing alongside Linux

**Back up the entire disk and have Linux recovery media available.** Use
the installation medium with Linux fully shut down. Before resizing, run
`e2fsck -f` from Linux recovery on the unmounted ext partition. Avoid
hibernation, encrypted containers, software RAID, LVM and shared disks.
A power failure or write error during installation can still lose data.

1. Boot in BIOS mode for a primary MBR Linux partition or UEFI mode for
   GPT. Select the existing ext2, ext3 or ext4 partition and press **R**.
   Enter its **new total size** in MiB. The starting sector stays fixed.
   Growth requires adjacent free space. A star marks a pending size change.
2. For a dual boot, move to an unused slot, press **C** to create an
   installation area in the largest free gap, then press **I** on that area.
   Leave another slot free for EFS. **D** deletes a partition.
3. When Setup detects GRUB, choose **N** to keep GRUB first, **Y** to
   replace its boot path, or **Q** to cancel. Review all changes before
   accepting both disk warnings. A resize is committed with installation.
4. **N** appends a FAT volume serial search and chainloader entry to the
   existing GRUB configuration. Setup checks `/boot/grub/grub.cfg` and
   `/boot/grub2/grub.cfg`, including separate boot partitions where these
   paths start at `/grub` or `/grub2`. A later Linux GRUB regeneration can
   remove the entry. Save the new stanza in the distribution's persistent
   custom configuration before regenerating.
5. **Y** adds **Linux** to the EFI64-DOS menu. BIOS saves the previous
   MBR boot code in the new FAT reserved area and leaves the GRUB core
   sectors in place. UEFI saves `EFI/<vendor>/grubx64.efi` as
   `E64GRUB.EFI` in the same directory, writes `E64BOOT.CFG` on that
   ESP and replaces the vendor loader. The menu locates the backup by GPT
   partition GUID. Keep the Linux boot files and original ESP. Secure Boot
   and custom loader names are unsupported. Firmware boot order is unchanged.

Setup requires an identifiable loader for replacement and a single editable
configuration for preservation. Ambiguous targets cancel the plan. The
resizer supports clean, directly accessible filesystems with 1–4 KiB blocks.
It rejects multi-mount protection, bigalloc, external journals and pending
journal recovery. The in-memory write queue holds at most 65,536 sector
writes and flush markers across all partitions. A large relocation can
exceed that limit. In that case resize with Linux recovery tools first.
Setup reopens the staged filesystem before committing and applies shrinks
before allocating the freed space and growth after updating the table.

The first build downloads SHA-256-pinned e2fsprogs 1.47.2 and builds the
offline resize engine with the kernel disk adapter in `ext/`. For offline
builds place the original archive at `<build>/installer/ext/e2fs.tar.xz`.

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
   Allow at least 24 MiB and one additional free slot. Reserve 48 MiB or more for the full media profile with Java. Selecting either Java runtime file toggles both. Selecting a recognized
   EFI64-DOS EFS pair reformats both volumes. Other ESPs are preserved unless
   explicitly deleted or selected for GRUB replacement. Whole-disk replacement is disabled on existing GPT.
4. Review the disk, slot numbers, LBAs and removals. **Q** discards the plan.
   Edits take effect only when you confirm installation. The installer checks
   the original table again before writing and updates the backup GPT first.
   Keep power connected throughout the install.

## Customize installation media

Edit [INSTALL.LST](INSTALL.LST) or pass a separate profile to CMake. Each line selects one absolute EFS path. Omit a file to leave it on the source medium only. Place a space between the marker and path.

| Entry | Result |
| --- | --- |
| `! /bin/LOGIN.EXE` | Required on every installation |
| `+ /bin/TCC.EXE` | Selected by default |
| `- /DEMO.C` | Offered but initially unchecked |
| `?+ /bin/DOOM.EXE` | Selected when present on the source medium |

A leading `?` allows the image builder to skip a missing input. All other missing files fail the build. Use `#` for comment lines. The builder inserts the kernel from `blcfg.plist` first. It also creates the on-disk `/INSTALL.LST`. Leave both entries out of the source profile.

For example, from the configured workspace, include your own program by adding `+ /bin/TOOLS.EXE` to your profile and building with

```sh
cmake -S system -B cmake-build-debug \
  -DINSTALLER_MANIFEST="$PWD/my-profile.lst" \
  -DINSTALLER_EXTRA_FILES="$PWD/TOOLS.EXE"
cmake --build cmake-build-debug --target bootdisk bootiso -j4
```

Extra inputs use their basenames on EFS. Use a quoted semicolon-separated list for multiple files. The generated manifest allows 64 entries including the kernel, up to 4096 bytes in total. Paths use printable ASCII and are limited to 253 bytes with at most 55 bytes per component.

## At installation time

After planning partitions, use J/K or the arrow keys and Space to change optional selections. Enter opens the final disk review. Q cancels before writing. The installer snapshots selected inputs from C and checks target capacity and identity before formatting. It retains selected local files and all download entries in the installed manifest. Older unmarked paths remain required. The bootloader and configuration are installed with the ESP independently of the file list.

## Installer-only ISO

The workspace target `installer-iso` reads the [system catalog](https://github.com/EFI64-DOS/system/blob/main/packages.json) at build time. CMake generates the media profile and trusted recipes together. Each download becomes an unchecked `@ /NAME.EXE` entry in `C:/INSTALL.LST`. TinyCC uses the platform headers in `/usr/include` and the static runtime and ncurses archives in `/usr/lib64`. Root links `/include`, `/lib` and `/lib64` point into `/usr`.
Leave GitHub entries unchecked for an offline install.

With a selection, the guest obtains a DHCP lease, resolves names, sets UTC
from pool.ntp.org and connects to codeload.github.com over TLS 1.2 or later using
the configured CA bundle, including ISRG X1/X2. Provide RDRAND, DNS, UDP 123 and HTTPS access.
Setup requires `/bin/OPENSSL.EXE` and both OpenSSL shared libraries under `/usr/lib64`. For each HTTPS request it launches the isolated Ring 3 helper. The helper creates a private Unix-domain socket pair for the plaintext HTTP request and response. Failed certificate checks abort the download.
The installer checks the ordered source paths, lengths and bytes against
pinned SHA-256 hashes before compiling in RAM. Download or build failure
stops preparation before disk writes. Review the final disk selection.
The installed manifest keeps downloads available. Games require separate data.

Setup always installs `/etc/ssl/certs/ca-certificates.crt`. The build needs the [ca-certificates checkout](https://github.com/EFI64-DOS/system#clone-the-workspace) alongside this repository. Only public certificates present in TLS_ROOTS are installed. Both providers read the file through `/ipc/ca`.

The GNU Wget HTTPS subset ships as `/bin/wget.exe` with the required userland.

## Optional GCC and GNU binutils

Select the GCC/G++ option during installation or in Add Features.
Setup downloads a pinned archive from EFI64-DOS/gnu, checks the SHA-256
lock on both parts, validates the paths, EDOS headers and archive magic,
then installs GCC, G++, the compiler frontends and GNU binutils under
`/bin`. The C++ and intrinsic headers go into `/usr/include` and the
static archives into `/usr/lib64`. Allow 120 MiB free on EFS.
Use `g++ hello.cpp -o hello.exe` for C++ with exceptions and RTTI.

Rerun Setup after an interrupted installation. It verifies existing files
before replacement and recognizes unmodified files from the previous
C-only, GCC/G++ and binutils packages. Update older installations first
to obtain the matching musl archive. GNU binutils also remains selectable
on its own. Selecting both downloads the combined toolchain once.

## Add features after installation

Boot the installed disk and run `setup` or `setup.exe` from any directory. Bash resolves the EDOS client through PATH. The kernel checks the executable path before opening the maintenance menu. Press **A** for Add Features. Select missing programs with **Space** and press **Enter** to build and add them to C:. **Q** cancels the selection. Setup skips existing paths and never enters the partition planner. It writes each completed build to a temporary file before renaming it. If a disk write fails, earlier additions remain installed. Retry after freeing space. The release fixes the catalog and recipe revisions at build time.

To update a recipe, review the corresponding checkout and run
`python3 system/tools/packages.py --pin HELLO.EXE 0 test` from the workspace, review the generated
diff and ensure every revision is public before rebuilding. Set TLS_ROOTS
to a public Mozilla PEM bundle containing both anchors if the Homebrew default
is unavailable. Treat the media and the pinned code as trusted. The installer runs in the kernel. Guest TinyCC runs in Ring 3 with a private RAM file interface.

## License

Original EFI64-DOS contributions use [GPL-2.0-only OR GPL-3.0-or-later](LICENSE), subject to the exceptions listed there.

### Perl and GNU Autotools

Select **GNU Autotools** in Custom Setup or run `setup` and choose **Add
Features** on an installed system. Setup selects Perl and GNU Make as
dependencies. Perl and Make can be installed individually. Plan for at
least 40 MiB of free EFS space and 2,000 free inodes for all three.
The network packages are separate from the ISO.

The Perl and Autotools package branches each carry an EDT1 file named
`f00`. Its catalog digest covers the whole tree, including all paths.
The little-endian format is a four-byte magic, a 32-bit count, then a
NUL-terminated absolute ASCII path, 32-bit length and file bytes for each
entry. Setup validates paths, sizes and duplicates before writing. The
last file identifies a completed package. Retry interrupted downloads
from Add Features. Local changes are preserved.

Build `autotools-guest` and `gnu_make`, then run
`python3 system/tools/package_tree.py cmake-build-debug build/packages`.
Use the built make.exe as Make's f00. Publish the corresponding source
and licenses with each package. Run the catalog pin command for
`make.exe`, `perl.exe` and `autoreconf` against their respective checkouts.
