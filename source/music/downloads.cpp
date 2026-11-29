#include "music/downloads.hpp"
#include "headers.hpp"
#include "network_decoder/network_io.hpp"
#include "youtube_parser/parser.hpp"
#include "rapidjson_wrapper.hpp"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include <sys/stat.h>
#include <deque>
#include <map>
#include <set>
#include <cstdio>
#include <cstring>
#include <cmath>

namespace Downloads {

namespace {

constexpr u64 CHUNK_SIZE = 256 * 1024; // 256 KB range chunks (gentle on 3DS RAM & avoids YT throttling)
constexpr int MAX_CHUNK_RETRIES = 3;
constexpr u64 PROGRESS_REFRESH_INTERVAL_MS = 300; // throttle UI repaints while chunks stream

Mutex lock;
Mutex io_lock; // serializes index.json SD writes WITHOUT blocking UI readers on `lock`
Thread worker_thread = NULL;
volatile bool running = false;
volatile bool cancel_current = false;

std::vector<DownloadedTrack> saved_tracks;
std::map<std::string, size_t> track_index_by_id;
std::vector<DownloadedCollection> saved_collections;
std::set<std::string> art_available_ids; // in-memory cache to avoid SD stat() on UI thread

std::deque<MusicTrack> download_queue;
std::set<std::string> queued_ids;
std::deque<MusicTrack> art_repair_queue;
std::set<std::string> art_repair_ids;
ActiveDownloadStatus active_status;
int state_version = 0;
bool index_art_repaired = false;

// Smoothed playlist/batch ETA estimation state (protected by `lock`)
double ema_bytes_per_sec = 0.0;
double ema_overhead_sec = 2.0;
double ema_bytes_per_audio_sec = 16500.0; // ~132 kbps AAC/Opus initial estimate
double ema_track_bytes = 3.5 * 1024.0 * 1024.0;
int batch_completed = 0;
int batch_total = 0;
u64 current_track_total_bytes = 0;
u64 current_track_downloaded_bytes = 0;
int current_track_duration_sec = 0;
u64 last_progress_refresh_ms = 0;

static std::string base_dir() { return DEF_MAIN_DIR + "downloads/"; }
static std::string audio_dir() { return base_dir() + "audio/"; }
static std::string art_dir() { return base_dir() + "art/"; }
static std::string index_path() { return base_dir() + "index.json"; }
static std::string index_tmp_path() { return base_dir() + "index.json.tmp"; }

static std::string sanitize_id(const std::string &id) {
	std::string out;
	out.reserve(id.size());
	for (char c : id) {
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
			out.push_back(c);
		}
	}
	return out;
}

static std::string audio_path_for(const std::string &video_id) {
	std::string safe = sanitize_id(video_id);
	return safe.empty() ? "" : audio_dir() + safe + ".m4a";
}

static std::string art_path_for(const std::string &video_id) {
	std::string safe = sanitize_id(video_id);
	return safe.empty() ? "" : art_dir() + safe + ".jpg";
}

static void ensure_dirs() {
	auto make_dir = [](const std::string &p) {
		std::string cur;
		for (size_t i = 0; i < p.size(); i++) {
			cur.push_back(p[i]);
			if (p[i] == '/' && cur.size() > 1) {
				mkdir(cur.substr(0, cur.size() - 1).c_str(), 0777);
			}
		}
		if (!cur.empty() && cur.back() != '/') {
			mkdir(cur.c_str(), 0777);
		}
	};
	make_dir(base_dir());
	make_dir(audio_dir());
	make_dir(art_dir());
}

static void rebuild_index_map_wo_lock() {
	track_index_by_id.clear();
	for (size_t i = 0; i < saved_tracks.size(); i++) {
		track_index_by_id[saved_tracks[i].track.video_id] = i;
	}
}

static std::string remove_url_param(const std::string &url, const std::string &param) {
	std::string res;
	for (size_t i = 0; i < url.size();) {
		if (url[i] == '&' || url[i] == '?') {
			if (url.substr(i + 1, param.size() + 1) == param + "=") {
				i = std::find(url.begin() + i + 1, url.end(), '&') - url.begin();
			} else {
				res.push_back(url[i++]);
			}
		} else {
			res.push_back(url[i++]);
		}
	}
	return res;
}

static int parse_duration_seconds(const std::string &text) {
	if (text.empty()) {
		return 0;
	}
	int parts[3] = {0, 0, 0};
	int part_count = 0;
	int cur = 0;
	bool has_digit = false;
	for (size_t i = 0; i <= text.size(); i++) {
		char c = (i < text.size()) ? text[i] : ':';
		if (c >= '0' && c <= '9') {
			if (cur < 100000) {
				cur = cur * 10 + (c - '0');
			}
			has_digit = true;
		} else if (c == ':') {
			if (!has_digit || part_count >= 3) {
				return 0;
			}
			parts[part_count++] = cur;
			cur = 0;
			has_digit = false;
		} else if (c == ' ' || c == '\t') {
			continue;
		} else {
			return 0;
		}
	}
	if (part_count == 2) {
		return parts[0] * 60 + parts[1];
	}
	if (part_count == 3) {
		return parts[0] * 3600 + parts[1] * 60 + parts[2];
	}
	return 0;
}

static u64 estimate_track_bytes_wo_lock(const MusicTrack &tr) {
	int dur = parse_duration_seconds(tr.duration_text);
	if (dur > 0) {
		return (u64)std::max(128.0 * 1024.0, (double)dur * ema_bytes_per_audio_sec);
	}
	return (u64)ema_track_bytes;
}

static void reset_batch_tracking_wo_lock() {
	batch_completed = 0;
	batch_total = 0;
	current_track_total_bytes = 0;
	current_track_downloaded_bytes = 0;
	current_track_duration_sec = 0;
	active_status.progress = 0.0f;
	active_status.batch_progress = 0.0f;
	active_status.batch_completed = 0;
	active_status.batch_total = 0;
	active_status.eta_seconds = -1;
	active_status.bytes_per_sec = 0;
}

static void update_eta_and_batch_progress_wo_lock() {
	int remaining = (active_status.active ? 1 : 0) + (int)download_queue.size();
	active_status.queued_count = remaining;
	int total = std::max(batch_total, batch_completed + remaining);
	batch_total = total;
	active_status.batch_completed = batch_completed;
	active_status.batch_total = total;
	if (total > 0) {
		float cur_p = active_status.active ? active_status.progress : 0.0f;
		active_status.batch_progress = std::min(1.0f, std::max(0.0f, ((float)batch_completed + cur_p) / (float)total));
	} else {
		active_status.batch_progress = 0.0f;
	}

	if (remaining == 0) {
		active_status.eta_seconds = -1;
		active_status.bytes_per_sec = 0;
		return;
	}
	if (ema_bytes_per_sec < 1024.0) {
		active_status.eta_seconds = -1;
		active_status.bytes_per_sec = 0;
		return;
	}

	u64 cur_rem = 0;
	if (active_status.active) {
		u64 cur_est_total = current_track_total_bytes > 0
		                        ? current_track_total_bytes
		                        : (current_track_duration_sec > 0
		                               ? (u64)std::max(128.0 * 1024.0,
		                                               (double)current_track_duration_sec * ema_bytes_per_audio_sec)
		                               : (u64)ema_track_bytes);
		cur_rem = (cur_est_total > current_track_downloaded_bytes) ? (cur_est_total - current_track_downloaded_bytes) : 0;
	}

	u64 queued_bytes = 0;
	for (const auto &qt : download_queue) {
		queued_bytes += estimate_track_bytes_wo_lock(qt);
	}

	double transfer_sec = (double)(cur_rem + queued_bytes) / ema_bytes_per_sec;
	double overhead_sec = (double)download_queue.size() * ema_overhead_sec;
	if (active_status.active && current_track_downloaded_bytes == 0) {
		overhead_sec += ema_overhead_sec * 0.5;
	}
	active_status.eta_seconds = std::max(1, (int)std::lround(transfer_sec + overhead_sec));
	active_status.bytes_per_sec = (u64)ema_bytes_per_sec;
}

static std::string serialize_index_wo_lock() {
	rapidjson::StringBuffer sb;
	rapidjson::Writer<rapidjson::StringBuffer> w(sb);

	w.StartObject();
	w.Key("version");
	w.Int(1);
	w.Key("art_repaired");
	w.Bool(index_art_repaired);

	w.Key("tracks");
	w.StartArray();
	for (const auto &dt : saved_tracks) {
		w.StartObject();
		w.Key("video_id");
		w.String(dt.track.video_id.c_str());
		w.Key("title");
		w.String(dt.track.title.c_str());
		w.Key("artist");
		w.String(dt.track.artist.c_str());
		w.Key("album");
		w.String(dt.track.album.c_str());
		w.Key("duration_text");
		w.String(dt.track.duration_text.c_str());
		w.Key("thumbnail_url");
		w.String(dt.track.thumbnail_url.c_str());
		w.Key("file_size");
		w.Uint64(dt.file_size);
		w.Key("downloaded_at");
		w.Uint64(dt.downloaded_at);
		w.EndObject();
	}
	w.EndArray();

	w.Key("collections");
	w.StartArray();
	for (const auto &col : saved_collections) {
		w.StartObject();
		w.Key("id");
		w.String(col.id.c_str());
		w.Key("title");
		w.String(col.title.c_str());
		w.Key("subtitle");
		w.String(col.subtitle.c_str());
		w.Key("kind");
		w.Int((int)col.kind);
		w.Key("cover_video_id");
		w.String(col.cover_video_id.c_str());
		w.Key("track_ids");
		w.StartArray();
		for (const auto &tid : col.track_ids) {
			w.String(tid.c_str());
		}
		w.EndArray();
		w.EndObject();
	}
	w.EndArray();

	w.EndObject();

	return std::string(sb.GetString(), sb.GetSize());
}

static void write_index_to_disk(const std::string &json_str) {
	io_lock.lock();
	ensure_dirs();
	AtomicFileIO io(index_path(), index_tmp_path());
	auto res = io.save(json_str);
	if (res.code != 0) {
		logger.error("downloads", "Failed saving index.json: " + res.string);
	}
	io_lock.unlock();
}

// Fast startup load: reads ONLY index.json (1 SD read, 0 per-track stat() calls) so the app opens immediately.
// File existence checks and one-time v1.0.1 cover-art repair run asynchronously on the background worker thread.
static void load_index_fast_wo_lock() {
	saved_tracks.clear();
	saved_collections.clear();
	track_index_by_id.clear();
	art_available_ids.clear();
	index_art_repaired = false;

	AtomicFileIO io(index_path(), index_tmp_path());
	auto loaded = io.load([](const std::string &buf) {
		if (buf.empty()) {
			return false;
		}
		rapidjson::Document doc;
		doc.Parse(buf.c_str());
		return !doc.HasParseError() && doc.IsObject() && doc.HasMember("tracks");
	});
	if (loaded.first.code != 0 || loaded.second.empty()) {
		return;
	}

	rapidjson::Document doc;
	std::string err;
	RJson root = RJson::parse(doc, loaded.second.c_str(), err);
	if (!root.is_valid()) {
		logger.error("downloads", "Failed parsing index.json: " + err);
		return;
	}
	if (root.has_key("art_repaired")) {
		index_art_repaired = root["art_repaired"].bool_value();
	}

	for (auto item : root["tracks"].array_items()) {
		DownloadedTrack dt;
		dt.track.video_id = item["video_id"].string_value();
		dt.track.title = item["title"].string_value();
		dt.track.artist = item["artist"].string_value();
		dt.track.album = item["album"].string_value();
		dt.track.duration_text = item["duration_text"].string_value();
		dt.track.thumbnail_url = item["thumbnail_url"].string_value();
		dt.file_size = (u64)item["file_size"].double_value();
		dt.downloaded_at = (u64)item["downloaded_at"].double_value();
		if (dt.track.video_id.empty()) {
			continue;
		}
		saved_tracks.push_back(dt);
		art_available_ids.insert(dt.track.video_id);
	}
	rebuild_index_map_wo_lock();

	for (auto item : root["collections"].array_items()) {
		DownloadedCollection col;
		col.id = item["id"].string_value();
		col.title = item["title"].string_value();
		col.subtitle = item["subtitle"].string_value();
		col.kind = (MusicCollection::Kind)item["kind"].int_value();
		col.cover_video_id = item["cover_video_id"].string_value();
		for (auto tid : item["track_ids"].array_items()) {
			std::string id = tid.string_value();
			if (!id.empty()) {
				col.track_ids.push_back(id);
			}
		}
		if (!col.id.empty() && !col.track_ids.empty()) {
			saved_collections.push_back(col);
		}
	}
}

// Runs once on the background download worker thread AFTER the UI is already open:
// verifies audio/art files exist and performs one-time v1.0.1 playlist cover-art self-healing.
static void verify_and_repair_library_bg() {
	lock.lock();
	std::vector<DownloadedTrack> tracks_snap = saved_tracks;
	std::vector<DownloadedCollection> cols_snap = saved_collections;
	bool need_dup_scan = !index_art_repaired;
	lock.unlock();

	if (tracks_snap.empty()) {
		return;
	}

	auto is_mismatched_ytimg = [](const std::string &url, const std::string &vid) {
		size_t pos = url.find("/vi/");
		if (pos == std::string::npos) {
			return false;
		}
		pos += 4;
		size_t slash = url.find('/', pos);
		if (slash == std::string::npos || slash <= pos) {
			return false;
		}
		return url.substr(pos, slash - pos) != vid;
	};
	auto files_identical = [](const std::string &a, const std::string &b) {
		if (a == b) {
			return false;
		}
		u64 sa = 0, sb = 0;
		if (Path(a).get_size(sa).code != 0 || Path(b).get_size(sb).code != 0 || sa == 0 || sa != sb) {
			return false;
		}
		std::vector<u8> ba, bb;
		if (Path(a).read_entire_file(ba).code != 0 || Path(b).read_entire_file(bb).code != 0) {
			return false;
		}
		return ba == bb;
	};

	std::set<std::string> missing_audio_ids;
	std::map<std::string, u64> updated_sizes;
	std::set<std::string> missing_art_ids;
	std::set<std::string> poisoned_art_ids;

	std::map<std::string, const DownloadedTrack *> snap_by_id;
	for (const auto &dt : tracks_snap) {
		snap_by_id[dt.track.video_id] = &dt;
	}

	for (size_t i = 0; i < tracks_snap.size() && running; i++) {
		const auto &dt = tracks_snap[i];
		std::string apath = audio_path_for(dt.track.video_id);
		u64 actual_size = 0;
		if (apath.empty() || Path(apath).get_size(actual_size).code != 0 || actual_size == 0) {
			missing_audio_ids.insert(dt.track.video_id);
		} else if (actual_size != dt.file_size) {
			updated_sizes[dt.track.video_id] = actual_size;
		}

		if (is_mismatched_ytimg(dt.track.thumbnail_url, dt.track.video_id)) {
			poisoned_art_ids.insert(dt.track.video_id);
		} else {
			std::string artp = art_path_for(dt.track.video_id);
			if (!artp.empty() && !Path(artp).is_file()) {
				missing_art_ids.insert(dt.track.video_id);
			}
		}
		if ((i & 7) == 7) {
			usleep(2000);
		}
	}

	if (need_dup_scan && running) {
		for (const auto &col : cols_snap) {
			if (!running) {
				break;
			}
			if (col.kind != MusicCollection::Kind::PLAYLIST || col.track_ids.size() < 2) {
				continue;
			}
			const std::string &first_id = col.track_ids[0];
			auto first_it = snap_by_id.find(first_id);
			std::string first_thumb = (first_it != snap_by_id.end()) ? first_it->second->track.thumbnail_url : "";
			std::string first_art = art_path_for(first_id);
			for (size_t i = 1; i < col.track_ids.size() && running; i++) {
				const std::string &tid = col.track_ids[i];
				if (tid == first_id || missing_audio_ids.count(tid) || poisoned_art_ids.count(tid)) {
					continue;
				}
				auto it = snap_by_id.find(tid);
				if (it == snap_by_id.end()) {
					continue;
				}
				std::string artp = art_path_for(tid);
				bool same_thumb = !first_thumb.empty() && it->second->track.thumbnail_url == first_thumb;
				bool same_file = !first_art.empty() && !artp.empty() && files_identical(first_art, artp);
				if (same_thumb || same_file) {
					poisoned_art_ids.insert(tid);
				}
				if ((i & 7) == 7) {
					usleep(2000);
				}
			}
		}
	}

	if (!running) {
		return;
	}

	std::vector<std::string> art_to_remove;
	std::string index_json;
	bool index_changed = false;
	bool ui_changed = false;

	lock.lock();
	if (!missing_audio_ids.empty()) {
		std::vector<DownloadedTrack> kept;
		kept.reserve(saved_tracks.size());
		for (auto &dt : saved_tracks) {
			if (missing_audio_ids.count(dt.track.video_id)) {
				art_available_ids.erase(dt.track.video_id);
				index_changed = true;
				ui_changed = true;
			} else {
				kept.push_back(std::move(dt));
			}
		}
		saved_tracks = std::move(kept);
		rebuild_index_map_wo_lock();
	}
	for (const auto &kv : updated_sizes) {
		auto it = track_index_by_id.find(kv.first);
		if (it != track_index_by_id.end()) {
			saved_tracks[it->second].file_size = kv.second;
			index_changed = true;
		}
	}
	for (const auto &vid : missing_art_ids) {
		art_available_ids.erase(vid);
		auto it = track_index_by_id.find(vid);
		if (it != track_index_by_id.end() && !art_repair_ids.count(vid)) {
			art_repair_ids.insert(vid);
			art_repair_queue.push_back(saved_tracks[it->second].track);
		}
	}
	for (const auto &vid : poisoned_art_ids) {
		art_available_ids.erase(vid);
		std::string artp = art_path_for(vid);
		if (!artp.empty()) {
			art_to_remove.push_back(artp);
		}
		auto it = track_index_by_id.find(vid);
		if (it != track_index_by_id.end()) {
			saved_tracks[it->second].track.thumbnail_url.clear();
			if (!art_repair_ids.count(vid)) {
				art_repair_ids.insert(vid);
				art_repair_queue.push_back(saved_tracks[it->second].track);
			}
			index_changed = true;
			ui_changed = true;
		}
	}
	if (need_dup_scan) {
		index_art_repaired = true;
		index_changed = true;
	}
	if (index_changed) {
		index_json = serialize_index_wo_lock();
	}
	if (ui_changed) {
		state_version++;
		var_need_refresh = true;
	}
	lock.unlock();

	for (const auto &p : art_to_remove) {
		remove(p.c_str());
	}
	if (!index_json.empty()) {
		write_index_to_disk(index_json);
	}
	if (!poisoned_art_ids.empty() || !missing_art_ids.empty()) {
		logger.info("downloads", "Background verify queued art repair for " +
		                             std::to_string(poisoned_art_ids.size() + missing_art_ids.size()) + " track(s).");
	}
}

static bool download_one_track(NetworkSessionList &session, MusicTrack track, std::string &err_out) {
	ensure_dirs();
	std::string apath = audio_path_for(track.video_id);
	std::string part_path = apath + ".part";
	if (apath.empty()) {
		err_out = "Invalid track ID";
		return false;
	}

	u64 track_start_ms = osGetTime();
	logger.info("downloads", "Resolving stream for " + track.video_id);
	YouTubeVideoDetail detail = youtube_resolve_audio_with_session(session, track.video_id);
	if (!running || cancel_current) {
		err_out = "Cancelled";
		return false;
	}
	if (!detail.is_audio_playable()) {
		err_out = !detail.playability_reason.empty() ? detail.playability_reason
		          : !detail.error.empty()            ? detail.error
		                                             : "No audio stream";
		return false;
	}
	if (detail.is_livestream) {
		err_out = "Cannot download livestreams";
		return false;
	}

	// Fill missing metadata from resolved detail
	if (track.title.empty()) {
		track.title = detail.title;
	}
	if (track.artist.empty()) {
		track.artist = detail.author.name;
	}
	if (track.duration_text.empty() && detail.duration_ms > 0) {
		track.duration_text = Util_convert_seconds_to_time((double)detail.duration_ms / 1000.0);
	}
	int resolved_dur_sec = detail.duration_ms > 0 ? (int)(detail.duration_ms / 1000) : parse_duration_seconds(track.duration_text);

	// Download cover art JPEG (best effort, 226x226 square for crisp top screen + dynamic theme)
	std::string art_url = track.thumbnail_url.empty() ? music_video_thumbnail_url(track.video_id)
	                                                  : music_thumbnail_url(track.thumbnail_url, 226);
	std::string local_art = art_path_for(track.video_id);
	bool have_art = !local_art.empty() && Path(local_art).is_file();
	if (!have_art && !art_url.empty() && !local_art.empty()) {
		auto art_res = session.perform(HttpRequest::GET(art_url, {}));
		if (!art_res.fail && art_res.status_code_is_success() && !art_res.data.empty()) {
			if (Path(local_art).write_file(art_res.data.data(), art_res.data.size()).code == 0) {
				have_art = true;
			}
		}
	}
	if (have_art) {
		lock.lock();
		art_available_ids.insert(track.video_id);
		lock.unlock();
	}

	if (!running || cancel_current) {
		err_out = "Cancelled";
		return false;
	}

	std::string stream_url = detail.audio_stream_url;
	int64_t total_len = extract_stream_length(stream_url);
	if (total_len < 0) {
		total_len = 0;
	}

	u64 resolve_end_ms = osGetTime();
	if (resolve_end_ms > track_start_ms) {
		double overhead_sample = std::min(15.0, std::max(0.2, (double)(resolve_end_ms - track_start_ms) / 1000.0));
		lock.lock();
		ema_overhead_sec = ema_overhead_sec * 0.70 + overhead_sample * 0.30;
		current_track_total_bytes = (u64)total_len;
		current_track_downloaded_bytes = 0;
		current_track_duration_sec = resolved_dur_sec;
		if (!track.title.empty()) {
			active_status.title = track.title;
		}
		update_eta_and_batch_progress_wo_lock();
		lock.unlock();
	}

	FILE *fp = fopen(part_path.c_str(), "wb");
	if (!fp) {
		err_out = "Failed to open SD file";
		return false;
	}
	// Large stdio write buffer reduces small SD card write bursts on 3DS
	setvbuf(fp, NULL, _IOFBF, 64 * 1024);

	u64 downloaded = 0;
	bool ok = true;
	while (running && !cancel_current) {
		if (total_len > 0 && downloaded >= (u64)total_len) {
			break;
		}
		u64 start = downloaded;
		u64 end = (total_len > 0) ? std::min<u64>(start + CHUNK_SIZE, (u64)total_len) : (start + CHUNK_SIZE);
		u64 expected_len = end - start;

		u64 chunk_start_ms = osGetTime();
		NetworkResult res;
		bool chunk_ok = false;
		for (int attempt = 0; attempt < MAX_CHUNK_RETRIES && running && !cancel_current; attempt++) {
			if (total_len == 0) {
				res = session.perform(HttpRequest::GET(
				    stream_url, {{"Range", "bytes=" + std::to_string(start) + "-" + std::to_string(end - 1)}}));
			} else {
				res = session.perform(HttpRequest::GET(
				    stream_url + "&range=" + std::to_string(start) + "-" + std::to_string(end - 1), {}));
			}
			if (!res.redirected_url.empty()) {
				stream_url = remove_url_param(res.redirected_url, "range");
			}
			if (!res.fail && res.status_code_is_success() && !res.data.empty()) {
				if (total_len == 0) {
					std::string cr = res.get_header("Content-Range");
					size_t slash = cr.find('/');
					if (slash != std::string::npos) {
						char *endp = NULL;
						long long parsed = strtoll(cr.c_str() + slash + 1, &endp, 10);
						if (parsed > 0 && (!endp || *endp == '\0')) {
							total_len = parsed;
						}
					}
					if (total_len == 0 && res.status_code == 200) {
						total_len = (int64_t)res.data.size();
					}
				}
				if (total_len > 0 && res.data.size() != expected_len &&
				    start + res.data.size() < (u64)total_len) {
					// Short read before EOF — retry this chunk
					continue;
				}
				chunk_ok = true;
				break;
			}
			usleep(200000);
		}

		if (!chunk_ok) {
			ok = false;
			err_out = res.fail ? res.error : ("HTTP " + std::to_string(res.status_code));
			break;
		}

		size_t written = fwrite(res.data.data(), 1, res.data.size(), fp);
		if (written < res.data.size()) {
			ok = false;
			err_out = "SD write failed (card full?)";
			break;
		}
		downloaded += written;
		u64 chunk_end_ms = osGetTime();
		double chunk_sec = std::max(0.05, (double)(chunk_end_ms - chunk_start_ms) / 1000.0);
		double sample_bps = std::min(10.0 * 1024.0 * 1024.0, std::max(4096.0, (double)written / chunk_sec));

		// Update progress & ETA WITHOUT bumping `state_version` (avoids rebuilding UI views on every chunk!)
		lock.lock();
		if (ema_bytes_per_sec < 1024.0) {
			ema_bytes_per_sec = sample_bps;
		} else {
			ema_bytes_per_sec = ema_bytes_per_sec * 0.65 + sample_bps * 0.35;
		}
		current_track_total_bytes = (u64)total_len;
		current_track_downloaded_bytes = downloaded;
		active_status.progress = (total_len > 0) ? std::min(1.0f, (float)downloaded / (float)total_len) : 0.5f;
		update_eta_and_batch_progress_wo_lock();
		if (chunk_end_ms - last_progress_refresh_ms >= PROGRESS_REFRESH_INTERVAL_MS ||
		    (total_len > 0 && downloaded >= (u64)total_len)) {
			last_progress_refresh_ms = chunk_end_ms;
			var_need_refresh = true;
		}
		lock.unlock();

		if (total_len == 0 && written < CHUNK_SIZE) {
			break;
		}
		// Gentle inter-chunk yield so UI, audio decoding, and SD bus stay silky smooth
		usleep(8000);
	}

	fclose(fp);

	if (!ok || !running || cancel_current || downloaded == 0) {
		remove(part_path.c_str());
		if (err_out.empty()) {
			err_out = cancel_current ? "Cancelled" : "Download incomplete";
		}
		return false;
	}

	remove(apath.c_str());
	if (rename(part_path.c_str(), apath.c_str()) != 0) {
		remove(part_path.c_str());
		err_out = "Failed finalizing file";
		return false;
	}

	DownloadedTrack dt;
	dt.track = track;
	dt.file_size = downloaded;
	dt.downloaded_at = (u64)time(NULL);

	std::string index_json;
	lock.lock();
	if (track_index_by_id.count(track.video_id)) {
		saved_tracks[track_index_by_id[track.video_id]] = dt;
	} else {
		saved_tracks.insert(saved_tracks.begin(), dt);
		rebuild_index_map_wo_lock();
	}
	ema_track_bytes = ema_track_bytes * 0.75 + (double)downloaded * 0.25;
	if (resolved_dur_sec > 10) {
		double bpas = std::min(64000.0, std::max(6000.0, (double)downloaded / (double)resolved_dur_sec));
		ema_bytes_per_audio_sec = ema_bytes_per_audio_sec * 0.70 + bpas * 0.30;
	}
	index_json = serialize_index_wo_lock();
	state_version++;
	var_need_refresh = true;
	lock.unlock();

	// Persist index.json to SD card OUTSIDE `lock` so UI never stalls waiting on SD flush
	write_index_to_disk(index_json);

	logger.info("downloads", "Saved " + track.video_id + " (" + format_bytes(downloaded) + ")");
	return true;
}

static void worker_thread_func(void *) {
	logger.info("downloads", "Worker thread started.");
	// Give the first UI frames clean access to SD & CPU before running background library verification
	for (int i = 0; i < 5 && running; i++) {
		usleep(50000);
	}
	if (running) {
		verify_and_repair_library_bg();
	}
	NetworkSessionList session;
	session.init();

	while (running) {
		MusicTrack next_track;
		bool has_job = false;

		lock.lock();
		cancel_current = false;
		bool was_active = active_status.active;
		while (!download_queue.empty()) {
			MusicTrack candidate = download_queue.front();
			download_queue.pop_front();
			if (track_index_by_id.count(candidate.video_id)) {
				queued_ids.erase(candidate.video_id);
				continue;
			}
			next_track = candidate;
			has_job = true;
			active_status.active = true;
			active_status.video_id = candidate.video_id;
			active_status.title = candidate.title.empty() ? candidate.video_id : candidate.title;
			active_status.progress = 0.0f;
			active_status.last_error = "";
			current_track_total_bytes = 0;
			current_track_downloaded_bytes = 0;
			current_track_duration_sec = parse_duration_seconds(candidate.duration_text);
			update_eta_and_batch_progress_wo_lock();
			if (!was_active) {
				state_version++;
			}
			var_need_refresh = true;
			break;
		}
		if (!has_job && active_status.active) {
			active_status.active = false;
			active_status.video_id = "";
			active_status.title = "";
			active_status.queued_count = 0;
			reset_batch_tracking_wo_lock();
			state_version++;
			var_need_refresh = true;
		}
		lock.unlock();

		if (!has_job) {
			// When idle on audio downloads and Wi-Fi is connected, repair any missing/poisoned cover art
			MusicTrack art_job;
			bool has_art_job = false;
			if (var_wifi_state == 2) {
				lock.lock();
				if (!art_repair_queue.empty()) {
					art_job = art_repair_queue.front();
					art_repair_queue.pop_front();
					art_repair_ids.erase(art_job.video_id);
					has_art_job = true;
				}
				lock.unlock();
			}
			if (has_art_job) {
				ensure_dirs();
				std::string local_art = art_path_for(art_job.video_id);
				std::string art_url = art_job.thumbnail_url.empty() ? music_video_thumbnail_url(art_job.video_id)
				                                                    : music_thumbnail_url(art_job.thumbnail_url, 226);
				if (!art_url.empty() && !local_art.empty() && !Path(local_art).is_file()) {
					auto art_res = session.perform(HttpRequest::GET(art_url, {}));
					if (!art_res.fail && art_res.status_code_is_success() && !art_res.data.empty()) {
						if (Path(local_art).write_file(art_res.data.data(), art_res.data.size()).code == 0) {
							lock.lock();
							art_available_ids.insert(art_job.video_id);
							state_version++;
							var_need_refresh = true;
							lock.unlock();
						}
					}
				}
				usleep(20000);
				continue;
			}
			usleep(120000);
			continue;
		}

		std::string err;
		bool ok = download_one_track(session, next_track, err);

		lock.lock();
		queued_ids.erase(next_track.video_id);
		if (!ok && !cancel_current && running) {
			active_status.last_error = err;
			logger.warning("downloads", "Failed " + next_track.video_id + ": " + err);
		}
		if (!cancel_current) {
			batch_completed++;
		}
		if (download_queue.empty()) {
			active_status.active = false;
			active_status.video_id = "";
			active_status.title = "";
			active_status.queued_count = 0;
			reset_batch_tracking_wo_lock();
			state_version++;
		} else {
			active_status.progress = 0.0f;
			current_track_total_bytes = 0;
			current_track_downloaded_bytes = 0;
			update_eta_and_batch_progress_wo_lock();
			if (!ok) {
				state_version++;
			}
		}
		var_need_refresh = true;
		lock.unlock();

		if (running && !cancel_current) {
			usleep(25000);
		}
	}

	logger.info("downloads", "Worker thread exited.");
	threadExit(0);
}

} // namespace

