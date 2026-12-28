#!/usr/bin/env python3
"""Apply the BambuTagger branding overlay to the cached upstream SPA sources.

The upstream frontend under `.upstream/bambuddy/frontend` stays unmodified in
git; this script is run by `scripts/build_spa.py` before every Vite build and
can be called directly after an upstream cache refresh:

- adds the BambuTagger logo above the Bambuddy logo in the sidebar (expanded
  wordmark; compact mark in the collapsed rail),
- points the sidebar GitHub links to VID-PRO/BambuTagger-BamBuddy-P4,
- adds Bambuddy's WLED spool search feature: the settings section under
  WLED (Location-Format, LED options, shelves, connection test) and the
  Filament/Inventory search highlight hook.
"""
from __future__ import annotations

import argparse
import json
import shutil
import sys
from pathlib import Path

try:
    from PIL import Image  # optional: exact-size PWA icons when Pillow is installed
except ImportError:  # pragma: no cover - host fallback copies the source mark
    Image = None  # type: ignore[assignment]

ROOT = Path(__file__).resolve().parents[1]
UPSTREAM = ROOT / ".upstream" / "bambuddy"
FRONTEND = UPSTREAM / "frontend"
LAYOUT = FRONTEND / "src" / "components" / "Layout.tsx"
REPO_URL = "https://github.com/VID-PRO/BambuTagger-BamBuddy-P4"
OLD_REPO_URL = "https://github.com/maziggy/bambuddy"
OVERLAY_DIR = ROOT / "scripts" / "spa_overlay"

WLED_SETTINGS_COMPONENT = "WLEDSpoolSearchSettings.tsx"
WLED_UTIL_FILE = "wledSpoolSearch.ts"
WLED_LOCALES_FILE = "wled_spool_search_locales.json"

WLED_CLIENT_TYPES_ANCHOR = """export interface WLEDConnectionInfo {
  name: string | null;
  version: string | null;
}
"""
WLED_CLIENT_TYPES_BLOCK = """
export interface WLEDSpoolShelfConfig {
  name: string;
  enabled: boolean;
  url: string | null;
  segment_id: number;
  rows: number;
  cols: number;
  pixels_per_spool: number;
}

export interface WLEDSpoolSearchConfig {
  enabled: boolean;
  location_format: string;
  brightness: number;
  color: string;
  pulse: boolean;
  spool_color: boolean;
  shelves: WLEDSpoolShelfConfig[];
}

export interface WLEDSpoolHighlightItem {
  id: number;
  storage_location: string | null;
  rgba: string | null;
}

export interface WLEDSpoolHighlightResponse {
  active: boolean;
  matched_spools: number;
  located_spools: number;
  shelves: Array<{ name: string; count: number }>;
}

export interface WLEDSpoolConnectionInfo {
  name: string | null;
  version: string | null;
  leds: number | null;
  max_segments: number | null;
}
"""
WLED_CLIENT_METHODS_ANCHOR = """  testWledPreset: (id: number, baseUrl: string, presetId: number) =>
    request<{ success: boolean }>(`/printers/${id}/wled/test-preset`, {
      method: 'POST',
      body: JSON.stringify({ base_url: baseUrl, preset_id: presetId }),
    }),
"""
WLED_CLIENT_METHODS_BLOCK = """  getWledSpoolSearchConfig: () =>
    request<WLEDSpoolSearchConfig>('/inventory/wled-search/config'),
  updateWledSpoolSearchConfig: (data: WLEDSpoolSearchConfig) =>
    request<WLEDSpoolSearchConfig>('/inventory/wled-search/config', {
      method: 'PUT',
      body: JSON.stringify(data),
    }),
  testWledSpoolConnection: (url: string) =>
    request<WLEDSpoolConnectionInfo>('/inventory/wled-search/test-connection', {
      method: 'POST',
      body: JSON.stringify({ url }),
    }),
  highlightWledSpools: (spools: WLEDSpoolHighlightItem[]) =>
    request<WLEDSpoolHighlightResponse>('/inventory/wled-search/highlight', {
      method: 'POST',
      body: JSON.stringify({ spools }),
    }),
"""
WLED_SETTINGS_IMPORT_ANCHOR = "import { WLEDSettings } from '../components/WLEDSettings';\n"
WLED_SETTINGS_IMPORT_LINE = "import { WLEDSpoolSearchSettings } from '../components/WLEDSpoolSearchSettings';\n"
WLED_SETTINGS_RENDER_ANCHOR = "      {activeTab === 'wled' && canManageWled && <WLEDSettings />}\n"
WLED_SETTINGS_RENDER_BLOCK = """      {activeTab === 'wled' && canManageWled && (
        <>
          <WLEDSettings />
          <WLEDSpoolSearchSettings />
        </>
      )}
"""
WLED_INVENTORY_HOOK_ANCHOR = """  // Reset page on filter changes
  const resetPage = () => setPageIndex(0);
"""
WLED_INVENTORY_HOOK = """  // WLED filament search: light up the spools that currently match the search
  // on the WLED strips mapped to their storage shelves. The search text is the
  // trigger; clearing the search or leaving the page releases the highlight.
  const wledSearchActive = search.trim().length > 0;
  const wledHighlightSpools = useMemo(
    () => (wledSearchActive
      ? filteredSpools.map((spool) => ({
          id: spool.id,
          storage_location: spool.storage_location ?? null,
          rgba: spool.rgba ?? null,
        }))
      : []),
    [wledSearchActive, filteredSpools],
  );
  const wledHighlightSentRef = useRef(false);
  useEffect(() => {
    const timer = window.setTimeout(() => {
      wledHighlightSentRef.current = wledHighlightSpools.length > 0;
      api.highlightWledSpools(wledHighlightSpools).catch(() => {});
    }, 180);
    return () => window.clearTimeout(timer);
  }, [wledHighlightSpools]);
  useEffect(() => () => {
    if (!wledHighlightSentRef.current) return;
    wledHighlightSentRef.current = false;
    api.highlightWledSpools([]).catch(() => {});
  }, []);

"""

