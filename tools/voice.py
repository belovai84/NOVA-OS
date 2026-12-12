"""Issue one temporary credential for a connected Community device."""
import datetime as dt
import getpass
import json
import re
import sys
import time
import urllib.error
import urllib.request
import warnings

import serial


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *args):
        return None


def mint(key):
    now = dt.datetime.now(dt.timezone.utc)
    body = {"uses": 1,
            "expireTime": (now + dt.timedelta(minutes=12)).isoformat(),
            "newSessionExpireTime": (now + dt.timedelta(minutes=5)).isoformat()}
    req = urllib.request.Request(
        "https://generativelanguage.googleapis.com/v1beta/auth_tokens",
        json.dumps(body).encode(),
        {"Content-Type": "application/json", "x-goog-api-key": key})
    with urllib.request.build_opener(NoRedirect).open(req, timeout=15) as response:
        token = json.load(response)["name"]
    if not re.fullmatch(r"auth_tokens/[a-zA-Z0-9_.~+/=:-]{8,1000}", token):
        raise ValueError("Invalid response")
    return token


def send(port, command, expected):
    port.reset_input_buffer()
    port.write(command + b"\n")
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        if expected in port.readline():
            return
    raise TimeoutError()


def main(device):
    warnings.simplefilter("error", getpass.GetPassWarning)
    with serial.Serial(baudrate=115200, timeout=.25, write_timeout=2) as port:
        port.port = device
        port.dtr, port.rts = True, False
        port.open()
        send(port, b"NOVA_LIVE_PROBE", b"USB provisioning ready")
        key = getpass.getpass("Your Gemini API key (hidden): ").strip()
        if not key:
            return
        while True:
            token = mint(key)
            send(port, b"NOVA_LIVE_TOKEN " + token.encode(), b"Temporary credential received")
            if input("Ready. Press Enter for another session or q to quit: ").strip():
                return


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("Usage: python tools/voice.py PORT")
    try:
        main(sys.argv[1])
    except urllib.error.HTTPError as error:
        sys.exit(f"Google returned HTTP {error.code}. Check API access and quota.")
    except (KeyboardInterrupt, EOFError):
        sys.exit(0)
    except Exception:
        sys.exit("Check the USB port, firmware, terminal and network connection.")
