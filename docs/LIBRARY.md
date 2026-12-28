# Phase 2c - Library files (core)

Subset of upstream `models/library.py` + `schemas/library.py` + `api/routes/library.py` +
`api/routes/library_variants.py`: managed 3MF uploads with metadata/thumbnail extraction and
sliced-output classification (`gcode.3mf`), list/get/update/soft-delete, download, thumbnail,
G-code extraction, slicer download tokens,
managed folders (tree, CRUD, ownership/shared access), tags, variant groups, stats, bulk
move/delete, trash bin + admin purge and queue sources (`library_file_id`). Schema **v15** adds `library_files` (v12),
`library_folders` (v13), `library_tags` + `library_file_tags` (v14) and `file_variant_groups` +
the `library_files.variant_*` columns (v15) (30 tables total at that slice); schema **v25**
adds `library_files.fs_modified_at` (external file mtime, no new tables; 43 tables total
after the later project/finance/auth slices, schema v26 adds `user_otp_codes` and v27 the
notification tables and v28 the OIDC/long-lived-token tables; 50 tables total). Firmware:
`components/bam_library/bam_library.cpp` (reuses `bam_threemf.cpp` from
`components/bam_archives`) + routes in `main/http_api.cpp`; uploaded files live under
`/sdcard/bambuddy/library/library_<16 hex>.3mf` (+ `.png` thumbnail). Simulator mirror +
`tests/test_simulator_library*.py` (incl. `test_simulator_variants.py`).

## Endpoints

