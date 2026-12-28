#pragma once

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

// BuddySearch configuration (Settings -> BuddySearch, like SpoolBuddy):
// up to 8 http://host[:port] targets persisted as a JSON array in the
// settings table under `buddysearch_urls` (no schema change).

// GET /api/v1/buddysearch/config -> {urls, enabled, max_targets, discovery}.
// Returns 503 with a detail object when the microSD database is not ready.
cJSON *bam_buddysearch_config_json(int *status);

// PUT/PATCH/POST /api/v1/buddysearch/config -> validates/normalizes body
// {urls: [...]} (or legacy {url: "..."} / {buddysearch_url: "..."}),
// persists it and returns the config object (same shape as GET).
cJSON *bam_buddysearch_config_update_json(const cJSON *body, int *status);

// POST /api/v1/buddysearch/scan -> mDNS discovery on _http._tcp.local,
// verified via GET /api/meta (name must contain "BuddySearch").
// Returns the discovery status object {running, done, generation, message,
// results:[{host, hostname, ip, version, chip, mac}]}.
cJSON *bam_buddysearch_scan_json(int *status);

// POST /api/v1/buddysearch/search -> validates {query, ids} and queues a
// coalesced broadcast to all configured targets (POST <url>/api/search with
// {"query": ..., "ids": [...]}, max 512 ids). Returns {ok, targets, queued,
// changed}; forwarding runs in a background worker task.
cJSON *bam_buddysearch_search_json(const cJSON *body, int *status);

// BuddySearch device settings (Location-Format, LED appearance, 4 shelves per
// device), persisted under settings key `buddysearch_locations`.
// GET /api/v1/buddysearch/locations -> {locationFormat, led, saved, targets, sync}.
cJSON *bam_buddysearch_locations_get_json(int *status);
// PUT/PATCH/POST /api/v1/buddysearch/locations -> validates, stores and pushes
// (PUT /api/config/bambuddy + PUT /api/config/led) to every configured device.
cJSON *bam_buddysearch_locations_update_json(const cJSON *body, int *status);
// POST /api/v1/buddysearch/locations/pull -> GET /api/config from every device,
// merges targets (and shared format/LED when includeShared is true).
cJSON *bam_buddysearch_locations_pull_json(const cJSON *body, int *status);

#ifdef __cplusplus
}
#endif