OLD_LOGO_BLOCK = """        {/* Logo */}
        <div className={`border-b border-bambu-dark-tertiary flex items-center justify-center ${isSidebarCompact || sidebarExpanded ? 'p-4' : 'p-2'}`}>
          <img
            src={resolvedMode === 'dark' ? '/img/bambuddy_logo_dark_transparent.png' : '/img/bambuddy_logo_light.png'}
            alt="Bambuddy"
            className={isSidebarCompact || sidebarExpanded ? 'h-16 w-auto' : 'h-8 w-8 object-cover object-left'}
          />
        </div>"""

PREVIOUS_BRANDED_LOGO_BLOCK = """        {/* Logo */}
        <div className={`border-b border-bambu-dark-tertiary flex items-center justify-center ${isSidebarCompact || sidebarExpanded ? 'p-4' : 'p-2'}`}>
          {isSidebarCompact || sidebarExpanded ? (
            <div className="flex flex-col items-center gap-2">
              <img
                src="/img/bambutagger_logo.png"
                alt="BambuTagger"
                className="h-7 w-auto"
              />
              <img
                src={resolvedMode === 'dark' ? '/img/bambuddy_logo_dark_transparent.png' : '/img/bambuddy_logo_light.png'}
                alt="Bambuddy"
                className="h-16 w-auto"
              />
            </div>
          ) : (
            <div className="flex flex-col items-center gap-1.5">
              <img
                src="/img/bambutagger_mark.png"
                alt="BambuTagger"
                className="h-6 w-6 object-contain"
              />
              <img
                src={resolvedMode === 'dark' ? '/img/bambuddy_logo_dark_transparent.png' : '/img/bambuddy_logo_light.png'}
                alt="Bambuddy"
                className="h-8 w-8 object-cover object-left"
              />
            </div>
          )}
        </div>"""

AUTH_LOGO_BLOCK = """          <div className="flex items-center justify-center mb-6">
            <img
              src={mode === 'dark' ? '/img/bambuddy_logo_dark_transparent.png' : '/img/bambuddy_logo_light.png'}
              alt="Bambuddy"
              className="h-16"
            />
          </div>"""

