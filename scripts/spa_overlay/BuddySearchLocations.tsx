import { useCallback, useEffect, useMemo, useRef, useState } from 'react';
import { AlertTriangle, Info, Loader2, RefreshCw, Save } from 'lucide-react';
import { Button } from './Button';
import { Card, CardContent, CardHeader } from './Card';
import { useToast } from '../contexts/ToastContext';
import { useAuth } from '../contexts/AuthContext';
import { getAuthToken } from '../api/client';

const MAX_LEDS_PER_SHELF = 300;
const FALLBACK_PINS = [10, 11, 12, 13, 14, 17, 18];
const DEFAULT_FORMAT = '{shelf} Row {row} Col {col}';

interface ShelfConfig {
  name: string;
  pin: number;
  enabled: boolean;
  rows: number;
  cols: number;
  pixelsPerSpool: number;
}

interface TargetConfig {
  url: string;
  loaded: boolean;
  allowedPins: number[];
  shelves: ShelfConfig[];
}

interface LedConfig {
  brightness: number;
  highlightColor: string;
  pulse: boolean;
  spoolColor: boolean;
}

interface SyncResult {
  url: string;
  ok: boolean;
  message: string;
}

interface SyncStatus {
  running: boolean;
  mode: string;
  done: number;
  total: number;
  results: SyncResult[];
}

interface LocationsConfig {
  locationFormat: string;
  led: LedConfig;
  saved: boolean;
  targets: TargetConfig[];
  sync: SyncStatus;
}

interface ShelfDraft {
  name: string;
  pin: string;
  rows: string;
  cols: string;
  pps: string;
  enabled: boolean;
}

interface TargetDraft {
  url: string;
  loaded: boolean;
  allowedPins: number[];
  shelves: ShelfDraft[];
}

