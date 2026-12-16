#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Package and boot a RenkuOS PowerPC development desktop on QEMU's Mac99."""

import argparse
from array import array
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile


# HAIKU_BOOT_ARCHIVE_IMAGE_OFFSET in build/jam/ArchitectureRules.
ARCHIVE_OFFSET = 384 * 1024



def prepare_icu_data(library, readelf):
    # The ICU 57.1-2 PPC package embedded a little-endian data archive
    # as native 32-bit words. Repair only that layout in the staged copy.
    sections = subprocess.check_output([readelf, "-SW", library], text=True)
    match = re.search(r"\.rodata\s+PROGBITS\s+\w+\s+(\w+)\s+(\w+)", sections)
    if not match:
        raise SystemExit("Cannot locate ICU data section")
    offset, size = (int(value, 16) for value in match.groups())
    with library.open("r+b") as output:
        output.seek(offset)
        data = array("I", output.read(size))
        if data[:4].tobytes() != bytes.fromhex("27da0080 00000014 00020000 446e6d43"):
            return
        data.byteswap()
        icupkg = shutil.which("icupkg") or "/opt/homebrew/opt/icu4c/sbin/icupkg"
        if not Path(icupkg).is_file():
            raise SystemExit("Install ICU tools and put icupkg on PATH")
        with tempfile.TemporaryDirectory() as temp:
            work = Path(temp)
            (work / "icudt57l.dat").write_bytes(data.tobytes())
            # Modern icupkg cannot convert the old break iterator and
            # confusables formats. Neither is required by the desktop.
            (work / "omit.txt").write_text("brkitr/*.brk\nconfusables.cfu\n")
            subprocess.run([icupkg, "--auto_toc_prefix", "--ignore-deps", "-tb",
                            "-r", "omit.txt", "icudt57l.dat", "icudt57b.dat"],
                           cwd=work, check=True)
            package = (work / "icudt57b.dat").read_bytes()
        if len(package) > size or package[8:16] != b"\x01\x00\x02\x00CmnD":
            raise SystemExit("Invalid converted ICU data")
        output.seek(offset)
        output.write(package.ljust(size, b"\0"))


def install_libraries(build, system, programs, readelf, packages):
    libraries = {}
    for lib in (build / "build_packages").glob("*-ppc/lib/*.so.*"):
        libraries[lib.name] = lib
    for package in ("ncurses6-6.0-1-ppc", "curl-7.40.0-1-ppc"):
        for lib in (packages / package / "lib").glob("*.so.*"):
            libraries[lib.name] = lib

    installed = {"_APP_"} | {p.name for p in (system / "lib").iterdir()}  # Add-ons import symbols from their host.
    while programs:
        dynamic = subprocess.check_output(
            [readelf, "-d", *programs], env=dict(os.environ, LC_ALL="C"), text=True)
        programs = []
        for name in re.findall(r"\(NEEDED\).*?\[([^]/]+)\]", dynamic):
            if name in installed:
                continue
            if name not in libraries:
                raise SystemExit("Missing PowerPC library " + name)
            installed.add(name)
            programs.append(libraries[name])
            shutil.copyfile(libraries[name], system / "lib" / name)
            if name == "libicudata.so.57":
                prepare_icu_data(system / "lib" / name, readelf)
    for license_file in (build / "build_packages").glob("*-ppc/data/licenses/*"):
        if license_file.is_file():
            shutil.copyfile(license_file, system / "data/licenses" / license_file.name)


def install_shell(system, packages):
    bash = packages / "bash-4.4.023-1-ppc"
    coreutils = packages / "coreutils-8.22-1-ppc"
    curses = packages / "ncurses6-6.0-1-ppc"
    licenses = system / "data/licenses"
    curl = packages / "curl-7.40.0-1-ppc"
    for package in (bash, coreutils, curses, curl):
        if not (package / ".PackageInfo").is_file():
            raise SystemExit(f"Extract {package.name}.hpkg into {package}")
        shutil.copyfile(package / ".PackageInfo", licenses / (package.name + ".info"))
    for name in ("GNU GPL v3", "MIT"):
        source = Path(__file__).resolve().parents[2] / "data/system/data/licenses"
        shutil.copyfile(source / name, licenses / name)

    shutil.copyfile(curl / "data/licenses/Curl", licenses / "Curl")
    commands = [bash / "bin/bash", curl / "bin/curl"]
    commands.extend(sorted((curses / "bin").iterdir()))
    commands.extend(sorted((coreutils / "bin").iterdir()))
    for program in commands:
        shutil.copy(program, system / "bin" / program.name)
    (system / "bin/sh").symlink_to("bash")
    terminfo = Path("data/terminfo/x")
    (system / terminfo).mkdir(parents=True)
    for name in ("xterm", "xterm-256color"):
        shutil.copyfile(curses / terminfo / name, system / terminfo / name)
    return commands


