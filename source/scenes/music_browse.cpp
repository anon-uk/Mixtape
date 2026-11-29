#include "headers.hpp"
#include <vector>
#include <string>
#include <map>
#include <memory>

#include "scenes/music_browse.hpp"
#include "scenes/video_player.hpp"
#include "music/music_parser.hpp"
#include "music/queue.hpp"
#include "music/downloads.hpp"
#include "oauth/oauth.hpp"
#include "ui/overlay.hpp"
#include "ui/colors.hpp"
#include "ui/ui.hpp"
#include "network_decoder/thumbnail_loader.hpp"
#include "util/async_task.hpp"

#define MAX_THUMBNAIL_LOAD_REQUEST 12
#define HEADER_HEIGHT 82
#define HEADER_ART_SIZE 68
#define ITEM_HEIGHT 46
#define BUTTON_HEIGHT 26
#define COLLECTION_CACHE_MAX 8

namespace MusicBrowse {
bool already_init = false;
bool exiting = false;

Mutex resource_lock;
std::string cur_browse_id;
MusicCollection collection;
std::map<std::string, MusicCollection> collection_cache;
int dl_view_version = -1;

int header_art_handle = -1;
// set by view callbacks, processed in MusicBrowse_draw()
int clicked_track = -1;
int long_held_track = -1;
int clicked_release = -1;
int pressed_button = -1; // 0 : play, 1 : shuffle, 2 : all songs, 3 : download all, 4 : sync with YT, 5 : cancel dl

int CONTENT_Y_HIGH = 240;
ScrollView *main_view = NULL;
CustomView *download_banner_view = NULL;
VerticalListView *track_list_view = NULL;
VerticalListView *release_list_view = NULL;
View *bottom_view = NULL;
TextView *toast_view = NULL;
int toast_frames_left = 0;
OverlayDialogView *action_dialog = NULL;
} // namespace MusicBrowse
using namespace MusicBrowse;

static void load_collection(void *);
static void load_more_tracks(void *);
static void download_full_collection(void *);
static void sync_offline_collection(void *);
static void build_views_wo_lock();

static void show_toast(const std::string &text) {
	toast_view->set_text(text);
	toast_view->set_is_visible(true);
	toast_frames_left = 100;
	var_need_refresh = true;
}

void MusicBrowse_init(void) {
	logger.info("browse/init", "Initializing...");
	toast_view = (new TextView((320 - 180) / 2, 182, 180, DEFAULT_FONT_INTERVAL + SMALL_MARGIN * 2))
	                 ->set_x_alignment(TextView::XAlign::CENTER)
	                 ->set_text_offset(0, -1)
	                 ->set_get_text_color([]() { return Theme::current().inverse_on_surface; });
	toast_view->set_corner_radius(10.0f);
	toast_view->set_get_background_color([](const View &) { return Theme::current().inverse_surface; });
	toast_view->set_is_visible(false);

	action_dialog = new OverlayDialogView(0, 0, 320, 240);
	action_dialog->set_is_visible(false);

	main_view = new ScrollView(0, 0, 320, 240);
	already_init = true;
}

void MusicBrowse_exit(void) {
	already_init = false;
	exiting = true;
	resource_lock.lock();
	if (header_art_handle != -1) {
		thumbnail_cancel_request(header_art_handle);
		header_art_handle = -1;
	}
	main_view->recursive_delete_subviews();
	download_banner_view = NULL;
	delete main_view;
	main_view = NULL;
	delete toast_view;
	toast_view = NULL;
	if (action_dialog) {
		action_dialog->recursive_delete_subviews();
		delete action_dialog;
		action_dialog = NULL;
	}
	resource_lock.unlock();
	logger.info("browse/exit", "Exited.");
}

void MusicBrowse_suspend(void) {}

static void show_loading_wo_lock() {
	if (header_art_handle != -1) {
		thumbnail_cancel_request(header_art_handle);
		header_art_handle = -1;
	}
	main_view->recursive_delete_subviews();
	download_banner_view = NULL;
	track_list_view = release_list_view = NULL;
	bottom_view = NULL;
	main_view->set_views({(new TextView(0, 0, 320, 40))
	                          ->set_text((std::function<std::string()>)[]() { return LOCALIZED(LOADING); })
	                          ->set_x_alignment(TextView::XAlign::CENTER)});
	main_view->reset();
}

