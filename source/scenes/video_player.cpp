#include "headers.hpp"
#include <vector>
#include <numeric>
#include <math.h>
#include <set>

#include "scenes/video_player.hpp"
#include "ui/overlay.hpp"
#include "ui/ui.hpp"
#include "youtube_parser/parser.hpp"
#include "network_decoder/network_io.hpp"
#include "network_decoder/network_decoder_multiple.hpp"
#include "network_decoder/thumbnail_loader.hpp"
#include "util/async_task.hpp"
#include "util/misc_tasks.hpp"
#include "util/util.hpp"
#include "music/music_parser.hpp"
#include "music/queue.hpp"
#include "music/downloads.hpp"
#include "data_io/history.hpp"
#include "oauth/oauth.hpp"

#define TAB_SELECTOR_HEIGHT 22
#define EQUALIZER_POPUP_WIDTH 280
#define EQUALIZER_POPUP_HEIGHT 240

#define MAX_THUMBNAIL_LOAD_REQUEST 12
#define MAX_RETRY_CNT 2           // 3 trials as a total
#define VIDEO_INFO_CACHE_MAX 30   // stream urls expire anyway, so don't keep too many
#define MAX_CONSECUTIVE_SKIPS 10  // stop auto-skipping unplayable tracks after this many in a row
#define MAX_TRUNCATED_RELOADS 3   // per track
#define ALBUM_ART_SIZE 226        // requested album art resolution
#define QUEUE_ITEM_HEIGHT 44
#define NOTICE_DURATION_MS 3000

#define TAB_CONTROLS 0
#define TAB_LYRICS 1
#define TAB_QUEUE 2
#define TAB_AUDIO 3

namespace VideoPlayer {
bool vid_thread_run = false;
bool vid_already_init = false;
bool vid_thread_suspend = true;
volatile bool vid_play_request = false;
volatile bool vid_seek_request = false;
volatile bool vid_change_video_request = false;
volatile bool vid_pausing = false;
volatile bool vid_pausing_seek = false;
volatile bool eof_reached = false;
volatile bool video_skip_drawing = false; // for performance reason, enabled when opening keyboard
volatile double seek_at_init_request = -1;
bool playing_offline = false;
int vid_sample_rate = 0;
double vid_duration = 0;
double vid_current_pos = 0;
volatile double vid_seek_pos = 0;
std::string vid_audio_format = "n/a";
std::string cur_playing_url = "";
Thread vid_decode_thread, vid_position_thread;

constexpr int CONTENT_Y_HIGH = 240 - TAB_SELECTOR_HEIGHT;

Thread stream_downloader_thread;
NetworkStreamDownloader stream_downloader;

Thread livestream_initer_thread;
NetworkMultipleDecoder network_decoder;
Mutex network_decoder_critical_lock; // locked when seeking or deiniting

Mutex small_resource_lock; // locking basically all std::vector, std::string, etc
YouTubeVideoDetail playing_video_info;
std::map<std::string, YouTubeVideoDetail> video_info_cache;
int video_retry_left = 0;
int consecutive_skips = 0;
// reloads of a stream that ended before the track's duration (see the EOF handling in decode_thread)
std::string truncated_reload_url;
int truncated_reload_count = 0;

// album art of the current track & dynamic theme sync
std::string album_art_url;
int album_art_handle = -1;
int theme_applied_art_handle = -1;
bool theme_has_track = false;
float wave_phase = 0.0f;
float wave_amp_scale = 0.0f;
u64 last_wave_ms = 0;
float play_fab_radius = 26.0f;

// Real-time circular audio visualizer (128-pt radix-2 FFT, beat-synced via timestamped ring buffer)
constexpr int VIZ_FFT_N = 128;
constexpr int VIZ_BANDS = 18;
constexpr int VIZ_RING_SIZE = 96;
struct VizFrame {
	double pos = -1.0;
	float bands[VIZ_BANDS] = {};
	float bass = 0.0f;
};
Mutex viz_lock;
VizFrame viz_ring[VIZ_RING_SIZE];
int viz_ring_write = 0;
float viz_smooth[VIZ_BANDS] = {};
float viz_bass_smooth = 0.0f;
float viz_agc_peak = 0.35f;
float viz_max_level = 0.0f;

static bool viz_luts_ready = false;
static float viz_hann[VIZ_FFT_N];
static int viz_bitrev[VIZ_FFT_N];
static float viz_tw_cos[VIZ_FFT_N / 2];
static float viz_tw_sin[VIZ_FFT_N / 2];
static int viz_band_lo[VIZ_BANDS];
static int viz_band_hi[VIZ_BANDS];

static void viz_init_luts() {
	if (viz_luts_ready) {
		return;
	}
	constexpr float PI_F = 3.14159265358979323846f;
	for (int i = 0; i < VIZ_FFT_N; i++) {
		viz_hann[i] = 0.5f * (1.0f - std::cos(2.0f * PI_F * (float)i / (float)(VIZ_FFT_N - 1)));
		int x = i, r = 0;
		for (int b = 0; b < 7; b++) {
			r = (r << 1) | (x & 1);
			x >>= 1;
		}
		viz_bitrev[i] = r;
	}
	for (int i = 0; i < VIZ_FFT_N / 2; i++) {
		float ang = -2.0f * PI_F * (float)i / (float)VIZ_FFT_N;
		viz_tw_cos[i] = std::cos(ang);
		viz_tw_sin[i] = std::sin(ang);
	}
	// Logarithmically spaced bin edges spanning FFT bins 1..63
	static const int edges[VIZ_BANDS + 1] = {1, 2, 3, 4, 5, 6, 8, 10, 12, 15, 18, 22, 26, 31, 37, 44, 51, 58, 64};
	for (int b = 0; b < VIZ_BANDS; b++) {
		viz_band_lo[b] = edges[b];
		viz_band_hi[b] = edges[b + 1];
	}
	viz_luts_ready = true;
}

static void viz_reset() {
	viz_lock.lock();
	for (int i = 0; i < VIZ_RING_SIZE; i++) {
		viz_ring[i].pos = -1.0;
	}
	viz_ring_write = 0;
	viz_lock.unlock();
}

static void viz_push_pcm(const int16_t *pcm, int total_frames, int ch, int sample_rate, double pos) {
	if (!var_circle_visualizer || !pcm || total_frames <= 0 || ch <= 0 || sample_rate <= 0) {
		return;
	}
	viz_init_luts();
	int step = (sample_rate >= 36000) ? 2 : 1;
	int needed = VIZ_FFT_N * step;
	int slices = (total_frames >= needed * 2) ? 2 : 1;

	float re[VIZ_FFT_N];
	float im[VIZ_FFT_N];

	for (int s = 0; s < slices; s++) {
		int start_frame = (slices == 2) ? (s * (total_frames / 2)) : 0;
		for (int i = 0; i < VIZ_FFT_N; i++) {
			int fi = start_frame + i * step;
			float sample = 0.0f;
			if (fi < total_frames) {
				int base = fi * ch;
				if (ch == 1) {
					sample = (float)pcm[base] * (1.0f / 32768.0f);
				} else {
					sample = ((float)pcm[base] + (float)pcm[base + 1]) * (0.5f / 32768.0f);
				}
			}
			int rev = viz_bitrev[i];
			re[rev] = sample * viz_hann[i];
			im[rev] = 0.0f;
		}
		// In-place radix-2 Cooley-Tukey FFT (7 stages for N=128)
		for (int len = 2; len <= VIZ_FFT_N; len <<= 1) {
			int half = len >> 1;
			int tw_step = VIZ_FFT_N / len;
			for (int i = 0; i < VIZ_FFT_N; i += len) {
				int tw = 0;
				for (int j = 0; j < half; j++) {
					float wr = viz_tw_cos[tw];
					float wi = viz_tw_sin[tw];
					tw += tw_step;
					int u = i + j;
					int v = u + half;
					float tr = wr * re[v] - wi * im[v];
					float ti = wr * im[v] + wi * re[v];
					re[v] = re[u] - tr;
					im[v] = im[u] - ti;
					re[u] += tr;
					im[u] += ti;
				}
			}
		}

		VizFrame vf;
		vf.pos = pos + (double)start_frame / (double)sample_rate;
		float bass_acc = 0.0f;
		for (int b = 0; b < VIZ_BANDS; b++) {
			float sum_sq = 0.0f;
			int cnt = 0;
			for (int k = viz_band_lo[b]; k < viz_band_hi[b]; k++) {
				sum_sq += re[k] * re[k] + im[k] * im[k];
				cnt++;
			}
			float rms = (cnt > 0) ? std::sqrt(sum_sq / (float)cnt) / (float)(VIZ_FFT_N * 0.25f) : 0.0f;
			// Gentle treble tilt so vocals and hi-hats pop alongside deep bass
			float tilted = rms * (1.0f + 0.07f * (float)b);
			float compressed = std::log1pf(tilted * 8.0f);
			vf.bands[b] = compressed;
			if (b < 3) {
				bass_acc += compressed;
			}
		}
		vf.bass = bass_acc / 3.0f;

		viz_lock.lock();
		viz_ring[viz_ring_write] = vf;
		viz_ring_write = (viz_ring_write + 1) % VIZ_RING_SIZE;
		viz_lock.unlock();
	}
}

// short messages (SponsorBlock skips, skipped tracks...) shown above the playing bar; set from any thread
Mutex notice_lock;
std::string notice_text;
u64 notice_until = 0;

TabView *main_view = NULL;
VerticalListView *controls_tab_view = NULL;
ScrollView *queue_tab_view = NULL;
VerticalListView *queue_list_view = NULL;
TextView *queue_header_view = NULL;
int queue_view_version = -1;
int queue_clicked_position = -1;
int queue_remove_position = -1;
ScrollView *lyrics_tab_view = NULL;
TextView *lyrics_text_view = NULL;
// lyrics are loaded when the lyrics tab is open; these are protected by `small_resource_lock`
std::string lyrics_requested_id; // track whose lyrics are loaded or being loaded
MusicLyrics lyrics_result;
bool lyrics_loading = false;
int lyrics_version = 0;
int lyrics_view_version = -1;
bool lyrics_dimmed = false; // a status message (loading, not available...) instead of lyrics is shown
// like status of the current track (signed in only); protected by `small_resource_lock`
enum class LikeState { UNKNOWN, LOADING, LIKED, NOT_LIKED };
std::string like_video_id; // track `like_state` is for
volatile LikeState like_state = LikeState::UNKNOWN;
bool like_request_value = false; // pending like/unlike sent by send_like
std::string like_request_video_id;
// "add to playlist" popup; data protected by `small_resource_lock`, views UI thread only
OverlayView *playlist_popup_view = NULL;
ScrollView *playlist_options_view = NULL;
std::string playlist_options_video_id;
std::vector<MusicPlaylistOption> playlist_options;
bool playlist_options_loading = false;
std::string playlist_options_error;
int playlist_options_version = 0;
int playlist_options_view_version = -1;
int clicked_playlist_option = -1;   // UI thread
bool new_playlist_requested = false; // UI thread
std::string new_playlist_title;
ScrollView *audio_tab_view = NULL;
CustomView *download_progress_view = NULL;
OverlayView *equalizer_popup_view = NULL;
}; // namespace VideoPlayer
using namespace VideoPlayer;

static const char *volatile network_waiting_status = NULL;
const char *get_network_waiting_status() {
	if (network_waiting_status) {
		return network_waiting_status;
	}
	return network_decoder.get_network_waiting_status();
}

// FourthTube suspended decoding on Old 3DS while the HOME menu is open (needed for video). Not needed for audio;
// the system itself stops application audio while the HOME menu is open anyway.
void video_set_should_suspend_decoding(bool should_suspend) { (void)should_suspend; }

static void load_video_page(void *);
static void load_radio(void *);
static void load_lyrics(void *);
static void load_like_status(void *);
static void send_like(void *);
static void load_playlist_options(void *);
static void toggle_playlist_option(void *);
static void create_playlist(void *);
static void decode_thread(void *arg);
static void position_thread(void *arg);
static void send_seek_request_wo_lock(double pos);
static void send_seek_request(double pos);

void music_player_show_notice(const std::string &text) {
	notice_lock.lock();
	notice_text = text;
	notice_until = osGetTime() + NOTICE_DURATION_MS;
	notice_lock.unlock();
	var_need_refresh = true;
}

static std::string repeat_mode_label(MusicQueue::RepeatMode mode) {
	return mode == MusicQueue::RepeatMode::ALL   ? LOCALIZED(REPEAT_ALL)
	       : mode == MusicQueue::RepeatMode::ONE ? LOCALIZED(REPEAT_ONE)
	                                             : LOCALIZED(REPEAT_OFF);
}

// should be called while `small_resource_lock` is locked
static void update_album_art_wo_lock(const MusicTrack &track) {
	std::string url = Downloads::get_local_art_path(track.video_id);
	if (url.empty()) {
		if (!track.thumbnail_url.empty()) {
			url = (track.thumbnail_url[0] == '/') ? track.thumbnail_url
			                                      : music_thumbnail_url(track.thumbnail_url, ALBUM_ART_SIZE);
		} else if (!track.video_id.empty()) {
			url = music_video_thumbnail_url(track.video_id);
		}
	}
	if (url == album_art_url) {
		return;
	}
	if (album_art_handle != -1) {
		thumbnail_cancel_request(album_art_handle);
	}
	album_art_url = url;
	theme_applied_art_handle = -1;
	album_art_handle = url.empty() ? -1
	                                : thumbnail_request(url, SceneType::VIDEO_PLAYER, PRIORITY_FOREGROUND * 2,
	                                                    ThumbnailType::ALBUM_ART);
}

