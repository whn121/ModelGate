-- Immutable authorization to admit once, independent of quota leases and task_claims.
CREATE TABLE IF NOT EXISTS client_request_claims (
 agent_id VARBINARY(128) NOT NULL, endpoint VARBINARY(64) NOT NULL,
 key_hash BINARY(64) NOT NULL, fingerprint BINARY(64) NOT NULL,
 request_id CHAR(48) NOT NULL, processing_until DATETIME(3) NOT NULL,
 retain_until DATETIME(3) NULL,
 PRIMARY KEY(agent_id,endpoint,key_hash), UNIQUE KEY(request_id), INDEX(retain_until)
) ENGINE=InnoDB;
INSERT IGNORE INTO schema_migrations(version) VALUES(5);