void init() {
	lock.lock();
	load_index_fast_wo_lock();
	state_version++;
	lock.unlock();

	running = true;
	// Keep download I/O & TLS off Core 0 (UI/GPU) and off Core 2 (audio decode) when Core 3 is available
	int worker_core = var_core3_available ? 3 : (var_core2_available ? 2 : 1);
	worker_thread = threadCreate(worker_thread_func, NULL, DEF_STACKSIZE, DEF_THREAD_PRIORITY_LOW + 4, worker_core, false);
	logger.info("downloads", "Initialized on core " + std::to_string(worker_core) + " with " +
	                             std::to_string(saved_tracks.size()) + " downloaded track(s).");
}

void exit() {
	running = false;
	cancel_current = true;
	if (worker_thread) {
		threadJoin(worker_thread, 10000000000ULL);
		threadFree(worker_thread);
		worker_thread = NULL;
	}
}

bool enqueue_track(const MusicTrack &track) {
	if (track.video_id.empty()) {
		return false;
	}
	lock.lock();
	if (track_index_by_id.count(track.video_id) || queued_ids.count(track.video_id)) {
		lock.unlock();
		return false;
	}
	bool starting_batch = !active_status.active && download_queue.empty();
	if (starting_batch) {
		reset_batch_tracking_wo_lock();
	}
	download_queue.push_back(track);
	queued_ids.insert(track.video_id);
	batch_total++;
	update_eta_and_batch_progress_wo_lock();
	state_version++;
	var_need_refresh = true;
	lock.unlock();
	return true;
}

