The Apple Macintosh port
======================================

The current target is "new world" machines, which have a more complete and reliable implementation
of Open Firmware.

* http://www.debian.org/releases/stable/powerpc/ch05s01.html.en
* http://www.kernelthread.com/mac/osx/arch_boot.html
* http://playground.sun.com/1275/mejohnson/
* http://homepages.gold.ac.uk/suzanne/startup.html
* http://www.netbsd.org/ports/macppc/SystemDisk-tutorial/
* http://www.netneurotic.net/mac/openfirmware.html
* http://www.netbsd.org/ports/macppc/faq.html
* http://mail-index.netbsd.org/port-macppc/1999/03/21/0001.html
* http://mail-index.netbsd.org/port-macppc/1999/06/25/0006.html
* http://ps-2.kev009.com/solinno.co.uk/7043-140/files/docs/ {OF,PReP}
* http://www.openfirmware.org/1275/bindings/chrp/

Booting the desktop on QEMU Mac99
----------------------------------

The development CD boots a single 32-bit PowerPC CPU with 1 GiB of RAM.
It mounts the ISO9660 volume through Open Firmware and keeps changes in
memory until reboot. It does not install a system or activate packages.
The CD includes the regular image's PowerPC-enabled applications, demos,
preferences, servers and native commands, with a small launch profile for
the live desktop. Only the services needed by that profile run at startup.
Tools that require installed packages, external codecs or an additional
HaikuPorts dependency may be unavailable or have limited functionality.

Building the live CD
--------------------

Use a case-sensitive filesystem for the source, build tools and output.
Install the host dependencies in ``ReadMe.Compiling.md``. Packaging also
needs Python 3.9 or newer, bsdtar with ISO9660 support and ICU's icupkg
on PATH. Install qemu-system-ppc with OpenBIOS for the emulator tests.

On a non-Haiku host, build Haiku's Jam if it is not already on PATH.
The macOS build used buildtools revision
``b15bcdeb013cd3536902679b3144758cc9b756c2`` and GCC 15.3.0.
This is a local PowerPC toolchain choice. Keep the CI pins unchanged.
From the RenkuOS source root, place buildtools alongside the checkout.

.. code-block:: sh

    git clone https://github.com/haiku/buildtools.git ../buildtools
    git -C ../buildtools checkout b15bcdeb013cd3536902679b3144758cc9b756c2
    mkdir -p "$HOME/bin"
    (cd ../buildtools/jam && make && ./jam0 -sBINDIR="$HOME/bin" install)
    export PATH="$HOME/bin:$PATH"

From the source root, configure an empty build directory with the prefix
of your installed cross compiler::

    mkdir generated.g3
    cd generated.g3
    ../configure --cross-tools-prefix /path/to/bin/powerpc-apple-haiku-
    jam -sHAIKU_PPC_CPU=750 -j10 ppc-mac99
    cd ..

To build the compiler from the sibling buildtools checkout instead, replace
the configure command with
``../configure --cross-tools-source ../../buildtools --build-cross-tools ppc -j8``.
Use a fresh output directory when changing the target CPU.

Create ``generated-ppc/fonts`` and put ``DejaVuSans.ttf``, ``DejaVuSans-Bold.ttf``,
``DejaVuSansMono.ttf`` and the accompanying license as ``LICENSE_DEJAVU`` there.
Alternatively, supply their directory with ``--font-dir``.

The CD uses the Bash, GNU coreutils, curl and ncurses binaries listed in
``build/jam/repositories/HaikuPorts/ppc``. Jam only downloads the packages
needed to compile the system. Fetch missing runtime packages from the
same snapshot. These hashes apply to the versions below.

