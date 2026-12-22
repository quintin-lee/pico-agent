-- V055: AI 长期记忆衰减归档原因与自动合并目标溯源 (SQLite)

ALTER TABLE ai_user_memories ADD COLUMN archive_reason TEXT NOT NULL DEFAULT '';
ALTER TABLE ai_user_memories ADD COLUMN merged_into_id INTEGER NOT NULL DEFAULT 0;