def install_manifests(build, system, menu, programs):
    destinations = {
        "servers": "servers",
        "tests": "bin",
        "apps": "apps",
        "preferences": "preferences",
        "bin": "bin",
        "libs": "lib",
        "media": "add-ons/media",
        "plugins": "add-ons/media/plugins",
        "translators": "add-ons/Translators",
        "print": "add-ons/Print",
        "transport": "add-ons/Print/transport",
        "savers": "add-ons/Screen Savers",
        "tracker": "add-ons/Tracker",
        "incoming": "add-ons/mail_daemon/inbound_protocols",
        "outgoing": "add-ons/mail_daemon/outbound_protocols",
        "inbound": "add-ons/mail_daemon/inbound_filters",
        "outbound": "add-ons/mail_daemon/outbound_filters",
        "settings": "add-ons/Network Settings",
        "disksystems": "add-ons/disk_systems",
        "filesystems": "add-ons/kernel/file_systems",
        "partitions": "add-ons/kernel/partitioning_systems",
        "keyboard": "add-ons/input_server/devices",
        "bluetooth": "add-ons/kernel/bluetooth",
        "network": "add-ons/kernel/network",
        "devices": "add-ons/kernel/network/devices",
        "datalink": "add-ons/kernel/network/datalink_protocols",
        "protocols": "add-ons/kernel/network/protocols",
        "buses": "add-ons/kernel/bus_managers",
        "pci": "add-ons/kernel/busses/pci",
        "usb": "add-ons/kernel/busses/usb",
        "net": "add-ons/kernel/drivers/dev/net",
        "audio": "add-ons/kernel/drivers/dev/audio/hmulti",
        "midi": "add-ons/kernel/drivers/dev/midi",
        "ports": "add-ons/kernel/drivers/dev/ports",
        "input": "add-ons/kernel/drivers/dev/input",
        "raw": "add-ons/kernel/drivers/dev/bus",
        "disk": "add-ons/kernel/drivers/disk",
        "ethernet": "add-ons/kernel/drivers/network",
    }
    for group, directory in destinations.items():
        dest = system / directory
        dest.mkdir(parents=True, exist_ok=True)
        for entry in dict.fromkeys((build / f"mac99-{group}.list").read_text().splitlines()):
            source = build / entry
            if group == "filesystems" and (system / "add-ons/kernel/boot" / source.name).exists():
                continue
            target = dest / source.name
            # Native commands (e.g. df) take precedence over coreutils.
            shutil.copyfile(source, target)
            target.chmod(0o755)
            if not directory.startswith("add-ons/kernel/"):
                programs.append(target)
            if group in ("apps", "preferences"):
                folder = menu / ("Applications" if group == "apps" else "Preferences")
                folder.mkdir(exist_ok=True)
                (folder / source.name).symlink_to("/boot/system/" + directory + "/" + source.name)


def check_architecture(system):
    # Some old bootstrap packages labeled ppc contain host executables.
    for directory in ("apps", "preferences", "bin", "lib", "servers", "add-ons"):
        for path in (system / directory).rglob("*"):
            if not path.is_file():
                continue
            with path.open("rb") as binary:
                header = binary.read(20)
            if header[:6] != b"\x7fELF\x01\x02" or header[18:20] != b"\x00\x14":
                raise SystemExit(f"Expected a big-endian PowerPC binary at {path}")