// starts loading and playing MusicQueue's current track
// should be called while `small_resource_lock` is locked
static void play_current_track_wo_lock(bool force_load) {
	MusicTrack track = MusicQueue::get_current();
	if (track.video_id.empty()) {
		return;
	}
	std::string url = youtube_get_video_url_by_id(track.video_id);
	remove_all_async_tasks_with_type(load_video_page);
	if (force_load) {
		video_info_cache.erase(url);
	}
	vid_play_request = false; // stops the current track, if any
	cur_playing_url = url;
	video_retry_left = MAX_RETRY_CNT;
	update_album_art_wo_lock(track);

	// Prefer downloaded local audio on SD card for instant, zero-Wi-Fi playback!
	std::string local_audio = Downloads::get_local_audio_path(track.video_id);
	if (!local_audio.empty()) {
		playing_offline = true;
		YouTubeVideoDetail info;
		info.id = track.video_id;
		info.title = track.title;
		info.author.name = track.artist;
		info.audio_stream_url = local_audio;
		info.playability_status = "OK";
		info.is_livestream = false;
		playing_video_info = info;
		vid_change_video_request = true;
		if (network_decoder.ready) {
			network_decoder.interrupt = true;
		}
		if (var_history_enabled && !track.title.empty()) {
			HistoryVideo hv;
			hv.id = track.video_id;
			hv.title = track.title;
			hv.author_name = track.artist;
			hv.length_text = track.duration_text;
			hv.my_view_count = 1;
			hv.last_watch_time = time(NULL);
			add_watched_video(hv);
			misc_tasks_request(TASK_SAVE_HISTORY);
		}
		var_need_refresh = true;
		return;
	}

	playing_offline = false;
	queue_async_task(load_video_page, NULL);
	var_need_refresh = true;
}

void music_player_play_queue() {
	small_resource_lock.lock();
	consecutive_skips = 0;
	play_current_track_wo_lock(false);
	small_resource_lock.unlock();
}

void music_player_next() {
	small_resource_lock.lock();
	consecutive_skips = 0;
	if (MusicQueue::next(false)) {
		play_current_track_wo_lock(false);
	} else if (var_autoplay_level != 0 && MusicQueue::has_current()) {
		if (!is_async_task_running(load_radio)) {
			queue_async_task(load_radio, (void *)1);
		}
	}
	small_resource_lock.unlock();
}

void music_player_prev() {
	small_resource_lock.lock();
	consecutive_skips = 0;
	if (network_decoder.ready && vid_current_pos > 3) {
		send_seek_request_wo_lock(0); // like most players : restart the track first
	} else if (MusicQueue::prev()) {
		play_current_track_wo_lock(false);
	} else if (network_decoder.ready) {
		send_seek_request_wo_lock(0);
	}
	small_resource_lock.unlock();
}

static void toggle_pause() {
	small_resource_lock.lock();
	if (vid_play_request) {
		if (vid_pausing) {
			vid_pausing = false;
			if (eof_reached) {
				send_seek_request_wo_lock(0);
			}
			if (!vid_pausing_seek) {
				Util_speaker_resume(0);
			}
		} else {
			vid_pausing = true;
			if (!vid_pausing_seek) {
				Util_speaker_pause(0);
			}
		}
	} else if (MusicQueue::has_current() && !is_async_task_running(load_video_page)) {
		network_waiting_status = NULL;
		play_current_track_wo_lock(false);
	}
	var_need_refresh = true;
	small_resource_lock.unlock();
}

/* ------------------------------------------------------------------------------------------------------------------ */
// views

