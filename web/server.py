#!/usr/bin/env python3
"""
Deci-Boo! Local Cloud-Connected Web Server (NETPIE 2020 Bridge)

Serves web/game.html locally (default: http://localhost:8000) and routes ALL
hardware telemetry & game commands through NETPIE 2020 Cloud REST API:

  STM32 <-> ESP32-S3 <--(MQTT)--> NETPIE 2020 Cloud <--(REST API)--> server.py <-> Browser

Zero external dependencies (Python 3 standard library only).

Credential loading order:
  1. CLI args (--client-id / --token)
  2. Environment variables (NETPIE_CLIENT_ID / NETPIE_TOKEN)
  3. web/.env
  4. firmware/esp32/deci_boo_bridge/secrets.h (auto-detected if present)

Same-origin POST /api/config can update credentials at runtime and save web/.env.
"""

import argparse
import ipaddress
import json
import math
import os
import re
import ssl
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT_DIR = Path(__file__).resolve().parent.parent
WEB_DIR = Path(__file__).resolve().parent
GAME_HTML_PATH = WEB_DIR / "game.html"
ENV_PATH = WEB_DIR / ".env"
SECRETS_H_PATH = ROOT_DIR / "firmware" / "esp32" / "deci_boo_bridge" / "secrets.h"

NETPIE_SHADOW_URL = "https://api.netpie.io/v2/device/shadow/data"
NETPIE_MSG_URL = "https://api.netpie.io/v2/device/message"
# NETPIE REST API automatically prepends "@msg/" to the topic query parameter,
# so REST sends "deciboo/cmd" while ESP32 MQTT subscribes to "@msg/deciboo/cmd".
DEFAULT_CMD_TOPIC = "deciboo/cmd"

ALLOWED_CMD_RE = re.compile(r"^[A-Z0-9,_]{1,32}$")
MATCH_ID_RE = re.compile(r"[0-9a-f]{32}")
ONLINE_STALE_MS = 12000  # ESP32 publishes every 2s (IoT) or 0.35s (Game)
SHADOW_CACHE_TTL_S = 0.15

# Ranked match constants (must match web/game.html & STM32 GAME_MIN_HOLD_MS)
RANKED_ROUNDS = 3
RANKED_ROAR_MS = 3000
RANKED_TH = 2000
MIN_HOLD_MS = 200

SSL_CTX = ssl.create_default_context()


def js_round(x: float) -> int:
    """Match JavaScript Math.round() for non-negative numbers."""
    return int(math.floor(x + 0.5))


def compute_roar_score(peak: int, hold: int, th: int = RANKED_TH, win_ms: int = RANKED_ROAR_MS, hw_pass: int = 1) -> int:
    """Recompute a single roar turn's score server-side from STM32 peak & hold_ms."""
    hold_i = js_round(max(0, hold))
    if hw_pass == 0 or peak < th or hold_i < MIN_HOLD_MS:
        return 0
    base = js_round(th / 10.0)
    over = js_round((peak - th) / 20.0)
    sus = js_round(min(1.0, hold_i / float(win_ms)) * 100.0)
    return base + over + sus


