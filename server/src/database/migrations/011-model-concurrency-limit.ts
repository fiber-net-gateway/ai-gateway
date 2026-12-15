export const modelConcurrencyLimitMigration = {
  id: '011-model-concurrency-limit',
  statements: [
    `CREATE TABLE IF NOT EXISTS schema_migrations (
      id VARCHAR(128) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
      applied_at DATETIME(6) NOT NULL,
      PRIMARY KEY (id)
    ) ENGINE = InnoDB`,
    `ALTER TABLE marketplace_model_specs
      ADD COLUMN concurrency_limit_enabled BOOLEAN NOT NULL DEFAULT FALSE AFTER rate_limit_max_tokens,
      ADD COLUMN concurrency_limit_max_per_user BIGINT UNSIGNED NULL AFTER concurrency_limit_enabled,
      ADD CONSTRAINT chk_model_spec_concurrency_limit CHECK (
        (concurrency_limit_enabled = FALSE AND concurrency_limit_max_per_user IS NULL)
        OR (concurrency_limit_enabled = TRUE AND concurrency_limit_max_per_user > 0)
      )`,
  ],
} as const
