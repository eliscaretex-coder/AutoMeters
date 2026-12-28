# AutoMeters

Water meter readers for a laundry: 9 washing machines (Cold, Warm and Hot inlets each), the
boiler meter and the canteen meter (one input each). Each reader (today an M5Stack AtomS3R)
counts the meter pulses, shows the totals on its screen and sends them to Supabase. A web page
on GitHub Pages shows the readings.

```
Atom (firmware/) --HTTPS--> Supabase: rpc/submit_reading --> devices, readings, reading_channels
                                                                   |
                    GitHub Pages (docs/) <-- read-only, publishable key + user login (Supabase Auth)
```

## Folders

| Folder | What is in it |
|---|---|
| `firmware/atoms3r_water_meter/` | Arduino sketch for the AtomS3R (pulse counting, screen, settings page, sending) and ESP-NOW gateway for the XIAO readers. |
| `firmware/xiao_c6_water_meter/` | Battery meter reader (Seeed XIAO ESP32-C6): deep sleep between pulses, sends over ESP-NOW to the AtomS3R, which forwards to Supabase. Bench test guide (Portuguese): `TESTE_BANCADA.md`. |
| `supabase/migrations/` | SQL that creates the database: tables, Row Level Security, views and the `submit_reading` function. |
| `docs/` | The web page (plain HTML/JS, no build step). Served by GitHub Pages. |
| `GUIDE.md` | Installation guide: wiring, Supabase set-up, flashing, on-site set-up, troubleshooting. |

## Security

- The Atoms and the web page only use the Supabase **publishable** key. It is public by design.
- Nobody can write the readings directly. The only table the page writes to is `sheet_values`
  (counters typed by hand for the weekly spreadsheet), and only when logged in. The Atoms call `submit_reading()`, which checks a
  secret **ingest token** (stored hashed in a schema the API does not expose).
- Readings are readable only by people who are **logged in** (Supabase Auth, e-mail and
  password), after `20261205000000_login_only.sql`. Accounts are created by an admin in the
  Supabase dashboard; public sign-up must be off (Authentication > Sign In / Providers >
  "Allow new users to sign up"). The Atom reads its "this week" totals through
  `device_week()`, which checks the ingest token like `submit_reading()`.
- Never commit the `secret` / `service_role` key or the ingest token. `firmware/**/secrets.h`
  is in `.gitignore` for that reason.

## Setting up

1. **Database:** run `supabase/migrations/20261120000000_water_meter.sql` in the Supabase SQL
   Editor, then `select private.create_ingest_token('Laundry Atoms');` and keep the token.
   Then run the later files in `supabase/migrations/` in date order (each is safe to run again).
   `20261201000001_compact_old_readings.sql` is optional: it shrinks readings stored before
   `20261201000000_compact_readings.sql` and deletes the repeated rows (back up first).
   `20261211000000_offline_backlog.sql` must run before an Atom gets firmware 2.9.0 (readings
   kept while offline are stored at their own time). `20261211000001_silence_alert.sql` e-mails
   you (from your own Gmail, through the Apps Script in `supabase/alert_mailer/Code.gs`) when a
   reader or an Atom sends nothing for over 1 hour: set it up as shown at the end of that file.
2. **Web page:** put the publishable key in `docs/assets/config.js`. In GitHub, go to
   **Settings > Pages**, choose **Deploy from a branch**, branch `main`, folder `/docs`.
3. **Users:** in Supabase, **Authentication > URL Configuration**, set **Site URL** to the
   GitHub Pages address of the page. Then **Authentication > Users > Add user > Send invitation**
   (they choose their own password from the e-mail) or **Create new user** (you set the password).
4. **Atoms:** flash `firmware/atoms3r_water_meter` and type the key and token on the settings
   page (or build them in with `secrets.h`). See `GUIDE.md`.

## Adding features

- New meters: nothing to change in the database. A device appears on the page after its first
  send; its inputs are whatever `channels` it sends (`[{name: "Water", litres, pulses}]` for a
  single meter). Send `"kind": "boiler"` / `"canteen"` or set `devices.kind` by hand.
- Weekly spreadsheet: `docs/assets/sheet.js` (Week close > Spreadsheet). The rows, their order and the
  litres per count are the `ROWS` list.
- New data from the devices: add it to the JSON the firmware sends. `submit_reading` already
  stores the whole message in `readings.payload`, so it is kept even before it gets its own column.
- New database changes: add a new file in `supabase/migrations/` (never edit one that was already run).
- New page sections: `docs/assets/api.js` has the queries, `app.js` the rendering, `chart.js` the chart,
  `week.js` the "Week close" table (every meter's week in L, m³ and counter, opened from the button at the top),
  `usage.js` the "Usage by time" table (what every meter used on a day between two times),
  `running.js` the machine running periods (short motor signals left out).
