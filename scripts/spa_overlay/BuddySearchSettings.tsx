import { useCallback, useEffect, useState } from 'react';
import { useTranslation } from 'react-i18next';
import { AlertTriangle, Info, Loader2, Plus, Save, Search, Trash2 } from 'lucide-react';
import { Button } from './Button';
import { Card, CardContent, CardHeader } from './Card';
import { BuddySearchLocations } from './BuddySearchLocations';
import { useToast } from '../contexts/ToastContext';
import { useAuth } from '../contexts/AuthContext';
import { getAuthToken } from '../api/client';

const MAX_TARGETS = 8;

interface DiscoveryResult {
  host: string;
  hostname: string;
  ip: string;
  version: string;
  chip: string;
  mac: string;
}

interface DiscoveryStatus {
  running: boolean;
  done: boolean;
  generation?: number;
  message: string;
  results: DiscoveryResult[];
}

interface BuddySearchConfig {
  urls: string[];
  enabled?: boolean;
  max_targets?: number;
  discovery?: DiscoveryStatus;
}

const buddyHost = (url: string) => url.trim().replace(/^https?:\/\//i, '').replace(/\/+$/, '');

// Discovered devices are saved by their mDNS name (e.g. "bambutagger-buddysearch.local").
// Keep a non-default port from the probed host; fall back to the IP/host only when no
// mDNS hostname was resolved.
const discoveredBuddyHost = (d: DiscoveryResult) => {
  if (!d.hostname) return buddyHost(d.host);
  const portMatch = d.host.match(/:(\d+)$/);
  const port = portMatch && portMatch[1] !== '80' ? `:${portMatch[1]}` : '';
  return `${buddyHost(d.hostname)}${port}`;
};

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
    const detail = error.detail;
    const message = typeof detail === 'string' ? detail : `HTTP ${response.status}`;
    throw new Error(message);
  }
  return await response.json() as T;
}