namespace {
// a touchable Material 3 Expressive pill button
TextView *make_button(std::function<std::string()> text, double width, double height,
                      std::function<bool()> is_highlighted, std::function<void()> on_press, bool tertiary = false) {
	TextView *res = (new TextView(0, 0, width, height))
	                    ->set_text(text)
	                    ->set_x_alignment(TextView::XAlign::CENTER)
	                    ->set_font_size(0.46, DEFAULT_FONT_INTERVAL)
	                    ->set_text_offset(0, -1);
	res->set_corner_radius((float)height * 0.5f);
	res->set_get_background_color([is_highlighted, tertiary](const View &view) -> u32 {
		const auto &t = Theme::current();
		bool active = is_highlighted && is_highlighted();
		u32 base = active ? (tertiary ? t.tertiary_container : t.primary_container) : t.surface_container_high;
		u32 pressed = active ? (tertiary ? t.tertiary : t.primary) : t.secondary_container;
		return Theme::blend(base, pressed, (float)view.touch_darkness * 0.45f);
	});
	res->set_get_text_color([is_highlighted, tertiary]() -> u32 {
		const auto &t = Theme::current();
		bool active = is_highlighted && is_highlighted();
		return active ? (tertiary ? t.on_tertiary_container : t.on_primary_container) : t.on_surface;
	});
	res->set_on_view_released([on_press](View &) { on_press(); });
	return res;
}

// transport buttons : previous, morphing play/pause FAB, next
constexpr int TRANSPORT_HEIGHT = 58;
constexpr float TRANSPORT_X[3] = {80, 160, 240};
constexpr float PLAY_HALF = 25;
constexpr float SIDE_RADIUS = 19;
int transport_pressed = -1;

void draw_prev_icon(float cx, float cy, u32 color) {
	Draw_pill(cx - 9, cy - 8, 3, 16, color);
	C2D_DrawTriangle(cx + 8, cy - 8, color, cx + 8, cy + 8, color, cx - 5, cy, color, 0);
}
void draw_next_icon(float cx, float cy, u32 color) {
	Draw_pill(cx + 6, cy - 8, 3, 16, color);
	C2D_DrawTriangle(cx - 8, cy - 8, color, cx - 8, cy + 8, color, cx + 5, cy, color, 0);
}
void draw_play_pause_icon(float cx, float cy, bool playing, u32 color) {
	if (playing) {
		Draw_pill(cx - 8, cy - 10, 6, 20, color);
		Draw_pill(cx + 2, cy - 10, 6, 20, color);
	} else {
		C2D_DrawTriangle(cx - 5, cy - 11, color, cx - 5, cy + 11, color, cx + 11, cy, color, 0);
	}
}

CustomView *make_transport_view() {
	return (new CustomView(0, 0, 320, TRANSPORT_HEIGHT))
	    ->set_draw([](const CustomView &view) {
		    const auto &t = Theme::current();
		    float cy = (float)view.y0 + TRANSPORT_HEIGHT * 0.5f;
		    bool playing = vid_play_request && !vid_pausing && !eof_reached;

		    // Signature Material 3 Expressive shape morph: pill-circle when paused <-> expressive squircle when playing!
		    float target_r = playing ? 15.0f : PLAY_HALF;
		    if (std::fabs(play_fab_radius - target_r) > 0.3f) {
			    play_fab_radius += (target_r - play_fab_radius) * 0.25f;
			    var_need_refresh = true;
		    } else {
			    play_fab_radius = target_r;
		    }

		    // Side tonal buttons (Prev / Next)
		    for (int i : {0, 2}) {
			    float r = SIDE_RADIUS + (transport_pressed == i ? 2.0f : 0.0f);
			    u32 bg = (transport_pressed == i) ? t.primary_container : t.secondary_container;
			    u32 fg = (transport_pressed == i) ? t.on_primary_container : t.on_secondary_container;
			    C2D_DrawCircleSolid(TRANSPORT_X[i], cy, 0, r, bg);
			    if (i == 0) {
				    draw_prev_icon(TRANSPORT_X[i], cy, fg);
			    } else {
				    draw_next_icon(TRANSPORT_X[i], cy, fg);
			    }
		    }

		    // Center Expressive Morphing Play/Pause FAB
		    float half = PLAY_HALF + (transport_pressed == 1 ? 2.0f : 0.0f);
		    u32 fab_bg = (transport_pressed == 1) ? Theme::blend(t.primary, t.primary_container, 0.3f) : t.primary;
		    Draw_rounded_rect(TRANSPORT_X[1] - half, cy - half, half * 2.0f, half * 2.0f,
		                      std::min(half, play_fab_radius), fab_bg);
		    draw_play_pause_icon(TRANSPORT_X[1], cy, playing, t.on_primary);
	    })
	    ->set_update([](CustomView &view, Hid_info key) {
		    float cy = (float)view.y0 + TRANSPORT_HEIGHT * 0.5f;
		    auto button_at = [&](int x, int y) {
			    for (int i = 0; i < 3; i++) {
				    float r = i == 1 ? PLAY_HALF : SIDE_RADIUS;
				    if (std::hypot(x - TRANSPORT_X[i], y - cy) <= r + 4) {
					    return i;
				    }
			    }
			    return -1;
		    };
		    if (key.p_touch) {
			    transport_pressed = button_at(key.touch_x, key.touch_y);
			    var_need_refresh = true;
		    } else if (transport_pressed != -1 && !key.h_touch) {
			    int pressed = transport_pressed;
			    transport_pressed = -1;
			    if (pressed == 0) {
				    music_player_prev();
			    } else if (pressed == 1) {
				    toggle_pause();
			    } else {
				    music_player_next();
			    }
			    var_need_refresh = true;
		    } else if (transport_pressed != -1 && button_at(key.touch_x, key.touch_y) != transport_pressed) {
			    transport_pressed = -1; // dragged away : cancel
			    var_need_refresh = true;
		    }
	    });
}

// Interactive Material 3 Expressive scrubber positioned directly below Prev / Play-Pause / Next
constexpr int SCRUBBER_HEIGHT = 36;
constexpr float SCRUBBER_X0 = 16.0f;
constexpr float SCRUBBER_X1 = 304.0f;
bool scrubber_grabbed = false;
double scrubber_grab_pos = 0.0;
int scrubber_last_touch_x = -1;

CustomView *make_scrubber_view() {
	return (new CustomView(0, 0, 320, SCRUBBER_HEIGHT))
	    ->set_draw([](const CustomView &view) {
		    const auto &t = Theme::current();
		    double display_pos = scrubber_grabbed ? scrubber_grab_pos : vid_current_pos;
		    double progress =
		        network_decoder.ready && vid_duration > 0 ? network_decoder.get_bar_pos_from_timestamp(display_pos) : 0.0;
		    progress = std::max(0.0, std::min(1.0, progress));

		    float bar_y = (float)view.y0 + 9.0f;
		    bool wavy = !scrubber_grabbed && wave_amp_scale > 0.01f;
		    Draw_expressive_progress_bar(SCRUBBER_X0, bar_y, SCRUBBER_X1 - SCRUBBER_X0, 4.5f, (float)progress, t.primary,
		                                 t.surface_container_highest, t.primary, wavy, wave_phase, scrubber_grabbed,
		                                 wave_amp_scale);

		    Draw(Util_convert_seconds_to_time(display_pos), SCRUBBER_X0, bar_y + 10.0f, 0.42f, 0.42f,
		         scrubber_grabbed ? t.primary : t.on_surface_variant);
		    Draw_right(Util_convert_seconds_to_time(vid_duration), SCRUBBER_X1, bar_y + 10.0f, 0.42f, 0.42f,
		               t.on_surface_variant);
	    })
	    ->set_update([](CustomView &view, Hid_info key) {
		    float bar_y = (float)view.y0 + 11.0f;
		    if (!scrubber_grabbed && network_decoder.ready && key.p_touch && key.touch_x >= SCRUBBER_X0 - 8 &&
		        key.touch_x <= SCRUBBER_X1 + 8 && key.touch_y >= bar_y - 12 && key.touch_y <= bar_y + 16) {
			    scrubber_grabbed = true;
			    var_need_refresh = true;
		    }
		    if (scrubber_grabbed) {
			    int tx = (key.touch_x != -1) ? key.touch_x : scrubber_last_touch_x;
			    double ratio = std::max(0.0, std::min(1.0, (double)(tx - SCRUBBER_X0) / (double)(SCRUBBER_X1 - SCRUBBER_X0)));
			    scrubber_grab_pos = network_decoder.get_timestamp_from_bar_pos(ratio);
			    var_need_refresh = true;
		    }
		    if (scrubber_grabbed && key.touch_x == -1) {
			    if (network_decoder.ready) {
				    send_seek_request(scrubber_grab_pos);
			    }
			    scrubber_grabbed = false;
			    var_need_refresh = true;
		    }
		    small_resource_lock.lock();
		    if (!vid_pausing_seek && scrubber_grabbed && !vid_pausing) {
			    Util_speaker_pause(0);
		    }
		    if (vid_pausing_seek && !scrubber_grabbed && !vid_pausing) {
			    Util_speaker_resume(0);
		    }
		    vid_pausing_seek = scrubber_grabbed;
		    small_resource_lock.unlock();
		    scrubber_last_touch_x = key.touch_x;
	    });
}

void open_playlist_popup();
void on_like_pressed();

// title + artist, with "add to playlist" (left) and like (right) tonal circular icon buttons
constexpr int TITLE_ROW_HEIGHT = 38;
constexpr int TITLE_ICON_WIDTH = 40;
int title_icon_pressed = -1; // 0 : add to playlist, 1 : like

void draw_add_to_playlist_icon(float x, float y, u32 color) { // three lines and a plus, 18x14
	Draw_pill(x, y, 12, 2, color);
	Draw_pill(x, y + 5, 12, 2, color);
	Draw_pill(x, y + 10, 7, 2, color);
	Draw_pill(x + 13, y + 6, 2, 8, color);
	Draw_pill(x + 10, y + 9, 8, 2, color);
}

CustomView *make_title_view() {
	return (new CustomView(0, 0, 320, TITLE_ROW_HEIGHT))
	    ->set_draw([](const CustomView &view) {
		    const auto &t = Theme::current();
		    MusicTrack track = MusicQueue::get_current();
		    if (track.video_id.empty()) {
			    Draw_x_centered(LOCALIZED(NOTHING_PLAYING), 0, 320, view.y0 + 11, 0.5, 0.5, t.on_surface_variant);
			    return;
		    }
		    constexpr int TEXT_WIDTH = 320 - TITLE_ICON_WIDTH * 2 - SMALL_MARGIN * 2;
		    auto title =
		        truncate_str(track.title.empty() ? LOCALIZED(LOADING) : track.title, TEXT_WIDTH, 1, 0.55, 0.55);
		    auto artist = truncate_str(track.artist, TEXT_WIDTH, 1, 0.45, 0.45);
		    Draw_x_centered(title.size() ? title[0] : "", TITLE_ICON_WIDTH, 320 - TITLE_ICON_WIDTH, view.y0 + 5, 0.55,
		                    0.55, t.on_surface);
		    Draw_x_centered(artist.size() ? artist[0] : "", TITLE_ICON_WIDTH, 320 - TITLE_ICON_WIDTH, view.y0 + 22,
		                    0.45, 0.45, t.on_surface_variant);

		    float cy = (float)view.y0 + TITLE_ROW_HEIGHT * 0.5f;
		    // Left button: Add to playlist
		    C2D_DrawCircleSolid(TITLE_ICON_WIDTH * 0.5f, cy, 0, 14.0f,
		                        title_icon_pressed == 0 ? t.secondary_container : t.surface_container_high);
		    u32 icon_color = OAuth::is_authenticated() ? t.on_surface : t.outline;
		    draw_add_to_playlist_icon(TITLE_ICON_WIDTH * 0.5f - 9, cy - 7, icon_color);

		    // Right button: Like
		    bool liked = like_state == LikeState::LIKED;
		    u32 like_bg = liked ? t.primary_container
		                        : (title_icon_pressed == 1 ? t.secondary_container : t.surface_container_high);
		    C2D_DrawCircleSolid(320 - TITLE_ICON_WIDTH * 0.5f, cy, 0, 14.0f, like_bg);
		    Draw_x_centered("♥", 320 - TITLE_ICON_WIDTH, 320, view.y0 + 7, 0.78, 0.78,
		                    liked ? t.primary : icon_color);
	    })
	    ->set_update([](CustomView &view, Hid_info key) {
		    auto icon_at = [&](int x, int y) {
			    if (y < view.y0 || y >= view.y0 + TITLE_ROW_HEIGHT || MusicQueue::get_current().video_id.empty()) {
				    return -1;
			    }
			    return x < TITLE_ICON_WIDTH ? 0 : x >= 320 - TITLE_ICON_WIDTH ? 1 : -1;
		    };
		    if (key.p_touch) {
			    title_icon_pressed = icon_at(key.touch_x, key.touch_y);
			    var_need_refresh = true;
		    } else if (title_icon_pressed != -1 && !key.h_touch) {
			    int pressed = title_icon_pressed;
			    title_icon_pressed = -1;
			    if (pressed == 0) {
				    open_playlist_popup();
			    } else {
				    on_like_pressed();
			    }
			    var_need_refresh = true;
		    } else if (title_icon_pressed != -1 && icon_at(key.touch_x, key.touch_y) != title_icon_pressed) {
			    title_icon_pressed = -1; // dragged away : cancel
			    var_need_refresh = true;
		    }
	    });
}

// rebuilds the queue list if the queue changed; UI thread only
void update_queue_views() {
	if (!main_view || main_view->selected_tab != TAB_QUEUE) {
		return;
	}
	int q_ver = MusicQueue::get_version();
	int version = q_ver + Downloads::get_version() * 10000;
	if (version == queue_view_version) {
		return;
	}
	static int last_q_ver = -1;
	bool queue_changed = (q_ver != last_q_ver);
	last_q_ver = q_ver;
	queue_view_version = version;
	auto tracks = MusicQueue::get_play_order();
	int current = MusicQueue::get_current_position();

	std::vector<View *> views;
	for (size_t i = 0; i < tracks.size(); i++) {
		const auto &track = tracks[i];
		std::string local_art = Downloads::get_local_art_path(track.video_id);
		std::string thumbnail = !local_art.empty()
		                            ? local_art
		                            : (track.thumbnail_url.empty() ? music_video_thumbnail_url(track.video_id)
		                                                           : (track.thumbnail_url[0] == '/'
		                                                                  ? track.thumbnail_url
		                                                                  : music_thumbnail_url(track.thumbnail_url, 120)));
		SuccinctVideoView *cur_view = (new SuccinctVideoView(0, 0, 320, QUEUE_ITEM_HEIGHT))
		                                  ->set_square_thumbnail(true)
		                                  ->set_title_lines(truncate_str(
		                                      track.title.empty() ? LOCALIZED(LOADING) : track.title,
		                                      320 - QUEUE_ITEM_HEIGHT - 20, 1, 0.5, 0.5))
		                                  ->set_auxiliary_lines({track.artist})
		                                  ->set_bottom_right_overlay(track.duration_text)
		                                  ->set_thumbnail_url(thumbnail);
		if (Downloads::is_downloaded(track.video_id)) {
			cur_view->set_badge_text(LOCALIZED(OFFLINE_BADGE), true);
		}
		bool is_current = (int)i == current;
		cur_view->set_get_background_color([is_current](const View &view) -> u32 {
			const auto &t = Theme::current();
			return is_current ? t.primary_container : View::CARD_BACKGROUND(view);
		});
		cur_view->add_on_long_hold(40, [i](View &) { queue_remove_position = i; });
		cur_view->set_on_view_released([i](View &) { queue_clicked_position = i; });
		views.push_back(cur_view);
	}
	queue_list_view->recursive_delete_subviews();
	queue_list_view->views = views;
	queue_header_view->set_text(tracks.empty() ? LOCALIZED(QUEUE_EMPTY)
	                                           : std::to_string(tracks.size()) + " " + LOCALIZED(SONGS_LOWER) + " • " +
	                                                 LOCALIZED(QUEUE_HOLD_TO_REMOVE));
	// keep the current track in view when the queue itself changed (preserve scroll on background download updates)
	if (queue_changed && current >= 0) {
		double target = current * (QUEUE_ITEM_HEIGHT + SMALL_MARGIN) - (CONTENT_Y_HIGH / 2);
		queue_tab_view->set_offset(std::max(0.0, target));
	}
	var_need_refresh = true;
}

// requests the lyrics of the current track while the lyrics tab is open, and rebuilds the lyrics view; UI thread only
void update_lyrics_views() {
	static bool was_open = false;
	bool open = main_view->selected_tab == TAB_LYRICS;
	std::string current_id = MusicQueue::get_current().video_id;

	small_resource_lock.lock();
	if (open && !current_id.empty()) {
		// after an error, retry when the tab is opened again
		bool retry = !was_open && current_id == lyrics_requested_id && !lyrics_loading && lyrics_result.error != "";
		if (current_id != lyrics_requested_id || retry) {
			lyrics_requested_id = current_id;
			lyrics_result = MusicLyrics();
			lyrics_loading = true;
			lyrics_version++;
			remove_all_async_tasks_with_type(load_lyrics);
			queue_async_task(load_lyrics, NULL);
		}
	}
	was_open = open;

	int version = current_id.empty() ? -2 : lyrics_version;
	if (version == lyrics_view_version) {
		small_resource_lock.unlock();
		return;
	}
	lyrics_view_version = version;
	MusicLyrics result = lyrics_result;
	bool loading = lyrics_loading;
	small_resource_lock.unlock();

	constexpr int LYRICS_WIDTH = 320 - SMALL_MARGIN * 4;
	std::vector<std::string> lines;
	lyrics_dimmed = true;
	if (current_id.empty()) {
		lines = {LOCALIZED(NOTHING_PLAYING)};
	} else if (loading) {
		lines = {LOCALIZED(LOADING)};
	} else if (result.error != "") {
		lines = truncate_str(result.error, LYRICS_WIDTH, 5, 0.5, 0.5);
	} else if (!result.available) {
		lines = {result.message != "" ? result.message : LOCALIZED(LYRICS_NOT_AVAILABLE)};
	} else {
		lyrics_dimmed = false;
		for (const auto &line : split_string(result.text, '\n')) {
			if (line.empty()) {
				lines.push_back("");
				continue;
			}
			auto wrapped = truncate_str(line, LYRICS_WIDTH, 10, 0.5, 0.5);
			lines.insert(lines.end(), wrapped.begin(), wrapped.end());
		}
		if (result.source != "") {
			lines.push_back("");
			lines.push_back(result.source);
		}
	}
	lyrics_text_view->set_text_lines(lines);
	lyrics_text_view->set_height(lines.size() * DEFAULT_FONT_INTERVAL + SMALL_MARGIN * 2);
	lyrics_tab_view->reset();
	var_need_refresh = true;
}

void show_sign_in_required() {
	std::string text = LOCALIZED(SIGN_IN_REQUIRED);
	auto pos = text.find("%0");
	if (pos != std::string::npos) {
		text.replace(pos, 2, LOCALIZED(SETTINGS) + " > " + LOCALIZED(SETTINGS_ADVANCED));
	}
	music_player_show_notice(text);
}

// requests the like status of the current track when it changes (signed in only); UI thread only
void update_like_status() {
	if (!OAuth::is_authenticated()) {
		return;
	}
	std::string current_id = MusicQueue::get_current().video_id;
	small_resource_lock.lock();
	if (current_id != like_video_id) {
		like_video_id = current_id;
		like_state = current_id.empty() ? LikeState::UNKNOWN : LikeState::LOADING;
		remove_all_async_tasks_with_type(load_like_status);
		if (!current_id.empty()) {
			queue_async_task(load_like_status, NULL);
		}
		var_need_refresh = true;
	}
	small_resource_lock.unlock();
}

void on_like_pressed() {
	if (!OAuth::is_authenticated()) {
		show_sign_in_required();
		return;
	}
	small_resource_lock.lock();
	if ((like_state == LikeState::LIKED || like_state == LikeState::NOT_LIKED) && !is_async_task_running(send_like)) {
		bool like = like_state == LikeState::NOT_LIKED;
		like_state = like ? LikeState::LIKED : LikeState::NOT_LIKED; // shown right away, reverted if it fails
		like_request_value = like;
		like_request_video_id = like_video_id;
		queue_async_task(send_like, NULL);
	}
	small_resource_lock.unlock();
	var_need_refresh = true;
}

void open_playlist_popup() {
	if (!OAuth::is_authenticated()) {
		show_sign_in_required();
		return;
	}
	std::string current_id = MusicQueue::get_current().video_id;
	if (current_id.empty()) {
		return;
	}
	small_resource_lock.lock();
	playlist_options_video_id = current_id;
	playlist_options.clear();
	playlist_options_error = "";
	playlist_options_loading = true;
	playlist_options_version++;
	remove_all_async_tasks_with_type(load_playlist_options);
	queue_async_task(load_playlist_options, NULL);
	small_resource_lock.unlock();
	playlist_options_view->reset();
	playlist_popup_view->set_is_visible(true);
	var_need_refresh = true;
}

// rebuilds the playlist list of the popup when it changed; UI thread only
void update_playlist_popup_views() {
	small_resource_lock.lock();
	if (playlist_options_version == playlist_options_view_version) {
		small_resource_lock.unlock();
		return;
	}
	playlist_options_view_version = playlist_options_version;
	auto options = playlist_options;
	bool loading = playlist_options_loading;
	std::string error = playlist_options_error;
	small_resource_lock.unlock();

	constexpr int WIDTH = EQUALIZER_POPUP_WIDTH;
	std::vector<View *> views;
	auto status_view = [&](const std::string &text) {
		auto lines = truncate_str(text, WIDTH - SMALL_MARGIN * 4, 3, 0.5, 0.5);
		return (new TextView(0, 0, WIDTH, DEFAULT_FONT_INTERVAL * lines.size() + SMALL_MARGIN * 2))
		    ->set_text_lines(lines)
		    ->set_x_alignment(TextView::XAlign::CENTER);
	};
	if (loading) {
		views.push_back(status_view(LOCALIZED(LOADING)));
	} else if (error != "") {
		views.push_back(status_view(error));
	} else if (options.empty()) {
		views.push_back(status_view(LOCALIZED(NO_PLAYLISTS)));
	} else {
		for (size_t i = 0; i < options.size(); i++) {
			auto title = truncate_str(options[i].title, WIDTH - SMALL_MARGIN * 2 - 20, 1, 0.5, 0.5);
			bool contains = options[i].contains_video;
			// a check mark for playlists that already contain the song
			TextView *view = (new TextView(0, 0, WIDTH, DEFAULT_FONT_INTERVAL + SMALL_MARGIN * 2))
			                     ->set_text(std::string(contains ? "✓ " : "    ") + (title.size() ? title[0] : ""))
			                     ->set_text_offset(0, -1);
			view->set_get_text_color([contains]() {
				const auto &t = Theme::current();
				return contains ? t.primary : t.on_surface;
			});
			view->set_get_background_color(View::STANDARD_BACKGROUND);
			view->set_on_view_released([i](View &) { clicked_playlist_option = i; });
			views.push_back(view);
		}
	}
	playlist_options_view->recursive_delete_subviews();
	playlist_options_view->set_views(views);
	var_need_refresh = true;
}
} // namespace

