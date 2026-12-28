#!/usr/bin/env python3
"""WLED highlight for filament spool locations during the inventory search.

Host-side port of Bambuddy's ``wled_spool_search`` service/schemas/manager for
the ESP32-P4 simulator (stdlib only). Maps each spool's free-text storage
location (``{shelf} Row {row} Col {col}`` by default) onto a zigzag shelf grid
and drives the shelf's WLED controller/segment through its JSON API.

WLED visual options mirror BambuTagger-BuddySearch:
  * row-by-row zigzag wiring starting at the top left,
  * ``pixels_per_spool`` consecutive LEDs per spool,
  * configured highlight colour or spool colour (Bambuddy rgba),
  * ``pulse`` fades between 28 % and 100 % over 1.6 s.
"""
from __future__ import annotations

import ipaddress
import json
import math
import re
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field

DEFAULT_LOCATION_FORMAT = "{shelf} Row {row} Col {col}"
DEFAULT_HIGHLIGHT_COLOR = "#00E676"

MAX_SHELVES = 4
MAX_LEDS_PER_SHELF = 300
MAX_ROWS = 12
MAX_COLS = 12
MAX_PIXELS_PER_SPOOL = 8
MAX_SEGMENT_ID = 31

COLOR_RE = re.compile(r"^#[0-9A-Fa-f]{6}$")

PULSE_PERIOD_SECONDS = 1.6
PULSE_MIN_FACTOR = 0.28
PULSE_MAX_FACTOR = 1.0
MAX_COLORS_PER_REQUEST = 256
DEFAULT_HIGHLIGHT_RGB: tuple[int, int, int] = (0x00, 0xE6, 0x76)

_METADATA_HOSTNAMES = {
    "metadata",
    "metadata.google.internal",
    "instance-data",
    "metadata.azure.internal",
}
_METADATA_IPS = {
    ipaddress.ip_address("169.254.169.254"),
    ipaddress.ip_address("169.254.170.2"),
    ipaddress.ip_address("192.0.0.192"),
    ipaddress.ip_address("100.100.100.200"),
    ipaddress.ip_address("fd00:ec2::254"),
}


class LocationFormatError(ValueError):
    """The location template does not contain the required placeholders."""


class WledResponseError(RuntimeError):
    """WLED returned a response that is not a JSON object."""


class WledHttpStatusError(RuntimeError):
    def __init__(self, status_code: int) -> None:
        super().__init__(f"WLED returned HTTP {status_code}")
        self.status_code = status_code


class WledConnectionError(RuntimeError):
    """WLED could not be reached / did not answer."""


def default_config() -> dict:
    return {
        "enabled": False,
        "location_format": DEFAULT_LOCATION_FORMAT,
        "brightness": 100,
        "color": DEFAULT_HIGHLIGHT_COLOR,
        "pulse": True,
        "spool_color": False,
        "shelves": [],
    }


# ---- WLED URL validation ----------------------------------------------------

def _url_hostname(parsed: urllib.parse.ParseResult) -> str:
    host = parsed.hostname or ""
    if "%" in host:
        raise ValueError("WLED URL must not use an IPv6 zone id")
    return host


def assert_safe_lan_service_url(url: str) -> None:
    parsed = urllib.parse.urlparse(url)
    if parsed.scheme.lower() not in ("http", "https"):
        raise ValueError("WLED URL must use http or https")
    hostname = _url_hostname(parsed)
    if not hostname:
        raise ValueError("WLED URL must include a hostname")
    if not hostname.isascii():
        raise ValueError("WLED URL must use an ASCII host name")
    if hostname.lower() in _METADATA_HOSTNAMES:
        raise ValueError("WLED URL must not point to a cloud metadata endpoint")
    standard_ipv4 = bool(re.fullmatch(r"\d{1,3}(?:\.\d{1,3}){3}", hostname))
    numeric_like = bool(re.fullmatch(r"(?:0[xX][0-9a-fA-F]+|\d+)(?:\.(?:0[xX][0-9a-fA-F]+|\d+))*", hostname))
    if numeric_like and not standard_ipv4:
        raise ValueError("WLED URL must not use numeric-encoded IP addresses; use standard dotted-decimal notation")
    try:
        addr = ipaddress.ip_address(hostname)
    except ValueError:
        if standard_ipv4:
            raise ValueError("WLED URL contains an invalid IPv4 address") from None
        return  # symbolic hostname
    if isinstance(addr, ipaddress.IPv6Address) and addr.ipv4_mapped is not None:
        addr = addr.ipv4_mapped
    if addr in _METADATA_IPS:
        raise ValueError("WLED URL must not point to a cloud metadata endpoint")
    if addr.is_multicast or addr.is_unspecified:
        raise ValueError("WLED URL must not point to a multicast or unspecified address")
    if isinstance(addr, ipaddress.IPv4Address) and addr.is_link_local:
        raise ValueError("WLED URL must not point to a link-local address (169.254.x.x)")