void MusicBrowse_resume(std::string arg) {
	overlay_menu_on_resume();
	if (arg != "") {
		const std::string offline_prefix = MUSIC_OFFLINE_PREFIX;
		bool is_offline = arg.compare(0, offline_prefix.size(), offline_prefix) == 0;
		if (is_offline || arg != cur_browse_id) {
			resource_lock.lock();
			cur_browse_id = arg;
			remove_all_async_tasks_with_type(load_collection);
			remove_all_async_tasks_with_type(load_more_tracks);
			if (is_offline) {
				dl_view_version = Downloads::get_version();
				MusicCollection offline_col;
				if (Downloads::build_offline_collection(arg.substr(offline_prefix.size()), offline_col)) {
					collection = offline_col;
				} else {
					collection = MusicCollection();
					collection.error = LOCALIZED(NO_DOWNLOADS);
				}
				build_views_wo_lock();
				main_view->reset();
			} else {
				show_loading_wo_lock();
				queue_async_task(load_collection, NULL);
			}
			resource_lock.unlock();
		}
	}
	var_need_refresh = true;
}

/* ------------------------------------------------------------------------------------------------------------------ */
// views

enum class PillStyle { PRIMARY, SECONDARY, TERTIARY };

static TextView *make_button(std::function<std::string()> text, double width, int id, PillStyle style) {
	TextView *res = (new TextView(0, 0, width, BUTTON_HEIGHT))
	                    ->set_text(text)
	                    ->set_x_alignment(TextView::XAlign::CENTER)
	                    ->set_font_size(0.45, DEFAULT_FONT_INTERVAL)
	                    ->set_text_offset(0, -1);
	res->set_corner_radius((float)BUTTON_HEIGHT * 0.5f);
	res->set_get_text_color([style]() {
		const auto &t = Theme::current();
		if (style == PillStyle::PRIMARY) {
			return t.on_primary;
		}
		if (style == PillStyle::TERTIARY) {
			return t.on_tertiary_container;
		}
		return t.on_secondary_container;
	});
	res->set_get_background_color([style](const View &view) -> u32 {
		const auto &t = Theme::current();
		u32 base = style == PillStyle::PRIMARY    ? t.primary
		           : style == PillStyle::TERTIARY ? t.tertiary_container
		                                          : t.secondary_container;
		u32 pressed = style == PillStyle::PRIMARY    ? t.primary_container
		              : style == PillStyle::TERTIARY ? t.tertiary
		                                             : t.surface_container_highest;
		return Theme::blend(base, pressed, (float)view.touch_darkness * 0.45f);
	});
	res->set_on_view_released([id](View &) { pressed_button = id; });
	return res;
}

static View *track_to_view(const MusicTrack &track, int index, bool show_album) {
	constexpr int TITLE_WIDTH = 320 - ITEM_HEIGHT - 20;
	std::string subtitle = track.artist;
	if (show_album && !track.album.empty()) {
		subtitle += " • " + track.album;
	}
	std::string local_art = Downloads::get_local_art_path(track.video_id);
	std::string thumbnail = !local_art.empty()
	                            ? local_art
	                            : (track.thumbnail_url.empty() ? music_video_thumbnail_url(track.video_id)
	                                                           : (track.thumbnail_url[0] == '/'
	                                                                  ? track.thumbnail_url
	                                                                  : music_thumbnail_url(track.thumbnail_url, 120)));
	SuccinctVideoView *view = (new SuccinctVideoView(0, 0, 320, ITEM_HEIGHT))
	                              ->set_square_thumbnail(true)
	                              ->set_title_lines(truncate_str(track.title, TITLE_WIDTH, 1, 0.5, 0.5))
	                              ->set_auxiliary_lines(truncate_str(subtitle, TITLE_WIDTH, 1, 0.44, 0.44))
	                              ->set_bottom_right_overlay(track.duration_text)
	                              ->set_thumbnail_url(thumbnail);
	if (Downloads::is_downloaded(track.video_id)) {
		view->set_badge_text(LOCALIZED(OFFLINE_BADGE), true);
	}
	view->set_get_background_color(View::CARD_BACKGROUND);
	view->add_on_long_hold(40, [index](View &) { long_held_track = index; });
	view->set_on_view_released([index](View &) { clicked_track = index; });
	return view;
}

static View *release_to_view(const MusicItem &item, int index) {
	constexpr int TITLE_WIDTH = 320 - ITEM_HEIGHT - 20;
	SuccinctVideoView *view = (new SuccinctVideoView(0, 0, 320, ITEM_HEIGHT))
	                              ->set_square_thumbnail(true)
	                              ->set_title_lines(truncate_str(item.title, TITLE_WIDTH, 1, 0.5, 0.5))
	                              ->set_auxiliary_lines(truncate_str(item.subtitle, TITLE_WIDTH, 1, 0.44, 0.44))
	                              ->set_thumbnail_url(music_thumbnail_url(item.thumbnail_url, 120));
	view->set_get_background_color(View::CARD_BACKGROUND);
	view->set_on_view_released([index](View &) { clicked_release = index; });
	return view;
}

