-- MySQL 8 / InnoDB. Run serially with writes and concurrent DDL stopped.
-- Accept only the published 005 or 006 shape, even on a stamped database.
-- Count matched parts separately: neither an index name nor a column list
-- proves uniqueness, order or full-length coverage of the claim key.
-- Both duplicate lookup and completion join by request_id. Compare the
-- actual columns, not defaults inherited by future tables. Even without
-- metering, completion LEFT JOINs usage_attempts.
SET @mg_claim_check = '
SELECT CASE
 WHEN cols=7 AND parts=5 AND lifecycle=0 AND expiry=0 THEN 5
 WHEN cols=9 AND parts=7 AND lifecycle=2 AND expiry=2 THEN 6
 END INTO @mg_claim_shape
FROM (
 SELECT COUNT(*) AS cols,
  SUM(extra='''' AND column_default IS NULL AND
      is_nullable=IF(column_name=''retain_until'',''YES'',''NO'') AND
      (CAST(column_name AS BINARY),column_type) IN (
       (''agent_id'',''varbinary(128)''), (''endpoint'',''varbinary(64)''),
       (''key_hash'',''binary(64)''), (''fingerprint'',''binary(64)''),
       (''request_id'',''char(48)''), (''processing_until'',''datetime(3)''),
       (''retain_until'',''datetime(3)''))) AS base_cols,
  SUM(extra='''' AND is_nullable=''NO'' AND
      (CAST(column_name AS BINARY),CAST(column_type AS BINARY),CAST(column_default AS BINARY)) IN (
       (''claim_state'',''enum(''''legacy'''',''''owned'''',''''retryable'''',''''completed'''')'',''legacy''),
       (''retention_hours'',''smallint unsigned'',''0''))) AS lifecycle
 FROM information_schema.columns
 WHERE table_schema=DATABASE() AND table_name=''client_request_claims''
) c CROSS JOIN (
 SELECT COUNT(*) AS parts,
  SUM(full_part AND (idx,non_unique,seq_in_index,col) IN (
       (''PRIMARY'',0,1,''agent_id''), (''PRIMARY'',0,2,''endpoint''),
       (''PRIMARY'',0,3,''key_hash''), (''request_id'',0,1,''request_id''),
       (''retain_until'',1,1,''retain_until''))) AS base_parts,
  SUM(full_part AND idx=''claim_expiry'' AND non_unique=1 AND
      (seq_in_index,col) IN ((1,''claim_state''),(2,''retain_until''))) AS expiry
 FROM (
  SELECT CAST(index_name AS BINARY) AS idx, non_unique, seq_in_index, CAST(column_name AS BINARY) AS col,
         sub_part IS NULL AND index_type=''BTREE'' AND collation=''A'' AND is_visible=''YES'' AS full_part
  FROM information_schema.statistics
  WHERE table_schema=DATABASE() AND table_name=''client_request_claims''
 ) s
) i
WHERE base_cols=7 AND base_parts=5
 AND (SELECT COUNT(*)=4 AND COUNT(DISTINCT character_set_name,collation_name)=1
      FROM information_schema.columns WHERE table_schema=DATABASE()
       AND table_name IN (''client_request_claims'',''request_audits'',''usage_records'',''usage_attempts'')
       AND column_name=''request_id'' AND column_type=''char(48)'' AND is_nullable=''NO''
       AND character_set_name IS NOT NULL AND collation_name IS NOT NULL)
 AND EXISTS (SELECT 1 FROM information_schema.tables WHERE table_schema=DATABASE()
             AND table_name=''client_request_claims'' AND engine=''InnoDB'')
 AND NOT EXISTS (SELECT 1 FROM information_schema.table_constraints WHERE table_schema=DATABASE()
                 AND table_name=''client_request_claims'' AND constraint_type NOT IN (''PRIMARY KEY'',''UNIQUE''))';
PREPARE mg_claim_check FROM @mg_claim_check;
-- SELECT INTO can return no rows; never reuse a previous result.
SET @mg_claim_shape = NULL;
EXECUTE mg_claim_check;
SET @mg_claim_upgrade = @mg_claim_shape=5 AND NOT EXISTS (SELECT 1 FROM schema_migrations WHERE version=6);
SET @mg_claim_ddl = IF(@mg_claim_upgrade,
 'ALTER TABLE client_request_claims
 ADD COLUMN claim_state ENUM(''legacy'',''owned'',''retryable'',''completed'') NOT NULL DEFAULT ''legacy'',
 ADD COLUMN retention_hours SMALLINT UNSIGNED NOT NULL DEFAULT 0,
 ADD INDEX claim_expiry (claim_state,retain_until)',
 'DO 0');
PREPARE mg_claim_stmt FROM @mg_claim_ddl;
EXECUTE mg_claim_stmt;
DEALLOCATE PREPARE mg_claim_stmt;

-- The ALTER is atomic but the marker is separate. Verify again after DDL;
-- an interruption between the two can be retried without another ALTER.
SET @mg_claim_shape = NULL;
EXECUTE mg_claim_check;
DEALLOCATE PREPARE mg_claim_check;
-- SIGNAL is not preparable in MySQL 8. A deliberately unresolved identifier
-- fails PREPARE with a diagnostic and cannot execute the version insert.
SET @mg_claim_stamp = IF(@mg_claim_shape=6,
 'INSERT IGNORE INTO schema_migrations(version) VALUES(6)',
 'SELECT MODEL_GATE_006_INVALID_CLIENT_REQUEST_CLAIMS_SCHEMA');
PREPARE mg_claim_stmt FROM @mg_claim_stamp;
EXECUTE mg_claim_stmt;
DEALLOCATE PREPARE mg_claim_stmt;
