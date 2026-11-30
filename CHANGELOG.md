# Changelog

## v1.0.8

- **Fixed stuck Circle Visualizer**:
  - Replaced the 96-slot timestamped ring buffer (which overflowed because NDSP buffers up to 180 audio packets / ~4.2 s ahead, leaving no matching entry for `vid_current_pos`) with direct live hardware PCM sampling via `Util_speaker_get_live_pcm()` reading the currently playing `ndspWaveBuf` at `ndspChnGetSamplePos()`
  - Visualizer now reacts in real time (< 5 ms latency) across streaming, offline downloads, seeks, and toggling on mid-song, with zero FFT work in the decode thread

## v1.0.7

- **Circular Music Visualizer (Now Playing top screen)**:
  - Replaced the static circle behind the album art with a beat-synced, real-time 36-bar radial FFT audio visualizer (128-point Hann-windowed radix-2 FFT + timestamped ring buffer synced to live playback position, smooth AGC, fast-attack/smooth-decay ballistics, bass-reactive halo, and dynamic cover-art palette blending)
  - Added a **Circle visualizer** (`Off` / `On`) toggle under **Settings → Display & UI** — when turned **Off**, the circle and visualizer bars are completely removed and the cover art expands to a clean full-size rounded square

## v1.0.6

- **Dramatically faster app startup**:
  - Made `Downloads::init()` read only `index.json` synchronously (~5 ms, zero per-track SD card `stat()` calls or JPEG comparisons on the main thread); moved file verification and one-time v1.0.1 cover-art self-healing to the background worker thread and persisted `"art_repaired": true`
  - Removed the 1.2-second synchronous Wi-Fi sleep loop in `Menu_init()` (Home now auto-loads the feed as soon as Wi-Fi connects)
  - Moved blocking `lock_network_state()` (`ndm` exclusive state) and `load_watch_history()` into `misc_tasks_thread`, and moved initial `Menu_get_system_info()` onto Core 1
  - Removed unused `httpcInit(0x200000)` (saving init latency and 2 MB RAM) and 4 unused legacy status-bar `.t3x` texture loads
  - Lowered background `Extfont` loader priority with gentle yields so all 50 font sheets & extra system fonts load without stalling startup
  - Made `Home` Downloads tab and `History` view building lazy on startup, and added an instant Material 3 Mixtape splash frame right after GPU init

## v1.0.5

- **Eliminated system slowdown while downloading playlists**:
  - Decoupled live chunk progress updates from structural library version bumps so downloading no longer tears down and rebuilds UI lists or cancels/re-requests thumbnails multiple times per second
  - Offloaded the background download worker off Core 0 (UI/GPU) onto Core 3 on New 3DS / New 2DS XL (Core 2 fallback, Core 1 low-priority on Old 3DS/2DS) with 64 KB buffered SD writes and gentle inter-chunk yields
  - Moved `index.json` SD writes outside `Downloads::lock` and cached local cover-art presence in memory to eliminate synchronous SD-card `stat()` stalls on the UI thread
  - Made Home Downloads tab and Now Playing Up Next queue rebuilds lazy (only when those tabs are open) and preserved scroll position on download updates
- **Playlist download ETA & live progress banner**:
  - Added a smoothed, self-calibrating playlist/batch ETA estimator (accounting for track durations, real throughput, and per-track stream resolution overhead) showing remaining time, live speed, and track progress (`3/21`)
  - Displayed the live progress & ETA banner both in **Home → Downloads** and directly on the **Playlist / Album browse** screen

## v1.0.4

- **Improved Now Playing layout & scrubber**: moved the interactive Material 3 Expressive wavy scrubber directly underneath the Prev / Play-Pause / Next buttons with live timestamps and a generous touch grab area, removed the redundant cramped bottom mini bar on the Now Playing screen, and gave the bottom navigation bar + floating menu FAB clean spacing

## v1.0.3

- **Track Fade In & Out**: added a **Track fade in & out** (`Off` / `2s` / `4s` / `6s`) setting under **Settings → Playback** that applies a click-free cosine S-curve fade-in at the start and fade-out at the end of tracks during playlist and queue playback

## v1.0.2

