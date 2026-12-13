-- Intent is autocommitted before dispatch; terminal updates share the audit transaction.
CREATE TABLE IF NOT EXISTS usage_attempts (
 request_id CHAR(48) NOT NULL, attempt_no INT NOT NULL,
 agent_id VARCHAR(128) NOT NULL, model VARCHAR(128) NOT NULL, upstream_id VARCHAR(128) NOT NULL,
 traffic_class ENUM('online','batch') NOT NULL, reserved_tokens BIGINT NOT NULL,
 started_at BIGINT NOT NULL, finished_at BIGINT NULL, http_status INT NULL,
 meter_state ENUM('pending','not_sent','confirmed','unknown') NOT NULL DEFAULT 'pending',
 prompt_tokens BIGINT NULL, completion_tokens BIGINT NULL, total_tokens BIGINT NULL,
 PRIMARY KEY(request_id,attempt_no), INDEX(upstream_id,started_at),
 INDEX(upstream_id,meter_state,started_at)
) ENGINE=InnoDB;
INSERT IGNORE INTO schema_migrations(version) VALUES(3);
