#!/usr/bin/python3
"""Install or remove the per-user PhxAMDFB brightness agent from a GUI or SSH session."""
import argparse
import os
from pathlib import Path
import plistlib
import subprocess
import tempfile


LABEL = "local.nullarc.brightness"
LIBRARY = Path.home() / "Library"
SUPPORT = LIBRARY / "Application Support" / "Nullarc"
PROGRAM = SUPPORT / "phx-brightness"
PLIST = LIBRARY / "LaunchAgents" / (LABEL + ".plist")
DOMAIN = f"gui/{os.getuid()}"
SERVICE = f"{DOMAIN}/{LABEL}"


def loaded(name: str) -> bool:
    return subprocess.run(["/bin/launchctl", "print", name], capture_output=True).returncode == 0


def stop() -> None:
    if loaded(SERVICE):
        subprocess.run(["/bin/launchctl", "bootout", SERVICE], check=True)


def install() -> None:
    source = Path(__file__).resolve().parents[1] / "display" / "phx_brightness.m"
    config = plistlib.dumps({
        "Label": LABEL,
        "ProgramArguments": [str(PROGRAM), str(SUPPORT / "brightness.plist")],
        "LimitLoadToSessionType": "Aqua",
        "ProcessType": "Background",
        "RunAtLoad": True,
        "StandardErrorPath": str(LIBRARY / "Logs" / (LABEL + ".log")),
    })
    for directory in (SUPPORT, PLIST.parent, LIBRARY / "Logs"):
        directory.mkdir(parents=True, exist_ok=True, mode=0o700)
    with tempfile.TemporaryDirectory(dir=SUPPORT) as staging:
        binary = Path(staging) / PROGRAM.name
        agent = Path(staging) / PLIST.name
        subprocess.run(["/usr/bin/clang", "-Wall", "-Wextra", "-Werror", "-fobjc-arc", "-O2",
                        "-framework", "CoreGraphics", "-framework", "Foundation", "-framework", "IOKit",
                        source, "-o", binary], check=True)
        subprocess.run(["/usr/bin/codesign", "--sign", "-", "--force", binary], check=True)
        subprocess.run(["/usr/bin/codesign", "--verify", "--strict", binary], check=True)
        agent.write_bytes(config)
        agent.chmod(0o600)
        stop()
        binary.replace(PROGRAM)
        agent.replace(PLIST)
    if loaded(DOMAIN):
        subprocess.run(["/bin/launchctl", "bootstrap", DOMAIN, PLIST], check=True)
        print("Started", SERVICE)
    else:
        print("Installed for next graphical login")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("install", "remove"))
    args = parser.parse_args()
    if os.geteuid() == 0:
        parser.error("Run as the desktop user without sudo")
    if args.action == "install":
        install()
    else:
        stop()
        PLIST.unlink(missing_ok=True)
        PROGRAM.unlink(missing_ok=True)
        print("Removed agent. Saved brightness retained in", SUPPORT)


if __name__ == "__main__":
    main()