int enqueue_collection(const MusicCollection &collection) {
	if (collection.tracks.empty()) {
		return 0;
	}
	int added = 0;
	std::vector<std::string> art_files_to_remove;
	std::string index_json;

	lock.lock();
	bool starting_batch = !active_status.active && download_queue.empty();
	if (starting_batch) {
		reset_batch_tracking_wo_lock();
	}

	DownloadedCollection col;
	col.id = collection.browse_id.empty() ? ("col_" + collection.tracks[0].video_id) : collection.browse_id;
	col.title = collection.title;
	col.subtitle = collection.subtitle;
	col.kind = collection.kind;
	col.cover_video_id = collection.tracks[0].video_id;
	bool is_album = (collection.kind == MusicCollection::Kind::ALBUM);

	for (const auto &tr : collection.tracks) {
		if (tr.video_id.empty()) {
			continue;
		}
		col.track_ids.push_back(tr.video_id);
		auto existing_it = track_index_by_id.find(tr.video_id);
		if (existing_it != track_index_by_id.end()) {
			// Refresh metadata & repair per-track artwork for already-downloaded playlist tracks
			DownloadedTrack &dt = saved_tracks[existing_it->second];
			if (!tr.title.empty()) {
				dt.track.title = tr.title;
			}
			if (!tr.artist.empty()) {
				dt.track.artist = tr.artist;
			}
			if (!tr.album.empty()) {
				dt.track.album = tr.album;
			}
			if (!tr.duration_text.empty()) {
				dt.track.duration_text = tr.duration_text;
			}
			if (!is_album) {
				bool poisoned = (!collection.thumbnail_url.empty() && dt.track.thumbnail_url == collection.thumbnail_url &&
				                 tr.video_id != collection.tracks[0].video_id);
				bool has_better_thumb = (!tr.thumbnail_url.empty() && dt.track.thumbnail_url != tr.thumbnail_url);
				if (poisoned || has_better_thumb) {
					dt.track.thumbnail_url = tr.thumbnail_url;
					art_available_ids.erase(tr.video_id);
					std::string artp = art_path_for(tr.video_id);
					if (!artp.empty()) {
						art_files_to_remove.push_back(artp);
					}
					if (!art_repair_ids.count(tr.video_id)) {
						art_repair_ids.insert(tr.video_id);
						art_repair_queue.push_back(dt.track);
					}
				}
			}
		} else if (!queued_ids.count(tr.video_id)) {
			MusicTrack copy = tr;
			// Only albums share one cover art across all tracks; playlists keep each song's own artwork
			if (is_album && copy.thumbnail_url.empty() && !collection.thumbnail_url.empty()) {
				copy.thumbnail_url = collection.thumbnail_url;
			}
			if (is_album && copy.album.empty()) {
				copy.album = collection.title;
			}
			download_queue.push_back(copy);
			queued_ids.insert(copy.video_id);
			added++;
		}
	}

	// Insert or update saved collection entry
	bool updated = false;
	for (auto &existing : saved_collections) {
		if (existing.id == col.id) {
			existing = col;
			updated = true;
			break;
		}
	}
	if (!updated && !col.track_ids.empty()) {
		saved_collections.insert(saved_collections.begin(), col);
	}
	if (added > 0) {
		batch_total += added;
		update_eta_and_batch_progress_wo_lock();
	}
	index_json = serialize_index_wo_lock();
	state_version++;
	var_need_refresh = true;
	lock.unlock();

	for (const auto &p : art_files_to_remove) {
		remove(p.c_str());
	}
	write_index_to_disk(index_json);
	return added;
}

