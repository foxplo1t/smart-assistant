"""Publish a firmware update that the board installs over Wi-Fi (esp32/src/ota.cpp).

  python manage.py esp release      build the firmware at the version in esp32/platformio.ini,
                                    sign it, upload it to the relay, and (if the board is
                                    plugged in) tell it to install now and watch it confirm

Signing key: ~/.mail-board/firmware-signing.key (Ed25519 seed, never printed or uploaded).
The board only installs a version that is newer than its own, signed by that key, and
whose download matches the signed size and SHA-256. A new firmware that doesn't reach
Gmail and Discord within 10 minutes (or crashes first) is rolled back automatically.
Without the board on USB it picks the update up within 6 hours, or at once on /update in Discord.
"""
import hashlib
import json
import re
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

import config

ESP_DIR = config.BASE / "esp32"
BIN = ESP_DIR / ".pio" / "build" / "esp32c6" / "firmware.bin"
KEY = Path.home() / ".mail-board" / "firmware-signing.key"


def out(*a):
    print(*a, flush=True)


def ini_value(name):
    m = re.search(r'-D' + name + r'=\\"([^"\\]+)\\"', (ESP_DIR / "platformio.ini").read_text(encoding="utf-8"))
    return m.group(1) if m else None


def version_tuple(v):
    try:
        parts = tuple(int(x) for x in v.split("."))
        return parts if len(parts) == 3 else (0, 0, 0)
    except ValueError:
        return (0, 0, 0)


def fetch(url, method="GET"):
    req = urllib.request.Request(url, method=method, headers={"User-Agent": "mail-board-release"})
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return r.status, (r.read() if method == "GET" else b""), r.headers
    except urllib.error.HTTPError as e:
        return e.code, b"", e.headers


def sign_manifest(version, data, seed):
    import nacl.signing
    sk = nacl.signing.SigningKey(seed)
    m = {"version": version, "size": len(data), "sha256": hashlib.sha256(data).hexdigest()}
    m["sig"] = sk.sign(manifest_message(m)).signature.hex()
    return m, sk.verify_key.encode().hex()


def manifest_message(m):
    return f"mail-board firmware v1\n{m['version']}\n{m['size']}\n{m['sha256']}".encode()


def signed_by(m, pk_hex):
    """True if manifest `m` carries a valid signature by public key `pk_hex` (what the board checks)."""
    import nacl.exceptions
    import nacl.signing
    try:
        nacl.signing.VerifyKey(bytes.fromhex(pk_hex)).verify(manifest_message(m), bytes.fromhex(m["sig"]))
        return True
    except (KeyError, TypeError, ValueError, nacl.exceptions.BadSignatureError):
        return False


def main(args):
    import relay_link
    version, pk = ini_value("FW_VERSION"), ini_value("FW_SIGN_PK")
    if not version or not pk:
        sys.exit("FW_VERSION / FW_SIGN_PK missing in esp32/platformio.ini")
    if not KEY.exists():
        sys.exit(f"No signing key at {KEY}.")
    base = (config.env("RELAY_URL") or relay_link.DEFAULT_URL).rstrip("/")
    st, body, _ = fetch(base + "/fw/manifest.json")
    online = None
    if st == 200:
        try:
            current = json.loads(body)
        except ValueError:
            current = {}
        if signed_by(current, pk):
            online = current.get("version")
        else:
            # The board ignores a manifest your key didn't sign, so it doesn't count; it's replaced below.
            out(f"The relay's current manifest ({current.get('version')}) isn't signed by your key; replacing it.")
    if online and version_tuple(version) <= version_tuple(online):
        sys.exit(f"{version} isn't newer than the published {online}: raise FW_VERSION in esp32/platformio.ini first.")

    out(f"Building firmware {version} ...")
    r = subprocess.run([sys.executable, "-m", "platformio", "run", "-d", str(ESP_DIR), "-e", "esp32c6"],
                       capture_output=True, text=True)
    if r.returncode:
        sys.exit("Build failed:\n" + (r.stdout + r.stderr)[-2000:])
    data = BIN.read_bytes()
    if version.encode() not in data:
        sys.exit("The built image doesn't contain its version string; not publishing.")
    manifest, signer_pk = sign_manifest(version, data, KEY.read_bytes())
    if signer_pk != pk:
        sys.exit("The signing key doesn't match FW_SIGN_PK in platformio.ini: the board would refuse it.")
    out(f"  {len(data)} bytes, sha256 {manifest['sha256'][:16]}..., signed")

    user = config.env("RELAY_SFTP_USER")
    if not user:
        sys.exit("Add RELAY_SFTP_USER to .env (the panel's SFTP user).")
    tmp = Path(tempfile.mkdtemp(prefix="release-"))
    try:
        (tmp / "firmware.bin").write_bytes(data)
        (tmp / "manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
        q = relay_link.q
        # The image first, the manifest last: the board never sees a manifest without its image.
        relay_link.sftp("-mkdir www/relay/fw\n"
                        f"put {q(tmp / 'firmware.bin')} www/relay/fw/firmware-{version}.bin\n"
                        f"put {q(tmp / 'manifest.json')} www/relay/fw/manifest.json\n", user)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    st, body, _ = fetch(base + "/fw/manifest.json")
    st2, _, headers = fetch(base + f"/fw/firmware-{version}.bin", method="HEAD")
    size_ok = st2 == 200 and int(headers.get("Content-Length") or -1) == len(data)
    if st != 200 or json.loads(body) != manifest or not size_ok:
        sys.exit(f"Uploaded, but the relay doesn't serve it right (manifest {st}, image {st2}).")
    out(f"Published {version} at {base}/fw/ (manifest and image check out over HTTPS).")

    import esp_link
    try:
        port = esp_link.find_port()
    except SystemExit:
        port = None
    if not port:
        return out("The board picks it up within 6 hours, or now with /update in Discord.")
    board = esp_link.Board(port)
    try:
        board.request("OTA", {"ok"})
        out("Told the board to update now. Watching (up to 15 minutes) ...")
        for ev in board.events(15 * 60):
            kind = ev.get("evt")
            if kind == "ota":
                out(f"  [{time.strftime('%H:%M:%S')}] {ev.get('state')}: {ev.get('note') or ev.get('fw')}")
                if ev.get("state") == "confirmed":
                    return out(f"Done: the board runs {ev.get('fw')} and kept it.")
                if ev.get("state") == "checked":
                    return out("Not installed (see the note above).")
            elif kind == "boot":
                out(f"  [{time.strftime('%H:%M:%S')}] restarted into firmware {ev.get('fw')}")
            elif kind == "error":
                out(f"  [{time.strftime('%H:%M:%S')}] problem ({ev.get('where')}): {ev.get('msg')}")
        out("No confirmation seen yet: python manage.py esp status")
    finally:
        board.close()


if __name__ == "__main__":
    main(sys.argv[1:])
