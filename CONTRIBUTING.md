# Contributing

Bug reports from other panel models are especially welcome. Include the panel
model, its firmware version, your board, and the log from the **Logs** page.

**Clean the log first.** It contains zone names and arming times. Builds with
`ATS_DEV_DIAGNOSTICS` also log raw frames, and those contain the panel
password. Never post `tools/dev_nvs.csv` or anything from `keys/`.

## Code layout

| Folder in `main/` | Contents |
|---|---|
| `link/` | Serial port, frames, CRC |
| `panel/` | Session, reading tables, events, polling, control |
| `model/` | Current state of zones and areas |
| `mqtt/`, `notify/` | What goes out |
| `net/`, `web/`, `ota/` | Network, web interface, updates |
| `control/`, `service/` | PIN checks, serial passthrough |

"The design notes" in comments refers to the original author's working notes,
which are not published. The comment itself should say all you need; if it does
not, open an issue.

## Tests

Most of the logic builds with a normal C compiler, without ESP-IDF or hardware:

```bash
make -C test/host test
```

Please add a test for changes there, and build both `esp32c3` and `esp32s3`.
The mock panel is more forgiving than a real one. It does not punish a second
request while one is open, or reconnecting too fast.

After adding a `.c` file, run `idf.py reconfigure`. After changing
`sdkconfig.defaults`, delete `sdkconfig` first; otherwise nothing changes.

## Rules for panel code

- One request at a time. Nothing goes before acknowledging an event.
- Nothing on the panel task may block, network calls included.
- Read before you write. New commands that change the panel must be off by
  default.
- Describe what you measured and on which panel. Mark guesses as guesses.
- Do not add code, text or files from vendor software, or code whose license
  does not fit GPL-3.0.

Contributions are accepted under GPL-3.0.