void cancel_pending() {
	lock.lock();
	download_queue.clear();
	queued_ids.clear();
	cancel_current = true;
	active_status.queued_count = 0;
	reset_batch_tracking_wo_lock();
	state_version++;
	var_need_refresh = true;
	lock.unlock();
}

bool is_downloaded(const std::string &video_id) {
	if (video_id.empty()) {
		return false;
	}
	lock.lock();
	bool res = track_index_by_id.count(video_id) != 0;
	lock.unlock();
	return res;
}

bool is_downloading_or_queued(const std::string &video_id) {
	if (video_id.empty()) {
		return false;
	}
	lock.lock();
	bool res = queued_ids.count(video_id) != 0 || (active_status.active && active_status.video_id == video_id);
	lock.unlock();
	return res;
}

bool get_track(const std::string &video_id, DownloadedTrack &out) {
	lock.lock();
	auto it = track_index_by_id.find(video_id);
	if (it == track_index_by_id.end()) {
		lock.unlock();
		return false;
	}
	out = saved_tracks[it->second];
	lock.unlock();
	return true;
}

std::string get_local_audio_path(const std::string &video_id) {
	if (!is_downloaded(video_id)) {
		return "";
	}
	std::string p = audio_path_for(video_id);
	return Path(p).is_file() ? p : "";
}