static View *section_title(const std::string &text) {
	return (new TextView(SMALL_MARGIN * 2, 0, 320 - SMALL_MARGIN * 4, DEFAULT_FONT_INTERVAL + SMALL_MARGIN * 2))
	    ->set_text(text)
	    ->set_font_size(0.55, DEFAULT_FONT_INTERVAL + SMALL_MARGIN * 2);
}

static View *make_bottom_view() {
	if (collection.error != "" && collection.tracks.size()) {
		return (new TextView(0, 0, 320, DEFAULT_FONT_INTERVAL * 2))
		    ->set_text(collection.error)
		    ->set_x_alignment(TextView::XAlign::CENTER);
	}
	if (collection.has_more()) {
		return (new TextView(0, 0, 320, DEFAULT_FONT_INTERVAL * 2))
		    ->set_text((std::function<std::string()>)[]() { return LOCALIZED(LOADING); })
		    ->set_x_alignment(TextView::XAlign::CENTER);
	}
	return new EmptyView(0, 0, 320, SMALL_MARGIN * 2);
}

// rebuilds every view from `collection`; should be called while `resource_lock` is locked
static void build_views_wo_lock() {
	main_view->recursive_delete_subviews();
	download_banner_view = NULL;
	if (header_art_handle != -1) {
		thumbnail_cancel_request(header_art_handle);
		header_art_handle = -1;
	}
	if (collection.error != "" && collection.tracks.empty() && collection.releases.empty()) {
		main_view->set_views({(new TextView(0, 0, 320, 40))
		                          ->set_text(collection.error)
		                          ->set_x_alignment(TextView::XAlign::CENTER)});
		track_list_view = release_list_view = NULL;
		bottom_view = NULL;
		return;
	}
	if (collection.thumbnail_url != "") {
		std::string art_url = (collection.thumbnail_url[0] == '/')
		                          ? collection.thumbnail_url
		                          : music_thumbnail_url(collection.thumbnail_url, 120);
		header_art_handle = thumbnail_request(
		    art_url, SceneType::MUSIC_BROWSE, PRIORITY_FOREGROUND * 2,
		    collection.kind == MusicCollection::Kind::ARTIST ? ThumbnailType::ICON : ThumbnailType::ROUNDED_SQUARE);
	}
	auto title_lines = truncate_str(collection.title, 320 - HEADER_ART_SIZE - 30, 2, 0.58, 0.58);
	auto subtitle_lines = truncate_str(collection.subtitle, 320 - HEADER_ART_SIZE - 30, 2, 0.44, 0.44);
	View *header =
	    (new CustomView(0, 0, 320, HEADER_HEIGHT))->set_draw([title_lines, subtitle_lines](const CustomView &view) {
		    const auto &t = Theme::current();
		    Draw_rounded_rect(6, (float)view.y0 + 4, 308, HEADER_HEIGHT - 8, 14.0f, t.surface_container_low);
		    float x = 12.0f;
		    float y = (float)view.y0 + (HEADER_HEIGHT - HEADER_ART_SIZE) * 0.5f;
		    Draw_rounded_rect(x, y, HEADER_ART_SIZE, HEADER_ART_SIZE, 11.0f, t.surface_container_highest);
		    thumbnail_draw(header_art_handle, (int)x, (int)y, HEADER_ART_SIZE, HEADER_ART_SIZE);
		    float tx = x + HEADER_ART_SIZE + 10.0f;
		    float ty = y + 3.0f;
		    for (auto &line : title_lines) {
			    Draw(line, tx, ty, 0.58f, 0.58f, t.on_surface);
			    ty += 16.0f;
		    }
		    ty += 2.0f;
		    for (auto &line : subtitle_lines) {
			    Draw(line, tx, ty, 0.44f, 0.44f, t.on_surface_variant);
			    ty += 13.0f;
		    }
	    });

	std::vector<View *> views = {header};
	bool is_offline_view = cur_browse_id.compare(0, strlen(MUSIC_OFFLINE_PREFIX), MUSIC_OFFLINE_PREFIX) == 0;
	std::string offline_col_id = is_offline_view ? cur_browse_id.substr(strlen(MUSIC_OFFLINE_PREFIX)) : "";
	bool can_sync_offline = is_offline_view && !offline_col_id.empty() && offline_col_id.compare(0, 4, "col_") != 0;
	if (collection.tracks.size()) {
		if (!is_offline_view) {
			views.push_back(
			    (new HorizontalListView(0, 0, BUTTON_HEIGHT))
			        ->set_views({new EmptyView(0, 0, 8, BUTTON_HEIGHT),
			                     make_button([]() { return LOCALIZED(PLAY_ALL); }, 96, 0, PillStyle::PRIMARY),
			                     new EmptyView(0, 0, 8, BUTTON_HEIGHT),
			                     make_button([]() { return LOCALIZED(SHUFFLE); }, 96, 1, PillStyle::SECONDARY),
			                     new EmptyView(0, 0, 8, BUTTON_HEIGHT),
			                     make_button([]() { return "↓ " + LOCALIZED(DOWNLOAD_ALL); }, 96, 3,
			                                 PillStyle::TERTIARY)}));
		} else if (can_sync_offline) {
			views.push_back(
			    (new HorizontalListView(0, 0, BUTTON_HEIGHT))
			        ->set_views({new EmptyView(0, 0, 8, BUTTON_HEIGHT),
			                     make_button([]() { return LOCALIZED(PLAY_ALL); }, 96, 0, PillStyle::PRIMARY),
			                     new EmptyView(0, 0, 8, BUTTON_HEIGHT),
			                     make_button([]() { return LOCALIZED(SHUFFLE); }, 96, 1, PillStyle::SECONDARY),
			                     new EmptyView(0, 0, 8, BUTTON_HEIGHT),
			                     make_button([]() { return "↻ " + LOCALIZED(SYNC); }, 96, 4, PillStyle::TERTIARY)}));
		} else {
			views.push_back(
			    (new HorizontalListView(0, 0, BUTTON_HEIGHT))
			        ->set_views({new EmptyView(0, 0, 8, BUTTON_HEIGHT),
			                     make_button([]() { return LOCALIZED(PLAY_ALL); }, 148, 0, PillStyle::PRIMARY),
			                     new EmptyView(0, 0, 8, BUTTON_HEIGHT),
			                     make_button([]() { return LOCALIZED(SHUFFLE); }, 148, 1, PillStyle::SECONDARY)}));
		}
		views.push_back(new EmptyView(0, 0, 320, SMALL_MARGIN * 2));
	} else if (can_sync_offline) {
		views.push_back(
		    (new HorizontalListView(0, 0, BUTTON_HEIGHT))
		        ->set_views({new EmptyView(0, 0, 8, BUTTON_HEIGHT),
		                     make_button([]() { return "↻ " + LOCALIZED(SYNC); }, 120, 4, PillStyle::TERTIARY)}));
		views.push_back(new EmptyView(0, 0, 320, SMALL_MARGIN * 2));
	}

	// Live playlist download progress + ETA banner (collapses to 0px when idle; updates in-place with zero view rebuilds)
	{
		struct DlBannerCache {
			std::string last_raw_title;
			std::string truncated_title;
		};
		auto cache = std::make_shared<DlBannerCache>();
		auto init_st = Downloads::get_active_status();
		bool init_active = init_st.active || init_st.queued_count > 0;
		download_banner_view =
		    (new CustomView(0, 0, 320, init_active ? 60.0f : 0.0f))
		        ->set_draw([cache](const CustomView &v) {
			        auto st = Downloads::get_active_status();
			        if (!st.active && st.queued_count <= 0) {
				        return;
			        }
			        const auto &t = Theme::current();
			        Draw_rounded_rect(6, (float)v.y0, 308, 56, 12.0f, t.tertiary_container);
			        float bar_prog = (st.batch_total > 1) ? st.batch_progress : st.progress;
			        int pct = (int)(st.progress * 100.0f);
			        std::string hdr = LOCALIZED(DOWNLOADING) + " (" + std::to_string(pct) + "%)";
			        if (st.batch_total > 1) {
				        int cur_idx = std::min(st.batch_total, st.batch_completed + (st.active ? 1 : 0));
				        hdr += " • " + std::to_string(cur_idx) + "/" + std::to_string(st.batch_total);
			        } else if (st.queued_count > 1) {
				        hdr += " • +" + std::to_string(st.queued_count - 1);
			        }
			        std::string raw_title = st.title.empty() ? LOCALIZED(QUEUED) : st.title;
			        if (raw_title != cache->last_raw_title) {
				        cache->last_raw_title = raw_title;
				        auto lines = truncate_str(raw_title, 220, 1, 0.46, 0.46);
				        cache->truncated_title = lines.empty() ? raw_title : lines[0];
			        }
			        std::string eta_str;
			        if (st.eta_seconds >= 0) {
				        eta_str = Downloads::format_eta(st.eta_seconds) + " " + LOCALIZED(ETA_LEFT);
				        if (st.bytes_per_sec >= 1024) {
					        eta_str += " • " + Downloads::format_bytes(st.bytes_per_sec) + "/s";
				        }
			        } else {
				        eta_str = LOCALIZED(ESTIMATING_ETA);
			        }
			        Draw(hdr, 14, (float)v.y0 + 4, 0.42f, 0.42f, t.on_tertiary_container);
			        Draw(cache->truncated_title, 14, (float)v.y0 + 17, 0.45f, 0.45f, t.on_tertiary_container);
			        Draw(eta_str, 14, (float)v.y0 + 31, 0.40f, 0.40f, t.on_tertiary_container);
			        Draw_pill(14, (float)v.y0 + 45, 220, 5, t.surface_container_highest);
			        float fw = std::max(5.0f, 220.0f * bar_prog);
			        Draw_pill(14, (float)v.y0 + 45, std::min(220.0f, fw), 5, t.tertiary);
			        Draw_pill(242, (float)v.y0 + 17, 64, 22, t.error_container);
			        Draw_x_centered(LOCALIZED(CANCEL), 242, 306, (float)v.y0 + 21, 0.42f, 0.42f,
			                        t.on_error_container);
		        })
		        ->set_update([](CustomView &v, Hid_info key) {
			        if (v.is_visible && key.p_touch && key.touch_x >= 240 && key.touch_x <= 308 &&
			            key.touch_y >= v.y0 + 12 && key.touch_y <= v.y0 + 44) {
				        pressed_button = 5;
			        }
		        });
		download_banner_view->set_is_visible(init_active)->set_is_touchable(init_active);
		views.push_back(download_banner_view);
	}

	bool is_artist = collection.kind == MusicCollection::Kind::ARTIST;
	if (is_artist && collection.tracks.size()) {
		views.push_back(section_title(LOCALIZED(TOP_SONGS)));
	}
	track_list_view = (new VerticalListView(0, 0, 320))
	                      ->set_margin(SMALL_MARGIN)
	                      ->enable_thumbnail_request_update(MAX_THUMBNAIL_LOAD_REQUEST, SceneType::MUSIC_BROWSE);
	for (size_t i = 0; i < collection.tracks.size(); i++) {
		track_list_view->views.push_back(
		    track_to_view(collection.tracks[i], i, collection.kind != MusicCollection::Kind::ALBUM));
	}
	views.push_back(track_list_view);

	release_list_view = NULL;
	if (is_artist) {
		if (collection.all_songs_browse_id != "") {
			views.push_back(new EmptyView(0, 0, 320, SMALL_MARGIN));
			views.push_back((new HorizontalListView(0, 0, BUTTON_HEIGHT))
			                    ->set_views({new EmptyView(0, 0, 8, BUTTON_HEIGHT),
			                                 make_button([]() { return LOCALIZED(ALL_SONGS); }, 148, 2,
			                                             PillStyle::SECONDARY)}));
		}
		if (collection.releases.size()) {
			views.push_back(section_title(LOCALIZED(ALBUMS_AND_SINGLES)));
			release_list_view = (new VerticalListView(0, 0, 320))
			                        ->set_margin(SMALL_MARGIN)
			                        ->enable_thumbnail_request_update(MAX_THUMBNAIL_LOAD_REQUEST, SceneType::MUSIC_BROWSE);
			for (size_t i = 0; i < collection.releases.size(); i++) {
				release_list_view->views.push_back(release_to_view(collection.releases[i], i));
			}
			views.push_back(release_list_view);
		}
	}
	bottom_view = make_bottom_view();
	views.push_back(bottom_view);
	main_view->set_views(views);
	main_view->set_on_child_drawn(views.size() - 1, [](const ScrollView &, int) {
		if (collection.has_more() && collection.error == "" && !is_async_task_running(load_collection) &&
		    !is_async_task_running(load_more_tracks)) {
			queue_async_task(load_more_tracks, NULL);
		}
	});
}

