-- Thread-host desktop catalog (projects / thread entries / plugin registry)
-- and CLI workspace memories. Replaces the legacy <desktop_dir>/*.json files
-- and <pico_home>/memories/memories.json as the authoritative store; the JSON
-- files are imported once and kept as backups.

CREATE TABLE IF NOT EXISTS cli_catalog_projects (
    id TEXT PRIMARY KEY NOT NULL,
    name TEXT NOT NULL DEFAULT '',
    path TEXT NOT NULL DEFAULT '',
    added_at INTEGER NOT NULL DEFAULT 0,
    last_opened_at INTEGER NOT NULL DEFAULT 0,
    sort_order INTEGER NOT NULL DEFAULT 0
);

-- Thread presentation metadata, keyed by (connection_id, thread_id). Only
-- "local" connection entries were ever persisted by the legacy JSON catalog.
CREATE TABLE IF NOT EXISTS cli_catalog_entries (
    connection_id TEXT NOT NULL,
    thread_id TEXT NOT NULL,
    pinned INTEGER NOT NULL DEFAULT 0,
    has_section_id INTEGER NOT NULL DEFAULT 0,
    section_id TEXT NOT NULL DEFAULT '',
    archived INTEGER NOT NULL DEFAULT 0,
    last_viewed_at INTEGER NOT NULL DEFAULT 0,
    sort_order INTEGER NOT NULL DEFAULT 0,
    has_sandbox INTEGER NOT NULL DEFAULT 0,
    sandbox TEXT NOT NULL DEFAULT '',
    has_approval INTEGER NOT NULL DEFAULT 0,
    approval TEXT NOT NULL DEFAULT '',
    PRIMARY KEY (connection_id, thread_id)
);

-- Installed-plugin registry. item_json preserves the full legacy record
-- (name/version/category/description/author/source/sourcePath/skills[]) so
-- the JSON document round-trips losslessly; the scalar columns mirror
-- enabled/installedAt for querying.
CREATE TABLE IF NOT EXISTS cli_catalog_plugins (
    plugin_id TEXT PRIMARY KEY NOT NULL,
    enabled INTEGER NOT NULL DEFAULT 1,
    installed_at INTEGER NOT NULL DEFAULT 0,
    item_json TEXT NOT NULL DEFAULT ''
);

-- CLI/workspace memories (dedup by normalized content within scope+workspace).
CREATE TABLE IF NOT EXISTS cli_memories (
    id TEXT PRIMARY KEY NOT NULL,
    scope TEXT NOT NULL DEFAULT 'global',
    workspace_key TEXT NOT NULL DEFAULT '',
    category TEXT NOT NULL DEFAULT 'general',
    content TEXT NOT NULL DEFAULT '',
    content_norm TEXT NOT NULL DEFAULT '',
    pinned INTEGER NOT NULL DEFAULT 0,
    created_at INTEGER NOT NULL DEFAULT 0,
    updated_at INTEGER NOT NULL DEFAULT 0
);

-- One-time legacy JSON import tombstones (markers: projects.json,
-- thread_entries.json, plugins.json, memories.json). Once present, the
-- corresponding legacy file is never imported again.
CREATE TABLE IF NOT EXISTS cli_data_imports (
    marker TEXT PRIMARY KEY NOT NULL,
    imported_at INTEGER NOT NULL DEFAULT 0
);
