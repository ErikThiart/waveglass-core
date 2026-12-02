# Wavedesk Station

An always-on radio logger for Linux. Leave a computer running with the receiver plugged in, and Wavedesk Station listens around the clock and shows what it heard on a web page you can open on that computer or on your phone.

What it does, on its own:

- **Scans** the bands you choose (FM radio, aircraft, marine, walkie-talkies, two-way radio, ham radio, shortwave) about once a second.
- **Keeps a log** of every transmission it hears, with the time, the channel and how long it lasted.
- **Learns when each channel is busy**, as a week-long chart of busy hours.
- **Tells transmitters apart** on a channel by their small frequency error and their strength, and labels them A, B, C. You can name them.
- **Reads FM station names** and song titles (RDS).
- **Follows aircraft** a minute in every ten on 1090 MHz (ADS-B), with a map when they send positions.
- **Exports** its history for the Wavedesk Mac app, and the anonymous summary and table used by the Wavedesk Atlas map and the research dataset.

It is built on this repository's driver and signal-processing library, written in C, and needs nothing beyond what the driver needs.

## Install

You need the driver's build tools (`sudo apt install build-essential libusb-1.0-0-dev pkg-config`) and the receiver set up to work without root (`sudo linux/setup.sh`, once). Then, from the repository folder:

```bash
station/install.sh
```

That builds it, starts it, makes it start by itself whenever you log in, and adds **Wavedesk Station** to the applications menu. It prints the address to open on your phone.

- On the computer: http://localhost:8457/
- On a phone on the same Wi-Fi: http://the-computer's-address:8457/

To update after pulling new code, run `station/install.sh` again. To remove it, `station/install.sh --remove` (your history stays).

### Keeping it running

- **After a restart, before anyone logs in:** run `sudo loginctl enable-linger $USER` once.
- **With the lid closed (laptops):** set the laptop not to sleep when the lid closes on mains power. On Linux Mint: System Settings → Power Management → "When the lid is closed" (on A/C power) → Do nothing.
- **Unplugging the receiver** is fine: the station waits and carries on when it's plugged back in.

## Where things are kept

`~/.local/share/wavedesk-station/`:

| File | What |
|---|---|
| `activity.json` | The history: channels, busy hours, transmissions of the last week, transmitters, FM stations. Same format as the Mac app's `activity.json`, with extra RDS fields it ignores. |
| `station.json` | The aircraft log and running totals. |
| `settings.json` | Your choices from the Settings page. |

The history is saved every minute and when the station stops.

## Exports

From Settings → "Take the data with you", or directly:

| Address | What |
|---|---|
| `/export/activity.json` | History for the Wavedesk Mac app. Quit Wavedesk on the Mac and put it at `~/Library/Application Support/Wavedesk/activity.json`. |
| `/export/spectrum-summary.json` | `wavedesk.spectrum-summary/1`, the anonymous summary for Wavedesk Atlas (needs the grid square set). |
| `/export/dataset.csv` | The research dataset table: one row per channel per UTC hour of the week. |
| `/export/transmissions.csv` | Every transmission of the last week. |
| `/export/aircraft.csv` | Every aircraft heard. |

The summary and table follow `docs/SPECTRUM-MAP.md` in the Wavedesk app, with the same rules: only channels heard at least three times, hours in UTC, and no times, recordings or names.

## Running it by hand

```bash
make station
build/wavedesk-station            # dashboard on port 8457, all network interfaces
build/wavedesk-station -l 127.0.0.1 -p 9000 -d /tmp/test-history
```

`-w station/web` serves the dashboard files from the folder instead of the copy built into the program, for working on the page. Logs go to standard error, or `journalctl --user -u wavedesk-station` when installed.

The dashboard has no password. Anyone on your network can open it and change the settings, so don't forward its port to the internet.

## How it shares the receiver

There is one receiver, so the station takes turns:

1. **Scanning** most of the time: 7.2 MS/s, hops of about 5.6 MHz, 16 averaged 8192-point spectra per hop, the driver's settle hold so each hop starts on clean samples, fixed gain so levels compare over time.
2. **FM names** every few minutes: tunes each station it found, demodulates it and decodes RDS for up to 14 seconds, newest-unnamed first.
3. **Aircraft** for the chosen minutes in every ten: 6 MS/s on 1090 MHz, Mode S extended squitters, positions from CPR pairs.

The scanner, the activity log and the transmitter fingerprints are ports of the Wavedesk Mac app's, so the two produce the same kind of history.
