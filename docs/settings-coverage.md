# Configuration visibility in SQL

`hardcharger_settings()` is a curated registry of SQL settings and selected startup
settings; it is not automatically generated from the YAML/CLI configuration registry.
This inventory compares the 2.15.1 server's `--print-options-json` option names
with the distinct `cli_flag` values in `hardcharger_settings()` for an unrestricted
administrator. No configuration values or secrets are included.

## Coverage

- YAML/CLI configuration options: **173**.
- Options mapped into SQL settings: **86**, including `duckdb` counted once.
- Options without a SQL settings entry: **87**.
- The `config` file selector is separate from these options. SQL-only/session settings
  and process metadata (such as the version and instance ID) are not counted as options.

The missing entries do not imply that YAML, CLI or environment configuration is ignored.
They mean those configured values cannot be inspected through this table (or the Web UI’s
Server Configuration page, which reads it). This audit does not validate every option’s
runtime behavior.

## Names that differ

| YAML/CLI option | SQL setting |
| --- | --- |
| `query_timeout_seconds` | `hardcharger.query_timeout` |
| `cluster_distribution` | `hardcharger.distribution` |
| `cluster_distribution_admission_timeout` | `hardcharger.distribution_admission_timeout` |
| `cluster_exchange_bloom_max_bytes` | `hardcharger.exchange_bloom_max_bytes` |
| `duckdb` | `hardcharger.duckdb.<canonical_setting_name>` |

The [DuckDB startup settings](../README.md#duckdb-startup-settings) have dynamic
rows. An unrestricted administrator sees one read-only `STARTUP` row per supplied
entry, using the canonical DuckDB name and the effective value after init SQL.
If the server has no such entries, there are no `--duckdb` rows. For live engine
values, use `duckdb_settings()`.

## Unlisted options by group

This is a coverage inventory, not an instruction to expose every value. In particular,
`admin_password`, `secret_key`, `oauth_client_secret`, `trusted_proxy_secret` and
`audit_chain_key` must remain secret. Store URIs, initialization SQL, URLs and operator paths need an explicit exposure
and redaction policy before adding them. Other missing entries include ordinary public
configuration such as authentication policy, timeouts and logging controls.

| Group | Unlisted options |
| --- | --- |
| Listener | `trusted_proxies`, `trusted_proxy_secret` |
| TLS | `tls_cert`, `tls_key`, `mtls_ca_cert`, `mtls_require_client_cert`, `mtls_certificate_sign_in`, `mtls_crl_allow_missing_ca_crls`, `mtls_crl_file`, `mtls_identity_source`, `mtls_admin_identities`, `mtls_require_identity_match` |
| Database | `database`, `init_sql_commands`, `init_sql_commands_file` |
| Authentication | `admin_username`, `admin_password`, `secret_key`, `token_lifetime_seconds`, `allow_cross_instance_tokens`, `token_signature_verify_cert_path`, `token_allowed_issuer`, `token_allowed_audience`, `token_default_role`, `token_groups_claim`, `token_authorized_emails`, `token_jwks_uri`, `token_issuer_ca_file`, `token_auto_provision_users`, `token_auto_provision_issuer` |
| Browser sign-in | `oauth_client_id`, `oauth_client_secret`, `oauth_scopes`, `oauth_base_url`, `oauth_redirect_uri`, `oauth_instance_id`, `oauth_provider_name`, `oauth_max_flows` |
| Statements | `print_queries` |
| Access control | `rbac_store_uri`, `rbac_opa_url`, `rbac_opa_timeout_ms`, `rbac_store_timeout_seconds`, `rbac_store_startup_timeout_seconds`, `rbac_max_snapshot_age_seconds`, `rbac_store_shared`, `audit_chain_key` |
| Ranger policy | `rbac_ranger_url`, `rbac_ranger_service_name`, `rbac_ranger_cluster_name`, `rbac_ranger_username`, `rbac_ranger_password`, `rbac_ranger_ca_file`, `rbac_ranger_client_cert`, `rbac_ranger_client_key`, `rbac_ranger_cache_dir`, `rbac_ranger_timeout_ms`, `rbac_ranger_poll_interval_ms`, `rbac_ranger_max_policy_age_seconds`, `rbac_ranger_native_roles_as_ranger_roles` |
| Ranger audit | `rbac_ranger_audit_type`, `rbac_ranger_audit_url`, `rbac_ranger_audit_username`, `rbac_ranger_audit_password`, `rbac_ranger_audit_ca_file`, `rbac_ranger_audit_client_cert`, `rbac_ranger_audit_client_key`, `rbac_ranger_audit_spool_dir`, `rbac_ranger_audit_spool_max_mb`, `rbac_ranger_audit_queue_capacity`, `rbac_ranger_audit_batch_size`, `rbac_ranger_audit_flush_ms` |
| Guards | `sensitive_paths` |
| Cluster | `cluster_ca_cert`, `cluster_cert`, `cluster_key`, `cluster_crl_file` |
| Operations | `log_level`, `log_format`, `log_file`, `log_emoji`, `banner`, `stop_on_stdin_close`, `health_check_query`, `cors_origins` |
| Instrumentation | `instrumentation_db_path` |
| Catalog logging | `log_catalog_db_path` |

## Operational settings in the table

1. Cluster operations: `cluster_node_name`, `cluster_port`, `cluster_exchange_port`,
   `cluster_exchange_mode`, `cluster_exchange_location`, `cluster_exchange_object_wait_seconds`,
   `cluster_exchange_object_retention_hours`, `cluster_advertise_url`,
   `cluster_client_url`, `cluster_peers`, `cluster_heartbeat_seconds`,
   `cluster_stage_memory_bytes`, `cluster_stream_idle_seconds`, `cluster_node_timeout_seconds`,
   `cluster_write_orphan_lease_seconds`, `cluster_identity_source`, and `cluster_insecure_peers`.
2. Query limits and defaults: `max_result_partitions`, `result_batch_rows`,
   `result_retention_seconds`, `default_catalog`, and `default_schema`.
3. Service controls: `host`, `port`, `health_port`, `web_ui`, `web_ui_remote_servers`,
   `metrics_port`, `metrics_bind_address`, `block_sensitive_paths`, and
   `block_unredacted_secrets`.

These 31 entries are STARTUP settings. Cluster topology, listener/metrics
addresses and ports, catalog/schema defaults, and guard flags are administrator-only.
The query limits and Web UI feature flags are also visible to ordinary SQL users.
Values describe the loaded configuration, including saved cluster settings while disabled;
empty/default values can still resolve automatically at runtime. `cluster_peers` is a JSON
array. Credential values in cluster URLs are redacted, including inside the peer list.

## Preventing future omissions

The option declarations are in `server/src/config.cc`; SQL mappings are in
`server/src/settings.cc`. New inspectable configuration needs a mapping in both.
The settings tests verify reported defaults, configured operational values, startup-only
behavior, administrator-only visibility and credential redaction. They do not yet require
full option coverage; a future complete inventory should pair shared declarations with
explicit exposure decisions.