def normalize_wled_url(value: object, *, required: bool = False) -> str | None:
    if value is None:
        if required:
            raise ValueError("WLED URL is required")
        return None
    if not isinstance(value, str):
        raise ValueError("WLED URL must be a string")
    if len(value) > 500:
        raise ValueError("WLED URL must be at most 500 characters")
    normalized = value.strip().rstrip("/")
    if not normalized:
        if required:
            raise ValueError("WLED URL is required")
        return None
    assert_safe_lan_service_url(normalized)
    parsed = urllib.parse.urlparse(normalized)
    if parsed.username is not None or parsed.password is not None:
        raise ValueError("WLED URL must not include credentials")
    return normalized


# ---- Location format --------------------------------------------------------

def compile_location_format(fmt: str) -> tuple[tuple[str, str], ...]:
    if not isinstance(fmt, str) or not fmt:
        raise LocationFormatError("Location format must not be empty")
    tokens: list[tuple[str, str]] = []
    literal: list[str] = []
    counts = {"shelf": 0, "row": 0, "col": 0}
    i = 0
    length = len(fmt)
    while i < length:
        char = fmt[i]
        if char == "{":
            end = fmt.find("}", i + 1)
            if end == -1:
                raise LocationFormatError("Location format has an unclosed '{'")
            name = fmt[i + 1:end]
            if name not in counts:
                raise LocationFormatError(
                    f"Unknown placeholder '{{{name}}}' in location format; allowed: {{shelf}}, {{row}}, {{col}}")
            if literal:
                tokens.append(("lit", "".join(literal)))
                literal.clear()
            counts[name] += 1
            tokens.append((name, ""))
            i = end + 1
        elif char == "}":
            raise LocationFormatError("Location format has an unmatched '}'")
        else:
            literal.append(char)
            i += 1
    if literal:
        tokens.append(("lit", "".join(literal)))
    if any(count != 1 for count in counts.values()):
        raise LocationFormatError("Location format must contain {shelf}, {row} and {col} exactly once each")
    return tuple(tokens)


def validate_location_format(value: str) -> str:
    fmt = value.strip()
    compile_location_format(fmt)
    return fmt


# ---- Config validation ------------------------------------------------------

def _require_bool(raw: dict, key: str, default: bool) -> bool:
    if key not in raw:
        return default
    value = raw[key]
    if not isinstance(value, bool):
        raise ValueError(f"{key}: Input should be a valid boolean")
    return value


def _require_int(raw: dict, key: str, default: int, *, low: int | None = None,
                 high: int | None = None) -> int:
    if key not in raw:
        return default
    value = raw[key]
    if isinstance(value, bool) or not isinstance(value, int):
        raise ValueError(f"{key}: Input should be a valid integer")
    if low is not None and value < low:
        raise ValueError(f"{key}: Input should be greater than or equal to {low}")
    if high is not None and value > high:
        raise ValueError(f"{key}: Input should be less than or equal to {high}")
    return value