/* ------------------------------------------------------------------------------------------------------------------ */
// async tasks

static void load_collection(void *) {
	resource_lock.lock();
	std::string browse_id = cur_browse_id;
	bool cached = collection_cache.count(browse_id);
	MusicCollection result;
	if (cached) {
		result = collection_cache[browse_id];
	}
	resource_lock.unlock();

	if (!cached) {
		add_cpu_limit(ADDITIONAL_CPU_LIMIT);
		const std::string account_prefix = MUSIC_ACCOUNT_PREFIX;
		if (browse_id.compare(0, account_prefix.size(), account_prefix) == 0) {
			result = music_load_account_playlist(browse_id.substr(account_prefix.size()));
		} else {
			result = music_load_collection(browse_id);
		}
		remove_cpu_limit(ADDITIONAL_CPU_LIMIT);
	}

	resource_lock.lock();
	if (exiting || browse_id != cur_browse_id) {
		resource_lock.unlock();
		return;
	}
	collection = result;
	if (result.error == "" && !result.from_account) {
		if (collection_cache.size() >= COLLECTION_CACHE_MAX) {
			collection_cache.clear();
		}
		collection_cache[browse_id] = result;
	}
	build_views_wo_lock();
	main_view->reset();
	var_need_refresh = true;
	resource_lock.unlock();
}

