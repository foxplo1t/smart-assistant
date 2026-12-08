"""One-time Telnyx setup for the call-me system. Safe to re-run.

  1. Outbound voice profile: allow calls to Greece (GR).
  2. TeXML application "call-me" linked to that profile (-> TELNYX_APP_ID in .env).
  3. Your Greek number: found on the account, linked to the app (-> TELNYX_FROM_NUMBER).
  4. Switches PROVIDER=telnyx in .env once everything is in place.

Run:  .venv/Scripts/python.exe telnyx_setup.py
"""
import json
import re
import sys
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

from dotenv import dotenv_values

BASE = Path(__file__).resolve().parent
ENV = BASE / ".env"
API = "https://api.telnyx.com/v2"
vals = dotenv_values(ENV)
KEY = vals.get("TELNYX_API_KEY")


def call(method, path, body=None):
    req = urllib.request.Request(API + path, method=method, data=None if body is None else json.dumps(body).encode(),
                                 headers={"Authorization": f"Bearer {KEY}", "Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        detail = e.read().decode("utf-8", "replace")
        try:
            detail = "; ".join(x.get("detail") or x.get("title") for x in json.loads(detail)["errors"])
        except Exception:
            detail = detail[:300]
        raise SystemExit(f"Telnyx {method} {path} failed (HTTP {e.code}): {detail}")


def set_env(name, value):
    text = ENV.read_text(encoding="utf-8")
    line = f"{name}={value}"
    if re.search(rf"^{name}=.*$", text, flags=re.M):
        text = re.sub(rf"^{name}=.*$", line, text, flags=re.M)
    else:
        text = text.rstrip("\n") + "\n" + line + "\n"
    ENV.write_text(text, encoding="utf-8")


def main():
    if not KEY:
        sys.exit("TELNYX_API_KEY missing in .env")

    # 1. outbound profile that may call Greece
    profiles = call("GET", "/outbound_voice_profiles")["data"]
    prof = next((p for p in profiles if p["name"] == "call-me"), None) or (profiles[0] if profiles else None)
    if prof is None:
        prof = call("POST", "/outbound_voice_profiles", {"name": "call-me", "whitelisted_destinations": ["GR"]})["data"]
        print(f"Created outbound profile {prof['id']} (GR allowed)")
    elif "GR" not in (prof.get("whitelisted_destinations") or []):
        dest = sorted(set((prof.get("whitelisted_destinations") or []) + ["GR"]))
        call("PATCH", f"/outbound_voice_profiles/{prof['id']}", {"name": prof["name"], "whitelisted_destinations": dest})
        print(f"Outbound profile '{prof['name']}': calls to Greece allowed ({', '.join(dest)})")
    else:
        print(f"Outbound profile '{prof['name']}': Greece already allowed")

    # 2. TeXML application
    app_id = vals.get("TELNYX_APP_ID")
    if not app_id:
        apps = call("GET", "/texml_applications?" + urllib.parse.urlencode({"filter[friendly_name]": "call-me"}))["data"]
        app = apps[0] if apps else call("POST", "/texml_applications", {
            "friendly_name": "call-me",
            "voice_url": "https://example.com/call-me-placeholder",  # every call passes its own Url
            "voice_method": "post",
            "outbound": {"outbound_voice_profile_id": prof["id"]},
        })["data"]
        app_id = app["id"]
        set_env("TELNYX_APP_ID", app_id)
        print(f"TeXML application 'call-me': {app_id} (saved to .env)")
    else:
        print(f"TeXML application: {app_id}")

    # 3. Greek number
    nums = call("GET", "/phone_numbers?" + urllib.parse.urlencode({"page[size]": "50"}))["data"]
    greek = [n for n in nums if n["phone_number"].startswith("+30")]
    if not greek:
        print("\nNo Greek number on the account yet. In the Telnyx portal: Numbers > Buy Numbers > Greece,\n"
              "upload your ID + proof of address, and re-run this script once the number is active.")
        return
    num = greek[0]
    if num.get("connection_id") != app_id:
        call("PATCH", f"/phone_numbers/{num['id']}", {"connection_id": app_id})
    set_env("TELNYX_FROM_NUMBER", num["phone_number"])
    print(f"Greek number {num['phone_number'][:6]}****{num['phone_number'][-3:]} linked to the app "
          f"(status: {num.get('status')})")

    # 4. switch over
    set_env("PROVIDER", "telnyx")
    print("\nPROVIDER=telnyx set. Restart the server (manage.py stop, then start --no-claude) and run a test call.")
    if not vals.get("TELNYX_PUBLIC_KEY"):
        print("Optional but recommended: copy Portal > Keys & Credentials > Public Key into TELNYX_PUBLIC_KEY "
              "in .env so every webhook is signature-checked.")


if __name__ == "__main__":
    main()
