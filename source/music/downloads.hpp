#pragma once
#include <string>
#include <vector>
#include "types.hpp"
#include "music/music_parser.hpp"

// Offline YouTube Music download manager.
// Stores audio (.m4a), cover art (.jpg), and metadata index under /3ds/Mixtape/downloads/.
// Thread-safe: called from UI thread, player decode thread, and its own background download worker.

namespace Downloads {

struct DownloadedTrack {
	MusicTrack track;
	u64 file_size = 0;
	u64 downloaded_at = 0;
};

struct DownloadedCollection {
	std::string id; // browse_id
	std::string title;
	std::string subtitle;
	MusicCollection::Kind kind = MusicCollection::Kind::PLAYLIST;
	std::string cover_video_id; // first track with art, used for offline cover art
	std::vector<std::string> track_ids;
};

struct ActiveDownloadStatus {
	bool active = false;
	std::string video_id;
	std::string title;
	float progress = 0.0f;       // 0.0 .. 1.0 (current track)
	float batch_progress = 0.0f; // 0.0 .. 1.0 (overall playlist/batch)
	int queued_count = 0;        // remaining items including current
	int batch_completed = 0;     // finished items in current batch
	int batch_total = 0;         // total items in current batch
	int eta_seconds = -1;        // -1 = estimating, >= 0 = estimated seconds left for queue
	u64 bytes_per_sec = 0;       // smoothed end-to-end throughput (B/s)
	std::string last_error;
};

void init();
void exit();

// Enqueue a single track for background download. Returns false if already downloaded or already queued.
bool enqueue_track(const MusicTrack &track);
// Enqueue all tracks of an album or playlist and save the collection offline.
// Returns the number of newly queued tracks.
int enqueue_collection(const MusicCollection &collection);
void cancel_pending();

// Queries
bool is_downloaded(const std::string &video_id);
bool is_downloading_or_queued(const std::string &video_id);
bool get_track(const std::string &video_id, DownloadedTrack &out);
std::string get_local_audio_path(const std::string &video_id); // "" if not downloaded
std::string get_local_art_path(const std::string &video_id);   // "" if not on disk

std::vector<DownloadedTrack> get_tracks();
std::vector<DownloadedCollection> get_collections();
// Builds a MusicCollection from an offline collection id for viewing in MusicBrowse
bool build_offline_collection(const std::string &collection_id, MusicCollection &out);

u64 get_total_bytes();
int get_track_count();
ActiveDownloadStatus get_active_status();
// Incremented ONLY on library / active-state structural changes (NOT on every chunk progress tick)
// so UI scenes do not tear down and rebuild lists while chunks download.
int get_version();

// Deletion
void delete_track(const std::string &video_id);
void delete_collection(const std::string &collection_id, bool delete_tracks_too = false);
void delete_all();

// Utility
std::string format_bytes(u64 bytes);
std::string format_eta(int seconds);

// Prefix for opening offline saved collections in MusicBrowse
#define MUSIC_OFFLINE_PREFIX "offline:"

} // namespace Downloads