static std::string get_local_art_path_wo_lock(const std::string &video_id) {
	if (video_id.empty() || !art_available_ids.count(video_id)) {
		return "";
	}
	return art_path_for(video_id);
}

std::string get_local_art_path(const std::string &video_id) {
	if (video_id.empty()) {
		return "";
	}
	lock.lock();
	std::string p = get_local_art_path_wo_lock(video_id);
	lock.unlock();
	return p;
}

std::vector<DownloadedTrack> get_tracks() {
	lock.lock();
	auto copy = saved_tracks;
	lock.unlock();
	return copy;
}

std::vector<DownloadedCollection> get_collections() {
	lock.lock();
	auto copy = saved_collections;
	lock.unlock();
	return copy;
}

bool build_offline_collection(const std::string &collection_id, MusicCollection &out) {
	lock.lock();
	const DownloadedCollection *found = NULL;
	for (const auto &c : saved_collections) {
		if (c.id == collection_id) {
			found = &c;
			break;
		}
	}
	if (!found) {
		lock.unlock();
		return false;
	}
	out = MusicCollection();
	out.browse_id = std::string(MUSIC_OFFLINE_PREFIX) + found->id;
	out.title = found->title;
	out.subtitle = found->subtitle;
	out.kind = found->kind;
	out.thumbnail_url = get_local_art_path_wo_lock(found->cover_video_id);
	for (const auto &tid : found->track_ids) {
		auto it = track_index_by_id.find(tid);
		if (it != track_index_by_id.end()) {
			MusicTrack tr = saved_tracks[it->second].track;
			std::string art = get_local_art_path_wo_lock(tid);
			if (!art.empty()) {
				tr.thumbnail_url = art;
			}
			out.tracks.push_back(tr);
		}
	}
	lock.unlock();
	return true;
}