def make_image(build, image, fonts, packages):
    config = (build / "build/BuildConfig").read_text()
    match = re.search(r"^HAIKU_STRIP_ppc\s+\??=\s+(.+?)\s*;", config, re.M)
    if not match:
        raise SystemExit("Expected a configured PowerPC build directory")
    strip = match.group(1)
    objects = build / "objects/haiku/ppc/release"

    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        boot = root / "system/add-ons/kernel/boot"
        boot.mkdir(parents=True)
        subprocess.run([strip, "-o", root / "BOOT.ELF",
                        objects / "system/boot/openfirmware/boot_loader_openfirmware"],
                       check=True)
        subprocess.run([strip, "--strip-debug", "-o", root / "system/kernel_ppc",
                        objects / "system/kernel/kernel_ppc"], check=True)
        for module in (
            "interrupt_controllers/openpic/openpic",
            "drivers/disk/openfirmware/openfirmware_cd",
            "drivers/common/null",
            "drivers/common/dprintf",
            "drivers/graphics/framebuffer/framebuffer",
            "drivers/input/mac99_mouse/mac99_mouse",
            "drivers/input/mac99_keyboard/mac99_keyboard",
            "drivers/pty/pty",
            "generic/tty/tty",
            "file_systems/iso9660/iso9660",
            "file_systems/layers/write_overlay/write_overlay",
            "file_systems/layers/attribute_overlay/attribute_overlay",
        ):
            source = objects / "add-ons/kernel" / module
            subprocess.run([strip, "--strip-debug", "-o", boot / source.name, source],
                           check=True)

        # The loader reads its tar archive at a fixed sector. Reserve room
        # inside the first ISO file so the kernel can mount the same disc
        # normally and access the unpacked system tree via Rock Ridge.
        with tarfile.open(root / "boot.tgz", "w:gz", format=tarfile.USTAR_FORMAT) as tar:
            tar.add(root / "system", arcname="system")
        # Userland belongs on the mounted CD, outside the loader's
        # memory-limited tar archive. Preserve appended executable resources.
        system = root / "system"
        for directory in ("lib", "servers", "bin", "apps", "settings", "add-ons/accelerants",
                          "add-ons/input_server/devices", "data/launch",
                          "data/user_launch", "var", "cache"):
            (system / directory).mkdir(parents=True)
        (root / "home/config/settings").mkdir(parents=True)
        # A plain directory works without virtual-directory MIME attributes
        # on the read-only CD. Deskbar follows the link to the native app.
        menu = system / "data/deskbar/menu_entries"
        menu.mkdir(parents=True)
        (menu / "Terminal").symlink_to("/boot/system/apps/Terminal")
        font_dir = system / "data/fonts/ttfonts"
        font_dir.mkdir(parents=True)
        for name in ("DejaVuSans.ttf", "DejaVuSans-Bold.ttf", "DejaVuSansMono.ttf"):
            shutil.copyfile(fonts / name, font_dir / name)
        (system / "data/licenses").mkdir()
        shutil.copyfile(fonts / "LICENSE_DEJAVU", system / "data/licenses/DejaVu")

        # Match the default user and groups in images/definitions/common-tail.
        etc = system / "settings/etc"
        etc.mkdir()
        (etc / "passwd").write_text("baron:x:0:0:Root User:/boot/home:/bin/bash\n")
        (etc / "group").write_text("root:x:0:\nusers:x:100:\n")
        (etc / "shadow").touch(mode=0o600)
        (etc / "profile").write_text("export PATH=/bin\nexport TERMINFO=/boot/system/data/terminfo\n")
        (system / "settings/network").mkdir()
        data = Path(__file__).resolve().parents[2] / "data/system/data/network"
        shutil.copytree(data, system / "data/network")
        programs = install_shell(system, packages)
        install_manifests(build, system, menu, programs)
        for source, target in (
            ("system/runtime_loader/runtime_loader", "runtime_loader"),
            ("add-ons/input_server/devices/mouse/mouse", "add-ons/input_server/devices/mouse"),
            ("add-ons/input_server/devices/virtio/virtio", "add-ons/input_server/devices/virtio"),
            ("add-ons/accelerants/framebuffer/framebuffer.accelerant",
             "add-ons/accelerants/framebuffer.accelerant"),
            ("apps/deskbar/Deskbar", "Deskbar"),
            ("apps/tracker/Tracker", "Tracker"),
        ):
            shutil.copyfile(objects / source, system / target)
            (system / target).chmod(0o755)
            programs.append(system / target)
        install_libraries(build, system, programs,
                          strip.removesuffix("strip") + "readelf", packages)

        # Start only services present on this development CD. The normal
        # desktop profile also requires packagefs.
        (system / "data/launch/system").write_text("""service x-vnd.Haiku-registrar {
    launch /boot/system/servers/registrar
    port auth {
        capacity 100
    }
}
service x-vnd.Haiku-mount_server {
    launch /boot/system/servers/mount_server
}
service x-vnd.Haiku-net_server {
    launch /boot/system/servers/net_server
    legacy
}
service x-vnd.Haiku-media_server {
    launch /boot/system/servers/media_server
    legacy
    on initial_volumes_mounted
}
service x-vnd.Haiku-midi_server {
    launch /boot/system/servers/midi_server
    on_demand
}
service x-vnd.Haiku-notification_server {
    launch /boot/system/servers/notification_server
    on_demand
}
job x-vnd.Haiku-autologin {
    launch /boot/system/bin/autologin
}
""")
        (system / "data/user_launch/user").write_text("""service x-vnd.Haiku-app_server {
    launch /boot/system/servers/app_server
}
service x-vnd.Be-TRAK {
    launch /boot/system/Tracker
    legacy
}
service x-vnd.Be-TSKB {
    launch /boot/system/Deskbar
}
""")

        check_architecture(system)
        archive = (root / "boot.tgz").read_bytes()
        (root / "BOOT.ARC").write_bytes(archive + bytes(ARCHIVE_OFFSET))
        iso = bytearray(subprocess.check_output([
            "bsdtar", "--format", "iso9660", "--options",
            "iso9660:!joliet,iso9660:!pad,iso9660:volume-id=RENKUOS",
            "-cf", "-", "-C", root, "BOOT.ARC", "BOOT.ELF", "system", "home",
        ]))
        start = iso.index(archive)
        if start > ARCHIVE_OFFSET:
            raise SystemExit(f"ISO metadata ({start} bytes) overlaps the PowerPC boot archive")
        iso[start:ARCHIVE_OFFSET] = bytes(ARCHIVE_OFFSET - start)
        iso[ARCHIVE_OFFSET:ARCHIVE_OFFSET + len(archive)] = archive
        # Replace the ISO atomically so a running VM keeps its old medium.
        with tempfile.TemporaryDirectory(dir=image.parent) as tmp:
            output = Path(tmp) / image.name
            output.write_bytes(iso)
            output.replace(image)