BRANDED_AUTH_LOGO_BLOCK = """          <div className="flex flex-col items-center justify-center gap-2 mb-6">
            <img
              src={mode === 'dark' ? '/img/bambuddy_logo_dark_transparent.png' : '/img/bambuddy_logo_light.png'}
              alt="Bambuddy"
              className="h-16"
            />
            <div className="flex flex-col items-center gap-1">
              <span className="text-[10px] uppercase tracking-wider text-bambu-gray">Powered by</span>
              <img
                src="/img/bambutagger_logo.png"
                alt="BambuTagger"
                className="h-6 w-auto"
              />
            </div>
          </div>"""

NEW_LOGO_BLOCK = """        {/* Logo */}
        <div className={`border-b border-bambu-dark-tertiary flex items-center justify-center ${isSidebarCompact || sidebarExpanded ? 'p-4' : 'p-2'}`}>
          {isSidebarCompact || sidebarExpanded ? (
            <div className="flex flex-col items-center gap-2">
              <img
                src={resolvedMode === 'dark' ? '/img/bambuddy_logo_dark_transparent.png' : '/img/bambuddy_logo_light.png'}
                alt="Bambuddy"
                className="h-16 w-auto"
              />
              <div className="flex flex-col items-center gap-1">
                <span className="text-[10px] uppercase tracking-wider text-bambu-gray">Powered by</span>
                <img
                  src="/img/bambutagger_logo.png"
                  alt="BambuTagger"
                  className="h-6 w-auto"
                />
              </div>
            </div>
          ) : (
            <div className="flex flex-col items-center gap-1.5">
              <img
                src={resolvedMode === 'dark' ? '/img/bambuddy_logo_dark_transparent.png' : '/img/bambuddy_logo_light.png'}
                alt="Bambuddy"
                className="h-8 w-8 object-cover object-left"
              />
              <img
                src="/img/bambutagger_mark.png"
                alt="BambuTagger"
                title="Powered by BambuTagger"
                className="h-6 w-6 object-contain"
              />
            </div>
          )}
        </div>"""


