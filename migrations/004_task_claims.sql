-- Optional v1 correlation. A claim and its first usage intent commit together.
CREATE TABLE IF NOT EXISTS task_claims (
 agent_id VARBINARY(128) NOT NULL, task_id VARBINARY(96) NOT NULL,
 client_attempt_id VARBINARY(96) NOT NULL, request_id CHAR(48) NOT NULL,
 deadline_ms BIGINT NOT NULL, retries INT NOT NULL, token_budget BIGINT NOT NULL,
 PRIMARY KEY(agent_id,task_id,client_attempt_id), UNIQUE KEY(request_id)
) ENGINE=InnoDB;
INSERT IGNORE INTO schema_migrations(version) VALUES(4);