class RoarLedger:
    """Tracks real board roar results observed from NETPIE Shadow to verify Ranked matches server-side."""

    def __init__(self):
        self.lock = threading.Lock()
        self.reset()

    def reset(self):
        with self.lock:
            self.roars = {}

    def observe_shadow(self, shadow: dict):
        data = shadow.get("data") if isinstance(shadow.get("data"), dict) else {}
        match = data.get("roar_match")
        if not isinstance(match, str) or not MATCH_ID_RE.fullmatch(match):
            return
        try:
            seq = int(data["roarSeq"])
            result = {
                "peak": int(data["roarPeak"]),
                "hold": int(data["roarHold"]),
                "pass": int(data["roarPass"]),
                "threshold": int(data["roar_threshold"]),
                "duration": int(data["roar_duration"]),
                "consumed": False,
            }
        except (KeyError, TypeError, ValueError):
            return

        if seq > 0:
            with self.lock:
                self.roars.setdefault((match, seq), result)
                if len(self.roars) > 128:
                    del self.roars[next(iter(self.roars))]

    def verify_ranked_match(self, match: dict):
        """
        Verify a Ranked match strictly against board-observed roar results in NETPIE Shadow.
        Never trusts client-submitted scores or hwVerified flags.
        Returns (ok: bool, reason: str, details: dict | None).
        """
        if not bool(match.get("ranked", False)):
            return False, "not_ranked", None
        match_id = match.get("id", "")
        if not isinstance(match_id, str) or not MATCH_ID_RE.fullmatch(match_id):
            return False, "invalid_match_id", None

        try:
            rounds = int(match.get("rounds", 0) or 0)
            roar_ms = int(match.get("roarMs", 0) or 0)
        except (TypeError, ValueError):
            return False, "invalid_ranked_settings", None

        if rounds != RANKED_ROUNDS or roar_ms != RANKED_ROAR_MS:
            return False, "invalid_ranked_settings", None

        turns = match.get("turns")
        expected_turns = RANKED_ROUNDS * 2
        if not isinstance(turns, list) or len(turns) != expected_turns:
            return False, "missing_turns", None

        with self.lock:
            seen_seqs = set()
            previous_seq = 0
            totals = [0, 0]

            for index, t in enumerate(turns):
                if not isinstance(t, dict):
                    return False, "invalid_turn", None
                try:
                    player = int(t.get("player"))
                    rnd = int(t.get("round"))
                    seq = int(t.get("roarSeq"))
                except (TypeError, ValueError):
                    return False, "missing_board_seq", None

                if (player, rnd) != (index % 2, index // 2):
                    return False, "invalid_turn_slot", None
                if seq <= previous_seq:
                    return False, "out_of_order_seq", None
                hw = self.roars.get((match_id, seq))
                if hw is None:
                    return False, "unverified_board_seq", None
                if hw["consumed"]:
                    return False, "replayed_seq", None

                peak = hw["peak"]
                hold = hw["hold"]
                if not (0 <= peak <= 4095 and 0 <= hold <= RANKED_ROAR_MS + 300 and hw["pass"] in (0, 1)):
                    return False, "invalid_board_measurement", None
                if hw["threshold"] != RANKED_TH or hw["duration"] != RANKED_ROAR_MS:
                    return False, "non_ranked_roar_cmd", None

                totals[player] += compute_roar_score(peak, hold, RANKED_TH, RANKED_ROAR_MS, hw["pass"])
                previous_seq = seq
                seen_seqs.add(seq)

            return True, "verified", {
                "score1": totals[0],
                "score2": totals[1],
                "seqs": sorted(seen_seqs),
            }

    def mark_consumed(self, match_id, seqs):
        with self.lock:
            for seq in seqs:
                result = self.roars.get((match_id, seq))
                if result is not None:
                    result["consumed"] = True


class Config:
    def __init__(self):
        self.lock = threading.Lock()
        self.client_id = ""
        self.token = ""
        self.cmd_topic = DEFAULT_CMD_TOPIC
        self.source = "none"

    def configured(self) -> bool:
        with self.lock:
            return bool(
                self.client_id
                and self.token
                and not self.client_id.startswith("YOUR_")
                and not self.token.startswith("YOUR_")
            )

    def auth_header(self) -> str:
        with self.lock:
            return f"Device {self.client_id}:{self.token}"

    def preview(self) -> dict:
        with self.lock:
            cid = self.client_id
            masked = f"{cid[:6]}...{cid[-4:]}" if len(cid) > 12 else ("set" if cid else "")
            ok = bool(
                self.client_id
                and self.token
                and not self.client_id.startswith("YOUR_")
                and not self.token.startswith("YOUR_")
            )
            return {
                "configured": ok,
                "clientIdPreview": masked if ok else "",
                "topic": self.cmd_topic,
                "source": self.source,
            }

    def set(self, client_id: str, token: str, cmd_topic: str = "", source: str = "runtime"):
        with self.lock:
            self.client_id = client_id.strip()
            self.token = token.strip()
            if cmd_topic.strip():
                self.cmd_topic = normalize_rest_topic(cmd_topic)
            self.source = source


def normalize_rest_topic(topic: str) -> str:
    """NETPIE REST /v2/device/message prepends '@msg/' automatically."""
    t = (topic or "").strip()
    if t.startswith("@msg/"):
        t = t[len("@msg/"):]
    t = t.lstrip("/")
    return t or DEFAULT_CMD_TOPIC


CONFIG = Config()
LEDGER = RoarLedger()
SHADOW_CACHE = {"ts": 0.0, "payload": None, "err": None}
SHADOW_LOCK = threading.Lock()
MATCH_LOCK = threading.Lock()


def parse_env_file(path: Path) -> dict:
    vals = {}
    if not path.is_file():
        return vals
    for line in path.read_text(encoding="utf-8", errors="ignore").splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        vals[k.strip()] = v.strip().strip('"').strip("'")
    return vals


def parse_secrets_h(path: Path) -> dict:
    vals = {}
    if not path.is_file():
        return vals
    text = path.read_text(encoding="utf-8", errors="ignore")
    for key in ("NETPIE_CLIENT_ID", "NETPIE_TOKEN", "NETPIE_SECRET"):
        m = re.search(rf'#define\s+{key}\s+"([^"]*)"', text)
        if m:
            vals[key] = m.group(1).strip()
    return vals


def load_credentials(cli_client_id: str = "", cli_token: str = "", cli_topic: str = ""):
    if cli_client_id and cli_token:
        CONFIG.set(cli_client_id, cli_token, cli_topic or DEFAULT_CMD_TOPIC, "cli")
        return

    env_cid = os.environ.get("NETPIE_CLIENT_ID", "").strip()
    env_tok = os.environ.get("NETPIE_TOKEN", "").strip()
    env_top = os.environ.get("NETPIE_CMD_TOPIC", "").strip()
    if env_cid and env_tok:
        CONFIG.set(env_cid, env_tok, cli_topic or env_top or DEFAULT_CMD_TOPIC, "env")
        return

    dotenv = parse_env_file(ENV_PATH)
    if dotenv.get("NETPIE_CLIENT_ID") and dotenv.get("NETPIE_TOKEN"):
        CONFIG.set(
            dotenv["NETPIE_CLIENT_ID"],
            dotenv["NETPIE_TOKEN"],
            cli_topic or dotenv.get("NETPIE_CMD_TOPIC", DEFAULT_CMD_TOPIC),
            "web/.env",
        )
        return

    secrets = parse_secrets_h(SECRETS_H_PATH)
    if secrets.get("NETPIE_CLIENT_ID") and secrets.get("NETPIE_TOKEN"):
        CONFIG.set(
            secrets["NETPIE_CLIENT_ID"],
            secrets["NETPIE_TOKEN"],
            cli_topic or DEFAULT_CMD_TOPIC,
            "secrets.h",
        )


def save_env_file(client_id: str, token: str, topic: str):
    content = (
        "# Auto-saved by web/server.py (gitignored)\n"
        f"NETPIE_CLIENT_ID={client_id}\n"
        f"NETPIE_TOKEN={token}\n"
        f"NETPIE_CMD_TOPIC={topic}\n"
    )
    ENV_PATH.write_text(content, encoding="utf-8")


def is_allowed_cmd(cmd: str) -> bool:
    if not ALLOWED_CMD_RE.match(cmd):
        return False
    return (
        cmd.startswith("SET_TH,")
        or cmd in ("GAME,0", "GAME,1", "GAME,KEEP")
        or cmd.startswith("LED,")
        or cmd.startswith("ROAR,")
        or cmd in ("ROAR_STOP", "PING")
    )


def netpie_request(method: str, url: str, body: bytes = None, content_type: str = None, timeout: float = 5.0):
    headers = {"Authorization": CONFIG.auth_header()}
    if content_type:
        headers["Content-Type"] = content_type
    req = urllib.request.Request(url, data=body, headers=headers, method=method)
    with urllib.request.urlopen(req, timeout=timeout, context=SSL_CTX) as resp:
        return resp.status, resp.read().decode("utf-8", errors="replace")


def fetch_shadow(force: bool = False):
    now = time.time()
    with SHADOW_LOCK:
        if not force and SHADOW_CACHE["payload"] is not None and (now - SHADOW_CACHE["ts"]) < SHADOW_CACHE_TTL_S:
            return SHADOW_CACHE["payload"], None

    if not CONFIG.configured():
        return None, "NETPIE credentials not configured"

    try:
        _, raw = netpie_request("GET", NETPIE_SHADOW_URL, timeout=4.0)
        parsed = json.loads(raw)
    except urllib.error.HTTPError as e:
        err_body = e.read().decode("utf-8", errors="replace")[:200]
        return None, f"NETPIE HTTP {e.code}: {err_body}"
    except Exception as e:
        return None, f"NETPIE connection error: {e}"

    with SHADOW_LOCK:
        SHADOW_CACHE["ts"] = time.time()
        SHADOW_CACHE["payload"] = parsed
        SHADOW_CACHE["err"] = None
    LEDGER.observe_shadow(parsed)
    return parsed, None


def build_status_from_shadow(shadow: dict, match: str = "") -> dict:
    data = shadow.get("data") if isinstance(shadow.get("data"), dict) else {}
    now_ms = int(time.time() * 1000)

    modified = shadow.get("modified") or shadow.get("timestamp") or 0
    try:
        modified = int(modified)
    except (TypeError, ValueError):
        modified = 0
    if 0 < modified < 10**12:
        modified *= 1000  # convert seconds -> ms if needed

    age_ms = (now_ms - modified) if modified > 0 else 999999
    stm_flag = int(data.get("stm", 0) or 0)
    online = bool(stm_flag) and (age_ms < ONLINE_STALE_MS)

    leaderboard = data.get("leaderboard")
    if not isinstance(leaderboard, list):
        leaderboard = []

    mode = int(data.get("mode", 0) or 0)
    monitor_amp = data.get("amp")
    amp_val = int(monitor_amp or 0)
    game_amp = int(data.get("gameAmp", amp_val) or 0)
    monitor_active = bool(data.get("monitor_active", 1 if (online and mode == 0) else 0))
    owns_game = bool(match) and match == data.get("game_session") and online and mode == 1

    return {
        "online": online,
        "cloud": True,
        "configured": True,
        "source": "NETPIE",
        "shadowAgeMs": max(0, age_ms),
        "amp": game_amp if mode == 1 else amp_val,
        "monitorAmp": amp_val if online and monitor_amp is not None else None,
        "gameAmp": game_amp,
        "peak": int(data.get("peak", 0) or 0),
        "warn": int(data.get("warn", 200) or 200),
        "alert": int(data.get("alert", 400) or 400),
        "state": int(data.get("state", 0) or 0),
        "mode": mode if online and mode in (0, 1) else None,
        "monitorActive": online and monitor_active,
        "noise_events": int(data.get("noise_events", 0) or 0) if online else None,
        "game_encoder_steps": data.get("game_encoder_steps") if online else None,
        "ownsGame": owns_game,
        "roarSeq": int(data.get("roarSeq", 0) or 0),
        "roarPeak": int(data.get("roarPeak", 0) or 0),
        "roarHold": int(data.get("roarHold", 0) or 0),
        "roarPass": int(data.get("roarPass", 0) or 0),
        "roarForMatch": owns_game and match == data.get("roar_match"),
        "btnSeq": int(data.get("btnSeq", 0) or 0),
        "leaderboard": leaderboard,
        "lastMatch": data.get("lastMatch"),
    }


def publish_cmd_to_netpie(cmd: str, match: str = ""):
    if not CONFIG.configured():
        return False, "NETPIE credentials not configured"
    topic = normalize_rest_topic(CONFIG.cmd_topic)
    url = f"{NETPIE_MSG_URL}?topic={urllib.parse.quote(topic, safe='/')}"
    try:
        payload = f"{match}|{cmd}" if match else cmd
        status, _ = netpie_request("PUT", url, body=payload.encode("utf-8"), content_type="text/plain", timeout=4.0)
        print(f"[WEB -> NETPIE] {cmd} (topic={topic} -> @msg/{topic}) -> HTTP {status}", flush=True)
        return True, None
    except urllib.error.HTTPError as e:
        err_body = e.read().decode("utf-8", errors="replace")[:200]
        print(f"[WEB -> NETPIE] {cmd} FAILED: HTTP {e.code} {err_body}", flush=True)
        return False, f"NETPIE HTTP {e.code}: {err_body}"
    except Exception as e:
        print(f"[WEB -> NETPIE] {cmd} ERROR: {e}", flush=True)
        return False, str(e)


def save_match_to_netpie(match: dict):
    shadow, err = fetch_shadow(force=True)
    if err:
        return None, err

    data = shadow.get("data") if isinstance(shadow.get("data"), dict) else {}
    existing = data.get("leaderboard")
    if not isinstance(existing, list):
        existing = []

    match_id = match["id"]
    previous = data.get("lastMatch")
    if isinstance(previous, dict) and match_id == previous.get("id"):
        return {
            "ok": True,
            "duplicate": True,
            "rankedApplied": previous.get("verified", False),
            "verifyReason": previous.get("verifyReason"),
            "leaderboard": existing,
            "lastMatch": previous,
        }, None

    ranked_req = match["ranked"]
    verified_ok, verify_reason, verified_info = LEDGER.verify_ranked_match(match)

    p1_name = str(match.get("p1", "P1")).strip()[:20] or "P1"
    p2_name = str(match.get("p2", "P2")).strip()[:20] or "P2"

    if verified_ok:
        score1 = verified_info["score1"]
        score2 = verified_info["score2"]
        winner = "DRAW" if score1 == score2 else (p1_name if score1 > score2 else p2_name)
    else:
        score1, score2 = match["score1"], match["score2"]
        winner = "DRAW" if score1 == score2 else (p1_name if score1 > score2 else p2_name)

    best_by_name = {}
    for entry in existing:
        if isinstance(entry, dict) and entry.get("name"):
            name = str(entry["name"]).strip()[:20]
            score = int(entry.get("score", 0) or 0)
            if name and (name not in best_by_name or score > best_by_name[name]):
                best_by_name[name] = score

    if verified_ok:
        for name, score in ((p1_name, score1), (p2_name, score2)):
            if name and score > 0:
                if name not in best_by_name or score > best_by_name[name]:
                    best_by_name[name] = score

    sorted_lb = sorted(
        [{"name": k, "score": v} for k, v in best_by_name.items()],
        key=lambda x: (-x["score"], x["name"]),
    )[:10]

    lb_text = "\n".join(f"{i+1}. {r['name']} — {r['score']}" for i, r in enumerate(sorted_lb))
    last_match = {
        "id": match_id,
        "p1": p1_name,
        "p2": p2_name,
        "score1": score1,
        "score2": score2,
        "winner": winner,
        "ranked": ranked_req,
        "verified": verified_ok,
        "verifyReason": verify_reason,
        "ts": int(time.time()),
    }

    shadow_update = {"lastMatch": last_match}
    if verified_ok:
        shadow_update["leaderboard"] = sorted_lb
        shadow_update["leaderboard_text"] = lb_text

    payload = json.dumps({"data": shadow_update}).encode("utf-8")

    try:
        status, _ = netpie_request(
            "PUT", NETPIE_SHADOW_URL, body=payload, content_type="application/json", timeout=5.0
        )
        if verified_ok:
            LEDGER.mark_consumed(match_id, verified_info["seqs"])
        tag = "RANKED-VERIFIED" if verified_ok else f"UNRANKED({verify_reason})"
        print(
            f"[MATCH -> NETPIE] Saved {tag} match "
            f"({p1_name} {score1} vs {p2_name} {score2}) -> HTTP {status}",
            flush=True,
        )
        with SHADOW_LOCK:
            SHADOW_CACHE["ts"] = 0.0
        return {
            "ok": True,
            "rankedApplied": verified_ok,
            "verifyReason": verify_reason,
            "verifiedScores": [score1, score2] if verified_ok else None,
            "leaderboard": sorted_lb,
            "lastMatch": last_match,
        }, None
    except urllib.error.HTTPError as e:
        err_body = e.read().decode("utf-8", errors="replace")[:200]
        return None, f"NETPIE HTTP {e.code}: {err_body}"
    except Exception as e:
        return None, str(e)


class DeciBooHandler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        # Suppress noisy /api/status polling logs; commands & errors are printed explicitly.
        if args and "/api/status" in str(args[0]):
            return
        super().log_message(fmt, *args)

    def send_json(self, obj: dict, code: int = 200):
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def read_body(self) -> dict:
        try:
            length = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            return {}
        if length <= 0 or length > 65536:
            return {}
        raw = self.rfile.read(length).decode("utf-8", errors="replace")
        if self.headers.get_content_type() == "application/x-www-form-urlencoded":
            return {key: values[0] for key, values in urllib.parse.parse_qs(raw).items()}
        try:
            data = json.loads(raw)
            return data if isinstance(data, dict) else {}
        except json.JSONDecodeError:
            return {}

    def allow_config_request(self, *, write=False):
        # Use the actual listener address and port to reject unrelated Host names.
        # Matching Origin to an unchecked Host would allow DNS rebinding.
        address, port = self.connection.getsockname()[:2]
        ip = ipaddress.ip_address(address)
        hosts = [f"[{ip}]" if ip.version == 6 else str(ip)]
        if ip.is_loopback:
            hosts.append("localhost")
        bind_host = getattr(self.server, "configured_host", "").lower()
        if bind_host and bind_host not in ("0.0.0.0", "::"):
            hosts.append(bind_host)
        origins = {f"http://{host}" + (f":{port}" if port != 80 else "") for host in hosts}
        host_headers = self.headers.get_all("Host", [])
        origin_headers = self.headers.get_all("Origin", [])
        fetch_site = self.headers.get("Sec-Fetch-Site")
        origin = f"http://{host_headers[0].lower()}" if len(host_headers) == 1 else ""
        if port == 80:
            origin = origin.removesuffix(":80")
        if (
            origin not in origins
            or (origin_headers and origin_headers != [origin])
            or (write and not origin_headers)
            or fetch_site not in (None, "same-origin", "none")
        ):
            self.send_json({"ok": False, "error": "Config requires a same-origin request"}, code=403)
            return False
        if write and self.headers.get_content_type() != "application/json":
            self.send_json({"ok": False, "error": "Config requires application/json"}, code=415)
            return False
        return True

    def send_command(self, cmd: str, match: str):
        game_command = cmd != "PING" and not cmd.startswith("SET_TH,")
        if not is_allowed_cmd(cmd) or (game_command and not MATCH_ID_RE.fullmatch(match)):
            self.send_json({"ok": False, "error": "Invalid command or match"}, code=400)
            return
        ok, err = publish_cmd_to_netpie(cmd, match if game_command else "")
        if not ok:
            self.send_json({"ok": False, "error": err}, code=502)
            return
        self.send_json({"ok": True, "cmd": cmd, "via": "NETPIE"})

    def do_GET(self):
        parsed = urllib.parse.urlsplit(self.path)
        path = parsed.path
        qs = urllib.parse.parse_qs(parsed.query)

        if path in ("/", "/index.html", "/game.html"):
            if not GAME_HTML_PATH.is_file():
                self.send_error(404, "web/game.html not found")
                return
            html = GAME_HTML_PATH.read_bytes()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Length", str(len(html)))
            self.end_headers()
            self.wfile.write(html)
            return

        if path == "/api/config":
            if self.allow_config_request():
                self.send_json(CONFIG.preview())
            return

        if path == "/api/status":
            if not CONFIG.configured():
                self.send_json(
                    {
                        "online": False,
                        "cloud": True,
                        "configured": False,
                        "source": "NETPIE",
                        "error": "NETPIE credentials not configured",
                    }
                )
                return
            shadow, err = fetch_shadow()
            if err:
                self.send_json(
                    {
                        "online": False,
                        "cloud": True,
                        "configured": True,
                        "source": "NETPIE",
                        "error": err,
                    }
                )
                return
            self.send_json(build_status_from_shadow(shadow, qs.get("match", [""])[0]))
            return

        if path == "/api/cmd":
            cmd = (qs.get("c", [""])[0]).strip()
            self.send_command(cmd, qs.get("match", [""])[0])
            return

        if path == "/api/set":
            raw_th = (qs.get("th", [""])[0]).strip()
            try:
                th = max(100, min(4000, int(raw_th)))
            except ValueError:
                self.send_json({"ok": False, "error": "Invalid threshold"}, code=400)
                return
            ok, err = publish_cmd_to_netpie(f"SET_TH,{th}")
            if not ok:
                self.send_json({"ok": False, "error": err}, code=502)
                return
            self.send_json({"ok": True, "alert": th, "via": "NETPIE"})
            return

        if path == "/api/leaderboard":
            shadow, err = fetch_shadow()
            if err:
                self.send_json({"leaderboard": [], "error": err}, code=502)
                return
            status = build_status_from_shadow(shadow)
            self.send_json({"leaderboard": status["leaderboard"], "lastMatch": status["lastMatch"]})
            return

        self.send_error(404, "Not Found")

    def do_POST(self):
        parsed = urllib.parse.urlsplit(self.path)
        path = parsed.path

        if path == "/api/config":
            if not self.allow_config_request(write=True):
                return
            body = self.read_body()
            cid = str(body.get("clientId", "")).strip()
            tok = str(body.get("token", "")).strip()
            top = str(body.get("topic", DEFAULT_CMD_TOPIC)).strip() or DEFAULT_CMD_TOPIC
            if not cid or not tok:
                self.send_json({"ok": False, "error": "Client ID and Token are required"}, code=400)
                return
            CONFIG.set(cid, tok, top, "web-ui")
            LEDGER.reset()
            try:
                save_env_file(cid, tok, top)
            except OSError as e:
                print(f"[WARN] Could not write web/.env: {e}", flush=True)
            with SHADOW_LOCK:
                SHADOW_CACHE["ts"] = 0.0
            self.send_json({"ok": True, **CONFIG.preview()})
            return

        if path == "/api/cmd":
            qs = urllib.parse.parse_qs(parsed.query)
            body = self.read_body()
            cmd = str(body.get("c") or qs.get("c", [""])[0]).strip()
            match = str(body.get("match") or qs.get("match", [""])[0])
            self.send_command(cmd, match)
            return

        if path == "/api/matches":
            body = self.read_body()
            try:
                match_id = str(body["id"])
                p1 = str(body["p1"]).strip()
                p2 = str(body["p2"]).strip()
                score1, score2 = int(body["score1"]), int(body["score2"])
                rounds = int(body["rounds"])
                duration = int(body.get("duration") or body["roarMs"])
                ranked = int(body["ranked"])
                turns = body.get("turns", [])
                if isinstance(turns, str):
                    turns = json.loads(turns)
            except (KeyError, TypeError, ValueError):
                self.send_json({"ok": False, "error": "Invalid match"}, code=400)
                return
            if (not MATCH_ID_RE.fullmatch(match_id) or not p1 or not p2 or p1 == p2 or
                    max(len(p1), len(p2)) > 20 or not 1 <= rounds <= 6 or
                    duration not in (2000, 3000, 4000) or ranked not in (0, 1) or
                    not (0 <= score1 <= rounds * 510 and 0 <= score2 <= rounds * 510)):
                self.send_json({"ok": False, "error": "Invalid match"}, code=400)
                return
            body = {"id": match_id, "p1": p1, "p2": p2, "score1": score1, "score2": score2,
                    "rounds": rounds, "roarMs": duration, "ranked": bool(ranked), "turns": turns}
            with MATCH_LOCK:
                res, err = save_match_to_netpie(body)
            if err:
                self.send_json({"ok": False, "error": err}, code=502)
                return
            self.send_json(res)
            return

        self.send_error(404, "Not Found")


def main():
    parser = argparse.ArgumentParser(description="Deci-Boo! NETPIE 2020 Cloud Web Server")
    parser.add_argument("--host", default="127.0.0.1", help="Host to bind (default: 127.0.0.1)")
    parser.add_argument("--port", type=int, default=int(os.environ.get("PORT", "8000")), help="Port (default: 8000)")
    parser.add_argument("--client-id", default="", help="NETPIE 2020 Device Client ID")
    parser.add_argument("--token", default="", help="NETPIE 2020 Device Token")
    parser.add_argument("--topic", default="", help=f"NETPIE command topic (default: {DEFAULT_CMD_TOPIC})")
    args = parser.parse_args()

    load_credentials(args.client_id, args.token, args.topic)
    info = CONFIG.preview()

    print("=" * 60)
    print("  Deci-Boo! Cloud Web Server (NETPIE 2020 Bridge)")
    print(f"  Open in browser: http://localhost:{args.port}/")
    if info["configured"]:
        print(f"  NETPIE Device  : {info['clientIdPreview']} (loaded from {info['source']})")
        print(f"  Command Topic  : {info['topic']}")
    else:
        print("  NETPIE Device  : NOT CONFIGURED YET")
        print("  -> Fill in web/.env or the sketch's secrets.h, then restart")
    print("=" * 60, flush=True)

    srv = ThreadingHTTPServer((args.host, args.port), DeciBooHandler)
    srv.configured_host = args.host
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        print("\nShutting down...")
        srv.server_close()


if __name__ == "__main__":
    main()
