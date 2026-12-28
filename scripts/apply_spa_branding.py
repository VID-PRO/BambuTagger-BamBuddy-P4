#!/usr/bin/env python3
"""Apply the BambuTagger branding overlay to the cached upstream SPA sources.

The upstream frontend under `.upstream/bambuddy/frontend` stays unmodified in
git; this script is run by `scripts/build_spa.py` before every Vite build and
can be called directly after an upstream cache refresh:

- adds the BambuTagger logo above the Bambuddy logo in the sidebar (expanded
  wordmark; compact mark in the collapsed rail),
- points the sidebar GitHub links to VID-PRO/BambuTagger-BamBuddy-P4,
- adds the BuddySearch settings tab (host list up to 8 devices, mDNS scan,
  save) with API calls to /api/v1/buddysearch/config and /scan.
"""
from __future__ import annotations

import argparse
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
OVERLAY_DIR = ROOT / "scripts" / "spa_overlay"
BUDDYSEARCH_COMPONENT = "BuddySearchSettings.tsx"
BUDDYSEARCH_LOCATIONS_COMPONENT = "BuddySearchLocations.tsx"
BUDDYSEARCH_FORWARD_HELPER = "buddySearchForward.ts"
REPO_URL = "https://github.com/VID-PRO/BambuTagger-BamBuddy-P4"
OLD_REPO_URL = "https://github.com/maziggy/bambuddy"

