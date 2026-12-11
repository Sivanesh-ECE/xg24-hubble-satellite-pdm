import base64
import json
import os
import struct
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

API_BASE = "https://api.hubble.com"
STATE_FILE = Path(".hubble_poller_state.json")

# Exact 9-byte pdm_alert_9b_t layout matching Board 1 HEX output:
# [0]=status(u8), [1]=fault_class(u8), [2]=score(u8), [3]=persist(u8),
# [4..5]=vib_mg(u16 LE), [6..7]=temp_c_x100(i16 LE), [8]=seq_num(u8)
ALERT_9B_STRUCT = struct.Struct("<BBBBHhB")
FAULT_LABELS = {0: "NORMAL", 1: "AE_ANOMALY", 2: "IDLE_FAN_OFF", 3: "THERMAL_ALERT"}


def load_token() -> str | None:
    if STATE_FILE.exists():
        return json.loads(STATE_FILE.read_text()).get("continuation_token")
    return None


def save_token(token: str | None) -> None:
    if token:
        STATE_FILE.write_text(json.dumps({"continuation_token": token}))


def fetch_packets(org_id: str, api_key: str, device_id: str, token: str | None) -> dict:
    params = {"device.id": device_id, "limit": "50"}
    if token:
        params["continuation_token"] = token
    url = f"{API_BASE}/v1/org/{org_id}/packets?{urllib.parse.urlencode(params)}"
    req = urllib.request.Request(
        url,
        headers={
            "Authorization": f"Bearer {api_key}",
            "Accept": "application/json",
        },
    )
    with urllib.request.urlopen(req, timeout=15) as resp:
        return json.loads(resp.read().decode("utf-8"))


def extract_payload_bytes(pkt: dict) -> bytes | None:
    if isinstance(pkt.get('device'), dict):
        pkt = {**pkt, **pkt['device']}
    for key in ("payload_hex", "hex", "data_hex", "raw_hex"):
        val = pkt.get(key)
        if isinstance(val, str):
            clean = val.strip().removeprefix("0x")
            if len(clean) >= 18:
                try:
                    return bytes.fromhex(clean[:18])
                except ValueError:
                    pass
    for key in ("payload", "data", "raw_payload"):
        val = pkt.get(key)
        if isinstance(val, list) and len(val) >= 9:
            return bytes(val[:9])
        if isinstance(val, str):
            s = val.strip().removeprefix("0x")
            try:
                raw = bytes.fromhex(s)
                if len(raw) >= 9:
                    return raw[:9]
            except ValueError:
                pass
            try:
                raw = base64.b64decode(s, validate=True)
                if len(raw) >= 9:
                    return raw[:9]
            except Exception:
                pass
    return None


def decode_9b(raw9: bytes) -> dict:
    status, fault_cls, score, persist, vib_mg, temp_x100, seq_num = ALERT_9B_STRUCT.unpack(raw9)
    return {
        "seq_num": seq_num,
        "status": "NEEDS_ATTENTION" if status else "OK",
        "fault_label": FAULT_LABELS.get(fault_cls, f"CLASS_{fault_cls}"),
        "score_pct": score,
        "persist_count": persist,
        "vib_mg": vib_mg,
        "temp_c": temp_x100 / 100.0,
        "hex9": raw9.hex().upper(),
    }


def main() -> None:
    org_id = os.environ["HUBBLE_ORG_ID"].strip("<> ")
    api_key = os.environ["HUBBLE_API_KEY"].strip("<> ")
    device_id = os.environ["HUBBLE_DEVICE_ID"].strip("<> ")
    token = load_token()

    print(f"Polling Hubble Cloud for device {device_id} (org {org_id})...")
    while True:
        try:
            payload = fetch_packets(org_id, api_key, device_id, token)
        except urllib.error.HTTPError as e:
            body = e.read().decode("utf-8", errors="replace")
            print(f"HTTP {e.code}: {body}")
            time.sleep(15)
            continue
        except Exception as e:
            print(f"Request error: {e}")
            time.sleep(15)
            continue

        packets = payload.get("packets") or payload.get("data") or payload.get("items") or []
        if not packets:
            print("No new packets yet...")
        for pkt in packets:
            raw9 = extract_payload_bytes(pkt)
            if raw9:
                d = decode_9b(raw9)
                print(
                    f"RX #{d['seq_num']:03d} | {d['status']:15s} | {d['fault_label']:13s} | "
                    f"Score={d['score_pct']:3d}% | P={d['persist_count']}/6 | "
                    f"Vib={d['vib_mg']}mg | T={d['temp_c']:.2f}C | HEX={d['hex9']}"
                )
            else:
                print("Raw packet (check payload field name):", json.dumps(pkt))

        next_token = payload.get("next_continuation_token") or payload.get("continuation_token")
        if next_token and next_token != token:
            token = next_token
            save_token(token)

        time.sleep(15)


if __name__ == "__main__":
    main()