| Method | Path | Permission | Notes |
| --- | --- | --- | --- |
| `GET` | `/api/v1/library/files` (and `/`) | `library:read_all` or `library:read_own` | Own-only callers see rows with `created_by_id ==` their user id. Ordered `created_at DESC, id DESC`; `folder_name` resolved from the folder and `tags: [{id, name}]`; `?tag_ids=` (repeated, AND) bypasses folder/root scoping (see Tags). `?folder_id=` int; no folder filter + `include_root=true` (default) returns root files (`folder_id IS NULL`); `include_root=false` returns all files; `internal_only` / `external_only` booleans (`internal_only and external_only are mutually exclusive` -> 400; `internal_only` filters `is_external=0`, `external_only` filters `is_external=1`); `?with_variant_members=` bool fills variant detail fields and appends group members the filters left out (see Variant groups) |
| `POST` | `/api/v1/library/files` (and `/`) | `library:upload` | `multipart/form-data` part `file`; `?clears_plate=` bool (requires `printers:clear_plate` when true); `?folder_id=` positive int (target folder must be visible+writable: `404 Folder not found` / `403 You can only add to your own folders and folders shared with everyone`); body limit 16 MiB (`413 File too large`); returns `FileUploadResponse`. `.3mf` uploads validate ZIP/3MF metadata as before and classify `gcode.3mf` when the ZIP holds plate G-code, else `3mf` (metadata extracted, thumbnail `library/library_<suffix>.png`). Other extensions are stored raw under `library/library_<suffix><lower ext>` with `metadata=null` and `file_type` = lower extension without dot (no extension -> `unknown`): `.gcode` extracts embedded `; thumbnail begin ... ; thumbnail end` base64 PNG (`library/library_<suffix>.png`, first 50 KB scan, best <=300px block); images (`png/jpg/jpeg/gif/webp/bmp/tiff/tif`) under 500 KB are copied into `library/thumbnails/<32hex><ext>` as thumbnail (no PIL resize; larger images get `thumbnail_path=null`); other types (STL/STEP/PDF/etc.) store raw with no server thumbnail (client can fill via preview-thumbnail). Duplicate detection by SHA-256 across all types returns `duplicate_of` |
| `POST` | `/api/v1/library/files/extract-zip` | `library:upload` | Multipart `file` part; filename must end `.zip` (`400 Only ZIP files are supported`), body <= 16 MiB (`413 File too large`), invalid ZIP -> `400 Invalid or corrupted ZIP file`. Query: `folder_id` positive int, `preserve_structure` bool=true, `create_folder_from_zip` bool=false, `generate_stl_thumbnails` bool=true (accepted for API compatibility; STL rendering stays host-only), `clears_plate` bool=false (requires `printers:clear_plate` -> `403 Setting clears_plate requires printers:clear_plate`). Target folder must be visible+writable (`404 Folder not found` / `403 You can only add to your own folders and folders shared with everyone`); external folders answer `400 Cannot extract ZIP directly into an external folder. Extract the ZIP on the external mount and run 'Scan External Folder' instead.` (read-only external: `403 Cannot extract ZIP to a read-only external folder`). Extracts non-directory entries skipping `__MACOSX*` and dot-basename files; `preserve_structure` recreates nested folders (reusing writable same-named folders, else creating own/shared rows with `folders_created`), `create_folder_from_zip` creates/reuses a folder named after the ZIP; each file goes through the non-3MF upload classifier/storage (3MF metadata+thumbnail, gcode embedded thumbnail, small image copy, raw others, SHA-256 duplicate detection). Per-file failures are listed in `errors` while other files still extract. Response `{extracted, folders_created, files: [{filename, file_id, folder_id}], errors: [{filename, error}]}`. |
| `GET` | `/api/v1/library/files/{id}` | `library:read_all` / `library:read_own` | Invisible or missing rows -> `404 File not found` |
| `PUT` | `/api/v1/library/files/{id}` | `library:update_all` / `library:update_own` | JSON object <= 16 KiB. Missing/invisible row -> `404 File not found`; own-only mismatch -> `403 You can only update your own files` |
| `DELETE` | `/api/v1/library/files/{id}` | `library:delete_all` / `library:delete_own` | Soft delete to trash (`deleted_at`; bytes/thumbnail stay on disk until a future trash sweep). Own-only mismatch -> `403 You can only delete your own files`. Returns `{"status": "success", "message": "File moved to trash", "trashed": true}` |
| `GET` | `/api/v1/library/files/{id}/download` | `library:read_all` / `library:read_own` | Raw bytes, `Content-Type: application/octet-stream`, `Content-Disposition: attachment; filename="<name>"`. DB row missing/invisible -> `404 File not found`; bytes missing on disk -> `404 File not found on disk` |
| `GET` | `/api/v1/library/files/{id}/thumbnail` | media token (`?token=`) or header ownership | Auth disabled: anonymous allowed. Auth enabled with `?token=`: media token resolved to an active local user holding `library:read_all` (all) or `library:read_own` (owner check); invalid/expired/API-key-minted/deactivated -> `401 Valid media token required. Obtain one from POST /api/v1/auth/media-token`; neither permission -> `403 Missing permission: library:read_own or library:read_all`. No token: regular header ownership gate. `image/png`, `Cache-Control: no-cache, must-revalidate`; no thumbnail path -> `404 Thumbnail not found`; invisible row -> `404 File not found` |
| `POST` | `/api/v1/library/files/{id}/print` | `queue:create` (API keys `can_queue`) | Legacy deprecation stub: requires query `printer_id` signed int (missing/invalid -> `422 Invalid request`), does not look up the file, always returns `410 {"detail": "Direct library-file print has been removed. Create a print queue item with POST /queue/."}` |
| `POST` | `/api/v1/library/files/{id}/photos` | `library:update_all` / `library:update_own` | Multipart `file` part (empty/malformed -> `400 Invalid request body`, multipart body > 12 MiB -> `413 Photo too large (max 10 MB)`). Active file missing -> `404 File not found`; own-only caller not creator -> `403 You can only update your own files` (checked before extension); basename extension allowlist case-insensitive `.jpg`/`.jpeg`/`.png`/`.webp` else `400 File must be an image (.jpg, .jpeg, .png, .webp)`; content > 10 MiB -> `413 Photo too large (max 10 MB)`. Stores content at `library/photos/<file_id>/<8 hex><lower ext>` and appends the name to `library_files.photos`; returns `{"status": "uploaded", "filename": <name>, "photos": [...]}`. Schema unchanged (`library_files.photos` already existed) |
| `GET` | `/api/v1/library/files/{id}/photos/{filename}` | media token (`?token=`) or `library:read_all` / `library:read_own` | Same media-token/ownership gate as thumbnail/plate-thumbnail (`401 Valid media token required...`, `403 Missing permission: library:read_own or library:read_all`); invisible/own-only foreign or inactive file -> `404 File not found`; filename not in the file's photos list or missing on disk -> `404 Photo not found`. Serves raw bytes with extension content type (`image/jpeg` for jpg/jpeg, `image/png`, `image/webp`; fallback `image/jpeg`) and `Cache-Control: no-cache` |
| `DELETE` | `/api/v1/library/files/{id}/photos/{filename}` | `library:update_all` / `library:update_own` | Active file missing -> `404 File not found`; own-only caller not creator -> `403 You can only update your own files`; filename not listed -> `404 Photo not found`. Unlinks the file and removes the name from `photos` (column set NULL when empty); returns `{"status": "deleted", "photos": [...]}` where the remaining list is `[]` when empty (not null) |
| `POST` | `/api/v1/library/files/{id}/preview-thumbnail` | `library:update_all` / `library:update_own` | Multipart part `thumbnail` (wrong/missing field or empty body -> `400 Invalid request body`, multipart body > 3 MiB -> `413 Thumbnail too large`). Active file missing -> `404 File not found`; own-only caller not creator -> `403 You can only update your own files`; file type must be `step`/`stp`/`pdf`/`csv`/`xlsx`/`ods` else `400 File type does not accept client-rendered thumbnails`; existing `thumbnail_path` -> `200 {"updated": false}` without reading/validating bytes. Content > 2 MiB -> `413 Thumbnail too large`; non-PNG known image (JPEG/GIF/WEBP/BMP) -> `400 Thumbnail must be a PNG image`; unreadable PNG header/zero dimensions -> `400 Invalid thumbnail image`; PNG edge > 2048 -> `400 Thumbnail image dimensions too large`. Valid PNG stored at `library/thumbnails/<32 hex>.png`, `thumbnail_path` filled only when still NULL (race loser deletes its file and answers `updated:false`); returns `{"updated": true}`. The P4 stores the PNG verbatim without resizing/re-encoding (no PIL), so >512-edge images are not downscaled |
| `GET` | `/api/v1/library/files/{id}/gcode` | `library:read_all` / `library:read_own` | Query `plate` optional signed int (invalid -> `422 Invalid request`). Visible active file (`404 File not found`) and stored bytes (`404 File not found on disk`) are checked first; `plate < 1` -> `400 Plate index must be >= 1`. `file_type` `3mf`/`gcode.3mf` (or filename ending `.gcode.3mf`) reads `*.gcode` members from any ZIP path (not only `Metadata/`): default = lowest numbered `plate_<n>.gcode` else first `.gcode` member, `?plate=N` exact (`404 Plate N not found in this file`); no members -> `404 No gcode found in 3MF file`; unreadable ZIP -> `400 Invalid 3MF file`; entry > 16 MiB -> `413 G-code too large`; success raw G-code `text/plain; charset=utf-8`. Legacy `file_type == "gcode"` serves stored bytes as text/plain; any other type -> `400 Unsupported file type` |
| `POST` | `/api/v1/library/files/{id}/slicer-token` | `library:read_all` / `library:read_own` | Visible active file (`404 File not found`); returns `{"token"}` stored in `auth_ephemeral_tokens` (`token_type='slicer_download'`, `nonce='library:<id>'`, TTL 300 s; expired slicer tokens pruned on mint) |
| `GET` | `/api/v1/library/files/{id}/dl/{token}/{filename}` | slicer token only (no auth headers) | Token verified unexpired + bound to `library:<id>` (multi-use within TTL), else `403 Invalid or expired download token` (before file lookup). Missing/trashed file -> `404 File not found`; stored bytes missing -> `404 File not found on disk`. Serves stored upload bytes `Content-Type: application/octet-stream`, `Content-Disposition: attachment; filename="<file.filename>"`, `Cache-Control: no-store`; `{filename}` is cosmetic |
| `GET` | `/api/v1/library/files/{id}/plates` | `library:read_all` / `library:read_own` | Visible active file (`404 File not found`), stored bytes (`404 File not found on disk`; missing SD -> `503 Library storage not ready`). A filename not ending `.3mf` (case-insensitive) returns the early-minimal shape `{file_id, filename, plates: [], is_multi_plate: false, build_volume: null}` without parsing. Otherwise returns `{file_id, filename, plates, is_multi_plate, has_mixed_filaments, embedded_printer, embedded_process, design_overrides, design_filament_setting_overrides, build_volume}`; plate entries mirror the archive plates fields (`index, name, objects, object_count, has_thumbnail, thumbnail_url, print_time_seconds, filament_used_grams, filaments, mixed_filaments`) **without** per-plate `bed_type`, and there is no top-level `has_gcode`. Index discovery, name/object precedence, filament filtering/sorting and early-minimal/no-plate behavior match the archive route; invalid ZIP / malformed `slice_info.config` return the full shape with `plates: []`; malformed `model_settings.config` / `plate_<n>.json` are skipped. `embedded_printer`/`embedded_process`, `design_overrides`, `design_filament_setting_overrides`, `build_volume` and `mixed_filaments`/`has_mixed_filaments` follow the archive route (early-minimal from a readable ZIP without plate metadata carries the computed `build_volume`; the non-3MF filename early return has `build_volume: null`) |
| `GET` | `/api/v1/library/files/{id}/plate-thumbnail/{plate_index}` | media token (`?token=`) or header ownership | Same media-token/ownership gate as `/thumbnail` (`401 Valid media token required...` / `403 Missing permission: library:read_own or library:read_all`, invisible rows `404 File not found`). Any signed integer `plate_index`; reads `Metadata/plate_<n>.png` verbatim as `image/png` even for non-3MF filenames; missing entry / invalid ZIP -> `404 Thumbnail for plate <n> not found`; non-integer path -> `404 Not Found`; missing stored bytes -> `404 File not found on disk` |
| `GET` | `/api/v1/library/files/{id}/filament-requirements` | `library:read_all` / `library:read_own` | Visible active file (`404 File not found`), stored bytes (`404 File not found on disk`; missing SD -> `503 Library storage not ready`). Query `plate_id` / `full_slots` / `request_id` validated as for the archive route. A filename not ending `.3mf` (case-insensitive) returns the early-minimal shape `{file_id, filename, plate_id: <int|null>, filaments: [], mixed_filaments: [], variable_layer_height: false}` after the disk check. Otherwise returns `{file_id, filename, plate_id, filaments, mixed_filaments, variable_layer_height}` with the same slice_info/mixed/layer-height/project-fallback rules as archives (no `archive_id`). Invalid ZIP returns the empty defaults |