.. code-block:: sh

    repo=https://eu.hpkg.haiku-os.org/haikuports/master/build-packages
    snapshot=$(shasum -a 256 build/jam/repositories/HaikuPorts/ppc | awk '{print $1}')
    (
        set -e
        cd generated.g3/download
        while read -r hash name; do
            if [ ! -f "$name" ]; then
                curl -fL "$repo/$snapshot/packages/$name" -o "$name.part"
                mv "$name.part" "$name"
            fi
            echo "$hash  $name" | shasum -a 256 -c -
        done <<'EOF'
    3a74aa60820e5b1c128d6c9d087e017fc871addd88f26cbc27355e31c976dcb1 bash-4.4.023-1-ppc.hpkg
    46a7b6b0001b6b95c8c6b42bc6b535d0c69df6d5b7f75c93cac0598b8effdc32 coreutils-8.22-1-ppc.hpkg
    e96d8be461111fb3b33b8349def26b760d3bbe2054732fa107dbc915d9a1216a curl-7.40.0-1-ppc.hpkg
    ebf3e6cc15a978e61c6bdd41e7b87311eaf9fa7657a259351fc550c711199178 ncurses6-6.0-1-ppc.hpkg
    EOF
    )

Use the host package tool from this build. Keep each versioned directory
and its ``.PackageInfo`` file intact.

.. code-block:: sh

    host=$(uname -s | tr '[:upper:]' '[:lower:]')
    tools="generated.g3/objects/$host"
    pkg=$(find "$tools" -path '*/release/tools/package/package' -type f -print -quit)
    (
        set -e
        for name in bash-4.4.023-1-ppc coreutils-8.22-1-ppc \
            curl-7.40.0-1-ppc ncurses6-6.0-1-ppc
        do
            mkdir -p "generated-ppc/packages/$name"
            DYLD_LIBRARY_PATH="$PWD/$tools/lib" LD_LIBRARY_PATH="$PWD/$tools/lib" \
                "$pkg" extract -C "$PWD/generated-ppc/packages/$name" \
                "$PWD/generated.g3/download/$name.hpkg"
        done
    )

Use ``--package-dir`` to select another parent directory. The packager
copies the package metadata and licenses into the CD. Build the image
and run the same G3-compatible code on either CPU::

    build/scripts/ppc_mac99.py --build-dir generated.g3 --image-only generated-ppc/renku-mac99.iso
    build/scripts/ppc_mac99.py --cpu 750 generated-ppc/renku-mac99.iso
    build/scripts/ppc_mac99.py --cpu 7450 generated-ppc/renku-mac99.iso

The packager converts the incorrectly ordered data from ICU 57.1-2 PPC
to big-endian in the staged library. Modern icupkg cannot convert the
old break iterator rules or confusables table. This CD omits those two
data sets and leaves the original package untouched.

Testing the desktop
-------------------

The default CPU is a 750 (G3). The 7450 (G4) exercises the same kernel.
The runner uses Mac99 with a PMU, an 800 by 600 Open Firmware framebuffer,
and a serial console. Click in the QEMU window to capture the mouse.
Press Ctrl-A then X in the terminal to quit. Restart QEMU after rebuilding
the ISO so it reopens the new disc.

To start the current USB image directly in QEMU on macOS, use the
following command. Change ``7450`` to ``750`` to test the G3.

.. code-block:: sh

    qemu-system-ppc -M mac99,via=pmu -cpu 7450 -m 1024 -smp 1 \
        -netdev user,id=lan -device sungem,addr=0x11,netdev=lan \
        -cdrom generated-ppc/renku-mac99.iso -boot d \
        -prom-env 'boot-device=cd:\BOOT.ELF;1' \
        -prom-env output-device=scca -prom-env input-device=scca \
        -audiodev coreaudio,id=sound -device usb-audio,audiodev=sound,port=3 \
        -g 800x600x32 -display cocoa,zoom-to-fit=on,zoom-interpolation=off \
        -serial mon:stdio

Open Terminal directly from the RenkuOS menu or from Applications.
Preferences includes Network, Media and Sounds. Mount > Settings opens
Tracker's disk mounting preferences. To check the CPU and wired network
in Terminal, run::

    uname -sm
    ifconfig
    ping -c 3 10.0.2.2