void VideoPlayer_init(void) {
	logger.info(DEF_SAPP0_INIT_STR, "Initializing...");
	Result_with_string result;

	vid_thread_run = true;

	// controls tab : Title -> Prev/Play/Next -> Scrubber -> Shuffle/Repeat/Download -> Radio/Reload
	controls_tab_view =
	    (new VerticalListView(0, 0, 320))
	        ->set_views(
	            {new EmptyView(0, 0, 320, 2),
	             make_title_view(),
	             make_transport_view(),
	             make_scrubber_view(),
	             new EmptyView(0, 0, 320, 4),
	             (new HorizontalListView(0, 0, 26))
	                 ->set_views({new EmptyView(0, 0, 8, 26),
	                              make_button([]() { return LOCALIZED(SHUFFLE); }, 96, 26,
	                                          []() { return MusicQueue::get_shuffle(); },
	                                          []() {
		                                          MusicQueue::set_shuffle(!MusicQueue::get_shuffle());
		                                          var_need_refresh = true;
	                                          }),
	                              new EmptyView(0, 0, 8, 26),
	                              make_button([]() { return repeat_mode_label(MusicQueue::get_repeat()); }, 96, 26,
	                                          []() { return MusicQueue::get_repeat() != MusicQueue::RepeatMode::OFF; },
	                                          []() {
		                                          MusicQueue::cycle_repeat();
		                                          var_need_refresh = true;
	                                          }),
	                              new EmptyView(0, 0, 8, 26),
	                              make_button(
	                                  []() -> std::string {
		                                  MusicTrack tr = MusicQueue::get_current();
		                                  if (tr.video_id.empty()) {
			                                  return LOCALIZED(DOWNLOAD);
		                                  }
		                                  if (Downloads::is_downloaded(tr.video_id)) {
			                                  return "✓ " + LOCALIZED(SAVED);
		                                  }
		                                  auto st = Downloads::get_active_status();
		                                  if (st.active && st.video_id == tr.video_id) {
			                                  return std::to_string((int)(st.progress * 100.0f)) + "%";
		                                  }
		                                  if (Downloads::is_downloading_or_queued(tr.video_id)) {
			                                  return LOCALIZED(QUEUED);
		                                  }
		                                  return "↓ " + LOCALIZED(DOWNLOAD);
	                                  },
	                                  96, 26,
	                                  []() {
		                                  MusicTrack tr = MusicQueue::get_current();
		                                  return !tr.video_id.empty() && (Downloads::is_downloaded(tr.video_id) ||
		                                                                  Downloads::is_downloading_or_queued(tr.video_id));
	                                  },
	                                  []() {
		                                  MusicTrack tr = MusicQueue::get_current();
		                                  if (tr.video_id.empty()) {
			                                  return;
		                                  }
		                                  if (Downloads::is_downloaded(tr.video_id)) {
			                                  music_player_show_notice(LOCALIZED(ALREADY_DOWNLOADED));
		                                  } else if (Downloads::is_downloading_or_queued(tr.video_id)) {
			                                  music_player_show_notice(LOCALIZED(DOWNLOADING));
		                                  } else if (Downloads::enqueue_track(tr)) {
			                                  music_player_show_notice(LOCALIZED(DOWNLOAD_QUEUED));
		                                  }
	                                  },
	                                  true)}),
	             new EmptyView(0, 0, 320, 8),
	             (new HorizontalListView(0, 0, 26))
	                 ->set_views({new EmptyView(0, 0, 8, 26),
	                              make_button([]() { return LOCALIZED(START_RADIO); }, 132, 26, nullptr,
	                                          []() {
		                                          if (MusicQueue::has_current() && !is_async_task_running(load_radio)) {
			                                          queue_async_task(load_radio, (void *)0);
			                                          music_player_show_notice(LOCALIZED(LOADING));
		                                          }
	                                          }),
	                              new EmptyView(0, 0, 8, 26),
	                              make_button([]() { return LOCALIZED(RELOAD); }, 132, 26, nullptr,
	                                          []() {
		                                          small_resource_lock.lock();
		                                          if (!is_async_task_running(load_video_page)) {
			                                          seek_at_init_request = vid_current_pos;
			                                          play_current_track_wo_lock(true);
		                                          }
		                                          small_resource_lock.unlock();
	                                          })})});

	// lyrics tab
	lyrics_text_view = (new TextView(0, 0, 320, 0))
	                       ->set_x_alignment(TextView::XAlign::CENTER)
	                       ->set_y_alignment(TextView::YAlign::UP)
	                       ->set_text_offset(0, SMALL_MARGIN)
	                       ->set_get_text_color([]() { return lyrics_dimmed ? LIGHT1_TEXT_COLOR : DEFAULT_TEXT_COLOR; });
	lyrics_tab_view = (new ScrollView(0, 0, 320, CONTENT_Y_HIGH))->set_views({lyrics_text_view});
	lyrics_view_version = -1;

	// queue tab
	queue_header_view = (new TextView(SMALL_MARGIN, 0, 320 - SMALL_MARGIN, DEFAULT_FONT_INTERVAL + SMALL_MARGIN));
	queue_header_view->set_get_text_color([]() { return LIGHT1_TEXT_COLOR; });
	queue_list_view = (new VerticalListView(0, 0, 320))
	                      ->set_margin(SMALL_MARGIN)
	                      ->enable_thumbnail_request_update(MAX_THUMBNAIL_LOAD_REQUEST, SceneType::VIDEO_PLAYER);
	queue_tab_view = (new ScrollView(0, 0, 320, CONTENT_Y_HIGH))
	                     ->set_views({queue_header_view, queue_list_view, new EmptyView(0, 0, 320, SMALL_MARGIN)});

	// audio tab
	download_progress_view = (new CustomView(0, 0, 320, SMALL_MARGIN * 2))->set_draw([](const CustomView &view) {
		const auto &t = Theme::current();
		float y = (float)view.y0;
		int sample = 50;
		auto progress_bars = network_decoder.get_buffering_progress_bars(sample);
		if (progress_bars.size() && progress_bars[0].second.size()) {
			auto &cur_bar = progress_bars[0].second;
			float bar_len = 304.0f;
			Draw_pill(8.0f, y, bar_len, 4.0f, t.surface_container_highest);
			for (int i = 0; i < sample; i++) {
				u32 col = Theme::blend(t.surface_container_highest, t.primary_container, (float)(cur_bar[i] / 100.0));
				float xl = 8.0f + bar_len * i / sample;
				float xr = 8.0f + bar_len * (i + 1) / sample;
				C2D_DrawRectSolid(xl, y, 0, xr - xl, 4.0f, col);
			}
			Draw_pill(8.0f + bar_len * (float)progress_bars[0].first - 2.0f, y - 2.0f, 4.0f, 8.0f, t.primary);
		}
	});
	static double equalizer_values[18];
	std::fill(equalizer_values, equalizer_values + 18, 1.0);
	audio_tab_view =
	    (new ScrollView(0, 0, 320, CONTENT_Y_HIGH))
	        ->set_margin(SMALL_MARGIN)
	        ->set_views(
	            {(new EmptyView(0, 0, 320, 0)),
	             (new TextView(0, 0, 320, DEFAULT_FONT_INTERVAL))
	                 ->set_text((std::function<std::string()>)[]() { return LOCALIZED(BUFFERING_PROGRESS); }),
	             download_progress_view,
	             (new BarView(0, 0, 260, 30))                     // preamp
	                 ->set_values(std::log(0.25), std::log(4), 0) // exponential scale
	                 ->set_title([](const BarView &view) {
		                 return LOCALIZED(PREAMP) + " : " +
		                        std::to_string((int)std::round(std::exp(view.get_value()) * 100)) + "%";
	                 })
	                 ->set_while_holding([](BarView &view) {
		                 double volume = std::exp(view.get_value());
		                 if (volume >= 0.95 && volume <= 1.05) {
			                 volume = 1.0, view.set_value(0);
		                 }
		                 // volume change needs a reconstruction of the filter graph, so don't update volume too often
		                 static int cnt = 0;
		                 if (++cnt >= 15) {
			                 cnt = 0, network_decoder.set_preamp(volume);
		                 }
	                 })
	                 ->set_on_release([](BarView &view) {
		                 double volume = std::exp(view.get_value());
		                 if (volume >= 0.95 && volume <= 1.05) {
			                 volume = 1.0, view.set_value(0);
		                 }
		                 network_decoder.set_preamp(volume);
	                 }),
	             (new BarView(0, 0, 260, 30)) // speed
	                 ->set_values(0.25, 1.5, 1.0)
	                 ->set_title([](const BarView &view) {
		                 return LOCALIZED(SPEED) + " : " + std::to_string((int)std::round(view.get_value() * 100)) + "%";
	                 })
	                 ->set_while_holding([](BarView &view) {
		                 view.fix_close_values(0.97, 1.0, 1.03);
		                 static int cnt = 0;
		                 if (++cnt >= 15) {
			                 cnt = 0, network_decoder.set_tempo(view.get_value());
		                 }
	                 })
	                 ->set_on_release([](BarView &view) {
		                 view.fix_close_values(0.97, 1.0, 1.03);
		                 network_decoder.set_tempo(view.get_value());
	                 }),
	             (new BarView(0, 0, 260, 30)) // pitch
	                 ->set_values(0.5, 2.0, 1.0)
	                 ->set_title([](const BarView &view) {
		                 return LOCALIZED(PITCH) + " : " + std::to_string((int)std::round(view.get_value() * 100)) + "%";
	                 })
	                 ->set_while_holding([](BarView &view) {
		                 view.fix_close_values(0.97, 1.0, 1.03);
		                 static int cnt = 0;
		                 if (++cnt >= 15) {
			                 cnt = 0, network_decoder.set_pitch(view.get_value());
		                 }
	                 })
	                 ->set_on_release([](BarView &view) {
		                 view.fix_close_values(0.97, 1.0, 1.03);
		                 network_decoder.set_pitch(view.get_value());
	                 }),
	             make_button([]() { return LOCALIZED(OPEN_EQUALIZER); }, 140, 22, nullptr,
	                         []() { equalizer_popup_view->set_is_visible(true); }),
	             (new TextView(0, 0, 320, DEFAULT_FONT_INTERVAL))->set_text((std::function<std::string()>)[]() {
		             return LOCALIZED(AUDIO_FORMAT) + " : " + vid_audio_format;
	             })});

	// equalizer popup
	equalizer_popup_view = (new OverlayView(0, 0, 320, 240));
	std::vector<View *> equalizer_views;
	constexpr int equalizer_hz_list[18] = {65,   92,   131,  185,  262,  370,  523,   740,   1047,
	                                       1480, 2093, 2960, 4186, 5920, 8372, 11840, 16744, 20000};
	for (int i = 0; i < 18; i++) {
		BarView *bar_view = (new BarView(0, 0, 180, DEFAULT_FONT_INTERVAL))
		                        ->set_values_sync(0.0, 2.0, &equalizer_values[i])
		                        ->set_while_holding([i](BarView &view) {
			                        static int cnt = 0;
			                        if (++cnt >= 30) {
				                        cnt = 0;
				                        network_decoder.set_equalizer_value(i, view.get_value());
			                        }
		                        })
		                        ->set_on_release([i](BarView &view) {
			                        network_decoder.set_equalizer_value(i, view.get_value());
		                        });
		equalizer_views.push_back(
		    (new HorizontalListView(0, 0, DEFAULT_FONT_INTERVAL))
		        ->set_views({(new TextView(0, 0, 60, DEFAULT_FONT_INTERVAL))
		                         ->set_text(std::to_string(equalizer_hz_list[i]) + " Hz"),
		                     bar_view}));
	}
	equalizer_popup_view->set_subview(
	    (new VerticalListView(0, 0, EQUALIZER_POPUP_WIDTH))
	        ->set_views({(new TextView(0, 0, EQUALIZER_POPUP_WIDTH, 19))
	                         ->set_text([]() { return LOCALIZED(RESET); })
	                         ->set_x_alignment(TextView::XAlign::CENTER)
	                         ->set_get_background_color(View::STANDARD_BACKGROUND)
	                         ->set_on_view_released([](View &) {
		                         std::fill(equalizer_values, equalizer_values + 18, 1.0);
		                         for (int i = 0; i < 18; i++) {
			                         network_decoder.set_equalizer_value(i, 1);
		                         }
	                         }),
	                     (new RuleView(0, 0, EQUALIZER_POPUP_WIDTH, 1))->set_margin(0),
	                     (new ScrollView(0, 0, EQUALIZER_POPUP_WIDTH, EQUALIZER_POPUP_HEIGHT - 40))
	                         ->set_views(equalizer_views)
	                         ->set_get_background_color([](const View &) { return DEFAULT_BACK_COLOR; }),
	                     (new TextView(0, 0, EQUALIZER_POPUP_WIDTH, 20))
	                         ->set_text([]() { return LOCALIZED(CLOSE); })
	                         ->set_x_alignment(TextView::XAlign::CENTER)
	                         ->set_on_view_released([](View &) {
		                         equalizer_popup_view->set_is_visible(false);
		                         var_need_refresh = true;
	                         })
	                         ->set_get_background_color(View::STANDARD_BACKGROUND)})
	        ->set_draw_order({2, 0, 1, 3}));
	equalizer_popup_view->set_is_visible(false);

	// "add to playlist" popup
	playlist_popup_view = (new OverlayView(0, 0, 320, 240));
	playlist_options_view = new ScrollView(0, 0, EQUALIZER_POPUP_WIDTH, EQUALIZER_POPUP_HEIGHT - 60);
	playlist_options_view->set_get_background_color([](const View &) { return DEFAULT_BACK_COLOR; });
	auto popup_button = [](std::function<std::string()> text, std::function<void()> on_press) {
		return (new TextView(0, 0, EQUALIZER_POPUP_WIDTH, 20))
		    ->set_text(text)
		    ->set_x_alignment(TextView::XAlign::CENTER)
		    ->set_on_view_released([on_press](View &) { on_press(); })
		    ->set_get_background_color(View::STANDARD_BACKGROUND);
	};
	playlist_popup_view->set_subview(
	    (new VerticalListView(0, 0, EQUALIZER_POPUP_WIDTH))
	        ->set_views({(new TextView(0, 0, EQUALIZER_POPUP_WIDTH, 19))
	                         ->set_text([]() { return LOCALIZED(ADD_TO_PLAYLIST); })
	                         ->set_x_alignment(TextView::XAlign::CENTER)
	                         ->set_get_background_color([](const View &) { return DEFAULT_BACK_COLOR; }),
	                     (new RuleView(0, 0, EQUALIZER_POPUP_WIDTH, 1))->set_margin(0),
	                     playlist_options_view,
	                     (new RuleView(0, 0, EQUALIZER_POPUP_WIDTH, 1))->set_margin(0),
	                     popup_button([]() { return "+ " + LOCALIZED(NEW_PLAYLIST); },
	                                  []() { new_playlist_requested = true; }),
	                     popup_button([]() { return LOCALIZED(CLOSE); },
	                                  []() {
		                                  playlist_popup_view->set_is_visible(false);
		                                  var_need_refresh = true;
	                                  })})
	        ->set_draw_order({2, 0, 1, 3, 4, 5}));
	playlist_popup_view->set_is_visible(false);
	playlist_options_view_version = -1;

	main_view = (new TabView(0, 0, 320, 240))
	                ->set_stretch_subview(true)
	                ->set_tab_font_size(0.4)
	                ->set_views({controls_tab_view, lyrics_tab_view, queue_tab_view, audio_tab_view}, TAB_CONTROLS)
	                ->set_tab_texts<std::function<std::string()>>({[]() { return LOCALIZED(NOW_PLAYING); },
	                                                               []() { return LOCALIZED(LYRICS); },
	                                                               []() { return LOCALIZED(QUEUE); },
	                                                               []() { return LOCALIZED(AUDIO); }});

	add_cpu_limit(CPU_LIMIT);
	int core = var_is_new3ds ? 2 : 1;
	vid_decode_thread = threadCreate(decode_thread, (void *)(""), DEF_STACKSIZE, DEF_THREAD_PRIORITY_HIGH, core, false);
	vid_position_thread =
	    threadCreate(position_thread, (void *)(""), DEF_STACKSIZE, DEF_THREAD_PRIORITY_NORMAL, 0, false);
	livestream_initer_thread = threadCreate(livestream_initer_thread_func, &network_decoder, DEF_STACKSIZE,
	                                        DEF_THREAD_PRIORITY_NORMAL, core, false);
	stream_downloader_thread = threadCreate(network_downloader_thread, &stream_downloader, DEF_STACKSIZE,
	                                        DEF_THREAD_PRIORITY_NORMAL, 0, false);

	vid_current_pos = 0;
	vid_duration = 0;
	vid_audio_format = "n/a";

	VideoPlayer_resume("");
	vid_already_init = true;
	logger.info(DEF_SAPP0_INIT_STR, "Initialized.");
}