- **Redesigned top status bar**: replaced legacy bitmap icons (battery, charging, Eco, Wi-Fi) with crisp, right-aligned Material 3 Expressive vector indicators dynamically tinted to the current cover-art palette in both Light and Dark mode (vector battery gauge + percentage, ascending Wi-Fi signal bars / tonal `Offline` pill, and tonal `ECO` pill)
- **Fixed playlist track cover art & auto-repair**:
  - Downloaded playlist tracks now keep their own individual cover art instead of inheriting the first track's artwork (only albums share a single cover across tracks)
  - Automatically detects and self-heals already-downloaded playlists from v1.0.0/v1.0.1 on startup (and on **↻ Sync**), deleting duplicate cover files and re-fetching each song's true artwork in the background without re-downloading audio
  - Center-crops 16:9 YouTube thumbnails (`i.ytimg.com`) into clean full-bleed rounded squares so album covers fill the frame without black side bars
- **Fixed dynamic cover-art theming**:
  - Extracted dominant cover-art seed colors for all loaded thumbnails (not just `ALBUM_ART`), fixing dynamic theming when playing downloaded songs or tracks whose thumbnails were already cached by Home / Downloads / Search / Playlists
  - Boosted OKLCH surface, container, and hero chroma so dynamic cover-art tinting pops clearly on Nintendo 3DS LCDs in both Light and Dark mode

## v1.0.1

- **Fixed stack dump when playing downloaded music**: replaced stack-bound `AVIOContext` opaque pointer with heap-allocated `LocalFileState` so local `.m4a` decoding, seeking, reinit, and cleanup are memory-safe on 3DS
- **Fixed wavy progress bar animation**: the Material 3 Expressive track line now animates continuously at full frame rate while playing (even with Eco mode enabled) and smoothly flattens only when paused or stopped
- **Full playlist downloads & YouTube playlist syncing**:
  - **Save all** on albums and playlists (including signed-in YouTube playlists and Liked Music) now automatically loads all continuation pages and queues every track
  - Added **↻ Sync** button on saved offline playlists/albums to re-fetch updates from YouTube Music, update the saved playlist, and automatically download newly added songs
  - Offline playlist view refreshes live as tracks finish downloading
- Guarded long-hold dialogs and download banners against empty titles

## v1.0.0

First release of **Mixtape**, a Material 3 Expressive YouTube Music client for Nintendo 3DS, based on 3DTube Music v1.0.0.

- **Material 3 Expressive UI**: rounded cards and artwork, pill navigation bar and filter chips, animated wavy media progress bar, morphing play/pause FAB (circle ↔ rounded squircle), tonal elevation surfaces, and rounded dialogs/snackbars
- **Dynamic Cover-Art Theme**: extracts OKLCH tonal color palettes directly from the currently playing song's cover art and smoothly crossfades the entire app across both screens (toggleable in Settings > Display/UI)
- **Light & Dark Mode**: full Material 3 Light & Dark tonal palettes, configurable in Settings > Display/UI or via the 1-tap toggle in the quick menu
- **Offline Music Downloads & Playback**:
  - Download single songs or whole albums/playlists (**Save all**) to `/3ds/Mixtape/downloads/`
  - Caches audio (`.m4a`), cover art (`.jpg`), and metadata locally so offline playback shows album art and dynamic themes even with Wi-Fi off
  - Dedicated **Downloads** tab on Home with active download progress, cancel support, saved albums/playlists, Play All / Shuffle, and storage management
  - Fast, non-blocking startup when Wi-Fi is off, automatically opening the Downloads tab if saved music exists
- **Rebranded as Mixtape**: distinct CIA Unique ID (`0xBEA95`), SD folder (`/3ds/Mixtape/`), and custom Mixtape icon & banner so it coexists with 3DTube Music
- Includes all 3DTube Music features: ad-free audio playback, SponsorBlock, lyrics, radio, queue, 18-band equalizer, listening history, optional Google sign-in, and 7 UI languages

Install: copy `Mixtape.3dsx` to `sd:/3ds/` and open it from the Homebrew Launcher, or install `Mixtape.cia` with FBI. Requires Luma3DS and dumped DSP firmware.
