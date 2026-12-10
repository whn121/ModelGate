-- Run as migration/operator user after creating the schema; substitute the host
-- and randomly generated password securely. No production password belongs in Git.
CREATE USER 'modelgate'@'10.0.0.%' IDENTIFIED BY 'REPLACE_WITH_RANDOM_SECRET';
GRANT SELECT,INSERT,UPDATE,DELETE ON modelgate.* TO 'modelgate'@'10.0.0.%';
-- No DDL, FILE, SUPER, GRANT OPTION, or access to other databases.