static void load_more_tracks(void *) {
	resource_lock.lock();
	MusicCollection result = collection;
	resource_lock.unlock();

	add_cpu_limit(ADDITIONAL_CPU_LIMIT);
	result.load_more();
	remove_cpu_limit(ADDITIONAL_CPU_LIMIT);

	resource_lock.lock();
	if (exiting || result.browse_id != cur_browse_id || !track_list_view) {
		resource_lock.unlock();
		return;
	}
	for (size_t i = collection.tracks.size(); i < result.tracks.size(); i++) {
		track_list_view->views.push_back(
		    track_to_view(result.tracks[i], i, result.kind != MusicCollection::Kind::ALBUM));
	}
	collection = result;
	if (!collection.from_account) {
		collection_cache[collection.browse_id] = collection;
	}
	View *new_bottom_view = make_bottom_view();
	for (auto &view : main_view->views) {
		if (view == bottom_view) {
			delete view;
			view = new_bottom_view;
		}
	}
	bottom_view = new_bottom_view;
	var_need_refresh = true;
	resource_lock.unlock();
}

// Loads all continuation pages of the currently viewed playlist/album and queues every track for offline download.
static void download_full_collection(void *) {
	resource_lock.lock();
	MusicCollection result = collection;
	std::string browse_id = cur_browse_id;
	resource_lock.unlock();

	add_cpu_limit(ADDITIONAL_CPU_LIMIT);
	int pages = 0;
	while (!exiting && result.has_more() && result.error.empty() && pages < 20) {
		size_t prev_count = result.tracks.size();
		result.load_more();
		pages++;
		if (result.tracks.size() <= prev_count) {
			break;
		}
		usleep(10000);
	}
	remove_cpu_limit(ADDITIONAL_CPU_LIMIT);

	if (exiting) {
		return;
	}
	int queued = Downloads::enqueue_collection(result);

	resource_lock.lock();
	if (!exiting && browse_id == cur_browse_id) {
		if (result.tracks.size() > collection.tracks.size() && track_list_view) {
			for (size_t i = collection.tracks.size(); i < result.tracks.size(); i++) {
				track_list_view->views.push_back(
				    track_to_view(result.tracks[i], i, result.kind != MusicCollection::Kind::ALBUM));
			}
			collection = result;
			if (!collection.from_account) {
				collection_cache[collection.browse_id] = collection;
			}
		}
		if (queued > 0) {
			show_toast(std::to_string(queued) + " " + LOCALIZED(SONGS_LOWER) + " " + LOCALIZED(QUEUED));
		} else {
			show_toast(LOCALIZED(ALREADY_DOWNLOADED));
		}
	}
	resource_lock.unlock();
}

