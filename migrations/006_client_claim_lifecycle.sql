-- MySQL 8 / InnoDB: one atomic ALTER. Existing rows and inserts by 005
-- binaries are deliberately never eligible for rotation or automatic deletion.
-- If only part of the expected schema exists, the duplicate column/index
-- error must stop the migration rather than incorrectly stamping version 6.
SET @mg_claim_ddl = IF(
 (SELECT COUNT(*) FROM information_schema.columns WHERE table_schema=DATABASE()
  AND table_name='client_request_claims' AND is_nullable='NO' AND
  ((column_name='claim_state' AND column_type='enum(''legacy'',''owned'',''retryable'',''completed'')'
    AND column_default='legacy') OR
   (column_name='retention_hours' AND column_type='smallint unsigned' AND column_default='0'))) = 2
 AND (SELECT GROUP_CONCAT(column_name ORDER BY seq_in_index) FROM information_schema.statistics
      WHERE table_schema=DATABASE() AND table_name='client_request_claims' AND index_name='claim_expiry')
     = 'claim_state,retain_until',
 'DO 0',
 'ALTER TABLE client_request_claims
 ADD COLUMN claim_state ENUM(''legacy'',''owned'',''retryable'',''completed'') NOT NULL DEFAULT ''legacy'',
 ADD COLUMN retention_hours SMALLINT UNSIGNED NOT NULL DEFAULT 0,
 ADD INDEX claim_expiry (claim_state,retain_until)');
PREPARE mg_claim_stmt FROM @mg_claim_ddl;
EXECUTE mg_claim_stmt;
DEALLOCATE PREPARE mg_claim_stmt;

INSERT IGNORE INTO schema_migrations(version) VALUES(6);