u64 get_total_bytes() {
	lock.lock();
	u64 total = 0;
	for (const auto &dt : saved_tracks) {
		total += dt.file_size;
	}
	lock.unlock();
	return total;
}

int get_track_count() {
	lock.lock();
	int n = (int)saved_tracks.size();
	lock.unlock();
	return n;
}

ActiveDownloadStatus get_active_status() {
	lock.lock();
	auto copy = active_status;
	lock.unlock();
	return copy;
}

int get_version() {
	lock.lock();
	int v = state_version;
	lock.unlock();
	return v;
}

void delete_track(const std::string &video_id) {
	if (video_id.empty()) {
		return;
	}
	std::string apath = audio_path_for(video_id);
	std::string artp = art_path_for(video_id);
	std::string index_json;
	lock.lock();
	auto it = track_index_by_id.find(video_id);
	if (it != track_index_by_id.end()) {
		saved_tracks.erase(saved_tracks.begin() + it->second);
		rebuild_index_map_wo_lock();
	}
	art_available_ids.erase(video_id);
	index_json = serialize_index_wo_lock();
	state_version++;
	var_need_refresh = true;
	lock.unlock();

	if (!apath.empty()) {
		remove(apath.c_str());
	}
	if (!artp.empty()) {
		remove(artp.c_str());
	}
	write_index_to_disk(index_json);
}