API-key scopes: `library:read*` -> `can_read_status`; `library:upload`, `library:update_*`,
`library:delete_*` -> `can_manage_library` (both `_all` and `_own` names map to the same flag,
so keys with the flag get all rows). `created_by_id` = caller user id (JWT, or API-key owner
id; legacy ownerless keys / auth off -> `null`).

## Upload validation and metadata

1. Filename (`FileUploadResponse.filename` keeps the original name, path components stripped):
   basename only; non-empty, <= 255 chars; no control chars, no `< > : " / \ | ? *`, no trailing
   dot/space, DOS reserved stems (`CON`, `PRN`, `AUX`, `NUL`, `COM1..9`, `LPT1..9`) rejected ->
   `400 Filename contains characters not allowed on printer SD cards` (or `Filename is required
   and must be at most 255 characters`).
2. Only `.3mf` (case-insensitive) is accepted in this slice -> other extensions answer
   `400 Only .3mf files are supported yet` (upstream supports gcode/STL/images/PDF with
   dedicated parsers, deferred).
3. `.3mf` content must start with `PK\x03\x04` and parse as a readable ZIP (same parser as
   archives; see `docs/ARCHIVES.md`), else `400 This .3mf file isn't a valid ZIP container. 3MF
   files are ZIP archives - either the file is corrupted or it's raw gcode renamed to .3mf.
   Re-export from your slicer using its 'Export Plate Sliced File' action.`
4. `file_metadata` JSON stores the extracted 3MF fields minus the title/print_name (upstream
   `_without_print_name` on import): `print_time_seconds`, `filament_used_grams`,
   `filament_type`, `filament_color`, `layer_height`, `nozzle_diameter`, `bed_type`,
   `sliced_for_model` (only present keys; `null` metadata when nothing extracted). Because
   `print_name` is stripped, `FileResponse.print_name` / list `print_name` are `null` and
   metadata-derived fields come from `metadata`. `file_type` is classified from the ZIP
   contents like upstream `classify_file_type`: a `.3mf`/`.gcode.3mf` holding any `*.gcode`
   plate member is stored as `gcode.3mf`, one without G-code as `3mf`.
5. Thumbnail from `Metadata/plate_1.png` / `Metadata/thumbnail.png` (PNG only) stored next to
   the upload as `library/library_<hex>.png` (`thumbnail_path` null when absent).
6. Duplicate detection: SHA-256 `file_hash`; `duplicate_of` = id of the oldest active file with
   the same hash (or `null`); list/detail `duplicate_count` / `duplicates` ignore trashed rows.

## PUT body (FileUpdate subset)

Absent fields stay unchanged; `null` is ignored (`IgnoresNullForRequiredColumns`-style; clearing
is done with `""` / `0` / `false`):

| Field | Rules |
| --- | --- |
| `filename` | string 1..255, same filename validation (`400` reason on invalid characters); DB name only, stored bytes keep their `library_...` path |
| `folder_id` | int; `<= 0` clears the folder; positive ids must be visible+writable (`404 Folder not found` / `403 You can only add to your own folders and folders shared with everyone`) |
| `project_id` | int; `0` clears; any other id -> `404 Project not found` |
| `notes` | string <= 100000; `""` -> `null` |
| `external_url` | string <= 500, trimmed; `""` -> `null`; otherwise must start `http://` or `https://` (case-insensitive) else `422 Invalid request` |
| `clears_plate` | bool; switching `false -> true` requires `printers:clear_plate` (`403 Setting clears_plate requires printers:clear_plate`) |

Validation errors: `422 Invalid request` (wrong type/range), malformed JSON `400 Invalid JSON
body`, non-object JSON `422 Invalid request`, body > 16 KiB `400 Invalid request body`.

## Response shapes

`FileUploadResponse`: `id, filename, file_type ("3mf" or "gcode.3mf"), file_size,
thumbnail_path, duplicate_of, metadata`.

