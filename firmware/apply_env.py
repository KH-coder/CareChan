#!/usr/bin/env python3
"""Read repo-root .env and write a git-ignored firmware header."""
from __future__ import annotations

import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
ENV_PATH = ROOT / ".env"
HEADER = pathlib.Path(__file__).resolve().parent / "main" / "carechan" / "env_config.h"


def parse_env(text: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        value = value.strip()
        if len(value) >= 2 and value[0] == value[-1] and value[0] in "\"'":
            value = value[1:-1]
        out[key.strip()] = value
    return out


def c_escape(value: str) -> str:
    return value.replace("\\", "\\\\").replace('"', '\\"')


def validate(env: dict[str, str]) -> None:
    ssid = env.get("WIFI_SSID", "")
    password = env.get("WIFI_PASSWORD", "")
    ota = env.get("OTA_URL", "")
    if ssid and (len(ssid.encode()) > 32 or "\0" in ssid):
        raise SystemExit("WIFI_SSID must be 1-32 bytes")
    if len(password.encode()) > 64 or "\0" in password:
        raise SystemExit("WIFI_PASSWORD must be at most 64 bytes")
    if ota and not (ota.startswith("http://") or ota.startswith("https://")):
        raise SystemExit("OTA_URL must start with http:// or https://")


def write_header(env: dict[str, str]) -> None:
    text = (
        "#pragma once\n"
        f'#define CARECHAN_WIFI_SSID "{c_escape(env.get("WIFI_SSID", ""))}"\n'
        f'#define CARECHAN_WIFI_PASSWORD "{c_escape(env.get("WIFI_PASSWORD", ""))}"\n'
        f'#define CARECHAN_OTA_URL "{c_escape(env.get("OTA_URL", ""))}"\n'
    )
    if HEADER.exists() and HEADER.read_text(encoding="utf-8") == text:
        return
    HEADER.write_text(text, encoding="utf-8")


def self_check() -> None:
    parsed = parse_env('WIFI_SSID="home"\nOTA_URL=http://10.0.0.2:8003/xiaozhi/ota/\n')
    assert parsed["WIFI_SSID"] == "home"
    assert c_escape('a"b\\c') == 'a\\"b\\\\c'
    validate({"WIFI_SSID": "home", "WIFI_PASSWORD": "x", "OTA_URL": "http://x"})
    try:
        validate({"OTA_URL": "ftp://x"})
    except SystemExit:
        return
    raise SystemExit("self-check failed")


def main() -> None:
    if "--self-check" in sys.argv:
        self_check()
        print("ok")
        return
    env = parse_env(ENV_PATH.read_text(encoding="utf-8")) if ENV_PATH.exists() else {}
    validate(env)
    write_header(env)
    print(f"wrote {HEADER.name} from {'.env' if ENV_PATH.exists() else 'empty defaults'}")


if __name__ == "__main__":
    main()
