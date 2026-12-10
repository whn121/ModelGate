-- Non-destructive precision upgrade for authoritative propagation timestamps.
ALTER TABLE control_state MODIFY updated_at TIMESTAMP(3) DEFAULT CURRENT_TIMESTAMP(3) ON UPDATE CURRENT_TIMESTAMP(3);
INSERT IGNORE INTO schema_migrations(version) VALUES(2);
