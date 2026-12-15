import { test, expect } from "@playwright/test";
import { choiceValue, exportConfiguration, optionChoices, parseConfiguration, type ServerOption } from "../src/configuration";

const option = (name: string, type: ServerOption["type"], managed = false, secret = false): ServerOption => ({ name, type, managed, secret, yaml_key: name, group: "Test", description: name, default: "" });
const schema = [option("port", "integer"), option("memory_limit", "string"), option("print_queries", "boolean"), option("token_authorized_emails", "list"), option("oauth_client_secret", "string", false, true), option("host", "string", true)];

test("server configuration YAML round-trips types and omits stored secrets", () => {
  const options = parseConfiguration('port: 31400\nmemory_limit: 2GB\nprint_queries: false\ntoken_authorized_emails:\n  - "*@example.com"\noauth_client_secret: private-value\n', schema);
  const exported = exportConfiguration(31400, options, schema);
  expect(exported).not.toContain("private-value");
  expect(exported).not.toContain("oauth_client_secret");
  const { oauth_client_secret: _, ...publicOptions } = options;
  expect(parseConfiguration(exported, schema)).toEqual(publicOptions);
});

test("DuckDB YAML settings use the server's public setting names and round-trip as assignments", () => {
  const defs = [...schema, { ...option("duckdb", "list"), setting_names: ["threads", "temp_directory", "preserve_insertion_order"] }];
  const options = parseConfiguration("duckdb:\n  threads: 4\n  preserve_insertion_order: false\n  temp_directory: a=b\n", defs);
  expect(options.duckdb).toEqual(["threads=4", "preserve_insertion_order=false", "temp_directory=a=b"]);
  expect(parseConfiguration(exportConfiguration(31337, options, defs), defs).duckdb).toEqual(options.duckdb);
  for (const invalid of ["{password: private-canary}", "[allow_unsigned_extensions=true]", "{threads: [1, 2]}",
                         "[threads]", "[\"threads=4\\npassword=invalid\"]"]) {
    expect(() => parseConfiguration("duckdb: " + invalid, defs)).toThrow(/^Use one supported DuckDB setting=value per line\.$/);
  }
});

test("disabled cluster settings survive YAML export and import without the shared key", () => {
  const clusterSchema = [...schema, option("cluster_enabled", "boolean"), option("cluster_port", "integer"),
    option("cluster_peers", "list"), option("cluster_cert", "string"), option("secret_key", "string", false, true)];
  const dormant = { cluster_enabled: false, cluster_port: 31338, cluster_peers: ["https://peer.example:31338"],
    cluster_cert: "/cluster/node.pem", secret_key: "__HARDCHARGER_STORED_SECRET__" };
  const exported = exportConfiguration(31337, dormant, clusterSchema);
  expect(exported).not.toContain("secret_key");
  const { secret_key: _, ...publicOptions } = dormant;
  expect(parseConfiguration(exported, clusterSchema)).toEqual({ port: 31337, ...publicOptions });
});

test("invalid YAML and options cannot become a staged configuration", () => {
  for (const text of ['port: 31400\nport: 31401', 'host: 0.0.0.0', 'unknown_option: true', 'port: "31337"', 'print_queries: "false"', 'token_authorized_emails: [1]', 'port: 80', '- memory_limit: 2GB']) {
    expect(() => parseConfiguration(text, schema)).toThrow();
  }
});

test("fixed choices reject invalid imports and preserve boolean types", () => {
  const profile = { ...option("capture_query_profile", "string"), choices: ["off", "standard", "detailed"] };
  const level = { ...option("log_level", "string"), choices: ["debug", "info", "warning", "warn", "error"], choices_ignore_case: true };
  const choicesSchema = [...schema, profile, level];
  expect(optionChoices(schema[2])).toEqual(["true", "false"]);
  expect(choiceValue(profile, "Off")).toBeUndefined();
  expect(choiceValue(level, "INFO")).toBe("info");
  for (const text of ['capture_query_profile: Off', 'capture_query_profile: typo', 'log_level: trace'])
    expect(() => parseConfiguration(text, choicesSchema)).toThrow(/must be one of/);
  expect(parseConfiguration('capture_query_profile: detailed\nprint_queries: false\nlog_level: INFO', choicesSchema))
    .toEqual({ capture_query_profile: "detailed", print_queries: false, log_level: "INFO" });
});
