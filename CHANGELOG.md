# Changelog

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
