export const providerVipKeysMigration = {
  id: '012-provider-vip-keys',
  statements: [
    `CREATE TABLE IF NOT EXISTS schema_migrations (
      id VARCHAR(128) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
      applied_at DATETIME(6) NOT NULL,
      PRIMARY KEY (id)
    ) ENGINE = InnoDB DEFAULT CHARSET = utf8mb4`,
    `CREATE TABLE IF NOT EXISTS marketplace_provider_vip_keys (
      version_id BINARY(16) NOT NULL,
      provider_id BINARY(16) NOT NULL,
      token_id BINARY(16) NOT NULL,
      user_id BINARY(16) NOT NULL,
      username VARCHAR(64) CHARACTER SET utf8mb4 COLLATE utf8mb4_0900_bin NOT NULL,
      updated_by BINARY(16) NOT NULL,
      updated_at DATETIME(6) NOT NULL,
      PRIMARY KEY (version_id, token_id),
      KEY idx_provider_vip_keys_provider (version_id, provider_id, user_id),
      KEY idx_provider_vip_keys_user (version_id, user_id, provider_id),
      CONSTRAINT chk_provider_vip_key_username_bytes CHECK (OCTET_LENGTH(username) BETWEEN 1 AND 64),
      CONSTRAINT fk_provider_vip_key_version FOREIGN KEY (version_id) REFERENCES configuration_versions (id),
      CONSTRAINT fk_provider_vip_key_provider FOREIGN KEY (provider_id) REFERENCES marketplace_providers (id),
      CONSTRAINT fk_provider_vip_key_token FOREIGN KEY (token_id) REFERENCES marketplace_provider_tokens (id),
      CONSTRAINT fk_provider_vip_key_user FOREIGN KEY (user_id) REFERENCES users (id),
      CONSTRAINT fk_provider_vip_key_updater FOREIGN KEY (updated_by) REFERENCES users (id)
    ) ENGINE = InnoDB DEFAULT CHARSET = utf8mb4`,
  ],
} as const
