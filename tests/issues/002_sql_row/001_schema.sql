-- Canonical up migrations run in caller-supplied order.
CREATE SCHEMA IF NOT EXISTS app;
CREATE TABLE app.accounts (
    id BIGINT,
    label VARCHAR(250) NOT NULL DEFAULT 'a,b; ?',
    old_name TEXT,
    unused BOOLEAN,
    CONSTRAINT account_key PRIMARY KEY (id)
);
CREATE INDEX account_label ON app.accounts (label);
CREATE TABLE temporary (id BIGINT PRIMARY KEY);
CREATE TABLE settings (name TEXT PRIMARY KEY, value TEXT DEFAULT NULL);