def _validate_shelf(raw: object) -> dict:
    if not isinstance(raw, dict):
        raise ValueError("Shelf input should be a valid object")
    name_raw = raw.get("name")
    if not isinstance(name_raw, str):
        raise ValueError("Shelf name: Input should be a valid string")
    if len(name_raw) > 100:
        raise ValueError("Shelf name: String should have at most 100 characters")
    name = name_raw.strip()
    if not name:
        raise ValueError("Shelf name must not be empty")
    enabled = _require_bool(raw, "enabled", True)
    url_raw = raw.get("url")
    if url_raw is not None and not isinstance(url_raw, str):
        raise ValueError("WLED URL must be a string")
    url = normalize_wled_url(url_raw)
    segment_id = _require_int(raw, "segment_id", 0, low=0, high=MAX_SEGMENT_ID)
    rows = _require_int(raw, "rows", 4, low=1, high=MAX_ROWS)
    cols = _require_int(raw, "cols", 5, low=1, high=MAX_COLS)
    pps = _require_int(raw, "pixels_per_spool", 2, low=1, high=MAX_PIXELS_PER_SPOOL)
    if enabled and not url:
        raise ValueError(f"Shelf '{name}': WLED URL is required when the shelf is enabled")
    leds = rows * cols * pps
    if leds > MAX_LEDS_PER_SHELF:
        raise ValueError(f"Shelf '{name}' has {leds} LEDs; at most {MAX_LEDS_PER_SHELF} are allowed")
    return {
        "name": name,
        "enabled": enabled,
        "url": url,
        "segment_id": segment_id,
        "rows": rows,
        "cols": cols,
        "pixels_per_spool": pps,
    }


def validate_config_payload(payload: object) -> dict:
    if not isinstance(payload, dict):
        raise ValueError("Input should be a valid object")
    enabled = _require_bool(payload, "enabled", False)
    location_format_raw = payload.get("location_format", DEFAULT_LOCATION_FORMAT)
    if not isinstance(location_format_raw, str):
        raise ValueError("location_format: Input should be a valid string")
    if len(location_format_raw) > 200:
        raise ValueError("location_format: String should have at most 200 characters")
    location_format = validate_location_format(location_format_raw)
    brightness = _require_int(payload, "brightness", 100, low=0, high=100)
    color_raw = payload.get("color", DEFAULT_HIGHLIGHT_COLOR)
    if not isinstance(color_raw, str):
        raise ValueError("color: Input should be a valid string")
    color = color_raw.strip()
    if not COLOR_RE.match(color):
        raise ValueError("Highlight colour must be in #RRGGBB format")
    color = color.upper()
    pulse = _require_bool(payload, "pulse", True)
    spool_color = _require_bool(payload, "spool_color", False)
    shelves_raw = payload.get("shelves", [])
    if not isinstance(shelves_raw, list):
        raise ValueError("shelves: Input should be a valid list")
    if len(shelves_raw) > MAX_SHELVES:
        raise ValueError(f"List should have at most {MAX_SHELVES} items")
    shelves: list[dict] = []
    names: set[str] = set()
    endpoints: set[tuple[str, int]] = set()
    for item in shelves_raw:
        shelf = _validate_shelf(item)
        name_key = shelf["name"].casefold()
        if name_key in names:
            raise ValueError(f"Shelf name '{shelf['name']}' is used more than once")
        names.add(name_key)
        if shelf["enabled"] and shelf["url"]:
            endpoint = (shelf["url"], shelf["segment_id"])
            if endpoint in endpoints:
                raise ValueError(
                    f"Shelf '{shelf['name']}': WLED URL and segment {shelf['segment_id']} are already used by another shelf")
            endpoints.add(endpoint)
        shelves.append(shelf)
    return {
        "enabled": enabled,
        "location_format": location_format,
        "brightness": brightness,
        "color": color,
        "pulse": pulse,
        "spool_color": spool_color,
        "shelves": shelves,
    }


# ---- Location parsing -------------------------------------------------------

def _match_literal(literal: str, text: str, pos: int) -> int | None:
    i = 0
    p = pos
    n = len(literal)
    while i < n:
        char = literal[i]
        if char.isspace():
            while i < n and literal[i].isspace():
                i += 1
            while p < len(text) and text[p].isspace():
                p += 1
        else:
            if p >= len(text) or text[p].casefold() != char.casefold():
                return None
            p += 1
            i += 1
    return p