// Re-fetches a saved offline playlist/album from YouTube Music, updates its track list, and downloads any new songs.
static void sync_offline_collection(void *) {
	resource_lock.lock();
	std::string browse_id = cur_browse_id;
	resource_lock.unlock();

	const std::string offline_prefix = MUSIC_OFFLINE_PREFIX;
	if (browse_id.compare(0, offline_prefix.size(), offline_prefix) != 0) {
		return;
	}
	std::string source_id = browse_id.substr(offline_prefix.size());
	const std::string account_prefix = MUSIC_ACCOUNT_PREFIX;

	add_cpu_limit(ADDITIONAL_CPU_LIMIT);
	MusicCollection fresh;
	if (source_id.compare(0, account_prefix.size(), account_prefix) == 0) {
		fresh = music_load_account_playlist(source_id.substr(account_prefix.size()));
	} else {
		fresh = music_load_collection(source_id);
	}
	int pages = 0;
	while (!exiting && fresh.has_more() && fresh.error.empty() && pages < 20) {
		size_t prev_count = fresh.tracks.size();
		fresh.load_more();
		pages++;
		if (fresh.tracks.size() <= prev_count) {
			break;
		}
		usleep(10000);
	}
	remove_cpu_limit(ADDITIONAL_CPU_LIMIT);

	if (exiting) {
		return;
	}
	if (!fresh.error.empty() || fresh.tracks.empty()) {
		resource_lock.lock();
		if (!exiting && browse_id == cur_browse_id) {
			show_toast(fresh.error.empty() ? LOCALIZED(ACTION_FAILED) : fresh.error);
		}
		resource_lock.unlock();
		return;
	}

	int queued = Downloads::enqueue_collection(fresh);

	resource_lock.lock();
	if (!exiting && browse_id == cur_browse_id) {
		MusicCollection offline_col;
		if (Downloads::build_offline_collection(source_id, offline_col)) {
			collection = offline_col;
			dl_view_version = Downloads::get_version();
			build_views_wo_lock();
		}
		if (queued > 0) {
			show_toast(LOCALIZED(SYNCED) + " • +" + std::to_string(queued) + " " + LOCALIZED(QUEUED));
		} else {
			show_toast(LOCALIZED(SYNCED) + " • " + LOCALIZED(UP_TO_DATE));
		}
	}
	resource_lock.unlock();
}

