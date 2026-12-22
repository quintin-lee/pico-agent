-- V068: OAuth PKCE/state/nonce one-time store & persistent TOTP replay protection

CREATE TABLE IF NOT EXISTS oauth_auth_states (
    state         TEXT PRIMARY KEY,
    provider      TEXT NOT NULL,
    code_verifier TEXT NOT NULL,
    nonce         TEXT NOT NULL DEFAULT '',
    expires_at    INTEGER NOT NULL,
    created_at    INTEGER NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_oauth_auth_states_expires
    ON oauth_auth_states(expires_at);

CREATE TABLE IF NOT EXISTS totp_used_steps (
    user_id    INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    time_step  INTEGER NOT NULL,
    expires_at INTEGER NOT NULL,
    used_at    INTEGER NOT NULL,
    PRIMARY KEY (user_id, time_step)
);

CREATE INDEX IF NOT EXISTS idx_totp_used_steps_expires
    ON totp_used_steps(expires_at);
