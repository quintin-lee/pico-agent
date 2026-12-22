-- V065: Mobile biometric refresh tokens (device-bound, rotated, revocable)

CREATE TABLE IF NOT EXISTS user_refresh_tokens (
    id              INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id         INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    device_id       TEXT NOT NULL,
    device_name     TEXT NOT NULL DEFAULT '',
    token_hash      TEXT NOT NULL UNIQUE,
    token_version   INTEGER NOT NULL DEFAULT 0,
    expires_at      INTEGER NOT NULL,
    last_used_at    INTEGER,
    revoked_at      INTEGER,
    created_at      INTEGER NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_user_refresh_tokens_user_device
    ON user_refresh_tokens(user_id, device_id);

CREATE INDEX IF NOT EXISTS idx_user_refresh_tokens_expires
    ON user_refresh_tokens(expires_at);