void VideoPlayer_exit(void) {
	logger.info(DEF_SAPP0_EXIT_STR, "Exiting...");
	u64 time_out = 10000000000;

	vid_already_init = false;
	vid_thread_suspend = false;
	vid_thread_run = false;
	vid_play_request = false;

	stream_downloader.request_thread_exit();
	network_decoder.interrupt = true;
	network_decoder.request_thread_exit();
	logger.info(DEF_SAPP0_EXIT_STR, "threadJoin()...", threadJoin(vid_decode_thread, time_out));
	logger.info(DEF_SAPP0_EXIT_STR, "threadJoin()...", threadJoin(vid_position_thread, time_out));
	logger.info(DEF_SAPP0_EXIT_STR, "threadJoin()...", threadJoin(stream_downloader_thread, time_out));
	logger.info(DEF_SAPP0_EXIT_STR, "threadJoin()...", threadJoin(livestream_initer_thread, time_out));
	threadFree(vid_decode_thread);
	threadFree(vid_position_thread);
	threadFree(stream_downloader_thread);
	threadFree(livestream_initer_thread);
	stream_downloader.delete_all();

	small_resource_lock.lock();
	main_view->recursive_delete_subviews();
	delete main_view;
	main_view = NULL;
	equalizer_popup_view->recursive_delete_subviews();
	delete equalizer_popup_view;
	equalizer_popup_view = NULL;
	playlist_popup_view->recursive_delete_subviews();
	delete playlist_popup_view;
	playlist_popup_view = NULL;
	playlist_options_view = NULL;
	small_resource_lock.unlock();

	remove_cpu_limit(CPU_LIMIT);

	logger.info(DEF_SAPP0_EXIT_STR, "Exited.");
}

void VideoPlayer_suspend(void) {
	vid_thread_suspend = true;
	if (scrubber_grabbed) {
		scrubber_grabbed = false;
		small_resource_lock.lock();
		if (vid_pausing_seek && !vid_pausing) {
			Util_speaker_resume(0);
		}
		vid_pausing_seek = false;
		small_resource_lock.unlock();
	}
}

void VideoPlayer_resume(std::string arg) {
	if (arg != "") { // play a single YouTube link
		std::string video_id = youtube_get_video_id_by_url(arg);
		if (!video_id.empty() && (MusicQueue::get_current().video_id != video_id || !vid_play_request)) {
			MusicTrack track;
			track.video_id = video_id;
			MusicQueue::set({track}, 0);
			music_player_play_queue();
		}
	}
	main_view->reset_holding_status();
	queue_view_version = -1; // rebuild, which also scrolls to the current track

	overlay_menu_on_resume();
	vid_thread_suspend = false;
	var_need_refresh = true;
}

/* ------------------------------------------------------------------------------------------------------------------ */
// async tasks

static void load_video_page(void *) {
	small_resource_lock.lock();
	std::string url = cur_playing_url;
	YouTubeVideoDetail info;
	bool cached = video_info_cache.count(url);
	if (cached) {
		info = video_info_cache[url];
	}
	network_waiting_status = "Loading";
	var_need_refresh = true;
	small_resource_lock.unlock();

	if (!cached) {
		logger.info("player/load", "request : " + url);
		add_cpu_limit(ADDITIONAL_CPU_LIMIT);
		info = youtube_load_video_page(url);
		remove_cpu_limit(ADDITIONAL_CPU_LIMIT);
	}

	small_resource_lock.lock();
	if (network_waiting_status && std::string(network_waiting_status) == "Loading") {
		network_waiting_status = NULL;
	}
	if (!vid_already_init || url != cur_playing_url) { // app shut down or another track was requested meanwhile
		small_resource_lock.unlock();
		return;
	}
	// fill in metadata of tracks that were played from plain YouTube links
	MusicTrack metadata;
	metadata.video_id = info.id;
	metadata.title = info.title;
	metadata.artist = info.author.name;
	MusicQueue::update_current_metadata(metadata);

	if (info.is_audio_playable()) {
		if (video_info_cache.size() >= VIDEO_INFO_CACHE_MAX) {
			video_info_cache.clear();
		}
		video_info_cache[url] = info;
		playing_video_info = info;
		vid_change_video_request = true;
		if (network_decoder.ready) {
			network_decoder.interrupt = true;
		}
	} else {
		std::string reason = info.playability_reason != "" ? info.playability_reason
		                     : info.error != ""            ? info.error
		                                                   : "No audio stream";
		logger.warning("player/load", "unplayable : " + reason);
		consecutive_skips++;
		if (consecutive_skips < MAX_CONSECUTIVE_SKIPS && MusicQueue::next(false)) {
			music_player_show_notice(LOCALIZED(SKIPPED_UNPLAYABLE));
			play_current_track_wo_lock(false);
		} else {
			consecutive_skips = 0;
			music_player_show_notice(LOCALIZED(CANNOT_PLAY) + " : " + reason);
		}
	}
	var_need_refresh = true;
	small_resource_lock.unlock();
}

// arg : non-NULL to continue playback with the radio once it's loaded (used when the queue ended)
static void load_radio(void *arg) {
	bool continue_playback = arg != NULL;
	MusicTrack seed = MusicQueue::get_current();
	if (seed.video_id.empty()) {
		return;
	}
	std::string error;
	add_cpu_limit(ADDITIONAL_CPU_LIMIT);
	auto radio_tracks = music_load_radio(seed.video_id, error);
	remove_cpu_limit(ADDITIONAL_CPU_LIMIT);

	std::set<std::string> queued;
	for (auto &track : MusicQueue::get_play_order()) {
		queued.insert(track.video_id);
	}
	std::vector<MusicTrack> new_tracks;
	for (auto &track : radio_tracks) {
		if (!queued.count(track.video_id)) {
			queued.insert(track.video_id);
			new_tracks.push_back(track);
		}
	}

	small_resource_lock.lock();
	if (!vid_already_init) {
		small_resource_lock.unlock();
		return;
	}
	if (new_tracks.empty()) {
		music_player_show_notice(error != "" ? error : LOCALIZED(RADIO_NO_MORE_SONGS));
	} else {
		bool at_end = MusicQueue::get_current_position() == MusicQueue::size() - 1;
		MusicQueue::add_to_end(new_tracks);
		if (continue_playback && at_end && MusicQueue::next(false)) {
			play_current_track_wo_lock(false);
		} else {
			music_player_show_notice(LOCALIZED(RADIO_ADDED));
		}
	}
	var_need_refresh = true;
	small_resource_lock.unlock();
}

static void load_lyrics(void *) {
	small_resource_lock.lock();
	std::string video_id = lyrics_requested_id;
	small_resource_lock.unlock();
	if (video_id.empty()) {
		return;
	}
	add_cpu_limit(ADDITIONAL_CPU_LIMIT);
	MusicLyrics result = music_load_lyrics(video_id);
	remove_cpu_limit(ADDITIONAL_CPU_LIMIT);
	if (result.error != "") {
		logger.warning("player/lyrics", result.error);
	}

	small_resource_lock.lock();
	if (vid_already_init && video_id == lyrics_requested_id) { // otherwise another track was requested meanwhile
		lyrics_result = result;
		lyrics_loading = false;
		lyrics_version++;
		var_need_refresh = true;
	}
	small_resource_lock.unlock();
}

// signed-in actions

static void load_like_status(void *) {
	small_resource_lock.lock();
	std::string video_id = like_video_id;
	small_resource_lock.unlock();
	if (video_id.empty()) {
		return;
	}
	bool liked = false;
	std::string error = music_get_like_status(video_id, liked);
	if (error != "") {
		logger.warning("player/like", error);
	}
	small_resource_lock.lock();
	if (vid_already_init && video_id == like_video_id) {
		like_state = error != "" ? LikeState::UNKNOWN : liked ? LikeState::LIKED : LikeState::NOT_LIKED;
		var_need_refresh = true;
	}
	small_resource_lock.unlock();
}

static void send_like(void *) {
	small_resource_lock.lock();
	std::string video_id = like_request_video_id;
	bool like = like_request_value;
	small_resource_lock.unlock();

	std::string error = music_set_like(video_id, like);
	if (error != "") {
		logger.error("player/like", error);
		small_resource_lock.lock();
		if (video_id == like_video_id) { // revert the button
			like_state = like ? LikeState::NOT_LIKED : LikeState::LIKED;
		}
		small_resource_lock.unlock();
		music_player_show_notice(LOCALIZED(ACTION_FAILED));
	} else {
		// YouTube files likes made with the TV sign-in under Liked videos, not Liked Music (see YOUTUBE_API.md)
		music_player_show_notice(like ? LOCALIZED(ADDED_TO_LIKED_VIDEOS) : LOCALIZED(REMOVED_FROM_LIKED_VIDEOS));
	}
	var_need_refresh = true;
}

static void load_playlist_options(void *) {
	small_resource_lock.lock();
	std::string video_id = playlist_options_video_id;
	small_resource_lock.unlock();

	std::string error;
	auto options = music_get_add_to_playlist(video_id, error);
	if (error != "") {
		logger.error("player/playlists", error);
	}
	small_resource_lock.lock();
	if (vid_already_init && video_id == playlist_options_video_id) {
		playlist_options = options;
		playlist_options_error = error;
		playlist_options_loading = false;
		playlist_options_version++;
		var_need_refresh = true;
	}
	small_resource_lock.unlock();
}

// arg : index in `playlist_options`
static void toggle_playlist_option(void *arg) {
	size_t index = (size_t)arg;
	small_resource_lock.lock();
	if (index >= playlist_options.size()) {
		small_resource_lock.unlock();
		return;
	}
	MusicPlaylistOption option = playlist_options[index];
	std::string video_id = playlist_options_video_id;
	small_resource_lock.unlock();

	bool add = !option.contains_video;
	std::string error = music_edit_playlist(option.playlist_id, video_id, add);
	if (error != "") {
		logger.error("player/playlists", error);
		music_player_show_notice(LOCALIZED(ACTION_FAILED));
		return;
	}
	small_resource_lock.lock();
	if (video_id == playlist_options_video_id && index < playlist_options.size() &&
	    playlist_options[index].playlist_id == option.playlist_id) {
		playlist_options[index].contains_video = add;
		playlist_options_version++;
	}
	small_resource_lock.unlock();
	std::string notice = add ? LOCALIZED(ADDED_TO_PLAYLIST_NAME) : LOCALIZED(REMOVED_FROM_PLAYLIST_NAME);
	auto pos = notice.find("%0");
	if (pos != std::string::npos) {
		notice.replace(pos, 2, option.title);
	}
	music_player_show_notice(notice);
}

static void create_playlist(void *) {
	small_resource_lock.lock();
	std::string title = new_playlist_title;
	std::string video_id = playlist_options_video_id;
	small_resource_lock.unlock();

	std::string playlist_id;
	std::string error = music_create_playlist(title, video_id, playlist_id);
	if (error != "") {
		logger.error("player/playlists", error);
		music_player_show_notice(LOCALIZED(ACTION_FAILED));
		return;
	}
	small_resource_lock.lock();
	if (video_id == playlist_options_video_id) {
		MusicPlaylistOption option;
		option.playlist_id = playlist_id;
		option.title = title;
		option.privacy = "PRIVATE";
		option.contains_video = true;
		playlist_options.insert(playlist_options.begin(), option);
		playlist_options_version++;
	}
	small_resource_lock.unlock();
	std::string notice = LOCALIZED(ADDED_TO_PLAYLIST_NAME);
	auto pos = notice.find("%0");
	if (pos != std::string::npos) {
		notice.replace(pos, 2, title);
	}
	music_player_show_notice(notice);
}

/* ------------------------------------------------------------------------------------------------------------------ */
// seeking, SponsorBlock

