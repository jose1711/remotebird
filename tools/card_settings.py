"""Manage the Cardputer's FAT files. Run through deploy.sh from the card root."""
import fcntl
import getpass
import os
from pathlib import Path
import secrets
import sys
import tempfile


def replace_file(path, data):
    with tempfile.NamedTemporaryFile(dir=".", prefix=".nb-", delete=False) as tmp:
        name = tmp.name
        try:
            tmp.write(data)
            tmp.flush()
            os.fsync(tmp.fileno())
            os.replace(name, path)
        finally:
            Path(name).unlink(missing_ok=True)


def validate_profile(ssid, password):
    if not 1 <= len(ssid) <= 32 or len(password) > 64:
        raise ValueError("The SSID must have 1 to 32 bytes, the password at most 64.")
    if any(c in ssid + password for c in (b"\x00", b"\t", b"\r", b"\n")):
        raise ValueError("The SSID and password must not contain a tab, newline or NUL.")


def add_profile():
    path = Path("WIFI.TXT")
    profiles = {}
    if path.exists():
        for line in path.read_bytes().split(b"\n"):
            line = line.removesuffix(b"\r")
            if not line:
                continue
            ssid, sep, password = line.partition(b"\t")
            if not sep or ssid in profiles:
                raise ValueError("Invalid or duplicate profile in WIFI.TXT.")
            validate_profile(ssid, password)
            profiles[ssid] = password
    ssid = input("Wi-Fi SSID: ").encode()
    password = (getpass.getpass("Wi-Fi password (Enter for an open network): ")
                if sys.stdin.isatty() else input()).encode()
    validate_profile(ssid, password)
    profiles[ssid] = password
    if len(profiles) > 8:
        raise ValueError("WIFI.TXT holds at most 8 profiles.")
    replace_file(path, b"".join(s + b"\t" + p + b"\n" for s, p in profiles.items()))
    print(f"Wi-Fi profile saved ({len(profiles)} in total).")


def provision_identity():
    path = Path("NBID.BIN")
    if path.exists():
        key = path.read_bytes()
        if len(key) != 32 or key[0] & 7 or key[-1] & 0xC0 != 0x40:
            raise ValueError("The existing NBID.BIN is malformed. Check the card.")
        print("The SD identity already exists.")
        return
    key = bytearray(secrets.token_bytes(32))
    key[0] &= 248
    key[-1] = (key[-1] & 127) | 64
    replace_file(path, key)
    print("A private key for this card was saved to NBID.BIN.")


if __name__ == "__main__":
    try:
        # Serialize read-modify-write updates from concurrent deployments.
        fd = os.open(".", os.O_RDONLY)
        fcntl.flock(fd, fcntl.LOCK_EX)
        if "--wifi-profile" in sys.argv[1:]:
            add_profile()
        if "--sd-identity" in sys.argv[1:]:
            provision_identity()
    except (ValueError, EOFError, OSError) as exc:
        sys.exit(f"Nastavenie karty zlyhalo: {exc}")
