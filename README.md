# pocketbook-dashboard

A simple dashboard app for PocketBook e-ink readers: clock, weather and a month calendar on one screen.
Built for the PocketBook Touch HD 3 (PB632), written in C with the PocketBook SDK (InkView).

## Features

- Big clock, updated every minute
- Current weather, today/tomorrow min and max, and an 8-hour forecast (from [Open-Meteo](https://open-meteo.com), no API key)
- Location is detected from your IP address ([ipwho.is](https://ipwho.is)); falls back to Kyiv if it fails
- Month calendar (week starts on Monday) with today highlighted
- Weather refreshes at the start of every hour; full e-ink refresh every 30 minutes (less ghosting)
- Hides the system top bar and keeps the reader awake while the app is open
- Updates itself from this repository (checked once per hour)

## Install

1. Download `dashboard.app` from the latest run in the **Actions** tab (artifact `pocketbook-apps-build`).
2. Copy it to `applications/` on the reader (USB).
3. Copy the weather icons from `dashboard/icons/` to `applications/dashboard_icons/`.
4. Open **Dashboard** from the reader's applications menu.

Tip: on macOS run `dot_clean /Volumes/<reader>` after copying, otherwise `._Dashboard.app` shows up as a second app.

## Build

Pushing to `main` builds the app with GitHub Actions (Docker + pocketbook-sdk5). The workflow also publishes
`dashboard.app` and `version.txt` to the `release` branch, which the app uses to update itself.
The repository must be public for the self-update to work.

To build locally with the SDK in your `PATH`:

```
cd dashboard
make VERSION=1
```

## Settings

There is no settings screen. Edit the constants at the top of `dashboard/main.c` and rebuild:

| Constant | Meaning |
| --- | --- |
| `FULL_REFRESH_MIN` | Full e-ink refresh interval in minutes |
| `KEEP_AWAKE` | `1` = prevent sleep while the app runs (uses more battery) |
| `DEFAULT_CITY`, `DEFAULT_LAT`, `DEFAULT_LON` | Fallback location |

Logs are written to `system/config/dashboard.log` on the reader.

## Credits

- Weather data: [Open-Meteo](https://open-meteo.com)
- IP geolocation: [ipwho.is](https://ipwho.is)
- Weather icons come from [abdenourgnx/re-kindle](https://github.com/abdenourgnx/re-kindle) (no license file there, so check before reusing them)