The expected CPU identification is ``Haiku ppc``. QEMU provides DHCP and a
gateway at ``10.0.2.2`` on its user network. The guest uses a polled GMAC
driver on the emulated Sun GEM adapter. No host port forwards are needed.

The runner uses a USB Audio Class output device. On macOS, the default
backend is Core Audio. Use ``--audio none`` to mute the guest or ``--audio``
with the name of another installed QEMU audio backend. Start at low volume
and run ``SimplePlayerTest`` in Terminal to play a five-second stereo tone.

To run the desktop checks without a window, boot one guest at a time.
Concurrent builds or other guests can starve USB audio transfers.

.. code-block:: sh

    build/scripts/ppc_mac99.py --cpu 750 --smoke generated-ppc/renku-mac99.iso
    build/scripts/ppc_mac99.py --cpu 7450 --smoke generated-ppc/renku-mac99.iso

The test checks the serial log for boot milestones and faults, samples the guest
framebuffer for Tracker and Deskbar, moves the pointer, and opens and
dismisses the desktop context menu. It checks the Applications submenu,
opens Terminal and checks ``uname -sm``, a DHCP lease and a gateway ping
through ``/dev/dprintf``. It then records the USB output of
``SimplePlayerTest`` to a temporary WAV file and checks the amplitude and
frequency on both channels. Finally it exits Bash and checks the mount
settings. The input checks assume the default 800 by 600 desktop and
keymap.
Use ``--headless`` for a continuous serial console with the display hidden.

The default mouse and keyboard use USB HID through OHCI. The runner
detects older desktop CDs without USB input and attaches a PCI serial
mouse (1b36:0002) in slot F and a VirtIO keyboard (1af4:1052) in slot
0x10. Use ``--legacy-input`` to force those devices on a custom CD.

Preparing physical media
------------------------

Only QEMU Mac99 has been tested. The iMac G4 is an experimental target.
This image requires the Open Firmware ``cd`` alias and 2048-byte CD sectors.
It has no USB flash or hard disk boot path. Writing it to a USB stick
will not provide the device that the kernel expects.

Burn the ISO as a disc image on a blank CD-R. Keep the original ISO9660
layout because the loader expects the boot archive at 384 KiB. On macOS,
record the checksum of the tested image before burning and verify the disc.

.. code-block:: sh

    shasum -a 256 generated-ppc/renku-mac99.iso
    hdiutil burn -verifyburn -noaddpmap -nosynth generated-ppc/renku-mac99.iso

With a wired USB keyboard, hold Command-Option-O-F at power-on to enter
Open Firmware. Check ``devalias`` for the optical drive. The boot command
used by OpenBIOS is a starting point for testing Apple firmware.

.. code-block:: text

    boot cd:\BOOT.ELF;1

This is a one-time boot. Leave the CD inserted while the system runs.
To return to the installed system, restart and eject the CD. Record the
Mac model, firmware version, CPU, RAM, PCI and USB IDs, and the last
console output. If the kernel reports no boot partitions, check the
``cd`` alias and disc layout. A successful mount reports
``Mounted boot partition: /dev/disk/openfirmware/cd/raw``.

Remaining work
--------------

* Validate the firmware framebuffer, OpenPIC interrupts, OHCI keyboard
  and mouse, and repeated CD reads on real G3 and G4 Macs. The PCI bridge
  currently exposes firmware-enumerated OHCI slots. Native MacIO ATA,
  persistent installation and package activation remain outside the CD.
* Check the UniNorth Ethernet clock, PHY and link negotiation on hardware.
  The polled driver recognizes Apple IDs ``106b:0021``, ``106b:0024`` and
  ``106b:0032``. Test DHCP, the local gateway and a checksummed transfer.
  AirPort is unsupported.
* Test a USB Audio Class adapter at low volume and check for OHCI transfer
  errors under load. Internal iMac speakers still need I2S, DBDMA and
  codec support.
* Exercise syscall argument and return conventions, fork, signals and
  memory protection under stress. A working shell covers only a subset
  of the syscall table. User-space 64-bit atomics, alignment exceptions
  and AltiVec context handling need further work.