export function BuddySearchSettings() {
  const { t } = useTranslation();
  const { showToast } = useToast();
  const { hasPermission } = useAuth();
  const canEdit = hasPermission('settings:update');

  const [urls, setUrls] = useState<string[]>(['']);
  const [storedHosts, setStoredHosts] = useState<string[]>([]);
  const [discovery, setDiscovery] = useState<DiscoveryStatus | null>(null);
  const [loading, setLoading] = useState(true);
  const [saving, setSaving] = useState(false);
  const [scanning, setScanning] = useState(false);
  const [loadError, setLoadError] = useState<string | null>(null);

  const applyConfig = useCallback((config: BuddySearchConfig) => {
    const hosts = (config.urls ?? []).map(buddyHost);
    setStoredHosts(hosts);
    setUrls(hosts.length ? hosts : ['']);
    if (config.discovery) setDiscovery(config.discovery);
  }, []);

  useEffect(() => {
    let cancelled = false;
    setLoading(true);
    apiRequest<BuddySearchConfig>('/buddysearch/config')
      .then((config) => {
        if (cancelled) return;
        applyConfig(config);
        setLoadError(null);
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
  }, [applyConfig]);

  // If a scan is still running (hardware may answer while the worker finishes),
  // poll the config endpoint until the discovery status is done.
  useEffect(() => {
    if (!discovery?.running) return undefined;
    const timer = window.setInterval(() => {
      apiRequest<BuddySearchConfig>('/buddysearch/config')
        .then((config) => {
          if (config.discovery) setDiscovery(config.discovery);
        })
        .catch(() => { /* keep the last known discovery state */ });
    }, 700);
    return () => window.clearInterval(timer);
  }, [discovery?.running]);

  const saveBuddySearch = async () => {
    if (urls.length > MAX_TARGETS) {
      showToast(t('settings.buddysearch.tooMany', 'At most 8 BuddySearch devices are supported.'), 'error');
      return;
    }
    const hosts = urls.map(buddyHost).filter(Boolean);
    if (hosts.some((h) => /[\s/?#@]/.test(h) || h.includes('://'))) {
      showToast(t('settings.buddysearch.invalidHost', 'Enter only the hostname or IP address (no path).'), 'error');
      return;
    }
    if (new Set(hosts).size !== hosts.length) {
      showToast(t('settings.buddysearch.duplicate', 'Each BuddySearch address may only appear once.'), 'error');
      return;
    }
    setSaving(true);
    try {
      const config = await apiRequest<BuddySearchConfig>('/buddysearch/config', {
        method: 'PUT',
        body: JSON.stringify({ urls: hosts }),
      });
      applyConfig(config);
      const count = config.urls?.length ?? hosts.length;
      showToast(
        count === 0
          ? t('settings.buddysearch.savedDisabled', 'BuddySearch forwarding disabled')
          : count === 1
            ? t('settings.buddysearch.savedOne', 'BuddySearch target saved')
            : t('settings.buddysearch.savedMany', '{{count}} BuddySearch targets saved', { count }),
        'success',
      );
    } catch (err) {
      showToast(err instanceof Error ? err.message : t('settings.buddysearch.saveFailed', 'Could not save BuddySearch configuration'), 'error');
    } finally {
      setSaving(false);
    }
  };

  const scanBuddySearch = async () => {
    setScanning(true);
    try {
      const result = await apiRequest<DiscoveryStatus>('/buddysearch/scan', { method: 'POST' });
      setDiscovery(result);
      if (result.done && result.message) {
        showToast(result.message, result.results.length > 0 ? 'success' : 'info');
      } else {
        showToast(t('settings.buddysearch.scanStarted', 'Search for BuddySearch devices started'), 'info');
      }
    } catch (err) {
      showToast(err instanceof Error ? err.message : t('settings.buddysearch.scanFailed', 'Search for BuddySearch devices failed'), 'error');
    } finally {
      setScanning(false);
    }
  };

  const addBuddyHost = (host: string) => {
    const cleanedHost = buddyHost(host);
    if (!cleanedHost) return;
    setUrls((list) => {
      const cleaned = list.map((u) => u.trim()).filter(Boolean);
      if (cleaned.length >= MAX_TARGETS) return cleaned.length ? cleaned : [''];
      if (cleaned.some((u) => buddyHost(u).toLowerCase() === cleanedHost.toLowerCase())) {
        return cleaned.length ? cleaned : [''];
      }
      return [...cleaned, cleanedHost];
    });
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

  const enabled = storedHosts.length > 0;
  const enteredCount = urls.map((u) => u.trim()).filter(Boolean).length;
  const scanRunning = scanning || Boolean(discovery?.running);
  const readOnly = !canEdit;

  return (
    <div className="space-y-4">
      <Card>
        <CardHeader>
          <div className="flex items-start justify-between gap-3 flex-wrap">
            <div>
              <h2 className="text-lg font-semibold text-white">
                {t('settings.buddysearch.title', 'BuddySearch')}
              </h2>
              <p className="text-sm text-bambu-gray mt-1">
                {t(
                  'settings.buddysearch.subtitle',
                  'Forward inventory search results to up to 8 BuddySearch devices. Each device highlights only the spools on its own shelves.',
                )}
              </p>
            </div>
            <span
              className={`inline-flex items-center gap-1.5 px-2.5 py-1 rounded-full text-xs font-medium border ${
                enabled
                  ? 'bg-green-500/10 text-green-400 border-green-500/30'
                  : 'bg-gray-500/10 text-bambu-gray border-bambu-dark-tertiary'
              }`}
            >
              <span className={`w-1.5 h-1.5 rounded-full ${enabled ? 'bg-green-400' : 'bg-gray-500'}`} />
              {enabled
                ? t('settings.buddysearch.enabled', 'Forwarding active')
                : t('settings.buddysearch.disabled', 'Disabled')}
            </span>
          </div>
        </CardHeader>
        <CardContent className="space-y-4">
          {loadError && (
            <div className="flex items-start gap-2 rounded-lg border border-red-500/30 bg-red-500/10 px-3 py-2 text-sm text-red-400">
              <AlertTriangle className="w-4 h-4 mt-0.5 flex-shrink-0" />
              <span>{loadError}</span>
            </div>
          )}

          <div className="space-y-3">
            {urls.map((url, i) => (
              <div className="flex items-end gap-2" key={i}>
                <div className="flex-1 min-w-0">
                  <label
                    htmlFor={`buddysearch-host-${i}`}
                    className="block text-xs font-medium text-bambu-gray mb-1"
                  >
                    {t('settings.buddysearch.hostLabel', 'BuddySearch host {{n}}', { n: i + 1 })}
                  </label>
                  <input
                    id={`buddysearch-host-${i}`}
                    type="text"
                    value={url}
                    onChange={(e) => {
                      const value = e.target.value;
                      setUrls((list) => list.map((item, idx) => (idx === i ? value : item)));
                    }}
                    placeholder="bambutagger-buddysearch.local"
                    autoComplete="off"
                    spellCheck={false}
                    disabled={readOnly || saving}
                    className="w-full px-3 py-2 bg-bambu-dark border border-bambu-dark-tertiary rounded-lg text-white text-sm focus:outline-none focus:border-bambu-green disabled:opacity-60"
                  />
                </div>
                <Button
                  variant="secondary"
                  size="md"
                  onClick={() => setUrls((list) => (list.length <= 1 ? [''] : list.filter((_, idx) => idx !== i)))}
                  disabled={readOnly || saving}
                  aria-label={t('settings.buddysearch.removeHost', 'Remove BuddySearch host {{n}}', { n: i + 1 })}
                  title={t('settings.buddysearch.remove', 'Remove')}
                >
                  <Trash2 className="w-4 h-4" />
                </Button>
              </div>
            ))}
          </div>

          <div className="flex flex-wrap gap-2">
            <Button
              variant="secondary"
              onClick={() => void scanBuddySearch()}
              disabled={readOnly || scanRunning}
            >
              {scanRunning ? <Loader2 className="w-4 h-4 animate-spin" /> : <Search className="w-4 h-4" />}
              {scanRunning
                ? t('settings.buddysearch.searching', 'Searching...')
                : t('settings.buddysearch.scan', 'Find BuddySearch devices')}
            </Button>
            <Button
              variant="secondary"
              onClick={() => setUrls((list) => [...list, ''])}
              disabled={readOnly || saving || urls.length >= MAX_TARGETS}
            >
              <Plus className="w-4 h-4" />
              {t('settings.buddysearch.addDevice', 'Add another device')}
            </Button>
            <Button
              onClick={() => void saveBuddySearch()}
              disabled={readOnly || saving || Boolean(loadError)}
            >
              {saving ? <Loader2 className="w-4 h-4 animate-spin" /> : <Save className="w-4 h-4" />}
              {saving
                ? t('settings.buddysearch.saving', 'Saving...')
                : t('settings.buddysearch.save', 'Save BuddySearch targets')}
            </Button>
          </div>

          <p className="text-xs text-bambu-gray leading-relaxed">
            {t(
              'settings.buddysearch.hint',
              'Enter only the hostname or IP address of the BuddySearch devices, e.g. 192.168.1.125 or bambutagger-buddysearch.local; http:// is added automatically (port 80). An empty list disables forwarding.',
            )}
          </p>
          {readOnly && (
            <p className="text-xs text-yellow-500">
              {t('settings.buddysearch.readOnly', 'Saving requires the settings:update permission.')}
            </p>
          )}

          {discovery && (discovery.running || discovery.done || discovery.results.length > 0 || discovery.message) && (
            <div className="rounded-lg border border-bambu-dark-tertiary bg-bambu-dark p-3 space-y-2">
              {discovery.running ? (
                <p className="text-xs text-bambu-gray flex items-center gap-2">
                  <Loader2 className="w-3.5 h-3.5 animate-spin" />
                  {discovery.message || t('settings.buddysearch.searchingHint', 'Searching for BuddySearch devices via mDNS on the local network...')}
                </p>
              ) : (
                <>
                  {discovery.message && <p className="text-xs text-bambu-gray">{discovery.message}</p>}
                  {discovery.results.length > 0 && (
                    <div className="space-y-2">
                      {discovery.results.map((d) => {
                        const host = buddyHost(d.host);
                        const importHost = discoveredBuddyHost(d);
                        const already = urls.some((u) => {
                          const bu = buddyHost(u).toLowerCase();
                          if (!bu) return false;
                          return (
                            bu === host.toLowerCase() ||
                            bu === importHost.toLowerCase() ||
                            (Boolean(d.ip) && bu === d.ip.toLowerCase()) ||
                            (Boolean(d.hostname) && bu === buddyHost(d.hostname).toLowerCase())
                          );
                        });
                        const full = enteredCount >= MAX_TARGETS;
                        const meta = [
                          d.ip && d.ip !== d.hostname ? d.ip : host,
                          d.version ? `v${d.version}` : '',
                          d.chip,
                        ]
                          .filter(Boolean)
                          .join(' · ');
                        return (
                          <div
                            className="flex items-center justify-between gap-3 rounded-lg border border-bambu-dark-tertiary bg-bambu-dark-secondary px-3 py-2"
                            key={`${d.host}-${d.mac}`}
                          >
                            <div className="min-w-0">
                              <div className="text-sm text-white truncate">{d.hostname || d.host}</div>
                              {meta && <div className="text-xs text-bambu-gray truncate">{meta}</div>}
                            </div>
                            <Button
                              variant="secondary"
                              size="sm"
                              disabled={readOnly || already || full || !importHost}
                              onClick={() => addBuddyHost(importHost)}
                            >
                              <Plus className="w-3.5 h-3.5" />
                              {already
                                ? t('settings.buddysearch.alreadyAdded', 'Already added')
                                : full
                                  ? t('settings.buddysearch.maxReached', 'Max. 8 devices')
                                  : t('settings.buddysearch.add', 'Add')}
                            </Button>
                          </div>
                        );
                      })}
                    </div>
                  )}
                  {discovery.results.length > 0 && (
                    <p className="text-xs text-bambu-gray flex items-start gap-1.5">
                      <Info className="w-3.5 h-3.5 mt-0.5 flex-shrink-0" />
                      {t(
                        'settings.buddysearch.discoveryHint',
                        'Discovered devices are added by their mDNS name (e.g. .local); if no mDNS name was resolved, their IP address is used.',
                      )}
                    </p>
                  )}
                </>
              )}
            </div>
          )}
        </CardContent>
      </Card>

      <BuddySearchLocations hostsKey={storedHosts.join('\n')} />
    </div>
  );
}
