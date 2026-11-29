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
	float progress = 0.0f; // 0.0 .. 1.0
	int queued_count = 0;  // remaining items including current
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
// Incremented on every state/progress/list change so UI scenes can refresh reactively
int get_version();

// Deletion
void delete_track(const std::string &video_id);
void delete_collection(const std::string &collection_id, bool delete_tracks_too = false);
void delete_all();

// Utility
std::string format_bytes(u64 bytes);

// Prefix for opening offline saved collections in MusicBrowse
#define MUSIC_OFFLINE_PREFIX "offline:"

} // namespace Downloads