def _match_tokens(tokens: tuple[tuple[str, str], ...], index: int, text: str, pos: int,
                  shelf: str, row: int, col: int) -> tuple[str, int, int] | None:
    if index >= len(tokens):
        while pos < len(text) and text[pos].isspace():
            pos += 1
        return (shelf, row, col) if pos == len(text) else None
    kind, literal = tokens[index]
    if kind == "lit":
        next_pos = _match_literal(literal, text, pos)
        if next_pos is None:
            return None
        return _match_tokens(tokens, index + 1, text, next_pos, shelf, row, col)
    if kind == "shelf":
        start = pos
        while start < len(text) and text[start].isspace():
            start += 1
        for end in range(start + 1, len(text) + 1):
            candidate = text[start:end].strip()
            if not candidate:
                continue
            matched = _match_tokens(tokens, index + 1, text, end, candidate, row, col)
            if matched is not None:
                return matched
        return None
    p = pos
    while p < len(text) and text[p].isspace():
        p += 1
    value = 0
    for _ in range(3):
        if p >= len(text) or not ("0" <= text[p] <= "9"):
            break
        value = value * 10 + (ord(text[p]) - 48)
        p += 1
        if value <= 0:
            continue
        if kind == "row":
            matched = _match_tokens(tokens, index + 1, text, p, shelf, value, col)
        else:
            matched = _match_tokens(tokens, index + 1, text, p, shelf, row, value)
        if matched is not None:
            return matched
    return None


def parse_spool_location(location: str | None,
                         location_format: str = DEFAULT_LOCATION_FORMAT) -> tuple[str, int, int] | None:
    raw = (location or "").strip()
    if not raw:
        return None
    try:
        tokens = compile_location_format(location_format)
    except LocationFormatError:
        tokens = compile_location_format(DEFAULT_LOCATION_FORMAT)
    result = _match_tokens(tokens, 0, raw, 0, "", 0, 0)
    if result is None:
        return None
    shelf, row, col = result
    if not shelf or row <= 0 or col <= 0:
        return None
    return shelf, row, col


def cell_first_led(row: int, col: int, rows: int, cols: int, pixels_per_spool: int) -> int | None:
    if row < 1 or row > rows or col < 1 or col > cols or pixels_per_spool < 1:
        return None
    r = row - 1
    c = col - 1
    col_order = c if r % 2 == 0 else cols - 1 - c
    return (r * cols + col_order) * pixels_per_spool


# ---- Colours, pulse and WLED payloads --------------------------------------

def parse_hex_color(value: str | None, fallback: tuple[int, int, int]) -> tuple[int, int, int]:
    if not value:
        return fallback
    text = value.strip().lstrip("#")
    if len(text) < 6:
        return fallback
    text = text[:6]
    try:
        return int(text[0:2], 16), int(text[2:4], 16), int(text[4:6], 16)
    except ValueError:
        return fallback


def pulse_factor(pulse: bool, now: float) -> float:
    if not pulse:
        return 1.0
    phase = (now % PULSE_PERIOD_SECONDS) / PULSE_PERIOD_SECONDS
    return PULSE_MIN_FACTOR + (PULSE_MAX_FACTOR - PULSE_MIN_FACTOR) * (0.5 - 0.5 * math.cos(phase * 2.0 * math.pi))


def scale_color(rgb: tuple[int, int, int], brightness: int, factor: float) -> str:
    scale = max(0, min(100, brightness)) / 100.0 * factor
    r, g, b = (max(0, min(255, int(round(channel * scale)))) for channel in rgb)
    return f"{r:02X}{g:02X}{b:02X}"


@dataclass(frozen=True)
class SpoolRef:
    id: int
    storage_location: str | None
    rgba: str | None


@dataclass(frozen=True)
class Placement:
    first_led: int
    pixels: int
    rgb: tuple[int, int, int]


@dataclass(frozen=True)
class SegmentChannel:
    url: str
    segment_id: int
    shelf_name: str
    led_count: int
    placements: tuple[Placement, ...]


@dataclass
class HighlightPlan:
    channels_by_url: dict[str, list[SegmentChannel]] = field(default_factory=dict)
    located_spools: int = 0
    shelf_hits: list[tuple[str, int]] = field(default_factory=list)