/* ------------------------------------------------------------------------------------------------------------------ */

// should be called while `resource_lock` is locked
static void process_actions_wo_lock() {
	if (long_held_track != -1) {
		int index = long_held_track;
		long_held_track = clicked_track = -1;
		main_view->reset_holding_status();
		if (index < (int)collection.tracks.size()) {
			MusicTrack tr = collection.tracks[index];
			if (collection.kind == MusicCollection::Kind::ALBUM && tr.thumbnail_url.empty() &&
			    !collection.thumbnail_url.empty()) {
				tr.thumbnail_url = collection.thumbnail_url;
			}
			bool saved = Downloads::is_downloaded(tr.video_id);
			auto title_lines = truncate_str(tr.title.empty() ? tr.video_id : tr.title, 220, 1, 0.5, 0.5);
			std::string title = title_lines.empty() ? tr.video_id : title_lines[0];
			action_dialog->get_message_view()->set_text(title)->update_y_range(0, 30);
			action_dialog->set_buttons<std::function<std::string()>>(
			    {[]() { return LOCALIZED(PLAY_NEXT); },
			     [saved]() { return saved ? LOCALIZED(DELETE_DOWNLOAD) : LOCALIZED(DOWNLOAD); }},
			    [tr, saved](OverlayDialogView &, int btn) {
				    if (btn == 0) {
					    bool was_empty = !MusicQueue::has_current();
					    MusicQueue::add_next(tr);
					    if (was_empty) {
						    music_player_play_queue();
					    }
					    show_toast(LOCALIZED(ADDED_TO_QUEUE));
				    } else if (btn == 1) {
					    if (saved) {
						    Downloads::delete_track(tr.video_id);
						    show_toast(LOCALIZED(DOWNLOAD_REMOVED));
					    } else if (Downloads::enqueue_track(tr)) {
						    show_toast(LOCALIZED(DOWNLOAD_QUEUED));
					    } else {
						    show_toast(LOCALIZED(DOWNLOADING));
					    }
				    }
				    return true;
			    });
			action_dialog->set_is_visible(true);
			var_need_refresh = true;
		}
	}
	if (clicked_track != -1) {
		int index = clicked_track;
		clicked_track = -1;
		if (index < (int)collection.tracks.size()) {
			MusicQueue::set(collection.tracks, index);
			music_player_play_queue();
			global_intent.next_scene = SceneType::VIDEO_PLAYER;
			global_intent.arg = "";
		}
	}
	if (pressed_button == 0 || pressed_button == 1) {
		bool shuffle = pressed_button == 1;
		pressed_button = -1;
		if (collection.tracks.size()) {
			MusicQueue::set_shuffle(shuffle);
			int start = shuffle ? rand() % collection.tracks.size() : 0;
			MusicQueue::set(collection.tracks, start);
			music_player_play_queue();
			global_intent.next_scene = SceneType::VIDEO_PLAYER;
			global_intent.arg = "";
		}
	} else if (pressed_button == 2) {
		pressed_button = -1;
		if (collection.all_songs_browse_id != "") {
			global_intent.next_scene = SceneType::MUSIC_BROWSE;
			global_intent.arg = collection.all_songs_browse_id;
		}
	} else if (pressed_button == 3) {
		pressed_button = -1;
		if (collection.has_more()) {
			if (!is_async_task_running(download_full_collection)) {
				show_toast(LOCALIZED(LOADING));
				queue_async_task(download_full_collection, NULL);
			}
		} else {
			int queued = Downloads::enqueue_collection(collection);
			if (queued > 0) {
				show_toast(std::to_string(queued) + " " + LOCALIZED(SONGS_LOWER) + " " + LOCALIZED(QUEUED));
			} else {
				show_toast(LOCALIZED(ALREADY_DOWNLOADED));
			}
		}
	} else if (pressed_button == 4) {
		pressed_button = -1;
		const std::string offline_prefix = MUSIC_OFFLINE_PREFIX;
		std::string source_id = cur_browse_id.compare(0, offline_prefix.size(), offline_prefix) == 0
		                            ? cur_browse_id.substr(offline_prefix.size())
		                            : "";
		const std::string account_prefix = MUSIC_ACCOUNT_PREFIX;
		bool needs_account = source_id.compare(0, account_prefix.size(), account_prefix) == 0;
		if (needs_account && !OAuth::is_authenticated()) {
			show_toast(LOCALIZED(ACTION_FAILED));
		} else if (!is_async_task_running(sync_offline_collection)) {
			show_toast(LOCALIZED(SYNCING));
			queue_async_task(sync_offline_collection, NULL);
		}
	} else if (pressed_button == 5) {
		pressed_button = -1;
		Downloads::cancel_pending();
		show_toast(LOCALIZED(DOWNLOAD_CANCELLED));
	}
	if (clicked_release != -1) {
		int index = clicked_release;
		clicked_release = -1;
		if (index < (int)collection.releases.size()) {
			global_intent.next_scene = SceneType::MUSIC_BROWSE;
			global_intent.arg = collection.releases[index].browse_id;
		}
	}
}

