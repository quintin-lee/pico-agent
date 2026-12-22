-- V054: AI 消息记忆溯源持久化与记忆关联实体过时检测 (SQLite)

ALTER TABLE ai_messages ADD COLUMN memory_refs TEXT NOT NULL DEFAULT '';

ALTER TABLE ai_user_memories ADD COLUMN linked_entity_type TEXT NOT NULL DEFAULT '';
ALTER TABLE ai_user_memories ADD COLUMN linked_entity_id INTEGER NOT NULL DEFAULT 0;
ALTER TABLE ai_user_memories ADD COLUMN stale_reason TEXT NOT NULL DEFAULT '';
