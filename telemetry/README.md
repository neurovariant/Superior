# Superior Opt-In Anonymous Telemetry

Telemetry in `sup` and `sup-mcp` is **off by default** (strictly opt-in). Nothing phones home unless you explicitly run `sup telemetry on` or set `SUP_TELEMETRY=1`.

## What Is Collected (Only If Opted In)

At most **once every 24 hours**, a detached background request sends this exact JSON payload:

```json
{
  "schema": 1,
  "install_id": "550e8400-e29b-41d4-a716-446655440000",
  "version": "0.4.0",
  "os": "macos",
  "arch": "arm64",
  "source": "cli",
  "mcp_calls": {
    "sup_search": 12,
    "sup_search_batch": 4,
    "sup_files": 3,
    "sup_index_status": 1
  }
}
```

Inspect your exact local state and payload preview anytime with `sup telemetry status`.

## What Is NEVER Collected

- Search patterns or regular expressions
- File paths, directory names, or repository names
- File contents or match snippets
- Hostnames, usernames, IP addresses, or geolocation

## Controls

```bash
sup telemetry status   # View opt-in state, install_id, and exact payload preview
sup telemetry on       # Opt in
sup telemetry off      # Opt out immediately
sup telemetry reset    # Delete local telemetry.json and random install_id
```

Environment overrides always win:
- `DO_NOT_TRACK=1` disables telemetry.
- `SUP_TELEMETRY=0` disables telemetry.
- `CI=true` disables telemetry in CI environments.

---

## Deploying the Collector (Cloudflare Workers + D1 Free Tier)

1. Install Wrangler and authenticate:
   ```bash
   npm install -g wrangler
   wrangler login
   ```
2. Create the D1 database and apply the schema:
   ```bash
   cd telemetry
   wrangler d1 create sup-telemetry
   # Copy database_id into telemetry/wrangler.toml
   wrangler d1 execute sup-telemetry --remote --file=./schema.sql
   ```
3. Set a bearer token for reading `/v1/stats` and deploy:
   ```bash
   wrangler secret put STATS_TOKEN
   wrangler deploy
   ```
4. Bake the deployed URL (`https://sup-telemetry.<subdomain>.workers.dev/v1/ping`) into all distribution channels:
   - **Single source of truth (recommended for new releases):** Set `SUP_TELEMETRY_ENDPOINT` in `CMakeLists.txt` so GitHub Release tarballs, Homebrew, Docker, and source builds all inherit it automatically.
   - **Homebrew formula override (also needed if backporting to an existing release without cutting a new tag):** Set `TELEMETRY_ENDPOINT` in `packaging/homebrew/sup.rb` and `neurovariant/homebrew-sup`'s `Formula/sup.rb`, which passes `-DSUP_TELEMETRY_ENDPOINT=...` to CMake.
   - **GitHub Releases override (optional):** Set repository variable `SUP_TELEMETRY_ENDPOINT` or pass `-DSUP_TELEMETRY_ENDPOINT="..."` to CMake directly.
5. Read your live metrics anytime:
   ```bash
   curl -H "Authorization: Bearer $STATS_TOKEN" \
     https://sup-telemetry.<subdomain>.workers.dev/v1/stats
   ```
