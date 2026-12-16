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
import time


# HAIKU_BOOT_ARCHIVE_IMAGE_OFFSET in build/jam/ArchitectureRules.
ARCHIVE_OFFSET = 384 * 1024
MILESTONES = (
    b"Welcome to kernel debugger output!",
    b"using Classic paging",
    b"scheduler_init:",
    b"openpic_init_driver(): Successfully initialized!",
    b"get_boot_partitions(): boot method type:",
    b"Mounted boot partition: /dev/disk/openfirmware/cd/raw",
    b"usb ohci -1: successfully started the controller",
    b"loaded driver /boot/system/add-ons/kernel/drivers/dev/input/usb_hid",
    b"gmac: UniNorth Ethernet ready",
    b"app_server: desktop is ",
)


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


def has_test_tone(samples):
    # Require both channels to contain a full second of the expected tone.
    for offset in range(0, len(samples) - 96000 + 1, 12000):
        for channel in (0, 1):
            values = samples[offset + channel:offset + 96000:2]
            if min(values) >= -1000 or max(values) <= 1000:
                break
            crossings = sum(a < 0 <= b for a, b in zip(values, values[1:]))
            if not 180 <= crossings <= 195:
                break
        else:
            return True
    return False


def check_desktop(vm, work):
    deadline = time.monotonic() + 300
    console = work / "console.log"
    log = b""

    def check_vm(stage):
        nonlocal log
        if console.exists():
            data = console.read_bytes()
            sys.stdout.buffer.write(data[len(log):])
            sys.stdout.buffer.flush()
            log = data
            if any(error in log for error in (b"PANIC:", b"kdebug>", b"vm_page_fault:", b"DEBUGGER:",
                                              b"thread_hit_serious_debug_event")):
                raise SystemExit("Guest fault while waiting for " + stage)
        if vm.poll() is not None:
            raise SystemExit("QEMU exited while waiting for " + stage)
        if time.monotonic() >= deadline:
            raise SystemExit("Timed out waiting for " + stage)

    def monitor(command):
        vm.stdin.write((command + "\n").encode())
        vm.stdin.flush()

    def move(dx, dy):
        monitor(f"mouse_move {dx} {dy}")
        time.sleep(0.4)

    def click(button=1):
        monitor(f"mouse_button {button}")
        time.sleep(0.2)
        monitor("mouse_button 0")

    def open_menu():
        # Anchor in the upper right corner, then click the Deskbar logo.
        move(90, -85)
        move(-19, 3)
        click()
        time.sleep(1)

    def type_command(command):
        keys = {" ": "spc", ".": "dot", "-": "minus", ">": "shift-dot", "/": "slash", "\n": "ret"}
        for char in command + "\n":
            key = "shift-" + char.lower() if char.isupper() else keys.get(char, char)
            monitor(f"sendkey {key} 50")
            time.sleep(0.13)

    def screen():
        # Read the guest framebuffer, including its software cursor.
        dump = work / "screen.ppm"
        dump.unlink(missing_ok=True)
        monitor("screendump screen.ppm")
        header = b"P6\n800 600\n255\n"
        while True:
            time.sleep(0.1)
            check_vm("an 800x600 framebuffer")
            if dump.exists() and dump.stat().st_size >= len(header) + 800 * 600 * 3:
                data = dump.read_bytes()
                if not data.startswith(header):
                    raise SystemExit("Unexpected QEMU framebuffer format")
                return data[len(header):]

    def region(pixels, x, y, width, height):
        start = 3 * (y * 800 + x)
        stride = 800 * 3
        return b"".join(pixels[i:i + 3 * width]
                        for i in range(start, start + height * stride, stride))

    def detailed(pixels, x, y, width, height):
        # A plain desktop region has one color. Allow font rasterization
        # and clock changes without tying the check to a reference image.
        area = region(pixels, x, y, width, height)
        return len(set(zip(area[::3], area[1::3], area[2::3]))) > 8

    for marker in MILESTONES:
        while marker not in log:
            check_vm(marker.decode())
            time.sleep(0.2)

    # The fresh profile has Tracker's Trash at top left and Deskbar at
    # top right. Avoid the clock when checking whether the cursor moved.
    while True:
        check_vm("Tracker and Deskbar")
        before = screen()
        if detailed(before, 12, 12, 66, 60) and detailed(before, 670, 2, 125, 98):
            break
        time.sleep(0.5)

    time.sleep(4)
    before = screen()
    monitor("mouse_move -16 -9")
    while True:
        check_vm("cursor movement")
        moved = screen()
        if (region(before, 390, 290, 40, 40) != region(moved, 390, 290, 40, 40)
                and region(before, 300, 240, 90, 90) != region(moved, 300, 240, 90, 90)):
            break
        time.sleep(0.2)

    background = region(moved, 370, 310, 120, 110)
    click(2)
    while True:
        check_vm("Tracker's context menu")
        if detailed(screen(), 370, 310, 120, 110):
            break
        time.sleep(0.2)
    # Tracker can still be building submenus during the first repaint.
    # Wait for the pointer outside the menu before clicking to dismiss it.
    time.sleep(2)
    move(-30, -21)
    while True:
        check_vm("the pointer outside the menu")
        frame = screen()
        if detailed(frame, 145, 120, 110, 95) and detailed(frame, 370, 310, 120, 110):
            break
        time.sleep(0.2)
    # BMenu polls the buttons and can leave sticky mode on press. In that
    # case it needs the release before the menu can close.
    monitor("mouse_button 1")
    time.sleep(0.6)
    monitor("mouse_button 0")
    # A repaint can briefly leave a blank menu. Wait for the original
    # desktop pixels to return and stay visible.
    clear_frames = 0
    while clear_frames < 3:
        check_vm("left click to dismiss Tracker's menu")
        time.sleep(0.3)
        if region(screen(), 370, 310, 120, 110) != background:
            clear_frames = 0
        else:
            clear_frames += 1
    time.sleep(0.4)
    after = screen()
    if region(after, 370, 310, 120, 110) != background:
        raise SystemExit("Left click did not dismiss Tracker's menu")
    if not detailed(after, 670, 2, 125, 98):
        raise SystemExit("Deskbar disappeared after mouse input")

    # Check the Applications submenu and launch the direct Terminal link.
    open_menu()
    move(-30, 30)
    while not detailed(screen(), 345, 210, 115, 120):
        check_vm("Deskbar applications")
        time.sleep(0.3)
    move(0, 8)
    move(0, 8)
    click()
    while not detailed(screen(), 52, 72, 65, 12):
        check_vm("the Bash prompt")
        time.sleep(0.3)

    # This exercises keyboard input, the PTY, fork/exec and the guest's
    # actual uname binary. Only the result goes to the serial log.
    type_command("uname -sm >/dev/dprintf")
    while b"Haiku ppc" not in log:
        check_vm("uname -sm output")
        time.sleep(0.2)
    type_command("ifconfig >/dev/dprintf")
    while b"inet addr: 10.0.2.15" not in log:
        check_vm("DHCP on the QEMU network")
        time.sleep(0.2)
    type_command("ping -q -c 1 10.0.2.2 >/dev/dprintf")
    while b"1 packets received" not in log:
        check_vm("a reply from the QEMU gateway")
        time.sleep(0.2)
    # SimplePlayerTest sends a triangle wave, period 256 samples at 48 kHz,
    # through BSoundPlayer, the mixer, hmulti_audio and the USB endpoint.
    # Inspect the actual stereo output of QEMU. The RIFF size is not
    # finalized until QEMU closes the WAV file.
    capture = work / "audio.wav"
    start = capture.stat().st_size
    type_command("SimplePlayerTest")
    # Allow playback to finish before sending input to the shell again.
    time.sleep(5.5)
    while True:
        check_vm("USB audio from SimplePlayerTest")
        time.sleep(0.5)
        with capture.open("rb") as wav:
            header = wav.read(44)
            if len(header) < 44:
                continue
            if (header[:4] != b"RIFF" or header[8:12] != b"WAVE"
                    or header[22:28] != bytes.fromhex("0200 80bb0000")
                    or header[34:36] != b"\x10\x00"):
                raise SystemExit("Expected 48 kHz 16-bit stereo PCM from QEMU")
            wav.seek(max(44, start))
            frames = array("h", wav.read())
            if sys.byteorder == "big":
                frames.byteswap()
        if has_test_tone(frames):
            break
    type_command("exit")
    while detailed(screen(), 52, 72, 65, 12):
        check_vm("Terminal to exit")
        time.sleep(0.3)

    # Mount > Settings queries mount_server. Wait longer than Tracker's
    # reply timeout and check the two selected defaults on a fresh CD.
    open_menu()
    move(-33, 10)
    time.sleep(1)
    move(31, 0)
    move(0, 15)
    click()
    time.sleep(3)
    settings = screen()
    for y in (190, 274):
        red, green, blue = region(settings, 257, y, 1, 1)
        if not red < green < blue or blue - red < 60 or green > 100:
            raise SystemExit("Tracker did not load the mount server settings")