static void send_seek_request_wo_lock(double pos) {
	vid_seek_pos = pos;
	vid_current_pos = pos;
	vid_seek_request = true;
	if (network_decoder.ready) { // avoid locking while initing
		network_decoder.interrupt = true;
	}
}
static void send_seek_request(double pos) {
	small_resource_lock.lock();
	send_seek_request_wo_lock(pos);
	small_resource_lock.unlock();
}

namespace SponsorBlock {
std::string segments_video_id;
// a segment is auto-skipped once per pass, so the user can seek back into a segment that was just skipped
std::vector<bool> segment_skipped;

static std::string category_to_label(const std::string &category) {
	if (category == "music_offtopic") {
		return LOCALIZED(SB_MUSIC_OFFTOPIC);
	}
	if (category == "sponsor") {
		return LOCALIZED(SB_SPONSOR);
	}
	if (category == "selfpromo") {
		return LOCALIZED(SB_SELFPROMO);
	}
	if (category == "interaction") {
		return LOCALIZED(SB_INTERACTION);
	}
	return category;
}
} // namespace SponsorBlock

// called every frame from the main loop, regardless of the current scene
void video_update_sponsorblock() {
	using namespace SponsorBlock;
	if (!var_sponsorblock_enabled || !vid_play_request || !network_decoder.ready || vid_seek_request ||
	    vid_change_video_request || vid_pausing_seek || eof_reached) {
		return;
	}
	small_resource_lock.lock();
	const auto &segments = playing_video_info.sponsor_segments;
	if (segments_video_id != playing_video_info.id) {
		segments_video_id = playing_video_info.id;
		segment_skipped.assign(segments.size(), false);
	}
	double pos = vid_current_pos;
	for (size_t i = 0; i < segments.size(); i++) {
		if (pos < segments[i].start - 1) {
			segment_skipped[i] = false; // re-arm once playback is before the segment again (loop, seek back)
		}
		if (!segment_skipped[i] && pos >= segments[i].start && pos < segments[i].end - 0.5) {
			segment_skipped[i] = true;
			double target = segments[i].end;
			if (vid_duration > 1) {
				target = std::min(target, vid_duration - 0.5);
			}
			logger.info("sponsorblock", "skipping " + segments[i].category + " " + std::to_string(segments[i].start) +
			                                " -> " + std::to_string(target));
			send_seek_request_wo_lock(target);
			music_player_show_notice(LOCALIZED(SPONSORBLOCK_SKIPPED) + ": " + category_to_label(segments[i].category));
			break;
		}
	}
	small_resource_lock.unlock();
}

bool video_is_playing() {
	if (!vid_play_request && vid_pausing_seek) {
		small_resource_lock.lock();
		vid_pausing_seek = false;
		if (!vid_pausing) {
			Util_speaker_resume(0);
		}
		small_resource_lock.unlock();
	}
	return vid_play_request || MusicQueue::has_current();
}

/* ------------------------------------------------------------------------------------------------------------------ */
// the playing bar shown at the bottom of every scene

#define SMALL_FONT_SIZE 0.4

namespace Bar {
bool bar_grabbed = false;
double last_grab_timestamp = 0;
int last_touch_x = -1;
int last_touch_y = -1;
float bar_x_l, bar_x_r;
constexpr int MAXIMIZE_ICON_WIDTH = 28;
constexpr int TIME_STR_RIGHT_MARGIN = 2;
constexpr int TIME_STR_LEFT_MARGIN = 3;

void draw_notice(float bottom_y) {
	const auto &t = Theme::current();
	notice_lock.lock();
	bool show_notice = osGetTime() < notice_until;
	std::string text = notice_text;
	notice_lock.unlock();
	if (show_notice) {
		constexpr float NOTICE_HEIGHT = 16.0f;
		float notice_w = std::min<float>(308.0f, Draw_get_width(text, SMALL_FONT_SIZE) + 14.0f);
		float nx = 320.0f - notice_w - 6.0f;
		float ny = bottom_y - NOTICE_HEIGHT - 4.0f;
		Draw_pill(nx, ny, notice_w, NOTICE_HEIGHT, t.inverse_surface);
		Draw(text, nx + 7.0f, ny + 1.0f, SMALL_FONT_SIZE, SMALL_FONT_SIZE, t.inverse_on_surface);
		var_need_refresh = true; // keep redrawing so the notice disappears on time
	}
}

void draw() {
	const auto &t = Theme::current();
	float y_l = 240 - VIDEO_PLAYING_BAR_HEIGHT;
	float y_center = 240 - (float)VIDEO_PLAYING_BAR_HEIGHT / 2;

	Draw_texture(var_square_image[0], t.surface_container_high, 0, y_l, 320, VIDEO_PLAYING_BAR_HEIGHT);
	Draw_texture(var_square_image[0], t.outline_variant, 0, y_l, 320, 1);

	if (get_network_waiting_status() || is_async_task_running(load_video_page)) { // loading
		C2D_DrawCircleSolid(7, y_center, 0, 2, t.primary);
		C2D_DrawCircleSolid(13, y_center, 0, 2, t.primary);
		C2D_DrawCircleSolid(19, y_center, 0, 2, t.primary);
	} else if (vid_pausing || vid_pausing_seek || !vid_play_request) { // pausing
		C2D_DrawTriangle(9, y_l + 4, t.primary, 9, 240 - 4, t.primary,
		                 9 + (VIDEO_PLAYING_BAR_HEIGHT - 8) * std::sqrt(3) / 2, y_center, t.primary, 0);
	} else { // playing
		Draw_pill(8, y_l + 4, 4, VIDEO_PLAYING_BAR_HEIGHT - 8, t.primary);
		Draw_pill(15, y_l + 4, 4, VIDEO_PLAYING_BAR_HEIGHT - 8, t.primary);
	}
	// maximize / expand icon
	u32 icon_col = t.on_surface;
	Draw_texture(var_square_image[0], icon_col, 320 - MAXIMIZE_ICON_WIDTH + 5, y_l + 4, 7, 2);
	Draw_texture(var_square_image[0], icon_col, 320 - MAXIMIZE_ICON_WIDTH + 5, y_l + 4, 2, 5);
	Draw_texture(var_square_image[0], icon_col, 320 - MAXIMIZE_ICON_WIDTH + 5, 240 - 6, 7, 2);
	Draw_texture(var_square_image[0], icon_col, 320 - MAXIMIZE_ICON_WIDTH + 5, 240 - 8, 2, 4);
	Draw_texture(var_square_image[0], icon_col, 320 - 12, y_l + 4, 7, 2);
	Draw_texture(var_square_image[0], icon_col, 320 - 7, y_l + 4, 2, 5);
	Draw_texture(var_square_image[0], icon_col, 320 - 12, 240 - 6, 7, 2);
	Draw_texture(var_square_image[0], icon_col, 320 - 7, 240 - 8, 2, 4);

	double bar_timestamp = bar_grabbed ? last_grab_timestamp : vid_current_pos;
	double vid_progress = network_decoder.ready ? network_decoder.get_bar_pos_from_timestamp(bar_timestamp) : 0;

	std::string time_str0 = Util_convert_seconds_to_time(bar_timestamp);
	std::string time_str1 = "/ " + Util_convert_seconds_to_time(vid_duration);
	float time_str0_w = Draw_get_width(time_str0, SMALL_FONT_SIZE);
	float time_str1_w = Draw_get_width(time_str1, SMALL_FONT_SIZE);
	bar_x_l = 30;
	bar_x_r = 320 - std::max(time_str0_w, time_str1_w) - TIME_STR_RIGHT_MARGIN - TIME_STR_LEFT_MARGIN -
	          MAXIMIZE_ICON_WIDTH;

	float time_str_w = std::max(time_str0_w, time_str1_w);
	Draw(time_str0, bar_x_r + TIME_STR_LEFT_MARGIN + (time_str_w - time_str0_w) / 2, y_l - 0.5f, SMALL_FONT_SIZE,
	     SMALL_FONT_SIZE, t.on_surface);
	Draw(time_str1, bar_x_r + TIME_STR_LEFT_MARGIN + (time_str_w - time_str1_w) / 2, y_center - 1.5f, SMALL_FONT_SIZE,
	     SMALL_FONT_SIZE, t.on_surface_variant);

	float bar_w = bar_x_r - bar_x_l;
	Draw_pill(bar_x_l, y_center - 2.0f, bar_w, 4.0f, t.surface_container_highest);
	if (vid_duration != 0) {
		float fill_w = std::max(4.0f, (float)(bar_w * vid_progress));
		Draw_pill(bar_x_l, y_center - 2.0f, std::min(bar_w, fill_w), 4.0f, t.primary);
		Draw_pill(bar_x_l + bar_w * (float)vid_progress - (bar_grabbed ? 2.5f : 1.75f),
		          y_center - (bar_grabbed ? 6.0f : 4.5f), bar_grabbed ? 5.0f : 3.5f, bar_grabbed ? 12.0f : 9.0f,
		          t.primary);
	}

	// Material 3 floating inverse-surface pill snackbar notice
	draw_notice(y_l);
}

void update(Hid_info key) {
	float y_l = 240 - VIDEO_PLAYING_BAR_HEIGHT;
	float y_center = 240 - (float)VIDEO_PLAYING_BAR_HEIGHT / 2;

	constexpr int GRAB_TOLERANCE = 5;
	if (!bar_grabbed && network_decoder.ready && key.p_touch && bar_x_l - GRAB_TOLERANCE <= key.touch_x &&
	    key.touch_x <= bar_x_r + GRAB_TOLERANCE && y_center - 2 - GRAB_TOLERANCE <= key.touch_y &&
	    key.touch_y <= y_center + 2 + GRAB_TOLERANCE) {
		bar_grabbed = true;
		var_need_refresh = true;
	}
	if (bar_grabbed) {
		last_grab_timestamp = network_decoder.get_timestamp_from_bar_pos(
		    ((key.touch_x != -1 ? key.touch_x : last_touch_x) - bar_x_l) / (bar_x_r - bar_x_l));
	}
	if (bar_grabbed && key.touch_x == -1) {
		if (network_decoder.ready) {
			send_seek_request(last_grab_timestamp);
		}
		bar_grabbed = false;
		var_need_refresh = true;
	}
	if (key.p_touch && key.touch_x >= 320 - MAXIMIZE_ICON_WIDTH && key.touch_y >= 240 - VIDEO_PLAYING_BAR_HEIGHT) {
		global_intent.next_scene = SceneType::VIDEO_PLAYER;
		global_intent.arg = "";
	}
	small_resource_lock.lock();
	if (!vid_pausing_seek && bar_grabbed && !vid_pausing) {
		Util_speaker_pause(0);
	}
	if (vid_pausing_seek && !bar_grabbed && !vid_pausing) {
		Util_speaker_resume(0);
	}
	vid_pausing_seek = bar_grabbed;
	small_resource_lock.unlock();

	// start/stop
	if (!get_network_waiting_status() && !vid_pausing_seek && key.p_touch && key.touch_x < 22 && y_l <= key.touch_y) {
		toggle_pause();
	}

	last_touch_x = key.touch_x;
	last_touch_y = key.touch_y;
}
} // namespace Bar
void video_update_playing_bar(Hid_info key) { Bar::update(key); }
void video_draw_playing_bar() { Bar::draw(); }

void video_set_skip_drawing(bool skip) { video_skip_drawing = skip; }

/* ------------------------------------------------------------------------------------------------------------------ */
// top screen (Material 3 Expressive Hero + Cover-Art Dynamic Theme Sync)