void delete_collection(const std::string &collection_id, bool delete_tracks_too) {
	std::vector<std::string> files_to_remove;
	std::string index_json;
	lock.lock();
	std::vector<std::string> tids;
	for (auto it = saved_collections.begin(); it != saved_collections.end(); ++it) {
		if (it->id == collection_id) {
			tids = it->track_ids;
			saved_collections.erase(it);
			break;
		}
	}
	if (delete_tracks_too) {
		for (const auto &tid : tids) {
			auto idx = track_index_by_id.find(tid);
			if (idx != track_index_by_id.end()) {
				saved_tracks.erase(saved_tracks.begin() + idx->second);
				rebuild_index_map_wo_lock();
			}
			art_available_ids.erase(tid);
			std::string apath = audio_path_for(tid);
			std::string artp = art_path_for(tid);
			if (!apath.empty()) {
				files_to_remove.push_back(apath);
			}
			if (!artp.empty()) {
				files_to_remove.push_back(artp);
			}
		}
	}
	index_json = serialize_index_wo_lock();
	state_version++;
	var_need_refresh = true;
	lock.unlock();

	for (const auto &p : files_to_remove) {
		remove(p.c_str());
	}
	write_index_to_disk(index_json);
}

void delete_all() {
	cancel_pending();
	std::vector<std::string> files_to_remove;
	std::string index_json;
	lock.lock();
	for (const auto &dt : saved_tracks) {
		std::string apath = audio_path_for(dt.track.video_id);
		std::string artp = art_path_for(dt.track.video_id);
		if (!apath.empty()) {
			files_to_remove.push_back(apath);
		}
		if (!artp.empty()) {
			files_to_remove.push_back(artp);
		}
	}
	saved_tracks.clear();
	saved_collections.clear();
	track_index_by_id.clear();
	art_available_ids.clear();
	art_repair_queue.clear();
	art_repair_ids.clear();
	index_json = serialize_index_wo_lock();
	state_version++;
	var_need_refresh = true;
	lock.unlock();

	for (const auto &p : files_to_remove) {
		remove(p.c_str());
	}
	write_index_to_disk(index_json);
}