const buddyHost = (url: string) => url.trim().replace(/^https?:\/\//i, '').replace(/\/+$/, '');

function validLocationFormat(fmt: string): boolean {
  if (!fmt || fmt.length >= 64) return false;
  let shelf = 0;
  let row = 0;
  let col = 0;
  for (let i = 0; i < fmt.length;) {
    const ch = fmt[i];
    if (ch === '{') {
      const end = fmt.indexOf('}', i + 1);
      if (end < 0) return false;
      const token = fmt.slice(i + 1, end);
      if (token === 'shelf') shelf++;
      else if (token === 'row') row++;
      else if (token === 'col') col++;
      else return false;
      i = end + 1;
    } else if (ch === '}') {
      return false;
    } else {
      i++;
    }
  }
  return shelf === 1 && row === 1 && col === 1;
}

function shelfToDraft(s: ShelfConfig): ShelfDraft {
  return {
    name: s.name ?? '',
    pin: String(s.pin ?? ''),
    rows: String(s.rows ?? 4),
    cols: String(s.cols ?? 5),
    pps: String(s.pixelsPerSpool ?? 2),
    enabled: Boolean(s.enabled),
  };
}

function targetToDraft(t: TargetConfig): TargetDraft {
  const shelves = (t.shelves ?? []).slice(0, 4).map(shelfToDraft);
  while (shelves.length < 4) {
    shelves.push({
      name: '',
      pin: String(10 + shelves.length),
      rows: '4',
      cols: '5',
      pps: '2',
      enabled: false,
    });
  }
  return {
    url: t.url,
    loaded: t.loaded,
    allowedPins: [...(t.allowedPins ?? [])],
    shelves,
  };
}

function draftSummary(sh: ShelfDraft): string {
  const rows = Number(sh.rows);
  const cols = Number(sh.cols);
  const pps = Number(sh.pps);
  if (!Number.isInteger(rows) || !Number.isInteger(cols) || !Number.isInteger(pps) ||
      rows < 1 || cols < 1 || pps < 1) {
    return 'Raster unvollständig';
  }
  const leds = rows * cols * pps;
  if (leds > MAX_LEDS_PER_SHELF) return `${rows}×${cols}×${pps} = ${leds} LEDs (zu viele)`;
  return `${rows}×${cols}×${pps} = ${leds} LEDs`;
}

function allowedPinsFor(t: TargetDraft): number[] {
  return t.allowedPins.length ? t.allowedPins : FALLBACK_PINS;
}

function pinOptions(allowed: number[], current: string): number[] {
  const currentNumber = Number(current);
  const list = [...allowed];
  if (Number.isInteger(currentNumber) && currentNumber >= 0 && !list.includes(currentNumber)) {
    list.push(currentNumber);
  }
  return list;
}

async function apiRequest<T>(path: string, init: RequestInit = {}): Promise<T> {
  const headers: Record<string, string> = {
    'Content-Type': 'application/json',
    ...((init.headers as Record<string, string> | undefined) ?? {}),
  };
  const token = getAuthToken();
  if (token) headers.Authorization = `Bearer ${token}`;
  const response = await fetch(`/api/v1${path}`, {
    ...init,
    headers,
    cache: 'no-store',
    credentials: 'include',
  });
  if (!response.ok) {
    const error = await response.json().catch(() => ({}));
    const detail = error.detail ?? error.error;
    throw new Error(typeof detail === 'string' ? detail : `HTTP ${response.status}`);
  }
  return await response.json() as T;
}

export function BuddySearchLocations({ hostsKey }: { hostsKey: string }) {
  const { showToast } = useToast();
  const { hasPermission } = useAuth();
  const canEdit = hasPermission('settings:update');
  const readOnly = !canEdit;

  const [loading, setLoading] = useState(true);
  const [saving, setSaving] = useState(false);
  const [pulling, setPulling] = useState(false);
  const [loadError, setLoadError] = useState<string | null>(null);
  const [sync, setSync] = useState<SyncStatus | null>(null);
  const [format, setFormat] = useState(DEFAULT_FORMAT);
  const [brightness, setBrightness] = useState(75);
  const [highlightColor, setHighlightColor] = useState('#00E676');
  const [pulse, setPulse] = useState(true);
  const [spoolColor, setSpoolColor] = useState(false);
  const [targets, setTargets] = useState<TargetDraft[]>([]);
  const autoPulledRef = useRef('');

  const applyConfig = useCallback((cfg: LocationsConfig) => {
    setLoadError(null);
    setFormat(cfg.locationFormat || DEFAULT_FORMAT);
    setBrightness(cfg.led?.brightness ?? 75);
    setHighlightColor(cfg.led?.highlightColor || '#00E676');
    setPulse(cfg.led?.pulse ?? true);
    setSpoolColor(cfg.led?.spoolColor ?? false);
    setTargets((cfg.targets ?? []).map(targetToDraft));
    setSync(cfg.sync ?? null);
  }, []);

  useEffect(() => {
    let cancelled = false;
    setLoading(true);
    apiRequest<LocationsConfig>('/buddysearch/locations')
      .then((cfg) => {
        if (cancelled) return;
        applyConfig(cfg);
        setLoadError(null);
        const hasUnloaded = cfg.targets.length > 0 && cfg.targets.some((t) => !t.loaded);
        if (hasUnloaded && autoPulledRef.current !== hostsKey) {
          autoPulledRef.current = hostsKey;
          setPulling(true);
          apiRequest<LocationsConfig>('/buddysearch/locations/pull', {
            method: 'POST',
            body: JSON.stringify({ includeShared: !cfg.saved }),
          })
            .then((result) => {
              if (!cancelled) applyConfig(result);
            })
            .catch((err: Error) => {
              if (!cancelled) setLoadError(err.message);
            })
            .finally(() => {
              if (!cancelled) setPulling(false);
            });
        }
      })
      .catch((err: Error) => {
        if (!cancelled) setLoadError(err.message);
      })
      .finally(() => {
        if (!cancelled) setLoading(false);
      });
    return () => {
      cancelled = true;
    };
  }, [hostsKey, applyConfig]);

  const resultsByUrl = useMemo(() => {
    const map = new Map<string, { ok: boolean; message: string }>();
    for (const result of sync?.results ?? []) map.set(result.url, { ok: result.ok, message: result.message });
    return map;
  }, [sync?.results]);

  const updateShelf = (targetIndex: number, shelfIndex: number, patch: Partial<ShelfDraft>) => {
    setTargets((prev) => prev.map((target, ti) => (
      ti !== targetIndex
        ? target
        : {
          ...target,
          shelves: target.shelves.map((shelf, si) => (si === shelfIndex ? { ...shelf, ...patch } : shelf)),
        }
    )));
  };

  const formatValid = validLocationFormat(format.trim());

  const validateAll = (): string | null => {
    if (!formatValid) {
      return 'Location-Format muss {shelf}, {row} und {col} je einmal enthalten (maximal 63 Zeichen).';
    }
    if (!Number.isInteger(brightness) || brightness < 0 || brightness > 100) {
      return 'Helligkeit muss zwischen 0 und 100 % liegen.';
    }
    if (!/^#[0-9a-fA-F]{6}$/.test(highlightColor.trim())) {
      return 'Markierungsfarbe muss das Format #RRGGBB haben.';
    }
    if (targets.length === 0) return 'Keine BuddySearch-Geräte konfiguriert.';
    const seenNames = new Set<string>();
    for (const target of targets) {
      const label = buddyHost(target.url);
      const allowed = allowedPinsFor(target);
      if (target.shelves.length !== 4) return `${label}: Es müssen genau 4 Regale konfiguriert sein.`;
      let enabledCount = 0;
      const pins = new Set<number>();
      for (let i = 0; i < target.shelves.length; i++) {
        const shelf = target.shelves[i];
        const name = shelf.name.trim();
        const pin = Number(shelf.pin);
        const rows = Number(shelf.rows);
        const cols = Number(shelf.cols);
        const pps = Number(shelf.pps);
        const where = `${label} · Regal ${i + 1}`;
        if (name.length > 31) return `${where}: Name darf maximal 31 Zeichen lang sein.`;
        if (!Number.isInteger(pin) || !allowed.includes(pin)) {
          return `${where}: GPIO muss einer der erlaubten Pins ${allowed.join(', ')} sein.`;
        }
        if (!Number.isInteger(rows) || rows < 1 || rows > 12) {
          return `${where}: Reihen müssen zwischen 1 und 12 liegen.`;
        }
        if (!Number.isInteger(cols) || cols < 1 || cols > 12) {
          return `${where}: Spalten müssen zwischen 1 und 12 liegen.`;
        }
        if (!Number.isInteger(pps) || pps < 1 || pps > 8) {
          return `${where}: Pixel pro Spule müssen zwischen 1 und 8 liegen.`;
        }
        const leds = rows * cols * pps;
        if (leds > MAX_LEDS_PER_SHELF) {
          return `${where}: maximal ${MAX_LEDS_PER_SHELF} LEDs (${rows}×${cols}×${pps} = ${leds}).`;
        }
        if (!shelf.enabled) continue;
        if (!name) return `${where}: Bitte einen Regalnamen eintragen.`;
        const key = name.toLowerCase();
        if (seenNames.has(key)) return `Regalname "${name}" wird doppelt verwendet.`;
        if (pins.has(pin)) return `${label}: GPIO ${pin} wird von mehreren aktiven Regalen verwendet.`;
        seenNames.add(key);
        pins.add(pin);
        enabledCount++;
      }
      if (enabledCount === 0) return `${label}: Mindestens ein Regal muss aktiviert sein.`;
    }
    return null;
  };

  const save = async () => {
    const problem = validateAll();
    if (problem) {
      showToast(problem, 'error');
      return;
    }
    setSaving(true);
    try {
      const payload = {
        locationFormat: format.trim(),
        led: {
          brightness,
          highlightColor: highlightColor.trim().toUpperCase(),
          pulse,
          spoolColor,
        },
        targets: targets.map((target) => ({
          url: target.url,
          shelves: target.shelves.map((shelf) => ({
            name: shelf.name.trim(),
            pin: Number(shelf.pin),
            enabled: shelf.enabled,
            rows: Number(shelf.rows),
            cols: Number(shelf.cols),
            pixelsPerSpool: Number(shelf.pps),
          })),
        })),
      };
      const result = await apiRequest<LocationsConfig>('/buddysearch/locations', {
        method: 'PUT',
        body: JSON.stringify(payload),
      });
      applyConfig(result);
      const allOk = (result.sync?.results ?? []).every((r) => r.ok);
      showToast(
        allOk
          ? 'Konfiguration gespeichert – an alle BuddySearch-Geräte verteilt'
          : 'Konfiguration gespeichert – mindestens ein Gerät meldet einen Fehler',
        allOk ? 'success' : 'warning',
      );
    } catch (err) {
      showToast(err instanceof Error ? err.message : 'Speichern fehlgeschlagen', 'error');
    } finally {
      setSaving(false);
    }
  };

  const pull = async () => {
    setPulling(true);
    try {
      const result = await apiRequest<LocationsConfig>('/buddysearch/locations/pull', {
        method: 'POST',
        body: JSON.stringify({ includeShared: true }),
      });
      applyConfig(result);
      const allOk = (result.sync?.results ?? []).every((r) => r.ok);
      showToast(
        allOk
          ? 'Konfiguration von den BuddySearch-Geräten geladen'
          : 'Konfiguration geladen – mindestens ein Gerät meldet einen Fehler',
        allOk ? 'success' : 'warning',
      );
    } catch (err) {
      showToast(err instanceof Error ? err.message : 'Laden fehlgeschlagen', 'error');
    } finally {
      setPulling(false);
    }
  };

  if (loading) {
    return (
      <Card>
        <CardContent className="py-8 flex justify-center">
          <Loader2 className="w-6 h-6 animate-spin text-bambu-green" />
        </CardContent>
      </Card>
    );
  }

  const busy = saving || pulling || Boolean(sync?.running);

  return (
    <div className="space-y-4">
      <Card>
        <CardHeader>
          <div className="flex items-start justify-between gap-3 flex-wrap">
            <div>
              <h2 className="text-lg font-semibold text-white">BuddySearch-Geräte-Einstellungen</h2>
              <p className="text-sm text-bambu-gray mt-1">
                Location-Format, LED-Optik und Regale (4 Slots pro BuddySearch-Gerät) zentral laden,
                bearbeiten und an alle Geräte verteilen.
              </p>
            </div>
            {targets.length > 0 && (
              <Button
                variant="secondary"
                onClick={() => void pull()}
                disabled={readOnly || busy}
              >
                {pulling ? <Loader2 className="w-4 h-4 animate-spin" /> : <RefreshCw className="w-4 h-4" />}
                {pulling ? 'Lade von Geräten...' : 'Von Geräten laden'}
              </Button>
            )}
          </div>
        </CardHeader>
        <CardContent className="space-y-4">
          {loadError && (
            <div className="flex items-start gap-2 rounded-lg border border-red-500/30 bg-red-500/10 px-3 py-2 text-sm text-red-400">
              <AlertTriangle className="w-4 h-4 mt-0.5 flex-shrink-0" />
              <span>{loadError}</span>
            </div>
          )}
          {targets.length === 0 ? (
            <p className="text-sm text-bambu-gray">
              Noch keine BuddySearch-Geräte konfiguriert. Hinterlege oben die Hostnamen (bis zu 8) und
              speichere die Ziele; danach können hier Location-Format, LED-Optik und Regale gepflegt werden.
            </p>
          ) : (
            <p className="text-xs text-bambu-gray">
              {targets.filter((t) => t.loaded).length}/{targets.length} Geräte-Konfigurationen geladen.
              Noch nicht geladene Geräte zeigen Platzhalter-Regale; „Von Geräten laden“ holt die aktuellen
              Werte per <code>GET /api/config</code>.
            </p>
          )}
        </CardContent>
      </Card>

      {targets.length > 0 && (
        <>
          <Card>
            <CardHeader>
              <div className="flex items-start justify-between gap-3 flex-wrap">
                <div>
                  <h3 className="text-base font-semibold text-white">Location-Format</h3>
                  <p className="text-sm text-bambu-gray mt-1">
                    Gemeinsames Format für alle BuddySearch-Geräte: legt fest, wie Lagerorte in Regal,
                    Reihe und Spalte zerlegt werden.
                  </p>
                </div>
                <span
                  className={`inline-flex items-center gap-1.5 px-2.5 py-1 rounded-full text-xs font-medium border ${
                    formatValid
                      ? 'bg-green-500/10 text-green-400 border-green-500/30'
                      : 'bg-yellow-500/10 text-yellow-400 border-yellow-500/30'
                  }`}
                >
                  <span className={`w-1.5 h-1.5 rounded-full ${formatValid ? 'bg-green-400' : 'bg-yellow-400'}`} />
                  {formatValid ? 'Format gültig' : 'Format prüfen'}
                </span>
              </div>
            </CardHeader>
            <CardContent className="space-y-3">
              <div>
                <label htmlFor="buddysearch-location-format" className="block text-xs font-medium text-bambu-gray mb-1">
                  Location-Format
                </label>
                <input
                  id="buddysearch-location-format"
                  type="text"
                  value={format}
                  onChange={(e) => setFormat(e.target.value)}
                  placeholder={DEFAULT_FORMAT}
                  autoComplete="off"
                  spellCheck={false}
                  disabled={readOnly || busy}
                  className="w-full px-3 py-2 bg-bambu-dark border border-bambu-dark-tertiary rounded-lg text-white text-sm focus:outline-none focus:border-bambu-green disabled:opacity-60"
                />
                {Boolean(format.trim()) && !formatValid && (
                  <p className="mt-1 text-xs text-red-400">
                    Muss {'{shelf}'}, {'{row}'} und {'{col}'} je einmal enthalten (maximal 63 Zeichen).
                  </p>
                )}
              </div>
              <p className="text-xs text-bambu-gray leading-relaxed">
                Platzhalter <code>{'{shelf}'}</code>, <code>{'{row}'}</code> und <code>{'{col}'}</code> je
                genau einmal (1-basiert); Reihenfolge, Trennzeichen und Texte sind frei wählbar, z. B.{' '}
                <code>{'{shelf}/{row}/{col}'}</code> oder <code>{'{row}-{col}@{shelf}'}</code>.
              </p>
            </CardContent>
          </Card>

          <Card>
            <CardHeader>
              <h3 className="text-base font-semibold text-white">LED-Optik</h3>
              <p className="text-sm text-bambu-gray mt-1">
                Gemeinsame LED-Einstellungen für alle BuddySearch-Geräte: Helligkeit, Markierungsfarbe,
                Puls und LED in Spulenfarbe.
              </p>
            </CardHeader>
            <CardContent>
              <div className="grid grid-cols-1 sm:grid-cols-2 lg:grid-cols-4 gap-4">
                <div>
                  <label htmlFor="buddysearch-highlight-color" className="block text-xs font-medium text-bambu-gray mb-1">
                    Markierungsfarbe
                  </label>
                  <div className="flex items-center gap-2">
                    <input
                      type="color"
                      value={/^#[0-9a-fA-F]{6}$/.test(highlightColor) ? highlightColor : '#00E676'}
                      onChange={(e) => setHighlightColor(e.target.value.toUpperCase())}
                      disabled={readOnly || busy}
                      aria-label="Markierungsfarbe wählen"
                      className="h-9 w-10 rounded border border-bambu-dark-tertiary bg-bambu-dark cursor-pointer disabled:opacity-60"
                    />
                    <input
                      id="buddysearch-highlight-color"
                      type="text"
                      value={highlightColor}
                      onChange={(e) => setHighlightColor(e.target.value)}
                      placeholder="#00E676"
                      spellCheck={false}
                      autoComplete="off"
                      disabled={readOnly || busy}
                      className="flex-1 min-w-0 px-3 py-2 bg-bambu-dark border border-bambu-dark-tertiary rounded-lg text-white text-sm focus:outline-none focus:border-bambu-green disabled:opacity-60"
                    />
                  </div>
                  <p className="mt-1 text-xs text-bambu-gray">
                    {spoolColor
                      ? 'Wird ignoriert, solange „LED in Spulenfarbe“ aktiv ist.'
                      : 'Alle Pixel einer gefundenen Spule leuchten in dieser Farbe.'}
                  </p>
                </div>
                <div>
                  <label htmlFor="buddysearch-brightness" className="block text-xs font-medium text-bambu-gray mb-1">
                    Helligkeit (0–100 %)
                  </label>
                  <div className="flex items-center gap-3">
                    <input
                      id="buddysearch-brightness"
                      type="range"
                      min={0}
                      max={100}
                      step={1}
                      value={brightness}
                      onChange={(e) => setBrightness(Number(e.target.value))}
                      disabled={readOnly || busy}
                      className="flex-1 accent-bambu-green disabled:opacity-60"
                    />
                    <input
                      type="number"
                      min={0}
                      max={100}
                      value={brightness}
                      onChange={(e) => setBrightness(Number(e.target.value))}
                      disabled={readOnly || busy}
                      className="w-16 px-2 py-1.5 bg-bambu-dark border border-bambu-dark-tertiary rounded-lg text-white text-sm focus:outline-none focus:border-bambu-green disabled:opacity-60"
                    />
                  </div>
                  <p className="mt-1 text-xs text-bambu-gray">Gilt für alle LED-Streifen aller BuddySearch-Geräte.</p>
                </div>
                <label className="flex items-start gap-2 text-sm text-white cursor-pointer">
                  <input
                    type="checkbox"
                    checked={pulse}
                    onChange={(e) => setPulse(e.target.checked)}
                    disabled={readOnly || busy}
                    className="mt-0.5 accent-bambu-green"
                  />
                  <span>
                    Fundstellen pulsieren
                    <span className="block text-xs text-bambu-gray mt-0.5">
                      Gefundene Spulen atmen sanft, damit sie im Schrank sofort auffallen.
                    </span>
                  </span>
                </label>
                <label className="flex items-start gap-2 text-sm text-white cursor-pointer">
                  <input
                    type="checkbox"
                    checked={spoolColor}
                    onChange={(e) => setSpoolColor(e.target.checked)}
                    disabled={readOnly || busy}
                    className="mt-0.5 accent-bambu-green"
                  />
                  <span>
                    LED in Spulenfarbe
                    <span className="block text-xs text-bambu-gray mt-0.5">
                      Jede gefundene Spule leuchtet in ihrer eigenen Filamentfarbe statt in der Markierungsfarbe.
                    </span>
                  </span>
                </label>
              </div>
            </CardContent>
          </Card>

          {targets.map((target, ti) => {
            const allowed = allowedPinsFor(target);
            const enabledCount = target.shelves.filter((s) => s.enabled).length;
            const ledCount = target.shelves.reduce((sum, shelf) => {
              if (!shelf.enabled) return sum;
              const rows = Number(shelf.rows);
              const cols = Number(shelf.cols);
              const pps = Number(shelf.pps);
              if (!Number.isInteger(rows) || !Number.isInteger(cols) || !Number.isInteger(pps) ||
                  rows < 1 || cols < 1 || pps < 1) return sum;
              return sum + rows * cols * pps;
            }, 0);
            const result = resultsByUrl.get(target.url);
            return (
              <Card key={target.url}>
                <CardHeader>
                  <div className="flex items-start justify-between gap-3 flex-wrap">
                    <div>
                      <div className="text-[11px] font-medium text-bambu-gray uppercase tracking-wider">
                        BuddySearch-Gerät {ti + 1}
                      </div>
                      <h3 className="text-base font-semibold text-white mt-0.5">{buddyHost(target.url)}</h3>
                      <p className="text-xs text-bambu-gray mt-0.5">
                        {enabledCount} aktive{enabledCount === 1 ? 's' : ''} Regal{enabledCount === 1 ? '' : 'e'} · {ledCount} LEDs
                      </p>
                    </div>
                    <span
                      className={`inline-flex items-center gap-1.5 px-2.5 py-1 rounded-full text-xs font-medium border ${
                        result
                          ? result.ok
                            ? 'bg-green-500/10 text-green-400 border-green-500/30'
                            : 'bg-red-500/10 text-red-400 border-red-500/30'
                          : !target.loaded
                            ? 'bg-yellow-500/10 text-yellow-400 border-yellow-500/30'
                            : 'bg-bambu-dark text-bambu-gray border-bambu-dark-tertiary'
                      }`}
                    >
                      <span
                        className={`w-1.5 h-1.5 rounded-full ${
                          result
                            ? result.ok ? 'bg-green-400' : 'bg-red-400'
                            : !target.loaded ? 'bg-yellow-400' : 'bg-bambu-gray'
                        }`}
                      />
                      {result
                        ? result.ok ? 'Synchronisiert' : 'Fehler'
                        : !target.loaded ? 'Nicht geladen' : 'Bereit'}
                    </span>
                  </div>
                </CardHeader>
                <CardContent className="space-y-3">
                  {result && !result.ok && (
                    <div className="flex items-start gap-2 rounded-lg border border-red-500/30 bg-red-500/10 px-3 py-2 text-sm text-red-400">
                      <AlertTriangle className="w-4 h-4 mt-0.5 flex-shrink-0" />
                      <span>{result.message || 'Unbekannter Fehler'}</span>
                    </div>
                  )}
                  {!target.loaded && (
                    <div className="flex items-start gap-2 rounded-lg border border-blue-500/30 bg-blue-500/10 px-3 py-2 text-xs text-bambu-gray">
                      <Info className="w-4 h-4 mt-0.5 flex-shrink-0 text-blue-400" />
                      <span>
                        Noch keine Konfiguration von diesem Gerät geladen. Die Regale unten sind Platzhalter;
                        mit „Von Geräten laden“ werden die aktuellen Werte des Geräts übernommen.
                      </span>
                    </div>
                  )}
                  <p className="text-xs text-bambu-gray">
                    Erlaubte LED-GPIOs: <strong className="text-white">{allowed.join(', ')}</strong>
                    {target.allowedPins.length
                      ? ' (vom Gerät gelesen)'
                      : ' (Standardannahme – wird beim Laden vom Gerät aktualisiert)'}
                  </p>
                  <div className="space-y-3">
                    {target.shelves.map((shelf, si) => (
                      <div
                        key={si}
                        className={`rounded-lg border p-3 ${
                          shelf.enabled
                            ? 'border-bambu-green/40 bg-bambu-dark-secondary'
                            : 'border-bambu-dark-tertiary bg-bambu-dark'
                        }`}
                      >
                        <div className="flex items-center justify-between gap-3 mb-3 flex-wrap">
                          <label className="inline-flex items-center gap-2 text-sm text-white cursor-pointer">
                            <input
                              type="checkbox"
                              checked={shelf.enabled}
                              disabled={readOnly || busy}
                              onChange={(e) => updateShelf(ti, si, { enabled: e.target.checked })}
                              className="accent-bambu-green"
                            />
                            Regal {si + 1}
                          </label>
                          <span className="text-xs text-bambu-gray">{draftSummary(shelf)}</span>
                        </div>
                        <div className="grid grid-cols-1 sm:grid-cols-2 lg:grid-cols-5 gap-3">
                          <div className="sm:col-span-2 lg:col-span-2">
                            <label htmlFor={`bs-shelf-name-${ti}-${si}`} className="block text-xs font-medium text-bambu-gray mb-1">
                              Regalname
                            </label>
                            <input
                              id={`bs-shelf-name-${ti}-${si}`}
                              type="text"
                              value={shelf.name}
                              onChange={(e) => updateShelf(ti, si, { name: e.target.value })}
                              placeholder={`Billy-${String(ti * 4 + si + 1).padStart(2, '0')}`}
                              autoComplete="off"
                              spellCheck={false}
                              disabled={readOnly || busy}
                              className="w-full px-3 py-2 bg-bambu-dark border border-bambu-dark-tertiary rounded-lg text-white text-sm focus:outline-none focus:border-bambu-green disabled:opacity-60"
                            />
                          </div>
                          <div>
                            <label htmlFor={`bs-shelf-pin-${ti}-${si}`} className="block text-xs font-medium text-bambu-gray mb-1">
                              Daten-GPIO
                            </label>
                            <select
                              id={`bs-shelf-pin-${ti}-${si}`}
                              value={shelf.pin}
                              disabled={readOnly || busy}
                              onChange={(e) => updateShelf(ti, si, { pin: e.target.value })}
                              className="w-full px-3 py-2 bg-bambu-dark border border-bambu-dark-tertiary rounded-lg text-white text-sm focus:outline-none focus:border-bambu-green disabled:opacity-60"
                            >
                              {pinOptions(allowed, shelf.pin).map((pin) => (
                                <option key={pin} value={String(pin)}>{pin}</option>
                              ))}
                            </select>
                          </div>
                          {([
                            ['rows', 'Reihen', 1, 12],
                            ['cols', 'Spalten', 1, 12],
                            ['pps', 'Pixel/Spule', 1, 8],
                          ] as const).map(([key, label, min, max]) => (
                            <div key={key}>
                              <label htmlFor={`bs-shelf-${key}-${ti}-${si}`} className="block text-xs font-medium text-bambu-gray mb-1">
                                {label}
                              </label>
                              <input
                                id={`bs-shelf-${key}-${ti}-${si}`}
                                type="number"
                                min={min}
                                max={max}
                                value={shelf[key]}
                                onChange={(e) => updateShelf(ti, si, { [key]: e.target.value })}
                                disabled={readOnly || busy}
                                className="w-full px-3 py-2 bg-bambu-dark border border-bambu-dark-tertiary rounded-lg text-white text-sm focus:outline-none focus:border-bambu-green disabled:opacity-60"
                              />
                            </div>
                          ))}
                        </div>
                      </div>
                    ))}
                  </div>
                </CardContent>
              </Card>
            );
          })}

          <Card>
            <CardHeader>
              <h3 className="text-base font-semibold text-white">Zentral speichern &amp; verteilen</h3>
              <p className="text-sm text-bambu-gray mt-1">
                Speichert die Konfiguration in Bambuddy und sendet Location-Format, LED-Einstellungen sowie
                Regale an alle BuddySearch-Geräte (<code>PUT /api/config/bambuddy</code> und{' '}
                <code>PUT /api/config/led</code>).
              </p>
            </CardHeader>
            <CardContent className="space-y-3">
              <div className="flex flex-wrap gap-2">
                <Button onClick={() => void save()} disabled={readOnly || busy || !formatValid}>
                  {saving ? <Loader2 className="w-4 h-4 animate-spin" /> : <Save className="w-4 h-4" />}
                  {saving ? 'Speichere & verteile...' : 'Speichern & an alle Geräte verteilen'}
                </Button>
                <Button variant="secondary" onClick={() => void pull()} disabled={readOnly || busy}>
                  {pulling ? <Loader2 className="w-4 h-4 animate-spin" /> : <RefreshCw className="w-4 h-4" />}
                  {pulling ? 'Lade von Geräten...' : 'Von Geräten laden'}
                </Button>
              </div>
              <p className="text-xs text-bambu-gray leading-relaxed">
                Regalnamen müssen über alle Geräte eindeutig sein; pro Gerät gilt die 4-Regale-Grenze.
                Nach dem Laden werden die von den Geräten gemeldeten Werte (inklusive erlaubter GPIOs)
                direkt in die Bearbeitung übernommen.
              </p>
            </CardContent>
          </Card>
        </>
      )}
    </div>
  );
}