def check_boot(command):
    with tempfile.TemporaryDirectory() as work, subprocess.Popen(
            command + ["-monitor", "stdio", "-serial", "file:console.log"],
            cwd=work, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL) as vm:
        try:
            check_desktop(vm, Path(work))
        finally:
            try:
                vm.communicate(b"quit\n", timeout=3)
            except subprocess.TimeoutExpired:
                vm.kill()
    print("\nPowerPC desktop, mouse, Terminal, uname, DHCP, ping, USB audio and mount settings passed.")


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
    modes = parser.add_mutually_exclusive_group()
    parser.add_argument("--headless", action="store_true", help="use only the serial console")
    modes.add_argument("--image-only", action="store_true", help="skip QEMU")
    modes.add_argument("--smoke", action="store_true", help="test the desktop, input and shell")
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
    if args.smoke:
        audio = "wav,id=sound,path=audio.wav,out.frequency=48000"
    else:
        backend = args.audio or ("none" if args.headless else
                                 "coreaudio" if sys.platform == "darwin" else "sdl")
        audio = backend + ",id=sound"
    command.extend(["-audiodev", audio, "-device", "usb-audio,audiodev=sound,port=3",
                    "-g", "800x600x32"])
    if args.headless or args.smoke:
        command.extend(["-display", "none"])
    elif sys.platform == "darwin":
        command.extend(["-display", "cocoa,zoom-to-fit=on,zoom-interpolation=off"])
    if args.smoke:
        check_boot(command)
    else:
        os.execvp(command[0], command + ["-serial", "mon:stdio"])


if __name__ == "__main__":
    main()
