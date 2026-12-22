-- V019: one-time tickets for cross-device (web <-> desktop) login handoff.
-- A ticket is short-lived and single-use; it is bound to the user's current
-- token_version so a global logout invalidates outstanding tickets.

CREATE TABLE IF NOT EXISTS auth_device_tickets (
    id            INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id       INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    token_hash    TEXT NOT NULL UNIQUE,
    token_version INTEGER NOT NULL DEFAULT 0,
    expires_at    INTEGER NOT NULL,
    used_at       INTEGER,
    created_at    INTEGER NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_auth_device_tickets_expires
    ON auth_device_tickets(expires_at);