def build_highlight_plan(config: dict, spools: list[SpoolRef]) -> HighlightPlan:
    plan = HighlightPlan()
    enabled_shelves = [s for s in config.get("shelves", []) if s.get("enabled") and s.get("url")]
    if not config.get("enabled") or not enabled_shelves or not spools:
        return plan
    try:
        tokens = compile_location_format(config.get("location_format", DEFAULT_LOCATION_FORMAT))
    except LocationFormatError:
        tokens = compile_location_format(DEFAULT_LOCATION_FORMAT)
    highlight_rgb = parse_hex_color(config.get("color"), DEFAULT_HIGHLIGHT_RGB)
    shelf_index_by_name: dict[str, int] = {}
    for idx, shelf in enumerate(enabled_shelves):
        shelf_index_by_name.setdefault(shelf["name"].strip().casefold(), idx)
    placements: list[list[Placement]] = [[] for _ in enabled_shelves]
    hits: list[set[int]] = [set() for _ in enabled_shelves]
    located: set[int] = set()
    for spool in spools:
        if not spool.storage_location:
            continue
        raw = spool.storage_location.strip()
        if not raw:
            continue
        parsed = _match_tokens(tokens, 0, raw, 0, "", 0, 0)
        if parsed is None:
            continue
        shelf_name, row, col = parsed
        shelf_idx = shelf_index_by_name.get(shelf_name.strip().casefold())
        if shelf_idx is None:
            continue
        shelf = enabled_shelves[shelf_idx]
        first_led = cell_first_led(row, col, shelf["rows"], shelf["cols"], shelf["pixels_per_spool"])
        if first_led is None:
            continue
        rgb = highlight_rgb
        if config.get("spool_color"):
            rgb = parse_hex_color(spool.rgba, highlight_rgb)
        placements[shelf_idx].append(Placement(first_led, shelf["pixels_per_spool"], rgb))
        hits[shelf_idx].add(spool.id)
        located.add(spool.id)
    for idx, shelf in enumerate(enabled_shelves):
        if not placements[idx] or not shelf.get("url"):
            continue
        channel = SegmentChannel(
            url=shelf["url"],
            segment_id=shelf["segment_id"],
            shelf_name=shelf["name"],
            led_count=shelf["rows"] * shelf["cols"] * shelf["pixels_per_spool"],
            placements=tuple(placements[idx]),
        )
        plan.channels_by_url.setdefault(shelf["url"], []).append(channel)
        plan.shelf_hits.append((shelf["name"], len(hits[idx])))
    plan.located_spools = len(located)
    return plan


def render_channel_leds(channel: SegmentChannel, config: dict, factor: float) -> list[str]:
    leds = ["000000"] * channel.led_count
    for placement in channel.placements:
        color = scale_color(placement.rgb, int(config.get("brightness", 100)), factor)
        for offset in range(placement.pixels):
            index = placement.first_led + offset
            if 0 <= index < channel.led_count:
                leds[index] = color
    return leds


def build_frame_payloads(channels: list[SegmentChannel], config: dict, factor: float) -> list[dict]:
    payloads: list[dict] = []
    current: list[dict] = []
    current_size = 0

    def flush() -> None:
        nonlocal current, current_size
        if current:
            payloads.append({"seg": current})
            current = []
            current_size = 0

    for channel in channels:
        leds = render_channel_leds(channel, config, factor)
        for start in range(0, len(leds), MAX_COLORS_PER_REQUEST):
            chunk = leds[start:start + MAX_COLORS_PER_REQUEST]
            led_array: list = [start, *chunk] if start > 0 else chunk
            if current and current_size + len(chunk) > MAX_COLORS_PER_REQUEST:
                flush()
            current.append({"id": channel.segment_id, "i": led_array})
            current_size += len(chunk)
    flush()
    return payloads


# ---- HTTP client and manager -------------------------------------------------

def _http_json(url: str, *, payload: dict | None = None, timeout: float = 3.0) -> tuple[int, dict]:
    data = None
    headers = {"Accept": "application/json"}
    if payload is not None:
        data = json.dumps(payload, separators=(",", ":")).encode("utf-8")
        headers["Content-Type"] = "application/json"
    request = urllib.request.Request(url, data=data, method="POST" if payload is not None else "GET", headers=headers)
    try:
        with urllib.request.urlopen(request, timeout=timeout) as response:
            raw = response.read(131072)
            status = getattr(response, "status", 200)
    except urllib.error.HTTPError as exc:
        raise WledHttpStatusError(exc.code) from exc
    except Exception as exc:  # noqa: BLE001
        raise WledConnectionError(str(exc)) from exc
    try:
        body = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise WledResponseError("response is not valid JSON") from exc
    if not isinstance(body, dict):
        raise WledResponseError("response must be a JSON object")
    return status, body