BUDDYSEARCH_IMPORT_ANCHOR = "import { SpoolBuddySettings } from '../components/SpoolBuddySettings';\n"
BUDDYSEARCH_IMPORT_LINE = "import { BuddySearchSettings } from '../components/BuddySearchSettings';\n"
BUDDYSEARCH_TABS_OLD = "const validTabs = ['general', 'plugs', 'sensors', 'notifications', 'queue', 'filament', 'camera', 'network', 'wled', 'apikeys', 'virtual-printer', 'spoolbuddy', 'failure-detection', 'users', 'backup'] as const;"
BUDDYSEARCH_TABS_NEW = "const validTabs = ['general', 'plugs', 'sensors', 'notifications', 'queue', 'filament', 'camera', 'network', 'wled', 'apikeys', 'virtual-printer', 'spoolbuddy', 'buddysearch', 'failure-detection', 'users', 'backup'] as const;"
BUDDYSEARCH_SEARCH_ANCHOR = "registerSettingsSearch({ labelKey: 'settings.tabs.spoolbuddy', tab: 'spoolbuddy', keywords: 'spoolbuddy device scale nfc rfid kiosk unregister', anchor: 'card-spoolbuddy' });\n"
BUDDYSEARCH_SEARCH_LINE = "registerSettingsSearch({ labelKey: 'settings.tabs.buddysearch', labelFallback: 'BuddySearch', tab: 'buddysearch', keywords: 'buddysearch buddy search locate spool shelf regal markierung host mdns', anchor: 'card-buddysearch' });\n"
BUDDYSEARCH_TAB_LINE_OLD = "    { tab: 'buddysearch', icon: Search, label: t('settings.tabs.buddysearch', 'BuddySearch') },\n"
BUDDYSEARCH_SORT_ANCHOR = "  ] as SettingsTabEntry[]).sort((x, y) => x.label.localeCompare(y.label, i18n.language));\n"
BUDDYSEARCH_TAB_DECLS = """  const buddySearchTab: SettingsTabEntry = { tab: 'buddysearch', icon: Search, label: t('settings.tabs.buddysearch', 'BuddySearch') };
  const buddySearchWledIndex = otherTabs.findIndex((entry) => entry.tab === 'wled');
  const otherTabsWithBuddySearch = [...otherTabs];
  otherTabsWithBuddySearch.splice(
    buddySearchWledIndex >= 0 ? buddySearchWledIndex + 1 : otherTabsWithBuddySearch.length,
    0,
    buddySearchTab,
  );
"""
BUDDYSEARCH_RENDER_LIST_OLD = "        {[generalTab, ...otherTabs].map(({ tab, icon: Icon, label, extra }) => ("
BUDDYSEARCH_RENDER_LIST_NEW = "        {[generalTab, ...otherTabsWithBuddySearch].map(({ tab, icon: Icon, label, extra }) => ("
BUDDYSEARCH_INVENTORY_IMPORT_ANCHOR = "import { filterSpoolsByQuery } from '../utils/inventorySearch';\n"
BUDDYSEARCH_INVENTORY_IMPORT_LINE = "import { forwardInventorySearchToBuddySearch } from '../utils/buddySearchForward';\n"
BUDDYSEARCH_INVENTORY_HOOK_ANCHOR = "  // Reset page on filter changes\n  const resetPage = () => setPageIndex(0);\n"
BUDDYSEARCH_INVENTORY_HOOK = """  // Forward the active inventory search result IDs to BuddySearch (debounced)
  // so its shelf LEDs mark exactly the spools found here. An empty search
  // sends an empty ID list and clears the BuddySearch highlight.
  const buddySearchIds = filteredSpools.map((s) => s.id);
  const buddySearchKey = `${search.trim()}\\u0000${buddySearchIds.join(',')}`;
  const buddySearchLastSent = useRef('');
  useEffect(() => {
    const query = search.trim();
    const ids = query ? buddySearchIds : [];
    const payloadKey = `${query}\\u0000${ids.join(',')}`;
    const timer = window.setTimeout(() => {
      if (buddySearchLastSent.current === payloadKey) return;
      buddySearchLastSent.current = payloadKey;
      void forwardInventorySearchToBuddySearch(query, ids);
    }, 250);
    return () => window.clearTimeout(timer);
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [search, buddySearchKey]);

"""
BUDDYSEARCH_RENDER_ANCHOR = """      {/* SpoolBuddy Tab */}
      {activeTab === 'spoolbuddy' && (
        <div id="card-spoolbuddy">
          <SpoolBuddySettings />
        </div>
      )}
"""
BUDDYSEARCH_RENDER_BLOCK = """
      {/* BuddySearch Tab */}
      {activeTab === 'buddysearch' && (
        <div id="card-buddysearch">
          <BuddySearchSettings />
        </div>
      )}
"""
BUDDYSEARCH_EN = """    buddysearch: {
      title: 'BuddySearch',
      subtitle: 'Forward inventory search results to up to 8 BuddySearch devices. Each device highlights only the spools on its own shelves.',
      enabled: 'Forwarding active',
      disabled: 'Disabled',
      hostLabel: 'BuddySearch host {{n}}',
      removeHost: 'Remove BuddySearch host {{n}}',
      remove: 'Remove',
      scan: 'Find BuddySearch devices',
      searching: 'Searching...',
      searchingHint: 'Searching for BuddySearch devices via mDNS on the local network...',
      addDevice: 'Add another device',
      save: 'Save BuddySearch targets',
      saving: 'Saving...',
      hint: 'Enter only the hostname or IP address of the BuddySearch devices, e.g. 192.168.1.125 or bambutagger-buddysearch.local; http:// is added automatically (port 80). An empty list disables forwarding.',
      readOnly: 'Saving requires the settings:update permission.',
      alreadyAdded: 'Already added',
      maxReached: 'Max. 8 devices',
      add: 'Add',
      discoveryHint: 'Discovered devices are added by their mDNS name (e.g. name.local); if no mDNS name was resolved, their IP address is used.',
      tooMany: 'At most 8 BuddySearch devices are supported.',
      invalidHost: 'Enter only the hostname or IP address (no path).',
      duplicate: 'Each BuddySearch address may only appear once.',
      savedDisabled: 'BuddySearch forwarding disabled',
      savedOne: 'BuddySearch target saved',
      savedMany: '{{count}} BuddySearch targets saved',
      saveFailed: 'Could not save BuddySearch configuration',
      scanStarted: 'Search for BuddySearch devices started',
      scanFailed: 'Search for BuddySearch devices failed',
    },
"""
BUDDYSEARCH_DE = """    buddysearch: {
      title: 'BuddySearch',
      subtitle: 'Leitet Suchergebnisse aus dem Inventar an bis zu 8 BuddySearch-Geräte weiter. Jedes Gerät markiert nur die Spulen auf seinen eigenen Regalen.',
      enabled: 'Weiterleitung aktiv',
      disabled: 'Deaktiviert',
      hostLabel: 'BuddySearch-Host {{n}}',
      removeHost: 'BuddySearch-Host {{n}} entfernen',
      remove: 'Entfernen',
      scan: 'BuddySearch-Geräte suchen',
      searching: 'Suche läuft...',
      searchingHint: 'Suche nach BuddySearch-Geräten per mDNS im lokalen Netzwerk...',
      addDevice: 'Weiteres Gerät hinzufügen',
      save: 'BuddySearch-Ziele speichern',
      saving: 'Speichern...',
      hint: 'Nur Hostname oder IP-Adresse der BuddySearch-Geräte angeben, z. B. 192.168.1.125 oder bambutagger-buddysearch.local; http:// wird automatisch ergänzt (Port 80). Eine leere Liste deaktiviert die Weiterleitung.',
      readOnly: 'Zum Speichern wird die Berechtigung settings:update benötigt.',
      alreadyAdded: 'Bereits eingetragen',
      maxReached: 'Max. 8 Geräte',
      add: 'Hinzufügen',
      discoveryHint: 'Gefundene Geräte werden mit ihrem mDNS-Namen (z. B. name.local) übernommen; falls kein mDNS-Name aufgelöst wurde, mit IP-Adresse.',
      tooMany: 'Maximal 8 BuddySearch-Geräte werden unterstützt.',
      invalidHost: 'Bitte nur Hostname oder IP-Adresse angeben (ohne Pfad).',
      duplicate: 'Jede BuddySearch-Adresse darf nur einmal vorkommen.',
      savedDisabled: 'BuddySearch-Weiterleitung deaktiviert',
      savedOne: 'BuddySearch-Ziel gespeichert',
      savedMany: '{{count}} BuddySearch-Ziele gespeichert',
      saveFailed: 'BuddySearch-Konfiguration konnte nicht gespeichert werden',
      scanStarted: 'Suche nach BuddySearch-Geräten gestartet',
      scanFailed: 'Suche nach BuddySearch-Geräten fehlgeschlagen',
    },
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

    _apply_buddysearch_overlay(frontend)


def _apply_buddysearch_overlay(frontend: Path) -> None:
    """Add the BuddySearch settings tab and its React component."""
    component_src = OVERLAY_DIR / BUDDYSEARCH_COMPONENT
    if not component_src.is_file():
        raise FileNotFoundError(f"BuddySearch overlay component not found: {component_src}")
    shutil.copy2(component_src, frontend / "src" / "components" / BUDDYSEARCH_COMPONENT)
    locations_src = OVERLAY_DIR / BUDDYSEARCH_LOCATIONS_COMPONENT
    if not locations_src.is_file():
        raise FileNotFoundError(f"BuddySearch locations component not found: {locations_src}")
    shutil.copy2(locations_src, frontend / "src" / "components" / BUDDYSEARCH_LOCATIONS_COMPONENT)
    helper_src = OVERLAY_DIR / BUDDYSEARCH_FORWARD_HELPER
    if not helper_src.is_file():
        raise FileNotFoundError(f"BuddySearch forward helper not found: {helper_src}")
    (frontend / "src" / "utils").mkdir(parents=True, exist_ok=True)
    shutil.copy2(helper_src, frontend / "src" / "utils" / BUDDYSEARCH_FORWARD_HELPER)

    page = frontend / "src" / "pages" / "SettingsPage.tsx"
    if not page.is_file():
        raise FileNotFoundError(f"upstream SettingsPage.tsx not found: {page}")
    page_text = page.read_text(encoding="utf-8")
    page_crlf = "\r\n" in page_text
    page_norm = page_text.replace("\r\n", "\n")

    if BUDDYSEARCH_IMPORT_LINE not in page_norm:
        if page_norm.count(BUDDYSEARCH_IMPORT_ANCHOR) != 1:
            raise RuntimeError(
                "upstream SettingsPage.tsx SpoolBuddy import changed; update scripts/apply_spa_branding.py")
        page_norm = page_norm.replace(
            BUDDYSEARCH_IMPORT_ANCHOR, BUDDYSEARCH_IMPORT_ANCHOR + BUDDYSEARCH_IMPORT_LINE, 1)
    if BUDDYSEARCH_TABS_NEW not in page_norm:
        if page_norm.count(BUDDYSEARCH_TABS_OLD) != 1:
            raise RuntimeError(
                "upstream SettingsPage.tsx validTabs changed; update scripts/apply_spa_branding.py")
        page_norm = page_norm.replace(BUDDYSEARCH_TABS_OLD, BUDDYSEARCH_TABS_NEW, 1)
    if BUDDYSEARCH_SEARCH_LINE not in page_norm:
        if page_norm.count(BUDDYSEARCH_SEARCH_ANCHOR) != 1:
            raise RuntimeError(
                "upstream SettingsPage.tsx settings search registration changed; update scripts/apply_spa_branding.py")
        page_norm = page_norm.replace(
            BUDDYSEARCH_SEARCH_ANCHOR, BUDDYSEARCH_SEARCH_ANCHOR + BUDDYSEARCH_SEARCH_LINE, 1)
    # BuddySearch sits directly below WLED in the Settings navigation (not in
    # the alphabetically sorted otherTabs array). Migrate a previous overlay
    # run that still placed it inside that array.
    if BUDDYSEARCH_TAB_LINE_OLD in page_norm:
        page_norm = page_norm.replace(BUDDYSEARCH_TAB_LINE_OLD, "", 1)
    if "otherTabsWithBuddySearch" not in page_norm:
        if page_norm.count(BUDDYSEARCH_SORT_ANCHOR) != 1:
            raise RuntimeError(
                "upstream SettingsPage.tsx tab list changed; update scripts/apply_spa_branding.py")
        page_norm = page_norm.replace(
            BUDDYSEARCH_SORT_ANCHOR, BUDDYSEARCH_SORT_ANCHOR + BUDDYSEARCH_TAB_DECLS, 1)
    if BUDDYSEARCH_RENDER_LIST_NEW not in page_norm:
        if page_norm.count(BUDDYSEARCH_RENDER_LIST_OLD) != 1:
            raise RuntimeError(
                "upstream SettingsPage.tsx tab render list changed; update scripts/apply_spa_branding.py")
        page_norm = page_norm.replace(
            BUDDYSEARCH_RENDER_LIST_OLD, BUDDYSEARCH_RENDER_LIST_NEW, 1)
    if 'id="card-buddysearch"' not in page_norm:
        if page_norm.count(BUDDYSEARCH_RENDER_ANCHOR) != 1:
            raise RuntimeError(
                "upstream SettingsPage.tsx SpoolBuddy tab render block changed; update scripts/apply_spa_branding.py")
        page_norm = page_norm.replace(
            BUDDYSEARCH_RENDER_ANCHOR, BUDDYSEARCH_RENDER_ANCHOR + BUDDYSEARCH_RENDER_BLOCK, 1)

    if page_crlf:
        page_norm = page_norm.replace("\n", "\r\n")
    page.write_text(page_norm, encoding="utf-8", newline="")

    locales_dir = frontend / "src" / "i18n" / "locales"
    if not locales_dir.is_dir():
        raise FileNotFoundError(f"upstream locale directory not found: {locales_dir}")
    for locale in sorted(locales_dir.glob("*.ts")):
        text = locale.read_text(encoding="utf-8")
        locale_crlf = "\r\n" in text
        norm = text.replace("\r\n", "\n")
        if "\n      buddysearch: 'BuddySearch',\n" not in norm:
            lines = norm.splitlines(keepends=True)
            out: list[str] = []
            inserted = False
            for line in lines:
                out.append(line)
                if (not inserted and line.startswith("      spoolbuddy: ")
                        and line.rstrip().endswith(",")):
                    out.append("      buddysearch: 'BuddySearch',\n")
                    inserted = True
            if not inserted:
                raise RuntimeError(
                    f"upstream locale {locale.name} settings.tabs spoolbuddy entry not found; "
                    "update scripts/apply_spa_branding.py")
            norm = "".join(out)
        if locale.name in ("en.ts", "de.ts") and "\n    buddysearch: {\n" not in norm:
            block = BUDDYSEARCH_EN if locale.name == "en.ts" else BUDDYSEARCH_DE
            anchor = "\n    spoolbuddy: {\n"
            if norm.count(anchor) != 1:
                raise RuntimeError(
                    f"upstream locale {locale.name} settings.spoolbuddy block not found; "
                    "update scripts/apply_spa_branding.py")
            norm = norm.replace(anchor, "\n" + block + "    spoolbuddy: {\n", 1)
        if locale_crlf:
            norm = norm.replace("\n", "\r\n")
        locale.write_text(norm, encoding="utf-8", newline="")

    # Forward the active Filament/Inventory search to the configured
    # BuddySearch devices (POST /api/v1/buddysearch/search, debounced).
    inventory = frontend / "src" / "pages" / "InventoryPage.tsx"
    if not inventory.is_file():
        raise FileNotFoundError(f"upstream InventoryPage.tsx not found: {inventory}")
    inv_text = inventory.read_text(encoding="utf-8")
    inv_crlf = "\r\n" in inv_text
    inv_norm = inv_text.replace("\r\n", "\n")
    if BUDDYSEARCH_INVENTORY_IMPORT_LINE not in inv_norm:
        if inv_norm.count(BUDDYSEARCH_INVENTORY_IMPORT_ANCHOR) != 1:
            raise RuntimeError(
                "upstream InventoryPage.tsx inventorySearch import changed; update scripts/apply_spa_branding.py")
        inv_norm = inv_norm.replace(
            BUDDYSEARCH_INVENTORY_IMPORT_ANCHOR,
            BUDDYSEARCH_INVENTORY_IMPORT_ANCHOR + BUDDYSEARCH_INVENTORY_IMPORT_LINE,
            1,
        )
    if "buddySearchLastSent" not in inv_norm:
        if inv_norm.count(BUDDYSEARCH_INVENTORY_HOOK_ANCHOR) != 1:
            raise RuntimeError(
                "upstream InventoryPage.tsx filter hook anchor changed; update scripts/apply_spa_branding.py")
        inv_norm = inv_norm.replace(
            BUDDYSEARCH_INVENTORY_HOOK_ANCHOR,
            BUDDYSEARCH_INVENTORY_HOOK + BUDDYSEARCH_INVENTORY_HOOK_ANCHOR,
            1,
        )
    if inv_crlf:
        inv_norm = inv_norm.replace("\n", "\r\n")
    inventory.write_text(inv_norm, encoding="utf-8", newline="")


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
    print(f"Applied BambuTagger branding to {upstream / 'frontend'} (logo overlay + GitHub links + BuddySearch settings)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
