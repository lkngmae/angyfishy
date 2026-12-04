# 🐟 Angy Fish

![Image of the Billy Bass used for Angy Fish, based on a DIY Billy Bass made by Cian911](./images/billy.JPG)

Angy Fish is a Big Mouth Billy Bass that **tells people off when the room gets too loud**.
An ESP32 listens through an I²S microphone; when the sound level jumps relative to the room's
normal background level, the fish picks a phrase from a bank ("Shut up!", "Quiet in here!",
"Stop talking!", fish puns…), says it through its own speaker, and flaps its mouth and head.
Every reaction is reported over Wi-Fi/MQTT to a dashboard, along with a 60-second heartbeat.

> CS 147 (Internet of Things) project, Group 9 - Mae King & Kailee Kaocharoen.
> Based on [Cian911/billy-ai](https://github.com/Cian911/billy-ai); the voice-assistant
> / wake-word / AI-conversation parts of that project were removed (see *What changed*).

```
INMP441 mic ──► ESP32 ──► MAX98357A amp ──► Billy's speaker
 (I²S)           │  └────► L298N ─────────► mouth / head / tail motors
                 │
                 └─ Wi-Fi (TLS) ─► MQTT broker ─► dashboard ─► person
```

## How it works

1. **Listen** - the mic is sampled at 16 kHz. Each ~16 ms block is reduced to one number
   (RMS level, DC offset removed) and the audio is thrown away. Nothing is recorded, stored or sent.
2. **Detect** - `LoudnessDetector` (`angy_fish.h`) keeps a slow *baseline* of the room's ambient
   level and a fast *current* level. It fires when the current level stays above
   `baseline × 2.2` (about +6.85 dB) and above an absolute floor for
   `loud_hold_ms` (120 ms). A relative threshold means the same firmware works in a quiet dorm
   and at a loud party, and a slowly building crowd doesn't trigger it - a sudden jump does.
3. **React** - a random phrase from `phrases.h` (never the same one twice in a row) is streamed to
   the speaker while the Arduino playback loop measures the outgoing PCM level
   and drives the mouth.
   The head swings out at the start and back at the end.
4. **Don't listen to yourself** - the mic is ignored while the fish talks and for
   `post_speech_quiet_ms` (2.5 s) afterwards, and there is at most **one reaction per 5 s**.
5. **Report** - while armed, `loudness` readings are published every 200 ms and immediately
   on a trigger; during speech/cooldown they are published once per second. An `interaction`
   is published immediately when triggered, and a `heartbeat` every 60 s.

### MQTT messages

Topics: `angyfish/<device_id>/interaction`, `angyfish/<device_id>/heartbeat`,
`angyfish/<device_id>/loudness` (live detector readings), and
`angyfish/<device_id>/status` (online/offline birth + last-will message).

```json
{
  "type": "interaction",
  "device_id": "angyfish-01",
  "ts": "2026-11-12T21:14:05Z",
  "mic_rms": 0.09123,
  "seq": 57
}
```

```json
{
  "type": "heartbeat",
  "device_id": "angyfish-01",
  "ts": "2026-11-12T21:15:00Z",
  "uptime_s": 86400,
  "rssi_dbm": -58,
  "interactions_today": 143
}
```

```json
{
  "type": "loudness",
  "device_id": "angyfish-01",
  "ts": "2026-11-12T21:15:01Z",
  "fast_rms": 0.0200,
  "baseline_rms": 0.0041,
  "threshold_rms": 0.0090,
  "relative_db": 13.76,
  "threshold_db": 6.85,
  "armed": true
}
```

- `mic_rms` - the (fast) loudness that triggered the reaction, 0.0-1.0 of full scale.
- `seq` - increments on every event and survives reboots, so the server can detect missed or
  duplicated events. `uptime_s` shows reboots.
- `ts` is `null` until the clock has synced over NTP; the server should also stamp receive time.
- `interactions_today` resets at local midnight (`timezone` substitution).
- In `loudness`, `relative_db` is `20 log10(fast_rms / baseline_rms)` and `threshold_db`
  reports the active trigger threshold relative to ambient. The Dashboard 2 flow plots both
  values and reports whether the detector is armed. Trigger samples are sent immediately so
  short test sounds are less likely to fall between chart updates.

## Node-RED dashboard

Import [`nodered/flows.json`](./nodered/flows.json) into Node-RED with the
`@flowfuse/node-red-dashboard` package installed. Configure the broker node with the device's
broker host and a dashboard-only, read-only MQTT user; do not reuse the device credentials.
Keep TLS certificate verification enabled, then Deploy. Open
`http://localhost:1880/dashboard/angyfish` to view live relative loudness,
the loudness/threshold history, device status, heartbeats, and the latest interaction.
The flow also appends threshold-exceeded interactions and online/offline status
messages to `angyfish-events.jsonl` in Node-RED's user directory. Each line is a
JSON record; retained status snapshots are marked so they can be distinguished
from live transitions.

## The phrase bank

Phrases live in `tools/generate_phrases.py`. Edit the `PHRASES` list, then run:

```bash
# needs espeak-ng and ffmpeg
python3 tools/generate_phrases.py
```

This regenerates `phrases.h` (compiled into the firmware) and `sounds/*.wav` (previews you can
listen to). Current bank: *Shut up!* · *Quiet in here!* · *Stop talking!* · *Hush! You're making
waves!* · *Keep it koi-et, people!* · *You're krilling my vibe!* · *It's bass-ically a library in
here!* · *Water you doing? Pipe down!* · *Fin-ish talking already!* · *Reel quiet now, please!* ·
*Quit your carping!*

The bank costs about 450 KiB of flash. The custom single-app partition table leaves
nearly the full 4 MB flash available to this firmware; OTA is not configured.

## Files

| File | What it is |
| --- | --- |
| `platformio.ini` | PlatformIO ESP32-WROOM build configuration. |
| `src/main.cpp` | Arduino firmware: audio I/O, motors, Wi-Fi provisioning, TLS MQTT. |
| `angy_fish.h` | Loudness detector + phrase player (plain C++, unit-tested). |
| `phrases.h`, `sounds/` | Generated phrase audio. |
| `tools/` | Phrase generator and host-side unit tests. |
| `nodered/flows.json` | Node-RED Dashboard 2 flow for live loudness and device reporting. |
| `include/broker_ca.h` | Public CA certificate used to verify the broker's TLS certificate. |
| `partitions.csv` | Single-app partition table with space for the built-in phrase audio. |

See **[BUILD.md](./BUILD.md)** for wiring, setup, flashing and tuning.

## What changed from the original billy-ai

| Original | Angy Fish |
| --- | --- |
| Home Assistant voice assistant, wake word `hey_billy`, speech-to-text, TTS replies | Mic loudness trigger + preset phrase bank, no speech services |
| ESPHome-generated firmware | PlatformIO Arduino firmware for ESP32-WROOM |
| Mic audio streamed to Home Assistant | Mic audio is only measured locally and discarded |
| `models/openwakeword/*` | Removed (unused) |
| - | Heartbeat, event counter, rate limit, serial-provisioned per-device MQTT credentials |

## Security notes (from our STRIDE table)

| Threat | What the firmware does |
| --- | --- |
| Spoofing events | Per-device MQTT username/password; configure the broker to accept only that identity. |
| Tampering | Wi-Fi and MQTT credentials are entered over serial and stored in ordinary NVS, outside source control. NVS is not encrypted. Flash encryption and Secure Boot are not enabled; OTA is USB-only. |
| Repudiation | `seq` numbers expose gaps; broker should log receive time append-only. |
| Information disclosure | No microphone audio is recorded or transmitted; broker TLS certificates are verified. |
| Denial of service | One reaction per 5 s, deaf period after speaking, script ignores triggers while talking. |
| Elevation of privilege | Dashboard credentials should be read-only in the broker ACL. Also deny them publish on `angyfish/+/button/#`, which exposes the test buttons. |

## License

MIT - see [LICENSE.md](./LICENSE.md). Original project © Cian Gallagher.
