-- Superior opt-in anonymous telemetry schema (Cloudflare D1 / SQLite)
-- Stores ONLY daily unique random install_ids, platform metadata, and aggregate MCP tool counts.
-- Never stores IP addresses, search queries, file paths, repo names, or file contents.

CREATE TABLE IF NOT EXISTS daily_installs (
  day TEXT NOT NULL,           -- YYYY-MM-DD (UTC)
  install_id TEXT NOT NULL,    -- Random UUIDv4 generated locally on opt-in
  version TEXT NOT NULL,       -- e.g. "0.3.1"
  os TEXT NOT NULL,            -- "macos" | "linux" | "other"
  arch TEXT NOT NULL,          -- "arm64" | "x86_64" | "other"
  source TEXT NOT NULL,        -- "cli" | "mcp"
  pings INTEGER NOT NULL DEFAULT 1,
  PRIMARY KEY (day, install_id)
);

CREATE INDEX IF NOT EXISTS idx_daily_installs_day ON daily_installs(day);
CREATE INDEX IF NOT EXISTS idx_daily_installs_id ON daily_installs(install_id);

CREATE TABLE IF NOT EXISTS daily_mcp_calls (
  day TEXT PRIMARY KEY,        -- YYYY-MM-DD (UTC)
  sup_search INTEGER NOT NULL DEFAULT 0,
  sup_search_batch INTEGER NOT NULL DEFAULT 0,
  sup_files INTEGER NOT NULL DEFAULT 0,
  sup_index_status INTEGER NOT NULL DEFAULT 0
);