def needs_legacy_input(image):
    # On a Mac99 CD the ISO directory records precede the boot archive.
    # The first desktop images shipped only the PCI input drivers. Adding
    # a serial mouse to a USB-capable image can steal QEMU's pointer events.
    with image.open("rb") as stream:
        directory = stream.read(ARCHIVE_OFFSET)
    return b"mac99_mouse" in directory and b"usb_hid" not in directory


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path, help="path to the Mac99 ISO")
    parser.add_argument("--build-dir", type=Path, help="recreate the ISO from Jam outputs")
    parser.add_argument("--font-dir", type=Path,
                        help="DejaVu TTFs and LICENSE_DEJAVU (default: fonts beside ISO)")
    parser.add_argument("--package-dir", type=Path,
                        help="extracted PPC shell packages (default: packages beside ISO)")
    parser.add_argument("--cpu", choices=("750", "7450"), default="750")
    parser.add_argument("--audio", help="QEMU audio driver (e.g. coreaudio, sdl, none)")
    parser.add_argument("--legacy-input", action="store_true",
                        help="also attach serial mouse and VirtIO keyboard for older images")
    parser.add_argument("--headless", action="store_true", help="use only the serial console")
    parser.add_argument("--image-only", action="store_true", help="skip QEMU")
    args = parser.parse_args()
    if args.build_dir:
        fonts = args.font_dir or args.image.parent / "fonts"
        if not (fonts / "LICENSE_DEJAVU").is_file():
            parser.error("--font-dir must contain DejaVu Sans fonts and LICENSE_DEJAVU")
        packages = args.package_dir or args.image.parent / "packages"
        make_image(args.build_dir, args.image, fonts, packages)
    elif args.image_only:
        parser.error("--image-only requires --build-dir")
    if args.image_only:
        return

    command = [
        "qemu-system-ppc", "-M", "mac99,via=pmu", "-cpu", args.cpu,
        "-m", "1024", "-smp", "1", "-netdev", "user,id=lan",
        "-device", "sungem,addr=0x11,netdev=lan",
        "-cdrom", str(args.image.resolve()), "-boot", "d",
        "-prom-env", r"boot-device=cd:\BOOT.ELF;1",
        "-prom-env", "output-device=scca", "-prom-env", "input-device=scca",
    ]
    if args.legacy_input or needs_legacy_input(args.image):
        command.extend(["-chardev", "msmouse,id=mouse", "-device",
                        "pci-serial,addr=0xf,chardev=mouse", "-device",
                        "virtio-keyboard-pci,addr=0x10"])
    backend = args.audio or ("none" if args.headless else
                             "coreaudio" if sys.platform == "darwin" else "sdl")
    audio = backend + ",id=sound"
    command.extend(["-audiodev", audio, "-device", "usb-audio,audiodev=sound,port=3",
                    "-g", "800x600x32"])
    if args.headless:
        command.extend(["-display", "none"])
    elif sys.platform == "darwin":
        command.extend(["-display", "cocoa,zoom-to-fit=on,zoom-interpolation=off"])
    os.execvp(command[0], command + ["-serial", "mon:stdio"])


if __name__ == "__main__":
    main()
