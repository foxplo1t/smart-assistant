"""Check the Twilio account: credentials, trial status, verified number, Greece voice permission."""
import sys

from twilio.base.exceptions import TwilioRestException
from twilio.rest import Client

import config

m = config.mask
missing = config.missing_twilio()
if missing:
    sys.exit(f"Missing in .env: {', '.join(missing)}")
c = Client(config.TWILIO_ACCOUNT_SID, config.TWILIO_AUTH_TOKEN)
ok = True
try:
    acct = c.api.v2010.accounts(config.TWILIO_ACCOUNT_SID).fetch()
    print(f"Account {m(acct.sid)}: type={acct.type}, status={acct.status}")
    trial = acct.type == "Trial"
except TwilioRestException as e:
    sys.exit(f"Credentials rejected by Twilio ({e.code}): check TWILIO_ACCOUNT_SID / TWILIO_AUTH_TOKEN")

nums = c.incoming_phone_numbers.list(phone_number=config.TWILIO_FROM_NUMBER)
if nums:
    print(f"From number {m(config.TWILIO_FROM_NUMBER)} belongs to this account, voice={nums[0].capabilities.get('voice')}")
else:
    ok = False
    print(f"PROBLEM: {m(config.TWILIO_FROM_NUMBER)} is not a number on this account (Console > Phone Numbers > Active numbers)")

if trial:
    ver = c.outgoing_caller_ids.list(phone_number=config.MY_PHONE_NUMBER)
    if ver:
        print(f"Your number {m(config.MY_PHONE_NUMBER)} is verified (trial accounts can only call verified numbers)")
    else:
        ok = False
        print(f"PROBLEM: trial account and {m(config.MY_PHONE_NUMBER)} is NOT verified.\n"
              "  Console > Phone Numbers > Manage > Verified Caller IDs > Add a new Caller ID")
    print("Note: trial calls start with a short Twilio trial message; press any key on the phone to continue.")

try:
    gr = c.voice.v1.dialing_permissions.countries("GR").fetch()
    print(f"Greece (+30) voice permission: low_risk_numbers_enabled={gr.low_risk_numbers_enabled}")
    if not gr.low_risk_numbers_enabled:
        ok = False
        print("PROBLEM: calls to Greece are blocked.\n  Console > Voice > Settings > Geo permissions"
              " (twilio.com/console/voice/calls/geo-permissions/low-risk) > tick Greece > Save")
except TwilioRestException as e:
    print(f"Could not read Geo permissions ({e.code}); check manually: Console > Voice > Settings > Geo permissions > Greece")

print("ALL GOOD" if ok else "FIX THE PROBLEMS ABOVE")
sys.exit(0 if ok else 1)
