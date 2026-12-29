# Tools

| Script | What it does |
|---|---|
| `gen_signing_key.sh` | Creates your firmware signing key. Run once. See [FIRMWARE_UPDATES](../docs/FIRMWARE_UPDATES.md). |
| `gen_words.py <list.tsv>` | Builds a zone-name word list into the firmware. See [ZONE_NAMES](../docs/ZONE_NAMES.md). |
| `wifiConfig.sh <port>` | Writes settings from `dev_nvs.csv` over USB instead of using the setup page. **Replaces all stored settings, including the web password.** The first run creates `dev_nvs.csv` from the example; that file holds real credentials and is gitignored. |
| `test_passthrough.py <host>` | Talks to the panel through the device's service mode: logs in, then prints the panel version and zone names. Read-only. Service mode opens its port about 90 seconds after starting. `--words <list.tsv>` resolves built-in words. |