class WLEDSpoolSearchManager:
    """Owns the active search highlight, its pulse thread and WLED calls."""

    def __init__(self, *, debounce_seconds: float = 0.12, tick_seconds: float = 0.1,
                 retry_seconds: float = 2.0) -> None:
        self.debounce_seconds = debounce_seconds
        self.tick_seconds = tick_seconds
        self.retry_seconds = retry_seconds
        self._lock = threading.RLock()
        self._config = default_config()
        self._active_ids: tuple[int, ...] = ()
        self._active_spools: list[SpoolRef] = []
        self._channels_by_url: dict[str, list[SegmentChannel]] = {}
        self._located_spools = 0
        self._shelf_hits: list[tuple[str, int]] = []
        self._touched: set[tuple[str, int]] = set()
        self._powered_on: set[str] = set()
        self._retry_after: dict[str, float] = {}
        self._failures: dict[str, int] = {}
        self._unreachable: set[str] = set()
        self._generation = 0
        self._stopped = False

    @property
    def config(self) -> dict:
        with self._lock:
            return json.loads(json.dumps(self._config))

    def configure(self, config: dict) -> dict:
        with self._lock:
            self._config = json.loads(json.dumps(config))
            self._retry_after.clear()
            self._failures.clear()
            self._reschedule_locked()
            return self.config

    def reset(self) -> None:
        with self._lock:
            self._config = default_config()
            self._active_ids = ()
            self._active_spools = []
            self._retry_after.clear()
            self._failures.clear()
            self._unreachable.clear()
            self._reschedule_locked()

    def clear(self) -> dict:
        return self.set_search([], [])

    def set_search(self, spool_ids: list[int], spools: list[SpoolRef]) -> dict:
        ids = tuple(dict.fromkeys(int(spool_id) for spool_id in spool_ids if int(spool_id) > 0))
        with self._lock:
            self._active_ids = ids
            self._active_spools = list(spools) if ids else []
            self._retry_after.clear()
            self._failures.clear()
            self._reschedule_locked()
        return self.summary()

    def summary(self) -> dict:
        with self._lock:
            return {
                "active": bool(self._active_ids) and bool(self._config.get("enabled")),
                "matched_spools": len(self._active_spools),
                "located_spools": self._located_spools,
                "shelves": [{"name": name, "count": count} for name, count in self._shelf_hits],
            }

    def _reschedule_locked(self) -> None:
        self._generation += 1
        gen = self._generation
        if self._config.get("enabled") and self._active_ids:
            plan = build_highlight_plan(self._config, self._active_spools)
        else:
            plan = HighlightPlan()
        self._channels_by_url = plan.channels_by_url
        self._located_spools = plan.located_spools
        self._shelf_hits = plan.shelf_hits
        if self._channels_by_url or self._touched:
            thread = threading.Thread(target=self._run, args=(gen,), name="wled-spool-search", daemon=True)
            thread.start()

    def _run(self, generation: int) -> None:
        time.sleep(self.debounce_seconds)
        with self._lock:
            if generation != self._generation or self._stopped:
                return
        start = time.monotonic()
        while True:
            with self._lock:
                if generation != self._generation or self._stopped:
                    return
                channels_by_url = dict(self._channels_by_url)
                touched = set(self._touched)
                config = json.loads(json.dumps(self._config))
            if not channels_by_url and not touched:
                return
            now = time.monotonic()
            factor = pulse_factor(bool(config.get("pulse", True)), now - start)
            urls = set(channels_by_url)
            urls.update(url for url, _segment in touched)
            if urls:
                workers = max(1, min(8, len(urls)))
                with ThreadPoolExecutor(max_workers=workers) as pool:
                    list(pool.map(lambda url: self._sync_url(generation, url, channels_by_url.get(url, []), factor, now),
                                  urls))
            with self._lock:
                if generation != self._generation or self._stopped:
                    return
                if not self._channels_by_url and not self._touched:
                    return
            time.sleep(self.tick_seconds)

    def _sync_url(self, generation: int, url: str, channels: list[SegmentChannel], factor: float,
                  now: float) -> None:
        with self._lock:
            if self._retry_after.get(url, 0.0) > now:
                return
            active_segments = {channel.segment_id for channel in channels}
            stale = sorted(segment_id for u, segment_id in self._touched
                           if u == url and segment_id not in active_segments)
            payloads: list[dict] = []
            if channels and url not in self._powered_on:
                payloads.append({"on": True, "tt": 0})
            payloads.extend({"seg": [{"id": segment_id, "frz": False}]} for segment_id in stale)
            if channels:
                for channel in channels:
                    self._touched.add((url, channel.segment_id))
                payloads.extend(build_frame_payloads(channels, self._config, factor))
            config = json.loads(json.dumps(self._config))
        if not payloads:
            return
        ok = True
        for payload in payloads:
            with self._lock:
                if generation != self._generation or self._stopped:
                    return
            if not self._post(url, payload):
                ok = False
                break
        with self._lock:
            if ok:
                self._note_success_locked(url)
                for segment_id in stale:
                    self._touched.discard((url, segment_id))
                if channels:
                    self._powered_on.add(url)
                else:
                    self._powered_on.discard(url)
            else:
                self._note_failure_locked(url)

    def _post(self, url: str, payload: dict) -> bool:
        try:
            _status, body = _http_json(f"{url}/json/state", payload=payload, timeout=3.0)
            return isinstance(body, dict)
        except (WledConnectionError, WledHttpStatusError, WledResponseError):
            return False

    def _note_failure_locked(self, url: str) -> None:
        failures = self._failures.get(url, 0) + 1
        self._failures[url] = failures
        delay = min(self.retry_seconds * (2 ** (failures - 1)), 30.0)
        self._retry_after[url] = time.monotonic() + delay
        self._unreachable.add(url)

    def _note_success_locked(self, url: str) -> None:
        self._retry_after.pop(url, None)
        self._failures.pop(url, None)
        self._unreachable.discard(url)

    def get_info(self, url: str) -> dict:
        try:
            _status, payload = _http_json(f"{url}/json/info", timeout=3.0)
        except WledConnectionError as exc:
            raise WledConnectionError("Could not connect to WLED") from exc
        def clean(value: object) -> str | None:
            return value.strip() if isinstance(value, str) and value.strip() else None
        leds_raw = payload.get("leds") if isinstance(payload.get("leds"), dict) else {}
        led_count = leds_raw.get("count") if isinstance(leds_raw.get("count"), int) and not isinstance(leds_raw.get("count"), bool) else None
        max_segments = leds_raw.get("maxseg") if isinstance(leds_raw.get("maxseg"), int) and not isinstance(leds_raw.get("maxseg"), bool) else None
        return {
            "name": clean(payload.get("name")),
            "version": clean(payload.get("ver")),
            "leds": led_count,
            "max_segments": max_segments,
        }

    def unfreeze_all(self, segments: list[tuple[str, int]]) -> None:
        by_url: dict[str, list[int]] = {}
        for url, segment_id in segments:
            by_url.setdefault(url, []).append(segment_id)
        for url, segment_ids in by_url.items():
            self._post(url, {"seg": [{"id": sid, "frz": False} for sid in segment_ids]})

    def shutdown(self) -> None:
        with self._lock:
            self._stopped = True
            self._generation += 1
            touched = list(self._touched)
            self._touched.clear()
            self._powered_on.clear()
            self._retry_after.clear()
            self._failures.clear()
            self._unreachable.clear()
            self._active_ids = ()
            self._active_spools = []
            self._channels_by_url = {}
        if touched:
            try:
                self.unfreeze_all(touched)
            except Exception:  # noqa: BLE001
                pass

    def resume_for_tests(self) -> None:
        with self._lock:
            self._stopped = False

    def stop_for_tests(self) -> None:
        """Stop workers and drop state without touching WLED (test cleanup)."""
        with self._lock:
            self._stopped = True
            self._generation += 1
            self._config = default_config()
            self._active_ids = ()
            self._active_spools = []
            self._channels_by_url = {}
            self._located_spools = 0
            self._shelf_hits = []
            self._touched.clear()
            self._powered_on.clear()
            self._retry_after.clear()
            self._failures.clear()
            self._unreachable.clear()


wled_spool_search_manager = WLEDSpoolSearchManager()