void MusicBrowse_draw(void) {
	Hid_info key;
	Util_hid_query_key_state(&key);

	thumbnail_set_active_scene(SceneType::MUSIC_BROWSE);

	// Reactively refresh offline playlist view when tracks finish downloading or are deleted
	const std::string offline_prefix = MUSIC_OFFLINE_PREFIX;
	if (cur_browse_id.compare(0, offline_prefix.size(), offline_prefix) == 0) {
		int cur_dl_ver = Downloads::get_version();
		if (cur_dl_ver != dl_view_version) {
			resource_lock.lock();
			double prev_scroll = main_view->get_offset();
			dl_view_version = cur_dl_ver;
			MusicCollection offline_col;
			if (Downloads::build_offline_collection(cur_browse_id.substr(offline_prefix.size()), offline_col)) {
				collection = offline_col;
			} else {
				collection = MusicCollection();
				collection.error = LOCALIZED(NO_DOWNLOADS);
			}
			build_views_wo_lock();
			main_view->set_offset(prev_scroll);
			var_need_refresh = true;
			resource_lock.unlock();
		}
	}

	// Keep the live download progress + ETA banner height in sync without rebuilding views
	{
		auto st = Downloads::get_active_status();
		bool show_dl_banner = st.active || st.queued_count > 0;
		resource_lock.lock();
		if (download_banner_view) {
			float want_h = show_dl_banner ? 60.0f : 0.0f;
			if (download_banner_view->is_visible != show_dl_banner || download_banner_view->get_height() != want_h) {
				download_banner_view->set_height(want_h);
				download_banner_view->set_is_visible(show_dl_banner)->set_is_touchable(show_dl_banner);
				var_need_refresh = true;
			}
		}
		resource_lock.unlock();
	}

	bool video_playing_bar_show = video_is_playing();
	CONTENT_Y_HIGH = video_playing_bar_show ? 240 - VIDEO_PLAYING_BAR_HEIGHT : 240;
	main_view->update_y_range(0, CONTENT_Y_HIGH);

	if (toast_frames_left > 0 && --toast_frames_left == 0) {
		toast_view->set_is_visible(false);
		var_need_refresh = true;
	}

	if (var_need_refresh || !var_eco_mode) {
		var_need_refresh = false;
		Draw_frame_ready();
		video_draw_top_screen();

		Draw_screen_ready(2, DEFAULT_BACK_COLOR);

		resource_lock.lock();
		main_view->draw();
		if (toast_frames_left > 0) {
			toast_view->draw();
		}
		if (action_dialog && action_dialog->is_visible) {
			action_dialog->draw();
		}
		resource_lock.unlock();

		if (video_playing_bar_show) {
			video_draw_playing_bar();
		}
		draw_overlay_menu(video_playing_bar_show ? 240 - OVERLAY_MENU_ICON_SIZE - VIDEO_PLAYING_BAR_HEIGHT
		                                         : 240 - OVERLAY_MENU_ICON_SIZE);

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
	} else if (action_dialog && action_dialog->is_visible) {
		resource_lock.lock();
		action_dialog->update(key);
		resource_lock.unlock();
	} else {
		update_overlay_menu(&key);

		resource_lock.lock();
		main_view->update(key);
		process_actions_wo_lock();
		resource_lock.unlock();

		if (video_playing_bar_show) {
			video_update_playing_bar(key);
		}
		if (key.p_b) {
			global_intent.next_scene = SceneType::BACK;
		}
	}
}