static void draw_now_playing_top() {
	const auto &t = Theme::current();
	// Expressive vertical tonal backdrop across the top screen
	Draw_gradient_rect(0, 15, 400, 225, t.hero_top, t.hero_bottom);

	MusicTrack track = MusicQueue::get_current();
	if (track.video_id.empty()) {
		if (theme_has_track) {
			theme_has_track = false;
			theme_applied_art_handle = -1;
			Theme::reset_seed_color();
		}
		// Expressive decorative shapes behind Mixtape wordmark
		C2D_DrawCircleSolid(125, 110, 0, 56, t.hero_blob);
		C2D_DrawCircleSolid(280, 130, 0, 44, Theme::with_alpha(t.tertiary_container, 0x45));
		Draw_pill(142, 66, 116, 20, t.primary_container);
		Draw_xy_centered("MATERIAL 3", 142, 258, 66, 86, 0.42f, 0.42f, t.on_primary_container);
		Draw_xy_centered("Mixtape", 0, 400, 88, 146, 1.05f, 1.05f, t.on_surface);
		Draw_xy_centered(LOCALIZED(NOTHING_PLAYING), 0, 400, 148, 178, 0.48f, 0.48f, t.on_surface_variant);
		return;
	}
	theme_has_track = true;

	u64 now_ms = osGetTime();
	float dt = (last_wave_ms == 0 || now_ms < last_wave_ms)
	               ? 0.016f
	               : std::min(0.1f, (float)(now_ms - last_wave_ms) / 1000.0f);
	last_wave_ms = now_ms;
	bool is_actively_playing = vid_play_request && !vid_pausing && !eof_reached && network_decoder.ready;

	constexpr float FULL_ART_X = 16;
	constexpr float FULL_ART_Y = 26;
	constexpr float FULL_ART_BOX = 152;

	float art_x = FULL_ART_X;
	float art_y = FULL_ART_Y;
	float art_box = FULL_ART_BOX;
	float text_x = FULL_ART_X + FULL_ART_BOX + 16;

	if (var_circle_visualizer) {
		// Beat-synced circular music visualizer around centered album artwork
		constexpr float CX = 96.0f;
		constexpr float CY = 104.0f;
		constexpr float BASE_R = 62.0f;
		constexpr float MAX_BAR = 23.0f;
		constexpr int NUM_BARS = VIZ_BANDS * 2; // 36 mirrored radial bars
		constexpr float PI_F = 3.14159265358979323846f;

		float target_bands[VIZ_BANDS] = {};
		float target_bass = 0.0f;
		if (is_actively_playing) {
			double cur_p = vid_current_pos;
			VizFrame best;
			double best_diff = 0.65;
			bool found = false;
			viz_lock.lock();
			for (int i = 0; i < VIZ_RING_SIZE; i++) {
				if (viz_ring[i].pos >= 0.0) {
					double d = std::fabs(viz_ring[i].pos - cur_p);
					if (d < best_diff) {
						best_diff = d;
						best = viz_ring[i];
						found = true;
					}
				}
			}
			viz_lock.unlock();
			if (found) {
				float frame_peak = 0.01f;
				for (int b = 0; b < VIZ_BANDS; b++) {
					if (best.bands[b] > frame_peak) {
						frame_peak = best.bands[b];
					}
				}
				if (frame_peak > viz_agc_peak) {
					viz_agc_peak += (frame_peak - viz_agc_peak) * std::min(1.0f, dt * 8.0f);
				} else {
					viz_agc_peak = std::max(0.22f, viz_agc_peak * (1.0f - dt * 0.35f));
				}
				float inv_peak = 1.0f / std::max(0.22f, viz_agc_peak);
				for (int b = 0; b < VIZ_BANDS; b++) {
					target_bands[b] = std::min(1.0f, std::max(0.0f, best.bands[b] * inv_peak));
				}
				target_bass = std::min(1.0f, std::max(0.0f, best.bass * inv_peak));
			}
		}

		float atk = std::min(1.0f, dt * 22.0f);
		float dec = std::min(1.0f, dt * 6.5f);
		float max_lvl = 0.0f;
		for (int b = 0; b < VIZ_BANDS; b++) {
			float diff = target_bands[b] - viz_smooth[b];
			viz_smooth[b] += diff * (diff > 0.0f ? atk : dec);
			if (viz_smooth[b] < 0.002f) {
				viz_smooth[b] = 0.0f;
			}
			if (viz_smooth[b] > max_lvl) {
				max_lvl = viz_smooth[b];
			}
		}
		float bdiff = target_bass - viz_bass_smooth;
		viz_bass_smooth += bdiff * (bdiff > 0.0f ? atk : dec);
		if (viz_bass_smooth < 0.002f) {
			viz_bass_smooth = 0.0f;
		}
		viz_max_level = std::max(max_lvl, viz_bass_smooth);

		// 1. Soft bass-reactive glow behind the ring
		C2D_DrawCircleSolid(CX, CY, 0, BASE_R + 5.0f + viz_bass_smooth * 14.0f, t.hero_blob);

		// 2. 36 symmetric radial spectrum bars with rounded outer caps
		for (int i = 0; i < NUM_BARS; i++) {
			int bi = (i < VIZ_BANDS) ? i : (NUM_BARS - 1 - i);
			float prev_v = viz_smooth[bi > 0 ? bi - 1 : 0];
			float cur_v = viz_smooth[bi];
			float next_v = viz_smooth[bi + 1 < VIZ_BANDS ? bi + 1 : VIZ_BANDS - 1];
			float val = 0.2f * prev_v + 0.6f * cur_v + 0.2f * next_v;

			float angle = -PI_F * 0.5f + (float)i * (2.0f * PI_F / (float)NUM_BARS);
			float ca = std::cos(angle);
			float sa = std::sin(angle);
			float r0 = BASE_R - 1.0f;
			float r1 = BASE_R + 3.0f + val * MAX_BAR;

			float frac = (float)bi / (float)(VIZ_BANDS - 1);
			u32 bar_col = Theme::blend(t.primary, t.tertiary, frac);
			u32 tip_col = Theme::blend(bar_col, t.on_primary_container, val * 0.25f);
			float x0 = CX + ca * r0;
			float y0 = CY + sa * r0;
			float x1 = CX + ca * r1;
			float y1 = CY + sa * r1;
			C2D_DrawLine(x0, y0, bar_col, x1, y1, tip_col, 3.0f, 0);
			C2D_DrawCircleSolid(x1, y1, 0, 1.5f, tip_col);
		}

		// 3. Crisp circular frame disc holding the album art concentrically inside the ring
		C2D_DrawCircleSolid(CX, CY, 0, BASE_R + 1.5f, Theme::with_alpha(t.primary, 0x85));
		C2D_DrawCircleSolid(CX, CY, 0, BASE_R, t.surface_container_high);

		art_box = 92.0f;
		art_x = CX - art_box * 0.5f;
		art_y = CY - art_box * 0.5f;
		text_x = 190.0f;
		Draw_rounded_rect(art_x - 2.0f, art_y - 2.0f, art_box + 4.0f, art_box + 4.0f, 14.0f, t.surface_container_highest);
	} else {
		viz_max_level = 0.0f;
		// Visualizer OFF: no circle at all — clean full-size rounded album artwork
		Draw_rounded_rect(art_x - 2.0f, art_y - 2.0f, art_box + 4.0f, art_box + 4.0f, 21.0f, t.surface_container_high);
	}

	small_resource_lock.lock();
	int handle = album_art_handle;
	small_resource_lock.unlock();
	if (handle != -1 && thumbnail_is_available(handle)) {
		// Sync Material 3 Expressive dynamic theme palette to the current cover art!
		if (handle != theme_applied_art_handle) {
			u8 r, g, b;
			if (thumbnail_get_dominant_color(handle, &r, &g, &b)) {
				Theme::set_seed_color(r, g, b);
				theme_applied_art_handle = handle;
			}
		}
		int w = 0, h = 0;
		thumbnail_get_dimensions(handle, &w, &h);
		if (w > 0 && h > 0) {
			float scale = std::min(art_box / w, art_box / h);
			float dw = w * scale, dh = h * scale;
			thumbnail_draw(handle, art_x + (art_box - dw) / 2, art_y + (art_box - dh) / 2, dw, dh);
		}
	}

	// Track metadata typography
	float text_w = 400.0f - text_x - 12.0f;
	float y = FULL_ART_Y + 2;
	for (auto &line : truncate_str(track.title.empty() ? LOCALIZED(LOADING) : track.title, text_w, 3, 0.65, 0.65)) {
		Draw(line, text_x, y, 0.65, 0.65, t.on_surface);
		y += 19;
	}
	y += 4;
	for (auto &line : truncate_str(track.artist, text_w, 2, 0.5, 0.5)) {
		Draw(line, text_x, y, 0.5, 0.5, t.on_surface_variant);
		y += 15;
	}
	if (!track.album.empty()) {
		for (auto &line : truncate_str(track.album, text_w, 1, 0.43, 0.43)) {
			Draw(line, text_x, y, 0.43, 0.43, t.outline);
			y += 14;
		}
	}

	// Expressive tonal status & mode pills
	float pill_x = text_x;
	float pill_y = FULL_ART_Y + FULL_ART_BOX - 18;
	auto draw_chip = [&](const std::string &label, u32 bg, u32 fg) {
		float cw = Draw_get_width(label, 0.40f) + 12.0f;
		if (pill_x + cw > 392.0f) {
			return;
		}
		Draw_pill(pill_x, pill_y, cw, 15.0f, bg);
		Draw(label, pill_x + 6.0f, pill_y + 1.0f, 0.40f, 0.40f, fg);
		pill_x += cw + 5.0f;
	};

	if (playing_offline) {
		draw_chip(LOCALIZED(OFFLINE_BADGE), t.tertiary_container, t.on_tertiary_container);
	}
	if (get_network_waiting_status() || is_async_task_running(load_video_page)) {
		draw_chip(LOCALIZED(LOADING), t.primary_container, t.on_primary_container);
	} else if (vid_play_request && vid_pausing) {
		draw_chip(LOCALIZED(PAUSED), t.primary_container, t.on_primary_container);
	}
	if (MusicQueue::get_shuffle()) {
		draw_chip(LOCALIZED(SHUFFLE), t.secondary_container, t.on_secondary_container);
	}
	if (MusicQueue::get_repeat() != MusicQueue::RepeatMode::OFF) {
		draw_chip(repeat_mode_label(MusicQueue::get_repeat()), t.secondary_container, t.on_secondary_container);
	}

	// Material 3 Expressive wavy progress scrubber (continuously animated while playing, flat when paused)
	constexpr float BAR_X0 = FULL_ART_X;
	constexpr float BAR_X1 = 400 - FULL_ART_X;
	constexpr float BAR_Y = FULL_ART_Y + FULL_ART_BOX + 14;
	double top_pos = scrubber_grabbed ? scrubber_grab_pos : (Bar::bar_grabbed ? Bar::last_grab_timestamp : vid_current_pos);
	double progress =
	    network_decoder.ready && vid_duration > 0 ? network_decoder.get_bar_pos_from_timestamp(top_pos) : 0;
	progress = std::max(0.0, std::min(1.0, progress));

	float target_amp = is_actively_playing ? 1.0f : 0.0f;
	float amp_step = dt * 6.0f; // smooth ~165ms transition between wavy and flat
	if (wave_amp_scale < target_amp) {
		wave_amp_scale = std::min(target_amp, wave_amp_scale + amp_step);
	} else if (wave_amp_scale > target_amp) {
		wave_amp_scale = std::max(target_amp, wave_amp_scale - amp_step);
	}
	if (wave_amp_scale > 0.01f) {
		wave_phase -= dt * 5.2f; // constant ~0.83 wave cycles/sec
		if (wave_phase < -6.2831853f) {
			wave_phase += 6.2831853f;
		}
	}
	Draw_expressive_progress_bar(BAR_X0, BAR_Y, BAR_X1 - BAR_X0, 4.5f, (float)progress, t.primary,
	                             t.surface_container_highest, t.primary, !scrubber_grabbed && wave_amp_scale > 0.01f,
	                             wave_phase, scrubber_grabbed, wave_amp_scale);

	Draw(Util_convert_seconds_to_time(top_pos), BAR_X0, BAR_Y + 9, 0.42f, 0.42f, t.on_surface_variant);
	Draw_right(Util_convert_seconds_to_time(vid_duration), BAR_X1, BAR_Y + 9, 0.42f, 0.42f, t.on_surface_variant);

	MusicTrack next = MusicQueue::peek_next();
	if (!next.video_id.empty()) {
		std::string next_str = LOCALIZED(UP_NEXT) + ": " + (next.title.empty() ? next.video_id : next.title);
		if (!next.artist.empty()) {
			next_str += " • " + next.artist;
		}
		auto lines = truncate_str(next_str, 240, 1, 0.4f, 0.4f);
		if (!lines.empty()) {
			float nw = Draw_get_width(lines[0], 0.4f) + 14.0f;
			float nx = 200.0f - nw * 0.5f;
			Draw_pill(nx, BAR_Y + 8.5f, nw, 14.0f, t.surface_container_high);
			Draw_x_centered(lines[0], nx, nx + nw, BAR_Y + 9.0f, 0.4f, 0.4f, t.on_surface_variant);
		}
	}
}

bool video_needs_animation_refresh() {
	if (video_skip_drawing) {
		return false;
	}
	bool is_actively_playing = vid_play_request && !vid_pausing && !eof_reached && network_decoder.ready;
	if (is_actively_playing || wave_amp_scale > 0.01f || (var_circle_visualizer && viz_max_level > 0.01f)) {
		return true;
	}
	float target_fab_r = (vid_play_request && !vid_pausing && !eof_reached) ? 15.0f : 26.0f;
	if (std::fabs(play_fab_radius - target_fab_r) > 0.25f) {
		return true;
	}
	return false;
}

void video_draw_top_screen() {
	Draw_screen_ready(0, DEFAULT_BACK_COLOR);
	if (!video_skip_drawing) {
		draw_now_playing_top();
	}
	logger.draw();
	Draw_top_ui();
	if (var_debug_mode) {
		Draw_debug_info();
	}
}

/* ------------------------------------------------------------------------------------------------------------------ */
// threads