`FileResponse` (`GET /files/{id}`, `PUT`): `id, folder_id, folder_name (null), project_id,
project_name (null), is_external (false), filename, file_path (relative
`library/library_<hex>.3mf`), file_type, file_size, file_hash, thumbnail_path, metadata,
print_count (0), last_printed_at (null), notes, external_url, clears_plate, photos (stored list or []),
source_url (null), duplicates (array of `{id, filename, folder_id, folder_name, created_at}` or
null), duplicate_count, created_by_id, created_by_username, created_at, updated_at (ISO
`YYYY-MM-DDTHH:MM:SS`), print_name (null), print_time_seconds, filament_used_grams,
sliced_for_model`.

`FileListResponse` (`GET /files`): `id, folder_id, is_external, filename, file_type,
file_size, thumbnail_path, print_count, duplicate_count, created_by_id, created_by_username,
created_at, fs_modified_at (null), print_name, print_time_seconds, filament_used_grams,
sliced_for_model, tags ([{id, name}]), variant_group_id, variant_count, variant_group_name
(null unless `with_variant_members`), variant_position (null unless `with_variant_members`),
variant_group_editable (null unless `with_variant_members`), variant_elsewhere (false; true on
filtered-out members appended by `with_variant_members`), folder_name, external_url,
clears_plate, has_notes, photo_count (stored photos list length)`.

## Folders (`/api/v1/library/folders*`)

| Method | Path | Permission | Notes |
| --- | --- | --- | --- |
| `GET` | `/api/v1/library/folders` (and `/`) | `library:read_all` or `library:read_own` | Tree of visible folders (`children` nested, roots sorted by name). Read_own callers see their own folders, shared folders, folders holding a live own file, plus ancestors needed to reach those; file counts and activity times count only their own files for them |
| `POST` | `/api/v1/library/folders/external` | `settings:update` | Body `ExternalFolderCreate`: `name` 1..255, `external_path` 1..500, `readonly` bool default true, `show_hidden` bool default false, nullable `parent_id` int; invalid types -> `422 Invalid request`. Path validation: must resolve to an allowed root from `BAMBUDDY_EXTERNAL_ROOTS` (colon-separated env list; empty/default -> `400 External folders are not enabled on this deployment. Ask the operator to set BAMBUDDY_EXTERNAL_ROOTS=<colon-separated paths>.`), must not be under Bambuddy-managed data directories (`400 Cannot mount Bambuddy-managed directory: ...`), must be within an allowed root (`400 Path '...' is not within an allowed external root. Allowed roots: ...`), must exist/is directory/readable (`400 Path does not exist|is not a directory|is not readable: ...`). Duplicate resolved path -> `409 An external folder already exists for this path`; missing parent -> `404 Parent folder not found`. Creates a shared external folder (`is_external=true`, `created_by_id` = JWT user id, null for auth-off/API-key dependency) and returns `FolderResponse`. Firmware has no env allowlist, so on the P4 the default disabled `400` applies after body validation. |
| `POST` | `/api/v1/library/folders/{id}/scan` | `library:upload` | Visible folder (`404 Folder not found`); non-external or empty path -> `400 Not an external folder`; inaccessible/not-dir path -> `400 External path is not accessible: <path>`. Walks the mounted directory recursively (hidden dirs/files skipped unless `external_show_hidden`), creates external child folders (`is_external=1`, inherited readonly/show_hidden/owner/shared, `external_path`), scans allowed extensions (`3mf, gcode, gcode.3mf, stl, obj, step, stp, png, jpg, jpeg, gif, webp, svg, md, pdf, csv, xlsx, ods`; compound `.gcode.3mf` supported), skips symlink escapes/unsupported files, extracts 3MF metadata+thumbnail, G-code embedded thumbnail and small-image raw thumbnail copies, inserts `library_files` rows (`is_external=1`, absolute `file_path`, `file_hash` null, `fs_modified_at`), refreshes `fs_modified_at` on existing rows and folder mtime, removes vanished rows/thumbnails/queue references (pending/skipped queue rows cancelled, links cleared) and deletes empty vanished subfolders. Returns `200 {"status": "success", "added": N, "removed": N}`. |
| `POST` | `/api/v1/library/folders` | `library:upload` | `name` 1..255 required; `parent_id` optional (must be visible+writable); `project_id` non-null -> `404 Project not found`; `archive_id` optional (must be a visible active archive else `404 Archive not found`). `created_by_id` = caller user id, ownerless creation (auth off / no user) is `shared=true` |
| `GET` | `/api/v1/library/folders/{id}` | `library:read_all` / `library:read_own` | Invisible or missing -> `404 Folder not found` |
| `PUT` | `/api/v1/library/folders/{id}` | `library:update_all` / `library:update_own` | JSON object. With own-only: folder must be visible (`404`), must be owned by caller (`403 Only the folder's owner can change it`), `project_id`/`archive_id`/`shared` non-null -> `403 Linking folders requires library:update_all` / `403 Sharing folders requires library:update_all`. Fields: `name` 1..255; `parent_id` (`0` = root; own id -> `400 Folder cannot be its own parent`; missing parent -> `404 Parent folder not found`; moving into own subtree -> `400 Cannot move folder into its own subtree`; own-only target must be visible+writable); `project_id` (`0` unlink, else `404 Project not found`); `archive_id` (`0` unlink, else visible active archive `404 Archive not found`); `shared` bool (all-permission only). `null` ignored |
| `DELETE` | `/api/v1/library/folders/{id}` | `library:delete_all` / `library:delete_own` | Cascades: unlinks stored files and thumbnails of all files in the subtree (active + trashed), deletes their `library_files` rows, releases queue references (`library_file_id` cleared on every referencing row; pending rows are set to `cancelled` with `completed_at`), deletes the folder subtree. Returns `{"status": "success", "message": "Folder deleted"}`. Own-only delete blockers (`403`): not owner, folder or subtree linked to project/archive, subtree contains other users' folders/files (trashed files count), ownerless folder with children or files |
| `GET` | `/api/v1/library/folders/by-project/{project_id}` | `library:read_all` / `library:read_own` | Folders with `project_id` visible to the caller, ordered `name, id`; array of `FolderResponse` (`project_name` stays `null` until projects exist; hidden folders omitted). No match -> `[]` |
| `GET` | `/api/v1/library/folders/by-archive/{archive_id}` | `library:read_all` / `library:read_own` | Facade over the archive link: when the archive is missing, soft-deleted or invisible to the caller (archive read scope) -> `[]` (no folder rows leak); otherwise visible folders linked to that archive ordered `name, id` as `FolderResponse` (with `archive_id` / `archive_name` resolved) |
| `GET` | `/api/v1/library/folders/{id}/readme` | `library:read_all` / `library:read_own` | `404 Folder not found` when missing/invisible. Looks at active library files directly in the folder whose lower-case filename ends `.md` (read_own: own files only). No candidates -> `404 No markdown description in folder`. Preference: stem `readme`, then `description` (case-insensitive), otherwise alphabetically first lower-case filename. Missing bytes -> `404 Markdown file missing on disk`; unreadable -> `500 Could not read markdown file`. Returns `{"filename", "content", "truncated"}`: reads at most 512 KiB (`truncated=true` when longer), decodes UTF-8 replacing invalid bytes with U+FFFD. (Library uploads currently accept only `.3mf`, so markdown rows can only come from future file types/imports; the route answers the contract once present) |


