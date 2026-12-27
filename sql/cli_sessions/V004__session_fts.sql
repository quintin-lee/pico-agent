-- P1-4: FTS5 trigram full-text index over CLI session message content.
-- Populated on session save (coding_session_store_fts.c) and cleaned up on
-- session delete. The trigram tokenizer enables substring "recall" searches
-- across past-session message bodies. session_id/seq are stored but not
-- indexed (retrieval keys, not search text).
CREATE VIRTUAL TABLE IF NOT EXISTS cli_session_fts USING fts5(
    session_id UNINDEXED,
    seq        UNINDEXED,
    body,
    tokenize = 'trigram'
);
