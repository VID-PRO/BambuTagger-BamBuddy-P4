import { getAuthToken } from '../api/client';

/**
 * Forward the active inventory search result IDs to the configured
 * BuddySearch devices (Settings -> BuddySearch). Fire-and-forget: forwarding
 * must never disturb the inventory UI.
 */
export async function forwardInventorySearchToBuddySearch(query: string, ids: number[]): Promise<void> {
  const headers: Record<string, string> = { 'Content-Type': 'application/json' };
  const token = getAuthToken();
  if (token) headers.Authorization = `Bearer ${token}`;
  try {
    await fetch('/api/v1/buddysearch/search', {
      method: 'POST',
      headers,
      credentials: 'include',
      cache: 'no-store',
      body: JSON.stringify({ query, ids }),
    });
  } catch {
    /* BuddySearch forwarding must never disturb the inventory UI */
  }
}