std::string format_bytes(u64 bytes) {
	char buf[32];
	if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
		snprintf(buf, sizeof(buf), "%.2f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
	} else if (bytes >= 1024ULL * 1024ULL) {
		snprintf(buf, sizeof(buf), "%.1f MB", (double)bytes / (1024.0 * 1024.0));
	} else if (bytes >= 1024ULL) {
		snprintf(buf, sizeof(buf), "%.0f KB", (double)bytes / 1024.0);
	} else {
		snprintf(buf, sizeof(buf), "%llu B", (unsigned long long)bytes);
	}
	return std::string(buf);
}

std::string format_eta(int seconds) {
	if (seconds < 0) {
		return "";
	}
	if (seconds < 60) {
		return "~" + std::to_string(std::max(1, seconds)) + "s";
	}
	int mins = seconds / 60;
	int secs = seconds % 60;
	if (mins < 60) {
		if (secs == 0) {
			return "~" + std::to_string(mins) + "m";
		}
		return "~" + std::to_string(mins) + "m " + std::to_string(secs) + "s";
	}
	int hours = mins / 60;
	mins %= 60;
	if (mins == 0) {
		return "~" + std::to_string(hours) + "h";
	}
	return "~" + std::to_string(hours) + "h " + std::to_string(mins) + "m";
}

} // namespace Downloads
