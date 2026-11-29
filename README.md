# Mixtape

<img src="resource/art/icon_large.png" alt="Mixtape icon" width="96" align="right">

A **Material 3 Expressive** homebrew YouTube Music client for the Nintendo 3DS with **dynamic cover-art theming**, **Light & Dark mode**, and **offline music downloading & playback**.

Mixtape is based on [3DTube Music](https://github.com/NanoBunTV/3DTube-Music) by NanoBunTV (which builds on [FourthTube](https://github.com/erievs/FourthTube) and [ThirdTube](https://github.com/windows-server-2003/ThirdTube)). It plays music natively on the 3DS without JavaScript or a web browser.

## Features

- **Material 3 Expressive UI**
  - Dynamic **OKLCH tonal color schemes** extracted automatically from the currently playing song's cover art, smoothly crossfading across both screens (all surfaces, cards, navigation pills, buttons, progress bars, and dialogs)
  - **Light & Dark mode** (configurable in Settings > Display/UI and via the 1-tap toggle in the quick menu)
  - Expressive shape language: rounded cards & artwork, pill-shaped navigation bar & chips, animated **wavy progress scrubber** while playing, and a **morphing play/pause FAB** (circle ↔ rounded squircle)
  - Optional toggle in Settings > Display/UI to disable dynamic cover-art tinting and use Mixtape's default palette
- **Music Downloading & Offline Playback**
  - Download single songs (from Now Playing or by holding any song in Home, Search, Albums, or Playlists)
  - Download entire **albums and playlists** (including multi-page playlists, Liked Music, and signed-in YouTube playlists) with one tap (**Save all**)
  - **Sync saved playlists with YouTube**: sign in under **Settings → Advanced** to access your live YouTube Music Library (**Liked Music** + all playlists, plus **Add to playlist** / **Like**), and tap **↻ Sync** on any downloaded playlist to pull new tracks from YouTube automatically
  - Caches audio (`.m4a`), cover art (`.jpg`), and metadata locally under `/3ds/Mixtape/downloads/` so album art and dynamic themes still work **with Wi-Fi completely turned off**
  - Dedicated **Downloads** tab on Home with active download progress, cancel support, saved albums/playlists, Play All / Shuffle, and storage tracking
  - Local-first playback: any song already saved on the SD card plays instantly offline without hitting the network
  - Fast, non-blocking startup when Wi-Fi is off (automatically opens the Downloads tab if saved music exists)
- **Full YouTube Music Client**
  - Ad-free audio-only playback with 18-band equalizer, preamp, speed, and pitch controls
  - [SponsorBlock](https://sponsor.ajay.app/) auto-skip for non-music sections, sponsors, self-promotion, and interaction reminders
  - Search with Songs / Albums / Artists / Playlists filters, Home feed, Album/Playlist/Artist pages, Lyrics, Radio, Queue, Listening History, and optional Google account sign-in
  - Interface in English, German, French, Spanish, Italian, Brazilian Portuguese, and Japanese

## Controls

- **B**: Go back to the previous screen
- **C-Pad up/down**: Scroll
- **L / R**: Switch tabs (Home / Downloads / Library, search filters, or Now Playing / Lyrics / Queue / Audio)
- **Select + Start**: Turn off screen(s)
- **Tap a song**: Play it (queues the rest of the list)
- **Hold a song**: Open action menu (**Play next** / **Download** / **Delete**)
- **In Now Playing**:
  - **A**: Play / Pause
  - **ZL / ZR**: Previous / Next track
  - **D-Pad Left / Right**: Seek -10 s / +10 s
  - **Y**: Toggle shuffle
  - **X**: Cycle repeat (Off / All / One)
  - **Hold a song in Queue**: Remove it from the queue
- **Quick Menu (bottom-right FAB)**: Switch screens or toggle **Light / Dark mode** with one tap

## Installing

### FBI Remote Install (QR Code)

Open **FBI** on your 3DS → **Remote Install** → **Scan QR Code** to download and install the latest `Mixtape.cia` directly:

<img src="images/qr_cia.png" alt="FBI Remote Install QR code for latest Mixtape.cia" width="220">

<sub>Encodes <code>https://github.com/anon-uk/Mixtape/releases/latest/download/Mixtape.cia</code></sub>

### Manual Install

- **.3dsx**: Download `Mixtape.3dsx` from [Releases](https://github.com/anon-uk/Mixtape/releases/latest), copy it to `sd:/3ds/`, and launch from the Homebrew Launcher.
- **.cia**: Download `Mixtape.cia` from [Releases](https://github.com/anon-uk/Mixtape/releases/latest), copy it to your SD card, and install with [FBI](https://github.com/lifehackerhansol/FBI).

Mixtape uses its own CIA Unique ID (`0xBEA95`) and SD folder (`/3ds/Mixtape/`), so it can be installed alongside 3DTube Music without conflicts.

## Requirements

- A Nintendo 3DS / 2DS with [Luma3DS](https://github.com/LumaTeam/Luma3DS) and dumped DSP firmware (Rosalina menu → Misc. options → Dump DSP firmware).

## Building

Requires devkitPro (`devkitARM` + `3ds-zlib` + `3ds-mbedtls`) or Docker:

```bash
# With local devkitARM:
make

# Or using Docker (no local devkitPro install needed):
docker run --rm -v "$(pwd):/work" -w /work devkitpro/devkitarm:latest make
```

This produces `Mixtape.3dsx` and `Mixtape_dev.cia` (use `make release` for `Mixtape.cia`).

## Credits & License

Mixtape is licensed under the **GNU General Public License v3 (GPL v3)** (see [LICENSE.md](LICENSE.md)).

- **[NanoBunTV / 3DTube Music](https://github.com/NanoBunTV/3DTube-Music)** — the YouTube Music client this project is built upon.
- **[FourthTube](https://github.com/erievs/FourthTube)** (NCP 3.0 / erievs, Smu1zel, 2b-zipper, and translators).
- **[ThirdTube](https://github.com/windows-server-2003/ThirdTube)** (WindowsServer2003) & **Core 2 Extreme** ([Video player for 3DS](https://github.com/Core-2-Extreme/Video_player_for_3DS)).
- Third-party libraries: FFmpeg (LGPL v2.1), rapidjson (MIT), libctru (zlib), libcurl (curl), libbrotli (MIT), stb (MIT / Public Domain).

Mixtape is not affiliated with, endorsed by, or associated with Google or YouTube.
