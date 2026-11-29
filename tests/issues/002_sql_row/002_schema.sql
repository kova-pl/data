ALTER TABLE app.accounts RENAME COLUMN old_name TO note;
ALTER TABLE app.accounts DROP COLUMN unused;
ALTER TABLE app.accounts ADD COLUMN payload JSON NOT NULL DEFAULT ('{}');
ALTER TABLE app.accounts ALTER COLUMN label DROP NOT NULL;
ALTER TABLE settings RENAME TO preferences;
DROP TABLE temporary;