static void decode_thread(void *arg) {
	logger.info(DEF_SAPP0_DECODE_THREAD_STR, "Thread started.");

	Result_with_string result;
	int ch = 0;
	int audio_size = 0;

	while (vid_thread_run) {
		if (vid_play_request || vid_change_video_request) {
			vid_current_pos = 0;
			vid_duration = 0;
			vid_audio_format = "n/a";
			vid_change_video_request = false;
			vid_seek_request = false;
			eof_reached = false;
			vid_pausing = false;
			vid_play_request = true;
			viz_reset();

			network_waiting_status = "Reading Stream";
			small_resource_lock.lock();
			YouTubeVideoDetail info_to_play = playing_video_info;
			small_resource_lock.unlock();
			std::string url_to_play = youtube_get_video_url_by_id(info_to_play.id);
			result = network_decoder.init(info_to_play.audio_stream_url, stream_downloader,
			                              info_to_play.is_livestream ? info_to_play.stream_fragment_len : -1,
			                              info_to_play.needs_timestamp_adjusting(), var_is_new3ds);

			logger.info(DEF_SAPP0_DECODE_THREAD_STR,
			            "network_decoder.init()..." + result.string + result.error_description, result.code);
			if (result.code != 0) {
				small_resource_lock.lock();
				// ignore the failure if another track was requested in the meantime
				if (url_to_play == cur_playing_url && !vid_change_video_request) {
					if (video_retry_left > 0) {
						video_retry_left--;
						logger.caution("dec", "failed, retrying. retry cnt left:" + std::to_string(video_retry_left));
						int retry_left = video_retry_left;
						play_current_track_wo_lock(true);
						video_retry_left = retry_left;
					} else if (++consecutive_skips < MAX_CONSECUTIVE_SKIPS && MusicQueue::next(false)) {
						music_player_show_notice(LOCALIZED(SKIPPED_UNPLAYABLE));
						play_current_track_wo_lock(false);
					} else {
						consecutive_skips = 0;
						music_player_show_notice(LOCALIZED(CANNOT_PLAY) + " : " + result.string);
					}
				}
				small_resource_lock.unlock();
				vid_play_request = false;
			}
			network_waiting_status = NULL;

			if (vid_play_request) {
				consecutive_skips = 0; // the track actually started
				auto info = network_decoder.get_audio_info();
				vid_sample_rate = info.sample_rate;
				ch = info.ch;
				vid_audio_format = info.format_name;
				vid_duration = info.duration;
				Util_speaker_init(0, ch, vid_sample_rate);
			}

			if (seek_at_init_request >= 0) {
				vid_seek_request = true;
				vid_seek_pos = seek_at_init_request;
				seek_at_init_request = -1;
			}

			while (vid_play_request) {
				if (vid_seek_request && !vid_change_video_request) {
					network_waiting_status = "Seeking";
					Util_speaker_clear_buffer(0);
					viz_reset();
					network_decoder_critical_lock.lock();
					vid_current_pos = vid_seek_pos;
					while (vid_seek_request && !vid_change_video_request && vid_play_request) {
						small_resource_lock.lock();
						double seek_pos_bak = vid_seek_pos;
						vid_seek_request = false;
						network_decoder.interrupt = false;
						small_resource_lock.unlock();

						result = network_decoder.seek(seek_pos_bak * 1000 * 1000);
						// if seek failed because of the lock, it's probably another seek request or other requests
						// (change track etc...), so we can ignore it
						if (network_decoder.interrupt) {
							logger.info(DEF_SAPP0_DECODE_THREAD_STR, "seek interrupted");
							continue;
						}
						logger.info(DEF_SAPP0_DECODE_THREAD_STR,
						            "network_decoder.seek()..." + result.string + result.error_description,
						            result.code);
						if (result.code != 0) {
							vid_play_request = false;
						}
						break;
					}
					network_decoder_critical_lock.unlock();
					if (eof_reached) {
						vid_pausing = false; // if it was stuck at the end of the track, resume playing after seek
					}
					network_waiting_status = NULL;
					var_need_refresh = true;
				}
				if (vid_change_video_request || !vid_play_request) {
					break;
				}
				vid_duration = network_decoder.get_duration();

				auto type = network_decoder.next_decode_type();

				if (type == NetworkMultipleDecoder::PacketType::EoF) {
					// wait for the audio buffer to be empty
					while (!Util_speaker_is_buffer_empty(0) && vid_play_request && !vid_seek_request &&
					       !vid_change_video_request) {
						usleep(100000);
					}
					if (vid_seek_request || vid_change_video_request || !vid_play_request) {
						continue;
					}
					vid_pausing = true;
					bool break_flag = false;
					if (!eof_reached) { // the first time it reaches the end
						small_resource_lock.lock();
						// The stream ended well before the track's duration : YouTube stopped serving it (expired url,
						// or HTTP 403 after ~1 minute without a PO token). Reload the url and resume from here.
						bool truncated = !playing_offline && !playing_video_info.is_livestream && vid_duration > 10 &&
						                 vid_current_pos < vid_duration - 5;
						if (truncated && truncated_reload_url != cur_playing_url) {
							truncated_reload_url = cur_playing_url;
							truncated_reload_count = 0;
						}
						if (truncated && truncated_reload_count < MAX_TRUNCATED_RELOADS) {
							truncated_reload_count++;
							logger.caution("dec", "stream ended early at " + std::to_string(vid_current_pos) + "/" +
							                          std::to_string(vid_duration) + ", reloading");
							seek_at_init_request = vid_current_pos;
							play_current_track_wo_lock(true);
							break_flag = true;
						} else if (MusicQueue::get_repeat() == MusicQueue::RepeatMode::ONE) {
							vid_seek_request = true;
							vid_seek_pos = 0;
						} else if (MusicQueue::next(true)) {
							play_current_track_wo_lock(false);
							break_flag = true;
						} else if (var_autoplay_level != 0 && (!playing_offline || var_wifi_state == 2) &&
						           !is_async_task_running(load_radio)) {
							queue_async_task(load_radio, (void *)1);
						}
						var_need_refresh = true;
						small_resource_lock.unlock();
					}
					eof_reached = true;
					if (break_flag) {
						break;
					}
					usleep(10000);
					continue;
				} else {
					eof_reached = false;
				}

				if (type == NetworkMultipleDecoder::PacketType::AUDIO) {
					double pos;
					u8 *audio = NULL;
					result = network_decoder.decode_audio(&audio_size, &audio, &pos);
					if (result.code == 0) {
						// Smooth cosine S-curve fade-in & fade-out when enabled in Settings > Playback
						int fade_setting = var_track_fade_seconds;
						if (fade_setting > 0 && !playing_video_info.is_livestream && audio && audio_size >= 2 &&
						    ch > 0 && vid_sample_rate > 0 && vid_duration > 2.0) {
							double fade_sec = std::min((double)fade_setting, vid_duration * 0.4);
							int nframes = audio_size / 2;
							double buf_end = pos + (double)nframes / (double)vid_sample_rate;
							if (pos < fade_sec || buf_end > vid_duration - fade_sec) {
								int16_t *pcm = reinterpret_cast<int16_t *>(audio);
								constexpr double PI_D = 3.14159265358979323846;
								for (int f = 0; f < nframes; f++) {
									double t = pos + (double)f / (double)vid_sample_rate;
									double gain = 1.0;
									if (t < fade_sec) {
										double u = std::max(0.0, std::min(1.0, t / fade_sec));
										gain = std::min(gain, 0.5 * (1.0 - std::cos(PI_D * u)));
									}
									if (t > vid_duration - fade_sec) {
										double u = std::max(0.0, std::min(1.0, (vid_duration - t) / fade_sec));
										gain = std::min(gain, 0.5 * (1.0 - std::cos(PI_D * u)));
									}
									if (gain < 0.9999) {
										for (int c = 0; c < ch; c++) {
											int idx = f * ch + c;
											double scaled = std::round((double)pcm[idx] * gain);
											pcm[idx] = (int16_t)std::max(-32768.0, std::min(32767.0, scaled));
										}
									}
								}
							}
						}
						if (var_circle_visualizer && audio && audio_size >= 2 && ch > 0 && vid_sample_rate > 0) {
							viz_push_pcm(reinterpret_cast<const int16_t *>(audio), audio_size / 2, ch, vid_sample_rate, pos);
						}
						while (true) {
							result = Util_speaker_add_buffer(0, ch, audio, audio_size, pos);
							if (result.code == 0 || !vid_play_request || vid_seek_request ||
							    vid_change_video_request) {
								break;
							}
							usleep(10000);
						}
						free(audio);
						audio = NULL;
					} else if (result.code != DEF_ERR_NEED_MORE_INPUT) { // ignore NEED_MORE_INPUT error
						logger.error(DEF_SAPP0_DECODE_THREAD_STR,
						             "decode_audio()..." + result.string + result.error_description, result.code);
					}
				} else if (type == NetworkMultipleDecoder::PacketType::INTERRUPTED) {
					continue;
				} else if (type == NetworkMultipleDecoder::PacketType::VIDEO) {
					logger.error(DEF_SAPP0_DECODE_THREAD_STR, "unexpected video packet");
				} else {
					logger.error(DEF_SAPP0_DECODE_THREAD_STR, "unknown type of packet");
				}
			}

			network_waiting_status = NULL;

			while (Util_speaker_is_playing(0) && vid_play_request) {
				usleep(10000);
			}
			Util_speaker_exit(0);

			if (!vid_change_video_request) {
				vid_play_request = false;
			}

			network_decoder_critical_lock.lock();
			network_decoder.deinit();
			network_decoder_critical_lock.unlock();

			var_need_refresh = true;
			vid_pausing = false;
			vid_seek_request = false;
			logger.info(DEF_SAPP0_DECODE_THREAD_STR, "deinit complete");
		} else {
			usleep(DEF_ACTIVE_THREAD_SLEEP_TIME);
		}
	}

	logger.info(DEF_SAPP0_DECODE_THREAD_STR, "Thread exit.");
	threadExit(0);
}

// keeps vid_current_pos in sync with the audio actually being played
static void position_thread(void *arg) {
	while (vid_thread_run) {
		if (vid_play_request && !vid_seek_request && !vid_change_video_request && network_decoder.ready) {
			double pos = Util_speaker_get_current_timestamp(0, vid_sample_rate);
			if (pos != -1) {
				if ((int)pos != (int)vid_current_pos) {
					var_need_refresh = true; // the displayed time changed
				}
				vid_current_pos = pos;
			}
			usleep(50000);
		} else {
			usleep(DEF_ACTIVE_THREAD_SLEEP_TIME);
		}
	}
	threadExit(0);
}

/* ------------------------------------------------------------------------------------------------------------------ */
// the now-playing scene

void VideoPlayer_draw(void) {
	Hid_info key;
	Util_hid_query_key_state(&key);

	thumbnail_set_active_scene(SceneType::VIDEO_PLAYER);

	// note : the views of this scene are only touched from this (UI) thread, so no locking is needed for them.
	// Don't hold `small_resource_lock` while updating views : their callbacks (play/next...) lock it themselves.
	update_queue_views();
	update_lyrics_views();
	update_like_status();
	update_playlist_popup_views();

	if (var_need_refresh || !var_eco_mode) {
		var_need_refresh = false;
		Draw_frame_ready();
		video_draw_top_screen();

		Draw_screen_ready(2, DEFAULT_BACK_COLOR);

		main_view->draw();
		Bar::draw_notice(240 - TAB_SELECTOR_HEIGHT);
		draw_overlay_menu(240 - TAB_SELECTOR_HEIGHT - OVERLAY_MENU_ICON_SIZE);
		equalizer_popup_view->draw();
		playlist_popup_view->draw();

		if (Util_expl_query_show_flag()) {
			Util_expl_draw();
		}
		if (Util_err_query_error_show_flag()) {
			Util_err_draw();
		}
		Draw_touch_pos();
		Draw_apply_draw();
	} else {
		gspWaitForVBlank();
	}

	if (Util_err_query_error_show_flag()) {
		Util_err_main(key);
	} else if (Util_expl_query_show_flag()) {
		Util_expl_main(key);
	} else {
		update_overlay_menu(&key);
		if (equalizer_popup_view->is_visible) {
			equalizer_popup_view->update(key);
		} else if (playlist_popup_view->is_visible) {
			playlist_popup_view->update(key);
		} else {
			main_view->update(key);
		}
		// "add to playlist" popup actions (one change at a time)
		bool playlist_edit_running =
		    is_async_task_running(toggle_playlist_option) || is_async_task_running(create_playlist);
		if (clicked_playlist_option != -1) {
			if (!playlist_edit_running) {
				queue_async_task(toggle_playlist_option, (void *)(size_t)clicked_playlist_option);
			}
			clicked_playlist_option = -1;
		}
		if (new_playlist_requested) {
			new_playlist_requested = false;
			if (!playlist_edit_running) {
				SwkbdState keyboard;
				swkbdInit(&keyboard, SWKBD_TYPE_NORMAL, 2, 150);
				swkbdSetFeatures(&keyboard, SWKBD_DEFAULT_QWERTY | SWKBD_PREDICTIVE_INPUT);
				swkbdSetValidation(&keyboard, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
				swkbdSetHintText(&keyboard, LOCALIZED(NEW_PLAYLIST_NAME).c_str());
				swkbdSetButton(&keyboard, SWKBD_BUTTON_LEFT, LOCALIZED(CANCEL).c_str(), false);
				swkbdSetButton(&keyboard, SWKBD_BUTTON_RIGHT, LOCALIZED(OK).c_str(), true);
				char title[151];
				add_cpu_limit(40);
				video_set_skip_drawing(true);
				auto button_pressed = swkbdInputText(&keyboard, title, 150);
				video_set_skip_drawing(false);
				remove_cpu_limit(40);
				if (button_pressed == SWKBD_BUTTON_RIGHT) {
					small_resource_lock.lock();
					new_playlist_title = title;
					small_resource_lock.unlock();
					queue_async_task(create_playlist, NULL);
				}
				var_need_refresh = true;
			}
		}
		int clicked = queue_clicked_position;
		int remove = queue_remove_position;
		queue_clicked_position = queue_remove_position = -1;

		if (remove != -1) {
			main_view->reset_holding_status(); // the long hold must not turn into a click
			if (remove == MusicQueue::get_current_position()) {
				music_player_show_notice(LOCALIZED(CANNOT_REMOVE_PLAYING));
			} else {
				MusicQueue::remove(remove);
			}
		} else if (clicked != -1) {
			if (clicked != MusicQueue::get_current_position() && MusicQueue::jump_to(clicked)) {
				music_player_play_queue();
			}
		}

		if (key.p_a) {
			toggle_pause();
		} else if ((key.h_x && key.p_b) || (key.h_b && key.p_x)) { // stop
			small_resource_lock.lock();
			vid_play_request = false;
			small_resource_lock.unlock();
		} else if (key.p_b && playlist_popup_view->is_visible) {
			playlist_popup_view->set_is_visible(false);
			var_need_refresh = true;
		} else if (key.p_b) {
			global_intent.next_scene = SceneType::BACK;
		} else if (key.p_y && !key.h_select) { // Select + Y / X are debug shortcuts
			MusicQueue::set_shuffle(!MusicQueue::get_shuffle());
			var_need_refresh = true;
		} else if (key.p_x && !key.h_select) {
			MusicQueue::cycle_repeat();
			var_need_refresh = true;
		} else if (key.p_zl) {
			music_player_prev();
		} else if (key.p_zr) {
			music_player_next();
		} else if (key.p_d_right || key.p_d_left) {
			if (network_decoder.ready) {
				double pos = vid_current_pos + (key.p_d_right ? 10 : -10);
				pos = std::max<double>(0, std::min<double>(vid_duration, pos));
				send_seek_request(pos);
			}
		}
	}
}