Folder response (`FolderResponse`): `id, name, parent_id, project_id, archive_id (null when
the archive is missing/deleted/invisible), project_name (null), archive_name, is_external
(false), external_path (null), external_readonly (false), external_show_hidden (false),
file_count, latest_activity_at, created_by_id, shared, can_write, can_rename, can_delete,
created_at, updated_at`. Tree items (`FolderTreeItem`) carry the same fields without
`external_show_hidden`, `created_at`, `updated_at`, and with `children`; `latest_activity_at`
is the newest activity in the whole subtree (bubbled up from files/folders).

Access rules mirror upstream `services/library_folder_access.py`: read_all (and auth off)
sees/edits/deletes everything; read_own sees as described above; write = read_all, owner, or
shared folder; rename = update_all or (update_own and owner); delete = delete_all or
delete_own with the blocker rules. Owner is the API-key owner for named keys (`created_by_id`
= owner id), legacy ownerless keys own nothing.

## Tags (#1268)

Global cross-cutting labels for library files (catalog shared by all users; no
colors/icons; folders express hierarchy, tags express attributes). Association rows live in
`library_file_tags` (composite PK `(file_id, tag_id)`).

| Method | Path | Permission | Notes |
| --- | --- | --- | --- |
| `GET` | `/api/v1/library/tags` (and `/`) | `library:read_all` / `library:read_own` | Every catalog tag ordered by `lower(name), id`: `{id, name, file_count, created_at, updated_at}`. `file_count` = distinct active files carrying the tag; for read_own callers only their own active files count (catalog rows are still all visible) |
| `POST` | `/api/v1/library/tags` (and `/`) | `library:update_all` | Body `{"name": 1..64}` (trimmed; `name_key = lower(trim(name))` is unique). Duplicate key (case/whitespace-insensitive) -> `409 Tag with this name already exists`. Empty/whitespace-only or wrong type/range -> `422 Invalid request`. Returns **201** `TagResponse` with `file_count: 0` |
| `PATCH` | `/api/v1/library/tags/{id}` | `library:update_all` | Body `{"name": 1..64}` required. Missing -> `404 Tag not found`; duplicate key of another tag -> `409 Tag with this name already exists` (renaming to the same key, even different case/whitespace, is allowed and updates the stored name); `file_count` in the response counts every association row of the tag (trashed files included) |
| `DELETE` | `/api/v1/library/tags/{id}` | `library:update_all` | Deletes the tag and its association rows (files untouched), status **204** empty body; missing -> `404 Tag not found` |
| `POST` | `/api/v1/library/tags/bulk-assign` | `library:update_all` / `library:update_own` | Body `{"file_ids": [int, ...] (>=1), "tag_ids": [int, ...] (default []), "action": "add"|"remove"|"replace" (default "add")}`. Returns `{"files_updated", "associations_added", "associations_removed"}` |

Bulk-assign rules: the file scope is resolved first - only active files (`deleted_at IS NULL`)
visible to the caller (`update_all`: all; `update_own`: `created_by_id ==` caller user id);
other/unknown ids are silently dropped, and an empty scope returns all zeros. Unknown tag ids
are silently dropped too. `add` inserts missing `(file, tag)` pairs (idempotent);
`remove` deletes the listed pairs (zeros when no valid tag ids); `replace` deletes all pairs of
the visible files and inserts the new set (omitting `tag_ids` clears them; `associations_added`
= visible files x valid tags). For `add`/`remove` with no valid tag ids the response is all
zeros; otherwise `files_updated` is the resolved file count.

File listing integration: `FileListResponse.tags` carries the file's tags as
`[{"id", "name"}]` ordered by tag id (`FileResponse` has no `tags` field, matching upstream).
`GET /api/v1/library/files?tag_ids=A&tag_ids=B` (repeated parameter, positive ints; invalid ->
`422`) restricts the listing to active files carrying **all** listed tags (AND), bypassing the
folder/root/internal/external scoping (ownership filter still applies); unknown tag ids simply
match nothing. Soft-deleted files keep their associations for restore and are excluded from
bulk scopes and `GET /tags` counts; hard delete / folder cascade / empty trash remove the
association rows. `library:update_all` maps to the API-key scope flag `can_manage_library`, so
keys with that flag may manage the catalog; JWT users without the permission get
`403 Missing required permissions: library:update_all`.

## Variant groups (#671 / #2570)

One job sliced for several printer models. A group stores no model information: each member's
target model comes from the request's explicit `target_model` (persisted normalized into
`library_files.variant_target_model`), else `variant_target_model`, else
`file_metadata.sliced_for_model`, normalized like the queue's `normalize_model_name` (internal
codes such as `BL-P001`/`C12` and `Bambu Lab ...` spellings resolve to short names `X1C`/`P1S`).

