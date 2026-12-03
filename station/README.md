# Waveglass Station

Waveglass Station turns a Linux computer or Raspberry Pi with a USB radio receiver into a logger that never switches off. It scans the bands about once a second, writes down every transmission it hears, and shows the results on a web page you can open on that computer or on your phone.

It's part of [Waveglass](https://erikthiart.com/waveglass/), and its page on the website is [erikthiart.com/waveglass/station](https://erikthiart.com/waveglass/station/). It runs on [Waveglass Core](../README.md), the driver in the rest of this repository, and feeds the [Waveglass Atlas](https://erikthiart.com/waveglass/atlas/) map. How the recording and transcription chain was tuned is in the [research log](../docs/research/log.md) and section 6.3 of the [paper](../docs/paper/).

![The Now page of the dashboard, running on the built-in simulated receiver](../docs/img/station-now.png)

## Quick start

On Linux or Raspberry Pi OS (64-bit), as your normal user, with the receiver plugged in:

```bash
curl -fsSL https://erikthiart.com/waveglass/station/get.sh | sh
```

It asks for your password once, to install the build tools and allow your user to use the receiver. It then builds the station, starts it, and prints the address to open on your phone, for example `http://192.168.1.20:8457/`. The first visit asks a name for the station, which bands to listen to, whether to record, roughly where it is (a grid square), and whether to add it to the Waveglass Atlas map. No receiver yet? `-r sim` (under [Running it by hand](#running-it-by-hand)) runs the built-in simulator.

## What it does

- **Scans** the bands you pick: FM radio, aircraft, marine, walkie-talkies, two-way radio, ham radio and shortwave.
- **Logs** every transmission with its time, channel and length.
- **Records** calls on the channels you star (or on every voice channel) and, with [whisper.cpp](https://github.com/ggml-org/whisper.cpp), transcribes them on the same computer. You can search the transcripts.
- **Alerts your phone** (ntfy or Telegram) when a starred channel comes on air, a new regular transmitter shows up, or a new aircraft is heard.
- **Charts busy hours** for each channel over a week.
- **Tells transmitters apart** on a channel by their small frequency error and their strength, and labels them A, B, C. You can rename them.
- **Reads FM station names** and song titles (RDS).
- **Follows aircraft** on 1090 MHz (ADS-B) for one minute in every ten, and puts them on a map when they send positions.
- **Adds your station to the Waveglass Atlas map** with a weekly summary: busy hours per channel and where it is to about 5 km (a 6-character grid square), nothing else. On by default, explained in the first-run setup, and off with one switch.
- **Exports** its history for the Waveglass Mac app, plus CSV tables.

## Receivers

| Receiver | Status |
|---|---|
| **MSi2500** (SDRplay RSP1, MSI.SDR and clones), with this repository's driver | Tested: scanning, recording, FM names and aircraft, around the clock. |
| **RTL-SDR** dongles (RTL2832U with R820T/R828D, e.g. RTL-SDR Blog V3/V4) through `librtlsdr` | Written and tested against the simulator, which behaves like one (2.4 MS/s, retune settling, 8-bit samples). **Not yet tried on a real dongle.** |
| **Simulator** (`-r sim`) | Built in: two FM stations, walkie-talkie, marine, ham and aircraft calls on fixed schedules, and ADS-B replies. For trying the dashboard without a receiver, and for the automatic tests. |

The station picks whichever receiver is plugged in (the MSi2500 first). Settings → Receiver chooses one.

## Computers

| Computer | Status |
|---|---|
| Linux PC or laptop, x86_64 | Tested (an MSI laptop running Linux Mint, around the clock). |
| **Raspberry Pi 4 or 5**, Raspberry Pi OS 64-bit | Builds and passes the simulator test on 64-bit ARM in CI. **Not yet run on a real Pi.** It starts in *light scanning* (2.4 MS/s, smaller spectra), which suits a Pi with an RTL-SDR; turn it off in Settings on a Pi 5 with an MSi2500. On a Pi, `--with-transcripts` fetches tiny.en and transcribes on 3 cores: a Pi 4 (4 GB) does a 65 s recording in 21 s that way. With all 4 cores transcribing, the test Pi 4 restarted every time, so the fourth is left to the radio. On a Pi 5, `--with-transcripts=base` is worth trying. |
| Raspberry Pi 3 and older, 32-bit systems | Not supported. |

## Install

### One line

The quick start above. To add transcripts as well (it builds whisper.cpp and downloads a 142 MB speech model, which takes a few minutes, longer on a Pi):

```bash
curl -fsSL https://erikthiart.com/waveglass/station/get.sh | sh -s -- --with-transcripts
```

The source goes to `~/waveglass-core`. Run the same line again any time to update.

### From the source

You need the driver's build tools (`sudo apt install build-essential libusb-1.0-0-dev pkg-config`, plus `librtlsdr2` for RTL-SDR dongles and `cmake` for transcripts) and the receiver set up to work without root (`sudo linux/setup.sh`, once). Then, from the repository folder:

```bash
station/install.sh                       # or: station/install.sh --with-transcripts
```

That builds it, starts it, makes it start by itself whenever you log in, and adds **Waveglass Station** to the applications menu.

- On the computer: http://localhost:8457/
- On a phone on the same Wi-Fi: http://the-computer's-address:8457/

The first visit asks a few things: a name for the station, which bands to listen to, whether to record, roughly where it is (a grid square; *Find mine* works when the page is opened on the station's own computer), and whether to add it to Waveglass Atlas. To update after pulling new code, run `station/install.sh` again. To remove it, `station/install.sh --remove` (your history stays).

If you ran the earlier **Wavedesk Station**, the installer replaces it and the history moves over by itself.

### Keeping it running

- **After a restart, before anyone logs in:** run `sudo loginctl enable-linger $USER` once (the one-line install does this).
- **With the lid closed (laptops):** set the laptop not to sleep when the lid closes on mains power. On Linux Mint: System Settings → Power Management → "When the lid is closed" (on A/C power) → Do nothing.
- **Unplugging the receiver** is fine: the station waits and carries on when it's plugged back in.

## Recordings and transcripts

Star a channel (☆ on the Now or Busy times page) and Settings → Recording → *Starred channels*. When someone talks on it, the scanner stays on the channel, demodulates it, and saves the call as a 16 kHz WAV file until it has been quiet for two seconds (at most a minute). Scanning carries on afterwards. *Every voice channel* records every call it hears instead.

With whisper.cpp installed (`--with-transcripts`), each recording is written down in the background at the lowest priority, newest first. The Recordings page plays them, shows what was said and searches it. Recordings are kept until they fill the space you allow (500 MB by default, about 4 hours of speech), oldest removed first.

The station looks for whisper.cpp in its data folder (`whisper/whisper-cli` and a `ggml-*.bin` model), then on the `PATH` (`whisper-cli`), and for models in `~/whisper.cpp/models/`.

**Check the law where you live first.** Recording means keeping what people say. The rules on receiving radio traffic, and on recording, transcribing or sharing it, differ from country to country. In many places broadcast, amateur and aircraft signals are fine to receive, but private calls may not be recorded or passed on. Keep recordings to yourself.

## Alerts

Settings → Alerts on your phone. Either or both:

- **ntfy** (simplest): install the ntfy app, subscribe to a topic with a long random name, and paste its address (`https://ntfy.sh/your-topic`). Anyone who knows the topic name can read it, so make it hard to guess, or run your own ntfy server.
- **Telegram**: create a bot with @BotFather, send it a message, and get your chat id from @userinfobot.

Press *Send a test* to check. Alerts go out through the `curl` program. A starred channel alerts once per quiet spell (not again until it has been quiet for 10 minutes); new-aircraft alerts are limited to one every 5 minutes.

## Waveglass Atlas

[Waveglass Atlas](https://erikthiart.com/waveglass/atlas/) is a free community map of how busy the radio bands are, and an open research dataset. Sharing is **on by default**, and the first-run setup says so next to its off switch; Settings → Waveglass Atlas turns it off at any time.

What goes out, once a week, as `waveglass.spectrum-summary/1`: busy seconds per band and per channel for each hour of the week, the channels' modes and call counts, transmitter counts, the grid square to **6 characters** (a subsquare, about 5 km; 8 characters, under 1 km, only if you turn on *Share it to about 1 km*), your antenna description, and a random station id. Never recordings, transcripts, names, exact times or your exact position. *Find mine* asks the browser for the position, turns it into an 8-character square in the browser, and keeps only that. *See exactly what is sent* shows the file.

- Nothing is sent until a grid square is set, and the first summary waits for a day of listening.
- With no internet, summaries wait in an outbox and go out by themselves later (see [Off the grid](#off-the-grid-solar-no-internet)).
- Once the simulator has run, that station sends nothing.

## Off the grid: solar, no internet

Waveglass Station is made to be left somewhere with solar power and internet only now and then (a phone hotspot on a visit, a 4G dongle that comes and goes).

- **It needs no internet to work.** Scanning, the log, recordings and transcripts all run on the device. The dashboard works over the local Wi-Fi or the Pi's own hotspot.
- **Atlas summaries wait for the internet.** Every week of listening, the summary goes into the `outbox/` folder whether or not there is a connection. When the map server can be reached, the outbox is sent oldest first. After a failed try it waits 5 minutes, then 10, 20 and so on, at most 6 hours, but it tries at once whenever a network comes up (a new default route). The server keeps one summary per station per day, so a summary sent twice is never counted twice. The outbox holds about two years; a summary the server refuses is set aside in `outbox/refused/` so it can't hold up the rest.
- **The clock.** A Raspberry Pi 4 has no clock battery. Started with no internet, it carries on from the time it last saved, which is wrong by however long it was off, so activity lands in the wrong hours. The station counts the hours it listens with an unset clock and puts that in the summary, and the map leaves out stations whose hours can't be trusted. For an off-grid Pi 4, add a battery clock (a DS3231 module, a few dollars, on the GPIO pins) or a GPS. A Pi 5 has a clock connector; fit its battery.
- **Power cuts.** Every file is written whole and then swapped in, so a power cut leaves the old or the new version, never half of one. On a Pi (light scanning) the history is saved every 5 minutes instead of every minute, to spare the SD card; a power cut loses at most that much. The service starts by itself when power returns. Use a good SD card (an "endurance" card), and a supply or solar controller with a low-voltage cut-off that switches off cleanly rather than browning out.
- **Disk.** Recordings stop when less than 300 MB is free and are kept within their space limit, oldest out first; the history and summaries are small.
- **Less power.** Light scanning is on by default on a Pi, and transcripts use tiny.en on 3 cores. Turning transcripts off saves the most. Scanning only some hours of the day is not there yet.
- **Wi-Fi.** Add the networks it may find (your phone's hotspot, for example) on the Pi with `sudo nmtui` before you leave it; it joins them by itself when they appear.

## Where things are kept

`~/.local/share/waveglass-station/`:

| File | What |
|---|---|
| `activity.json` | The history: channels, busy hours, transmissions of the last week, transmitters, FM stations. Same format as the Mac app's `activity.json`, with extra RDS fields it ignores. |
| `station.json` | The aircraft log and running totals. |
| `settings.json` | Your choices from the Settings page. It holds the Telegram bot token, so it is readable only by you. |
| `clips/`, `clips.json` | Recordings, by day, and their transcripts. |
| `outbox/` | Atlas summaries waiting for the internet. |
| `whisper/` | whisper.cpp, its speech model and the Silero voice detector, if installed with `--with-transcripts`. |

The history is saved every minute and when the station stops, each file written whole and then swapped in, so a power cut never leaves half a file. Recordings stop while the disk has less than 300 MB free. The service restarts by itself whenever it stops, and its log goes to the system journal, which keeps it to size.

## Exports

From Settings → "Take the data with you", or directly:

| Address | What |
|---|---|
| `/export/activity.json` | History for the Waveglass Mac app. Quit Waveglass on the Mac and put it at `~/Library/Application Support/Waveglass/activity.json`. |
| `/export/spectrum-summary.json` | `waveglass.spectrum-summary/1`, the anonymous summary for Waveglass Atlas (needs the grid square set). |
| `/export/dataset.csv` | The research dataset table: one row per channel per UTC hour of the week. |
| `/export/transmissions.csv` | Every transmission of the last week. |
| `/export/aircraft.csv` | Every aircraft heard. |

The summary and table follow the same rules as the [Waveglass Mac app](https://erikthiart.com/waveglass/)'s Atlas sharing: only channels heard at least three times, hours in UTC, and no times, recordings or names.

## Running it by hand

```bash
make station
build/waveglass-station            # dashboard on port 8457, all network interfaces
build/waveglass-station -r sim -l 127.0.0.1 -p 9000 -d /tmp/test-history     # no receiver needed
station/tests/smoke.sh build/waveglass-station                                 # the automatic test
```

`-r` picks the receiver (`auto`, `msi2500`, `rtlsdr`, `sim`) whatever the settings say. `-w station/web` serves the dashboard files from the folder instead of the copy built into the program, for working on the page. Logs go to standard error, or `journalctl --user -u waveglass-station` when installed.

The dashboard has no password. Anyone on your network can open it, play the recordings and change the settings, so don't forward its port to the internet.

## How it shares the receiver

There is one receiver, so the station takes turns:

1. **Scanning** most of the time. MSi2500: 7.2 MS/s, hops of about 5.6 MHz, 16 averaged 8192-point spectra per hop, the driver's settle hold so each hop starts on clean samples. RTL-SDR and light scanning: 2.4 MS/s, hops of about 1.9 MHz, 8 averaged 4096-point spectra, and the samples from before each retune are dropped. Fixed gain, so levels compare over time.
2. **Recording**, when a starred channel is busy: the scanner stays there until the call ends.
3. **FM names** every few minutes: tunes each station it found, demodulates it and decodes RDS for up to 14 seconds, newest-unnamed first.
4. **Aircraft** for the chosen minutes in every ten: 1090 MHz, Mode S extended squitters, positions from CPR pairs. The MSi2500 samples at 6 MS/s; an RTL-SDR at 2.4 MS/s, with the signal's envelope resampled to 6 MS/s for the decoder (aircraft decode from the simulator this way; how many a real dongle catches is not yet measured).

The scanner, the activity log and the transmitter fingerprints are ports of the Waveglass Mac app's, so the two produce the same kind of history.