def _write_square_icon(src: Path, dst: Path, size: int) -> None:
    """Write a size×size PNG from the square BambuTagger mark (Pillow fallback copies)."""
    if Image is None:
        shutil.copy2(src, dst)
        return
    with Image.open(src) as opened:
        icon = opened.convert("RGBA")
    icon.thumbnail((size, size), Image.Resampling.LANCZOS)
    canvas = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    canvas.alpha_composite(icon, ((size - icon.width) // 2, (size - icon.height) // 2))
    canvas.save(dst, format="PNG")


def apply_branding(root: Path = ROOT, upstream: Path = UPSTREAM) -> None:
    frontend = upstream / "frontend"
    layout = frontend / "src" / "components" / "Layout.tsx"
    if not layout.is_file():
        raise FileNotFoundError(f"upstream Layout.tsx not found: {layout}")

    logo_src = root / "Logo" / "klein.png"
    mark_src = root / "Logo" / "bambutagger.png"
    if not logo_src.is_file() or not mark_src.is_file():
        raise FileNotFoundError("Logo/klein.png and Logo/bambutagger.png are required")
    img_dir = frontend / "public" / "img"
    img_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(logo_src, img_dir / "bambutagger_logo.png")
    shutil.copy2(mark_src, img_dir / "bambutagger_mark.png")

    # Favicon/PWA icons: the square BambuTagger mark at the upstream icon file names.
    for filename, size in (
        ("favicon-16x16.png", 16), ("favicon-32x32.png", 32), ("favicon.png", 512),
        ("apple-touch-icon.png", 180), ("android-chrome-192x192.png", 192),
        ("android-chrome-512x512.png", 512), ("maskable-192x192.png", 192),
        ("maskable-512x512.png", 512),
    ):
        _write_square_icon(mark_src, img_dir / filename, size)
    favicon_ico = root / "Logo" / "favicon.ico"
    if favicon_ico.is_file():
        shutil.copy2(favicon_ico, frontend / "public" / "favicon.ico")

    text = layout.read_text(encoding="utf-8")
    crlf = "\r\n" in text
    normalized = text.replace("\r\n", "\n")

    if NEW_LOGO_BLOCK in normalized:
        pass  # current logo overlay already applied
    elif PREVIOUS_BRANDED_LOGO_BLOCK in normalized:
        normalized = normalized.replace(PREVIOUS_BRANDED_LOGO_BLOCK, NEW_LOGO_BLOCK, 1)
    elif normalized.count(OLD_LOGO_BLOCK) == 1:
        normalized = normalized.replace(OLD_LOGO_BLOCK, NEW_LOGO_BLOCK, 1)
    else:
        raise RuntimeError(
            "upstream sidebar logo block changed; update scripts/apply_spa_branding.py "
            f"(found {normalized.count(OLD_LOGO_BLOCK)} original matches)")

    if OLD_REPO_URL not in normalized and REPO_URL not in normalized:
        raise RuntimeError("upstream sidebar GitHub links not found in Layout.tsx")
    normalized = normalized.replace(OLD_REPO_URL, REPO_URL)

    if crlf:
        normalized = normalized.replace("\n", "\r\n")
    layout.write_text(normalized, encoding="utf-8", newline="")

    # Same logo stack (Bambuddy + "Powered by" BambuTagger) on login and setup.
    for name in ("LoginPage.tsx", "SetupPage.tsx"):
        page = frontend / "src" / "pages" / name
        if not page.is_file():
            raise FileNotFoundError(f"upstream page not found: {page}")
        page_text = page.read_text(encoding="utf-8")
        page_crlf = "\r\n" in page_text
        page_norm = page_text.replace("\r\n", "\n")
        if BRANDED_AUTH_LOGO_BLOCK in page_norm:
            continue
        if page_norm.count(AUTH_LOGO_BLOCK) != 1:
            raise RuntimeError(
                f"upstream logo block changed in {name}; update scripts/apply_spa_branding.py "
                f"(found {page_norm.count(AUTH_LOGO_BLOCK)} matches)")
        page_norm = page_norm.replace(AUTH_LOGO_BLOCK, BRANDED_AUTH_LOGO_BLOCK, 1)
        if page_crlf:
            page_norm = page_norm.replace("\n", "\r\n")
        page.write_text(page_norm, encoding="utf-8", newline="")

    _apply_wled_overlay(frontend)


def _patch_text_once(text: str, anchor: str, replacement: str, label: str) -> str:
    if replacement in text:
        return text
    if text.count(anchor) != 1:
        raise RuntimeError(
            f"upstream {label} anchor changed ({text.count(anchor)} matches); "
            "update scripts/apply_spa_branding.py")
    return text.replace(anchor, replacement, 1)


def _apply_wled_overlay(frontend: Path) -> None:
    """Add Bambuddy's WLED spool search settings + Filament highlight hook."""
    settings_src = OVERLAY_DIR / WLED_SETTINGS_COMPONENT
    util_src = OVERLAY_DIR / WLED_UTIL_FILE
    locales_src = OVERLAY_DIR / WLED_LOCALES_FILE
    for src in (settings_src, util_src, locales_src):
        if not src.is_file():
            raise FileNotFoundError(f"WLED overlay source not found: {src}")
    shutil.copy2(settings_src, frontend / "src" / "components" / WLED_SETTINGS_COMPONENT)
    (frontend / "src" / "utils").mkdir(parents=True, exist_ok=True)
    shutil.copy2(util_src, frontend / "src" / "utils" / WLED_UTIL_FILE)

    client = frontend / "src" / "api" / "client.ts"
    client_text = client.read_text(encoding="utf-8")
    client_crlf = "\r\n" in client_text
    client_norm = client_text.replace("\r\n", "\n")
    if "export interface WLEDSpoolSearchConfig" not in client_norm:
        client_norm = _patch_text_once(
            client_norm,
            WLED_CLIENT_TYPES_ANCHOR,
            WLED_CLIENT_TYPES_ANCHOR + WLED_CLIENT_TYPES_BLOCK,
            "api/client.ts WLEDConnectionInfo",
        )
    if "getWledSpoolSearchConfig:" not in client_norm:
        client_norm = _patch_text_once(
            client_norm,
            WLED_CLIENT_METHODS_ANCHOR,
            WLED_CLIENT_METHODS_ANCHOR + WLED_CLIENT_METHODS_BLOCK,
            "api/client.ts testWledPreset",
        )
    if client_crlf:
        client_norm = client_norm.replace("\n", "\r\n")
    client.write_text(client_norm, encoding="utf-8", newline="")

    settings_page = frontend / "src" / "pages" / "SettingsPage.tsx"
    page_text = settings_page.read_text(encoding="utf-8")
    page_crlf = "\r\n" in page_text
    page_norm = page_text.replace("\r\n", "\n")
    if WLED_SETTINGS_IMPORT_LINE not in page_norm:
        page_norm = _patch_text_once(
            page_norm,
            WLED_SETTINGS_IMPORT_ANCHOR,
            WLED_SETTINGS_IMPORT_ANCHOR + WLED_SETTINGS_IMPORT_LINE,
            "SettingsPage.tsx WLEDSettings import",
        )
    if "WLEDSpoolSearchSettings" not in page_norm.split("export function SettingsPage", 1)[-1]:
        page_norm = _patch_text_once(
            page_norm,
            WLED_SETTINGS_RENDER_ANCHOR,
            WLED_SETTINGS_RENDER_BLOCK,
            "SettingsPage.tsx WLED render block",
        )
    if page_crlf:
        page_norm = page_norm.replace("\n", "\r\n")
    settings_page.write_text(page_norm, encoding="utf-8", newline="")

    inventory = frontend / "src" / "pages" / "InventoryPage.tsx"
    inv_text = inventory.read_text(encoding="utf-8")
    inv_crlf = "\r\n" in inv_text
    inv_norm = inv_text.replace("\r\n", "\n")
    if "wledHighlightSpools" not in inv_norm:
        inv_norm = _patch_text_once(
            inv_norm,
            WLED_INVENTORY_HOOK_ANCHOR,
            WLED_INVENTORY_HOOK + WLED_INVENTORY_HOOK_ANCHOR,
            "InventoryPage.tsx resetPage hook anchor",
        )
    if inv_crlf:
        inv_norm = inv_norm.replace("\n", "\r\n")
    inventory.write_text(inv_norm, encoding="utf-8", newline="")

    locale_blocks = json.loads(locales_src.read_text(encoding="utf-8"))
    fallback = locale_blocks.get("en.ts", "")
    locales_dir = frontend / "src" / "i18n" / "locales"
    if not locales_dir.is_dir():
        raise FileNotFoundError(f"upstream locale directory not found: {locales_dir}")
    for locale in sorted(locales_dir.glob("*.ts")):
        text = locale.read_text(encoding="utf-8")
        locale_crlf = "\r\n" in text
        norm = text.replace("\r\n", "\n")
        if "\n    spoolSearch: {\n" not in norm:
            anchor = "\n  // Settings page\n  wled: {\n"
            block = locale_blocks.get(locale.name, fallback)
            if anchor not in norm:
                anchor = "\n  wled: {\n"
            if not block or norm.count(anchor) != 1:
                raise RuntimeError(
                    f"upstream locale {locale.name} wled block anchor changed; "
                    "update scripts/apply_spa_branding.py")
            norm = norm.replace(anchor, anchor + block, 1)
        if locale_crlf:
            norm = norm.replace("\n", "\r\n")
        locale.write_text(norm, encoding="utf-8", newline="")


def main() -> int:
    parser = argparse.ArgumentParser(description="Apply BambuTagger branding to the cached upstream SPA sources")
    parser.add_argument("--upstream", default=str(UPSTREAM), help="upstream cache directory (.upstream/bambuddy)")
    args = parser.parse_args()
    upstream = Path(args.upstream)
    try:
        apply_branding(ROOT, upstream)
    except Exception as exc:  # noqa: BLE001
        print(f"SPA branding failed: {exc}", file=sys.stderr)
        return 1
    print(f"Applied BambuTagger branding to {upstream / 'frontend'} (logo overlay + GitHub links + WLED spool search)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