| Method | Path | Permission | Notes |
| --- | --- | --- | --- |
| `POST` | `/api/v1/library/variant-groups` (and `/`) | `library:update_all` / `library:update_own` | Body `{"members": [{"library_file_id": int, "target_model": str|null (<=50)}, ...] (>=2), "name": str|null (<=255)}`. Errors in order: `422 Invalid request` (validation); `400 The same file cannot appear twice in a variant group`; `404 Library file not found: <id>` (first missing/invisible active file; own-only callers only load their own rows); `409 <shown> already belongs to a variant group` (first offending member); `400 <shown> is not a sliced file — only sliced output can be a print variant` (`file_type` must be `gcode.3mf` or `gcode`); `400 <shown> does not say which printer it was sliced for — set its target model explicitly`; `400 <shown> and <earlier shown> are both sliced for <model> — variants must target different printers`. Returns **201** `VariantGroupResponse`. Default name = first member filename the caller may read, else `Variant group` (empty `name` falls back too). `created_by_id` = caller user id / API-key owner, `null` when auth is off or the key has no owner. Explicit target models are persisted normalized only when validation succeeds |
| `GET` | `/api/v1/library/variant-groups/by-file/{file_id}` | `library:read_all` / `library:read_own` | `404 Library file not found` (missing/invisible active file), `404 File is not part of a variant group`; returns `VariantGroupResponse` with visible members |
| `GET` | `/api/v1/library/variant-groups/{group_id}` | `library:read_all` / `library:read_own` | `404 Variant group not found` when missing or when the caller sees no live member (never confirms another user's group) |
| `PATCH` | `/api/v1/library/variant-groups/{group_id}` | `library:update_all` / `library:update_own` | Body `{"name": str|null (<=255), "member_file_ids": [int]|null}` (`null`/absent = unchanged; `name: ""` allowed). `member_file_ids` must contain exactly the set of live members (`400 member_file_ids must list exactly the group's current members`); duplicates or invisible/missing rows -> `404 Library file not found`; list order becomes `variant_position` 0..n-1. Returns `VariantGroupResponse` |
| `POST` | `/api/v1/library/variant-groups/{group_id}/members` | `library:update_all` / `library:update_own` | Body `VariantGroupMemberRequest` (`library_file_id`, optional `target_model`). `404 Library file not found`; `409 <shown> is already in this group` / `409 <shown> already belongs to a variant group`; then the same sliced/model/duplicate-model `400` checks (against live members). Appends at `variant_position` = live member count; returns `VariantGroupResponse` |
| `DELETE` | `/api/v1/library/variant-groups/{group_id}/members/{file_id}` | `library:update_all` / `library:update_own` | **204** empty body. Missing group, invisible file or file not in this group -> `404 Variant group not found`. Clears the member's group/position (other members keep their positions) and dissolves the group (ungroups all rows incl. trashed, deletes the group) when fewer than two live members remain |
| `DELETE` | `/api/v1/library/variant-groups/{group_id}` | `library:update_all` / `library:update_own` | **204** empty body. Ungroups every member (trashed included) and deletes the group; files stay intact. Missing -> `404 Variant group not found` |

`VariantGroupResponse`: `{"id", "name", "members": [{"library_file_id", "filename",
"target_model", "position", "clears_plate"}]}`; members are live rows ordered
`variant_position, id` restricted to rows the caller may read (read_own: own files only).

Visibility, masking and change rules (`#3628`): read_own callers never see other users'
members or counts. A stored group name is shown only when the caller created the group, the name
equals a visible member's filename, or the caller has read_all (auth off included); otherwise
`VariantGroupResponse` falls back to the first visible member's filename (or `""`) and the list
projection emits `variant_group_name: null`. Error messages call files the caller cannot read
`another file`. A caller without update_all may change a group only when they see at least one
live member (else `404 Variant group not found`) and every live member was created by them (else
`403 You may not change this variant group`).

File list integration: `FileListResponse.variant_group_id` and `variant_count` (live members of
the group the caller may see; 0 without a group) are always projected. With
`?with_variant_members=true` (bool; invalid -> `422`): `variant_group_name` (masked as above),
`variant_position` and `variant_group_editable` (update_all or auth off; otherwise update_own
and every live member is the caller's: `mine > 0 && mine == total`) are filled, and live visible
members of represented groups that the folder/root/tag filters left out are appended after the
listing (group id, position, id order) with `variant_elsewhere: true` and their `folder_name`
(main rows keep `variant_elsewhere: false`). `variant_count` still spans the whole visible
group. Trashed members keep their group link for restore but are excluded from responses,
counts, editability and member scopes; hard delete / folder cascade / empty trash simply remove
the row (a group that falls below two live members that way stays until a member is removed
through the endpoint above, mirroring upstream). API-key scopes are the library ones
(`can_read_status` for reads, `can_manage_library` for writes); the ownership gate answers the
generic `403 Missing permission: <own> or <all>` when a valid key lacks the mapped flag.

## Add to queue (bulk, `/api/v1/library/files/add-to-queue`)

| Method | Path | Permission | Notes |
| --- | --- | --- | --- |
| `POST` | `/api/v1/library/files/add-to-queue` (and `/`) | `queue:create` (API keys `can_queue`) | Body `{"file_ids": [int, ...] (>=1 required), "printer_id": int|null, "target_model": str|null}`; invalid types/empty ids -> `422 Invalid request`, malformed JSON `400 Invalid JSON body`. Returns `{"added": [{"file_id", "filename", "queue_item_id"}], "errors": [{"file_id", "filename", "error"}]}` in request order |

Batch-level targeting (before any per-file work): `target_model` is normalized like the queue
(`normalize_model_name`; empty string counts as absent). Naming both `printer_id` and a
non-empty normalized `target_model` -> `400 Cannot specify both printer_id and target_model`.
`printer_id` must exist (any printer row, even inactive) else `400 Printer not found`; without a
printer, a non-empty `target_model` must match an active printer's `model` case-insensitively
and is stored in that printer's spelling, else `400 No active printers for model: <normalized>`.

Per file (duplicates are processed per occurrence): the active library row must be visible to
the caller (`library:read_all` or own `created_by_id ==` caller; ownerless rows need
`library:read_all`) else error `filename: "(not found)"`, `error: "File not found"`. Files whose
lower-case name neither ends `.3mf` nor looks sliced (ends `.gcode` or contains `.gcode.`) ->
`Not a sliced file. Only .gcode or .gcode.3mf files can be printed.`; the stored file must exist
on disk else `File not found on disk`. `.3mf` files are judged by their ZIP contents: a readable
ZIP with no `*.gcode` member -> `<filename> isn't sliced yet. Slice it first, then print the
sliced file.`; an unreadable/missing-G-code file whose name is not sliced-named -> the
`Not a sliced file...` error. G-code compatibility uses the same family gate/message as
`POST /queue`: gate model is the named printer's model, else the explicit canonical
`target_model` (no gate when the model is inferred); mismatch ->
`File was sliced for <sliced_for> and cannot be dispatched to <gate_model> printers`.

Resulting queue row: `printer_id` = request printer (null otherwise); `target_model` = explicit
canonical model for every file when `target_model` was named, otherwise each file's inferred
model (`variant_target_model` override, else metadata `sliced_for_model`, normalized and
matched to an active printer's spelling; no active printer -> null/unassigned); `plate_id` =
lowest `Metadata/plate_<n>.gcode` number when the file carries at least two numbered plate
G-code members (null otherwise); `required_filament_types` = sorted unique JSON array of used
filaments from `slice_info.config` only when `target_model` is set (used = `used_g > 0` or a
`directly_used`/`used_for_object`/`used_for_support` flag `"true"`; restricted to the printed
plate when `plate_id` is set, else across all plates; empty -> null); `position` = max of
`position` over **all** queue rows + 1, incrementing per added file; `status = "pending"`;
`confirm_outcome` from settings key `default_confirm_outcome` (true only for `"true"`);
print options from settings keys `default_bed_levelling`, `default_flow_cali`,
`default_nozzle_offset_cali` (tri-state `on`/`off`/`auto`; `true`/`1` -> `on`, `false`/`0` ->
`off`, unknown -> `auto`), `default_vibration_cali` (default true), `default_layer_inspect`
(default false), `default_timelapse` (default false), booleans true only for stored `"true"`;
`manual_start` = review gate (auth enabled and caller lacks both `queue:start_unreviewed` and
`queue:update_all`); `clears_plate` copied from the library file; `created_by_id` = caller user
id / API-key owner (`null` auth off or ownerless key); `project_id` = library file's
`project_id` when set (folder project attribution is not present yet).

Partial success answers 200 with both arrays. If no file could be added and at least one error
exists the response is `400 {"detail": {"message": "No files could be added to the queue.",
"errors": [...]}}` and nothing is inserted. Upstream's MQTT/notification/WS "jobs added"
announcements remain deferred. Printer scope (#1727) is enforced: `printer_id` must be in the
caller's scope (`404 Printer not found`, checked before the missing-printer `400`), and a
restricted API key without a `printer_id` (including model-inferred/unassigned batches) gets
`400 A caller limited to certain printers must queue to a specific printer, not to any
printer of a model`; restricted JWT users keep allowing model targeting.

## Stats and bulk operations

| Method | Path | Permission | Notes |
| --- | --- | --- | --- |
| `GET` | `/api/v1/library/stats` (and `/`) | `library:read_all` / `library:read_own` | Active (`deleted_at IS NULL`) files in caller scope (read_own: own files). Returns `total_files`, `total_folders` (all folders for read_all/auth off; visible-folder count for read_own), `total_size_bytes` (sum `file_size`), `files_by_type` (map `file_type` -> count, e.g. `{"3mf": 1, "gcode.3mf": 2}`), `total_prints` (sum `print_count`), `disk_free_bytes`, `disk_total_bytes`, `disk_used_bytes` (`total - free`; FATFS `/sdcard` volume, zeros when unavailable) |
| `POST` | `/api/v1/library/files/move` (and `/`) | `library:update_all` / `library:update_own` | Body `{"file_ids": [int, ...] (required), "folder_id": int|null (null/omitted = root)}`. `folder_id` non-null must be an existing writable folder for the caller (all-scope: exists else `404 Folder not found`; own-scope: visible+writable else `404 Folder not found` / `403 You can only add to your own folders and folders shared with everyone`). Active files only (missing/trashed ids ignored); non-owned files are skipped (`update_own`) with `{"file_id", "code": "not_owner", "reason": "not the file owner"}`; duplicates are processed per occurrence; managed-to-managed moves are DB-only (`folder_id` only). Returns `{"status": "success", "moved", "skipped", "skipped_reasons": [...]}` |
| `POST` | `/api/v1/library/bulk-delete` (and `/`) | `library:delete_all` / `library:delete_own` | Body `{"file_ids": [int] = [], "folder_ids": [int] = []}` (fields optional; explicit null or invalid types -> `422`). Files: active rows in scope are soft-deleted to trash (non-owned skipped, missing/trashed ignored); `deleted_files` counts the files actually soft-deleted. Folders (processed after files): each existing folder in scope is deleted with the same cascade as `DELETE /folders/{id}` (files in its subtree incl. trashed are hard-deleted, bytes/thumbnails unlinked, queue references released, tag associations dropped, subfolders removed); own-only callers skip folders they cannot see and folders rejected by the folder delete blocker, and `deleted_files` additionally counts only **direct** active files in each deleted folder (descendant files removed by the cascade are not counted, matching upstream). Returns `{"deleted_files", "deleted_folders"}`. No external files/folders exist in this slice, so every file takes the trash path |

Validation: `422 Invalid request`, malformed JSON `400 Invalid JSON body`, non-object JSON `422
Invalid request`. API-key scopes are the library ones (`can_read_status` for stats,
`can_manage_library` for move/bulk delete); ownership gates answer the generic `403 Missing
permission: <own> or <all>` when a valid key lacks the mapped flag.

## Trash bin and admin purge (#1008)

| Method | Path | Permission | Notes |
| --- | --- | --- | --- |
| `GET` | `/api/v1/library/trash` | `library:delete_all` / `library:delete_own` | `limit` 1..500 (default 100), `offset` >= 0; ordered `deleted_at DESC, id DESC`. `delete_all` sees every trashed row, own-only only rows with `created_by_id ==` caller user id. Returns `{"items": [TrashFile], "total": int, "retention_days": int}`; `TrashFile` = `id, filename, file_size, thumbnail_path, folder_id, folder_name, created_by_id, created_by_username, deleted_at, auto_purge_at` (`deleted_at + retention_days`) |
| `POST` | `/api/v1/library/trash/{id}/restore` | `library:delete_all` / `library:delete_own` | Clears `deleted_at` (file reappears in listings/lists); missing or not trashed -> `404 Trashed file not found`; own-only mismatch -> `403 You can only manage your own trashed files`. Returns `{"status": "success", "id": id}` |
| `DELETE` | `/api/v1/library/trash/{id}` | `library:delete_all` / `library:delete_own` | Permanently deletes a trashed row: bytes + thumbnail unlinked, queue references released (see below), row removed. Returns `{"status": "success"}`. Same 404/403 as restore |
| `DELETE` | `/api/v1/library/trash` (and `/`) | `library:delete_all` / `library:delete_own` | Empties the caller's scope (all trashed rows for `delete_all`, own rows otherwise) with the same hard-delete semantics. Returns `{"deleted": int}` |
| `GET` | `/api/v1/library/trash/settings` (and `/`) | `library:purge` (admin only) | `{"retention_days": 30, "auto_purge_enabled": false, "auto_purge_days": 90, "auto_purge_include_never_printed": true}` (persisted in `settings` keys `library_trash_retention_days`, `library_auto_purge_enabled`, `library_auto_purge_days`, `library_auto_purge_include_never_printed`) |
| `PUT` | `/api/v1/library/trash/settings` (and `/`) | `library:purge` | Body `TrashSettings`: `retention_days` required int 1..365; `auto_purge_enabled` bool (default false); `auto_purge_days` int 7..3650 (default 90); `auto_purge_include_never_printed` bool (default true). Omitted optionals reset to their defaults; invalid -> `422 Invalid request`; returns the saved settings |
| `GET` | `/api/v1/library/purge/preview` | `library:purge` | Query `older_than_days` required 1..3650, `include_never_printed` bool default true. Read-only: `{"count", "total_bytes", "sample_filenames" (first 5 by created_at), "older_than_days", "include_never_printed"}` for active non-external files where `last_printed_at < now - days` or (`include_never_printed` and `last_printed_at IS NULL` and `created_at < now - days`) |
| `POST` | `/api/v1/library/purge` (and `/`) | `library:purge` | Body `{"older_than_days": 1..3650, "include_never_printed": bool = true}`; moves matching active files to the trash (`deleted_at = now`), returns `{"moved_to_trash": int}`; idempotent (already trashed rows are skipped) |

Hard-deleting a library file (single, empty trash, folder cascade or purge follow-up) releases
queue references: rows with `library_file_id = id` and `archive_id IS NULL` whose status is
`pending` or `skipped` become `cancelled` (`completed_at = now`, `error_message = "'<filename>'
was deleted from the library"`); every remaining row referencing the file gets
`library_file_id = NULL` (other statuses like `completed`/`printing` keep their status).

`library:purge` has no API-key scope mapping: API keys get `403 API keys cannot be used for
administrative operations`; JWT users without the permission get `403 Missing required
permissions: library:purge`. Ownership gates (`library:delete_all|own`) report the generic
`403 Missing permission: library:delete_own or library:delete_all` when credentials are valid
but neither permission (or the mapped API-key scope flag) is held. The background sweeper
(`main/sweepers.cpp`, simulator `run_sweepers()`, `docs/NOTIFICATIONS.md`) enforces trash
retention (hard-delete past `library_trash_retention_days`) and the throttled auto-purge
(once per 24 h when `library_auto_purge_enabled` is true).

## Queue integration (`library_file_id`)

`POST /api/v1/queue` accepts `library_file_id` as the source instead of `archive_id` (both
sent: the archive wins and `library_file_id` stays `null`). Gates: `queue:create`; file must be
active (`404 Library file not found`); with auth enabled the caller needs `library:read_all` or
own the file (`404 Library file not found` otherwise; API keys act as their owner for
`created_by_id`). No reprint permission is required for library sources. The cross-model G-code
gate uses `file_metadata.sliced_for_model`; `required_filament_types` (model-targeted jobs)
uses `file_metadata.filament_type` + override types; `print_time_seconds` cache and response
engine fields (`print_time_seconds`, `filament_used_grams`, `filament_type`, `filament_color`,
`layer_height`, `nozzle_diameter`, `sliced_for_model`, `bed_type`) come from the metadata;
`library_file_name` = `file_metadata.print_name` else `filename`, `library_file_thumbnail` =
`thumbnail_path`; `clears_plate` inherits the library file's flag unless the request sends an
explicit value (turning it on for a file that does not clear needs `printers:clear_plate`).
Existing queue rows keep their `library_file_id` after the file is trashed (trash only hides
the file from library listings).

Printer scope (#1727, auth enabled) also applies to folder archive links: an archive is
linkable/visible only when it is active, owned/visible per the library read rules, and
printed in the caller's scope (`print_archives.printer_id` NULL or in scope, or any
`print_log_entries` run of the archive on an in-scope printer). Folder responses and the
folder tree/by-project views hide other archive links as `archive_id: null, archive_name: null`;
creating/updating a folder with an out-of-scope archive answers `404 Archive not found`; and
`GET /folders/by-archive/{id}` returns `[]` for an invisible archive.

Schema note: external files and folders carry `fs_modified_at` (schema v25, `library_files.fs_modified_at`);
file/folder `latest_activity_at` uses `COALESCE(fs_modified_at, updated_at)`.

## Deferred

Variant-group
consumption on
the queue/File Manager print action (the group catalog exists; cross-model queue variants and
auto-matching on dispatch are deferred), server-side STL/PDF/image thumbnail rendering
(non-3MF uploads store raw; gcode baseline thumbnails and small-image raw copy are
implemented, larger images have no thumbnail until client-side/preview tools), `POST
/files/combine` (STL mesh combining stays host-only), queue job-added announcements.
Client-rendered preview thumbnails for non-3MF rows are implemented above (PNG stored
verbatim, no server-side downscale); `POST /files/extract-zip` is implemented above;
legacy `/files/{id}/print` is the 410 stub above. `project_id`, `project_name`,
`source_*` and `last_printed_at` stay `null`/0 until those slices. Plate responses
compute `mixed_filaments` / `has_mixed_filaments`, embedded presets, design overrides,
filament setting overrides and `build_volume` (see `docs/ARCHIVES.md`). Filament-requirements
omits slicer sidecar previews, 3MF geometry slot scoping, and `nozzle_id`/rack group
annotations.
