#include "headers.hpp"
#include <vector>
#include <string>
#include <memory>

#include "scenes/home.hpp"
#include "scenes/search.hpp"
#include "scenes/video_player.hpp"
#include "ui/ui.hpp"
#include "ui/overlay.hpp"
#include "network_decoder/thumbnail_loader.hpp"
#include "util/async_task.hpp"
#include "music/music_parser.hpp"
#include "music/queue.hpp"
#include "music/downloads.hpp"
#include "oauth/oauth.hpp"

#define MAX_THUMBNAIL_LOAD_REQUEST 12
#define TOP_HEIGHT 28
#define LIBRARY_ITEM_HEIGHT 46
#define DOWNLOAD_ITEM_HEIGHT 46

#define HOME_TAB_FEED 0
#define HOME_TAB_DOWNLOADS 1
#define HOME_TAB_LIBRARY 2

namespace Home {
bool thread_suspend = false;
bool already_init = false;
bool exiting = false;

Mutex resource_lock;

MusicHomeResult home_info; // YouTube Music home shelves
bool home_feed_requested = false;
// clicked home item, processed in Home_draw()
int clicked_shelf = -1;
int clicked_item = -1;
int long_held_shelf = -1;
int long_held_item = -1;

// Downloads tab state
std::vector<Downloads::DownloadedTrack> dl_tracks;
std::vector<Downloads::DownloadedCollection> dl_collections;
int dl_view_version = -1;
int dl_clicked_track = -1;
int dl_long_held_track = -1;
int dl_clicked_collection = -1;
int dl_long_held_collection = -1;
int dl_action_button = -1; // 0 : Play All, 1 : Shuffle, 2 : Cancel active downloads

int CONTENT_Y_HIGH = 240; // changes according to whether the playing bar is drawn or not

VerticalListView *main_view = NULL;
TabView *main_tab_view = NULL;
ScrollView *home_tab_view = NULL;
VerticalListView *home_list_view = NULL;
View *home_bottom_view = NULL;

ScrollView *downloads_tab_view = NULL;
VerticalListView *downloads_list_view = NULL;
VerticalListView *downloads_col_list_view = NULL;
OverlayDialogView *action_dialog = NULL;

// Library tab : the signed-in user's playlists (loaded the first time the tab is shown)
MusicLibraryResult library_info;
bool library_loaded = false;    // library_info is up to date for the current sign-in state
bool library_signed_in = false; // sign-in state the Library tab was built for
int clicked_library = -1;       // 0 : Liked Music, i + 1 : library_info.playlists[i]
ScrollView *library_tab_view = NULL;
VerticalListView *library_list_view = NULL;
View *library_bottom_view = NULL;
}; // namespace Home
using namespace Home;

static void load_home_page(void *);
static void load_library(void *);
static void update_home_bottom_view(bool loading);
static void update_library_views(bool loading);
static void update_downloads_views_wo_lock();

static void request_reload() {
	if (!is_async_task_running(load_home_page)) {
		queue_async_task(load_home_page, NULL);
	}
}
static void request_library_reload() {
	if (OAuth::is_authenticated() && !is_async_task_running(load_library)) {
		queue_async_task(load_library, NULL);
	} else if (library_tab_view) {
		library_tab_view->finish_pull_refresh();
	}
}

static TextView *make_pill_button(std::function<std::string()> text, double width, double height, bool primary,
                                  std::function<void()> on_press) {
	TextView *btn = (new TextView(0, 0, width, height))
	                    ->set_text(text)
	                    ->set_x_alignment(TextView::XAlign::CENTER)
	                    ->set_font_size(0.46, DEFAULT_FONT_INTERVAL)
	                    ->set_text_offset(0, -1);
	btn->set_corner_radius((float)height * 0.5f);
	btn->set_get_text_color([primary]() {
		const auto &t = Theme::current();
		return primary ? t.on_primary : t.on_secondary_container;
	});
	btn->set_get_background_color([primary](const View &view) {
		const auto &t = Theme::current();
		u32 base = primary ? t.primary : t.secondary_container;
		u32 pressed = primary ? t.primary_container : t.surface_container_highest;
		return Theme::blend(base, pressed, (float)view.touch_darkness * 0.45f);
	});
	btn->set_on_view_released([on_press](View &) { on_press(); });
	return btn;
}

void Home_init(void) {
	logger.info("home/init", "Initializing...");

	exiting = false;
	home_list_view = (new VerticalListView(0, 0, 320))
	                     ->set_margin(SMALL_MARGIN)
	                     ->enable_thumbnail_request_update(MAX_THUMBNAIL_LOAD_REQUEST, SceneType::HOME);
	home_bottom_view = new EmptyView(0, 0, 320, 0);
	home_tab_view = (new ScrollView(0, 0, 320, 0))
	                    ->set_views({home_list_view, home_bottom_view})
	                    ->set_pull_to_refresh(!var_disable_pull_to_refresh, request_reload);

	// Auto-select Downloads tab on launch if Wi-Fi is off and offline tracks exist
	int initial_tab = (var_wifi_state != 2 && Downloads::get_track_count() > 0) ? HOME_TAB_DOWNLOADS : HOME_TAB_FEED;

	downloads_tab_view = new ScrollView(0, 0, 320, 0);
	dl_view_version = -1;
	if (initial_tab == HOME_TAB_DOWNLOADS) {
		update_downloads_views_wo_lock();
	}

	library_list_view = (new VerticalListView(0, 0, 320))
	                        ->set_margin(SMALL_MARGIN)
	                        ->enable_thumbnail_request_update(MAX_THUMBNAIL_LOAD_REQUEST, SceneType::HOME);
	library_bottom_view = new EmptyView(0, 0, 320, 0);
	library_tab_view = (new ScrollView(0, 0, 320, 0))
	                       ->set_views({library_list_view, library_bottom_view})
	                       ->set_pull_to_refresh(!var_disable_pull_to_refresh, request_library_reload);
	library_loaded = false;
	library_signed_in = OAuth::is_authenticated();
	update_library_views(false);

	main_tab_view = (new TabView(0, 0, 320, CONTENT_Y_HIGH - TOP_HEIGHT))
	                    ->set_tab_font_size(0.45)
	                    ->set_views({home_tab_view, downloads_tab_view, library_tab_view}, initial_tab)
	                    ->set_tab_texts<std::function<std::string()>>({[]() { return LOCALIZED(HOME); },
	                                                                   []() { return LOCALIZED(DOWNLOADS); },
	                                                                   []() { return LOCALIZED(LIBRARY); }});
	main_tab_view->tab_selector_height = 22;

	main_view = (new VerticalListView(0, 0, 320))
	                ->set_views({(new CustomView(0, 0, 320, TOP_HEIGHT))
	                                 ->set_draw([](const CustomView &) { return Search_get_search_bar_view()->draw(); })
	                                 ->set_update([](const CustomView &, Hid_info key) {
		                                 return Search_get_search_bar_view()->update(key);
	                                 }),
	                             main_tab_view})
	                ->set_draw_order({1, 0});

	action_dialog = new OverlayDialogView(0, 0, 320, 240);
	action_dialog->set_is_visible(false);

	home_feed_requested = false;
	if (var_wifi_state == 2) {
		home_feed_requested = true;
		queue_async_task(load_home_page, NULL);
	} else {
		home_info.error = LOCALIZED(OFFLINE_MODE_HINT);
		update_home_bottom_view(false);
	}

	Home_resume("");
	already_init = true;
}
void Home_exit(void) {
	already_init = false;
	thread_suspend = false;
	exiting = true;

	resource_lock.lock();
	main_view->recursive_delete_subviews();
	delete main_view;
	main_view = NULL;
	main_tab_view = NULL;
	home_tab_view = NULL;
	home_list_view = NULL;
	home_bottom_view = NULL;
	downloads_tab_view = NULL;
	downloads_list_view = NULL;
	downloads_col_list_view = NULL;
	library_tab_view = NULL;
	library_list_view = NULL;
	library_bottom_view = NULL;
	if (action_dialog) {
		action_dialog->recursive_delete_subviews();
		delete action_dialog;
		action_dialog = NULL;
	}
	resource_lock.unlock();

	logger.info("home/exit", "Exited.");
}
void Home_suspend(void) { thread_suspend = true; }

void Home_update_pull_to_refresh(void) {
	if (!already_init) {
		return;
	}
	resource_lock.lock();
	home_tab_view->set_pull_to_refresh(!var_disable_pull_to_refresh, request_reload);
	library_tab_view->set_pull_to_refresh(!var_disable_pull_to_refresh, request_library_reload);
	update_home_bottom_view(is_async_task_running(load_home_page));
	update_library_views(is_async_task_running(load_library));
	resource_lock.unlock();
	var_need_refresh = true;
}

void Home_resume(std::string arg) {
	(void)arg;
	overlay_menu_on_resume();
	thread_suspend = false;
	var_need_refresh = true;

	// signed in or out in the settings : the library is reloaded when the tab is shown
	if (already_init && OAuth::is_authenticated() != library_signed_in) {
		resource_lock.lock();
		library_signed_in = OAuth::is_authenticated();
		library_loaded = false;
		library_info = MusicLibraryResult();
		update_library_views(false);
		resource_lock.unlock();
	}
}

// Rebuilds the Downloads tab from Downloads manager state; called under `resource_lock`
static void update_downloads_views_wo_lock() {
	int ver = Downloads::get_version();
	if (ver == dl_view_version) {
		return;
	}
	dl_view_version = ver;
	dl_tracks = Downloads::get_tracks();
	dl_collections = Downloads::get_collections();
	auto active = Downloads::get_active_status();

	double prev_scroll = downloads_tab_view->get_offset();
	downloads_tab_view->recursive_delete_subviews();
	downloads_list_view = NULL;
	downloads_col_list_view = NULL;

	std::vector<View *> views;
	views.push_back(new EmptyView(0, 0, 320, 4));

	// Active download card (live progress + playlist ETA + Cancel button; updates in-place without rebuilding views)
	if (active.active || active.queued_count > 0) {
		struct BannerCache {
			std::string last_raw_title;
			std::string truncated_title;
		};
		auto cache = std::make_shared<BannerCache>();
		CustomView *banner =
		    (new CustomView(0, 0, 320, 60))
		        ->set_draw([cache](const CustomView &v) {
			        const auto &t = Theme::current();
			        auto st = Downloads::get_active_status();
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
			        // Cancel pill on the right
			        Draw_pill(242, (float)v.y0 + 17, 64, 22, t.error_container);
			        Draw_x_centered(LOCALIZED(CANCEL), 242, 306, (float)v.y0 + 21, 0.42f, 0.42f,
			                        t.on_error_container);
		        })
		        ->set_update([](CustomView &v, Hid_info key) {
			        if (key.p_touch && key.touch_x >= 240 && key.touch_x <= 308 &&
			            key.touch_y >= v.y0 + 12 && key.touch_y <= v.y0 + 44) {
				        dl_action_button = 2;
			        }
		        });
		views.push_back(banner);
	}

	if (dl_tracks.empty() && dl_collections.empty()) {
		// Material 3 empty-state card
		CustomView *empty_card = (new CustomView(0, 0, 320, 96))->set_draw([](const CustomView &v) {
			const auto &t = Theme::current();
			Draw_rounded_rect(12, (float)v.y0 + 10, 296, 80, 16.0f, t.surface_container_low);
			Draw_x_centered(LOCALIZED(NO_DOWNLOADS), 16, 304, (float)v.y0 + 24, 0.56f, 0.56f, t.on_surface);
			auto lines = truncate_str(LOCALIZED(DOWNLOADS_HINT), 272, 3, 0.44f, 0.44f);
			float ly = (float)v.y0 + 46;
			for (const auto &l : lines) {
				Draw_x_centered(l, 16, 304, ly, 0.44f, 0.44f, t.on_surface_variant);
				ly += 13;
			}
		});
		views.push_back(empty_card);
	} else {
		// Summary + Play All / Shuffle pills
		if (!dl_tracks.empty()) {
			std::string summary = std::to_string(dl_tracks.size()) + " " + LOCALIZED(SONGS_LOWER) + " • " +
			                      Downloads::format_bytes(Downloads::get_total_bytes());
			views.push_back((new TextView(SMALL_MARGIN * 2, 0, 320 - SMALL_MARGIN * 4, DEFAULT_FONT_INTERVAL + 4))
			                    ->set_text(summary)
			                    ->set_font_size(0.46, DEFAULT_FONT_INTERVAL + 4)
			                    ->set_get_text_color([]() { return Theme::current().on_surface_variant; }));
			views.push_back(
			    (new HorizontalListView(0, 0, 26))
			        ->set_views({new EmptyView(0, 0, 8, 26),
			                     make_pill_button([]() { return LOCALIZED(PLAY_ALL); }, 148, 26, true,
			                                      []() { dl_action_button = 0; }),
			                     new EmptyView(0, 0, 8, 26),
			                     make_pill_button([]() { return LOCALIZED(SHUFFLE); }, 148, 26, false,
			                                      []() { dl_action_button = 1; })}));
			views.push_back(new EmptyView(0, 0, 320, 6));
		}

		// Saved Albums & Playlists
		if (!dl_collections.empty()) {
			views.push_back((new TextView(SMALL_MARGIN * 2, 0, 320 - SMALL_MARGIN * 4, DEFAULT_FONT_INTERVAL + 6))
			                    ->set_text([]() { return LOCALIZED(SAVED_COLLECTIONS); })
			                    ->set_font_size(0.54, DEFAULT_FONT_INTERVAL + 6));
			downloads_col_list_view = (new VerticalListView(0, 0, 320))
			                              ->set_margin(SMALL_MARGIN)
			                              ->enable_thumbnail_request_update(MAX_THUMBNAIL_LOAD_REQUEST, SceneType::HOME);
			constexpr int TITLE_W = 320 - DOWNLOAD_ITEM_HEIGHT - 20;
			for (size_t i = 0; i < dl_collections.size(); i++) {
				const auto &col = dl_collections[i];
				std::string art = Downloads::get_local_art_path(col.cover_video_id);
				std::string sub = std::to_string(col.track_ids.size()) + " " + LOCALIZED(SONGS_LOWER);
				if (!col.subtitle.empty()) {
					sub = col.subtitle + " • " + sub;
				}
				SuccinctVideoView *v = (new SuccinctVideoView(0, 0, 320, DOWNLOAD_ITEM_HEIGHT))
				                           ->set_square_thumbnail(true)
				                           ->set_title_lines(truncate_str(col.title, TITLE_W, 1, 0.5, 0.5))
				                           ->set_auxiliary_lines(truncate_str(sub, TITLE_W, 1, 0.44, 0.44))
				                           ->set_thumbnail_url(art)
				                           ->set_is_playlist(true);
				v->set_get_background_color(View::CARD_BACKGROUND);
				int idx = (int)i;
				v->set_on_view_released([idx](View &) { dl_clicked_collection = idx; });
				v->add_on_long_hold(40, [idx](View &) { dl_long_held_collection = idx; });
				downloads_col_list_view->views.push_back(v);
			}
			views.push_back(downloads_col_list_view);
			views.push_back(new EmptyView(0, 0, 320, 6));
		}

		// Downloaded Songs
		if (!dl_tracks.empty()) {
			views.push_back((new TextView(SMALL_MARGIN * 2, 0, 320 - SMALL_MARGIN * 4, DEFAULT_FONT_INTERVAL + 6))
			                    ->set_text([]() { return LOCALIZED(DOWNLOADED_SONGS); })
			                    ->set_font_size(0.54, DEFAULT_FONT_INTERVAL + 6));
			downloads_list_view = (new VerticalListView(0, 0, 320))
			                          ->set_margin(SMALL_MARGIN)
			                          ->enable_thumbnail_request_update(MAX_THUMBNAIL_LOAD_REQUEST, SceneType::HOME);
			constexpr int TITLE_W = 320 - DOWNLOAD_ITEM_HEIGHT - 20;
			for (size_t i = 0; i < dl_tracks.size(); i++) {
				const auto &dt = dl_tracks[i];
				std::string art = Downloads::get_local_art_path(dt.track.video_id);
				std::string sub = dt.track.artist;
				if (dt.file_size > 0) {
					sub += (sub.empty() ? "" : " • ") + Downloads::format_bytes(dt.file_size);
				}
				SuccinctVideoView *v =
				    (new SuccinctVideoView(0, 0, 320, DOWNLOAD_ITEM_HEIGHT))
				        ->set_square_thumbnail(true)
				        ->set_title_lines(
				            truncate_str(dt.track.title.empty() ? dt.track.video_id : dt.track.title, TITLE_W, 1, 0.5, 0.5))
				        ->set_auxiliary_lines(truncate_str(sub, TITLE_W, 1, 0.44, 0.44))
				        ->set_bottom_right_overlay(dt.track.duration_text)
				        ->set_badge_text(LOCALIZED(OFFLINE_BADGE), true)
				        ->set_thumbnail_url(art);
				v->set_get_background_color(View::CARD_BACKGROUND);
				int idx = (int)i;
				v->set_on_view_released([idx](View &) { dl_clicked_track = idx; });
				v->add_on_long_hold(40, [idx](View &) { dl_long_held_track = idx; });
				downloads_list_view->views.push_back(v);
			}
			views.push_back(downloads_list_view);
		}
	}
	views.push_back(new EmptyView(0, 0, 320, 8));
	downloads_tab_view->set_views(views);
	downloads_tab_view->set_offset(prev_scroll);
	var_need_refresh = true;
}

// should be called while `resource_lock` is locked
static void update_home_bottom_view(bool loading) {
	View *new_view;
	if (loading || home_info.error != "" || var_disable_pull_to_refresh) {
		TextView *text_view = (new TextView(0, 0, 320, DEFAULT_FONT_INTERVAL + SMALL_MARGIN * 4))
		                          ->set_text(loading                 ? LOCALIZED(LOADING)
		                                     : home_info.error != "" ? home_info.error + " (" + LOCALIZED(RETRY) + ")"
		                                                             : LOCALIZED(RELOAD))
		                          ->set_x_alignment(TextView::XAlign::CENTER);
		if (!loading) {
			text_view->set_corner_radius(10.0f)->set_bg_inset(16.0f, 2.0f);
			text_view->set_get_background_color(View::CARD_BACKGROUND);
			text_view->set_on_view_released([](View &) { request_reload(); });
		}
		new_view = text_view;
	} else {
		new_view = new EmptyView(0, 0, 320, SMALL_MARGIN * 2);
	}
	home_tab_view->set_views({home_list_view, new_view});
	delete home_bottom_view;
	home_bottom_view = new_view;
}

static std::vector<View *> home_shelves_to_views(const MusicHomeResult &home) {
	constexpr int ITEM_HEIGHT = 46;
	constexpr int TITLE_WIDTH = 320 - ITEM_HEIGHT - 20;
	std::vector<View *> res;
	for (size_t s = 0; s < home.shelves.size(); s++) {
		const auto &shelf = home.shelves[s];
		res.push_back((new TextView(SMALL_MARGIN * 2, 0, 320 - SMALL_MARGIN * 4, DEFAULT_FONT_INTERVAL + SMALL_MARGIN * 2))
		                  ->set_text(shelf.title)
		                  ->set_font_size(0.55, DEFAULT_FONT_INTERVAL + SMALL_MARGIN * 2));
		for (size_t i = 0; i < shelf.items.size(); i++) {
			const auto &item = shelf.items[i];
			SuccinctVideoView *view = (new SuccinctVideoView(0, 0, 320, ITEM_HEIGHT))
			                              ->set_square_thumbnail(true)
			                              ->set_title_lines(truncate_str(item.title, TITLE_WIDTH, 1, 0.5, 0.5))
			                              ->set_auxiliary_lines(truncate_str(item.subtitle, TITLE_WIDTH, 1, 0.44, 0.44))
			                              ->set_thumbnail_url(music_thumbnail_url(item.thumbnail_url, 120));
			if (item.type == MusicItem::Type::SONG && Downloads::is_downloaded(item.track.video_id)) {
				view->set_badge_text(LOCALIZED(OFFLINE_BADGE), true);
			}
			view->set_get_background_color(View::CARD_BACKGROUND);
			int shelf_index = s, item_index = i;
			if (item.type == MusicItem::Type::SONG) {
				view->add_on_long_hold(40, [shelf_index, item_index](View &) {
					long_held_shelf = shelf_index;
					long_held_item = item_index;
				});
			}
			view->set_on_view_released([shelf_index, item_index](View &) {
				clicked_shelf = shelf_index;
				clicked_item = item_index;
			});
			res.push_back(view);
		}
	}
	return res;
}

static void load_home_page(void *) {
	resource_lock.lock();
	if (exiting) {
		resource_lock.unlock();
		return;
	}
	home_info.error = "";
	update_home_bottom_view(true);
	var_need_refresh = true;
	resource_lock.unlock();

	add_cpu_limit(ADDITIONAL_CPU_LIMIT);
	auto results = music_load_home();
	remove_cpu_limit(ADDITIONAL_CPU_LIMIT);

	std::vector<View *> new_views = home_shelves_to_views(results);

	resource_lock.lock();
	if (exiting) {
		for (auto view : new_views) {
			delete view;
		}
		resource_lock.unlock();
		return;
	}
	home_info = results;
	home_list_view->recursive_delete_subviews();
	home_list_view->set_views(new_views);
	update_home_bottom_view(false);
	home_tab_view->finish_pull_refresh();

	var_need_refresh = true;
	resource_lock.unlock();
}

static SuccinctVideoView *library_item_view(const std::string &title, const std::string &subtitle,
                                            const std::string &thumbnail_url, int index) {
	constexpr int THUMBNAIL_WIDTH = LIBRARY_ITEM_HEIGHT * VIDEO_LIST_THUMBNAIL_WIDTH / VIDEO_LIST_THUMBNAIL_HEIGHT;
	constexpr int TITLE_WIDTH = 320 - THUMBNAIL_WIDTH - 16;
	SuccinctVideoView *view = (new SuccinctVideoView(0, 0, 320, LIBRARY_ITEM_HEIGHT))
	                              ->set_title_lines(truncate_str(title, TITLE_WIDTH, 1, 0.5, 0.5))
	                              ->set_auxiliary_lines(truncate_str(subtitle, TITLE_WIDTH, 1, 0.44, 0.44))
	                              ->set_thumbnail_url(thumbnail_url);
	view->set_get_background_color(View::CARD_BACKGROUND);
	view->set_on_view_released([index](View &) { clicked_library = index; });
	return view;
}

// rebuilds the Library tab from `library_info`; should be called while `resource_lock` is locked
static void update_library_views(bool loading) {
	std::vector<View *> items;
	std::vector<std::string> status_lines;
	bool status_tappable = false;
	if (!OAuth::is_authenticated()) {
		std::string hint = LOCALIZED(LIBRARY_SIGN_IN_HINT);
		auto pos = hint.find("%0");
		if (pos != std::string::npos) {
			hint.replace(pos, 2, LOCALIZED(SETTINGS) + " > " + LOCALIZED(SETTINGS_ADVANCED));
		}
		status_lines = truncate_str(hint, 320 - SMALL_MARGIN * 4, 4, 0.5, 0.5);
	} else if (loading) {
		status_lines = {LOCALIZED(LOADING)};
	} else if (library_info.error != "") {
		status_lines = truncate_str(library_info.error + " (" + LOCALIZED(RETRY) + ")", 320 - SMALL_MARGIN * 4, 3, 0.5,
		                            0.5);
		status_tappable = true;
	} else if (library_loaded) {
		items.push_back(library_item_view(LOCALIZED(LIKED_MUSIC), "", "", 0));
		for (size_t i = 0; i < library_info.playlists.size(); i++) {
			const auto &playlist = library_info.playlists[i];
			items.push_back(library_item_view(playlist.title, playlist.subtitle, playlist.thumbnail_url, i + 1));
		}
		if (var_disable_pull_to_refresh) {
			status_lines = {LOCALIZED(RELOAD)};
			status_tappable = true;
		}
	}
	library_list_view->recursive_delete_subviews();
	library_list_view->views = items;

	View *new_bottom_view;
	if (status_lines.size()) {
		TextView *text_view =
		    (new TextView(0, 0, 320, DEFAULT_FONT_INTERVAL * status_lines.size() + SMALL_MARGIN * 4))
		        ->set_text_lines(status_lines)
		        ->set_x_alignment(TextView::XAlign::CENTER);
		if (status_tappable) {
			text_view->set_corner_radius(10.0f)->set_bg_inset(16.0f, 2.0f);
			text_view->set_get_background_color(View::CARD_BACKGROUND);
			text_view->set_on_view_released([](View &) { request_library_reload(); });
		}
		new_bottom_view = text_view;
	} else {
		new_bottom_view = new EmptyView(0, 0, 320, SMALL_MARGIN);
	}
	library_tab_view->set_views({library_list_view, new_bottom_view});
	delete library_bottom_view;
	library_bottom_view = new_bottom_view;
	var_need_refresh = true;
}

static void load_library(void *) {
	resource_lock.lock();
	if (exiting) {
		resource_lock.unlock();
		return;
	}
	library_info.error = "";
	update_library_views(true);
	resource_lock.unlock();

	add_cpu_limit(ADDITIONAL_CPU_LIMIT);
	MusicLibraryResult result = music_load_library();
	remove_cpu_limit(ADDITIONAL_CPU_LIMIT);
	if (result.error != "") {
		logger.warning("home/library", result.error);
	}

	resource_lock.lock();
	if (exiting) {
		resource_lock.unlock();
		return;
	}
	library_info = result;
	library_loaded = true;
	update_library_views(false);
	library_tab_view->finish_pull_refresh();
	resource_lock.unlock();
}

static std::vector<MusicTrack> build_offline_track_list() {
	std::vector<MusicTrack> out;
	out.reserve(dl_tracks.size());
	for (const auto &dt : dl_tracks) {
		MusicTrack tr = dt.track;
		std::string art = Downloads::get_local_art_path(tr.video_id);
		if (!art.empty()) {
			tr.thumbnail_url = art;
		}
		out.push_back(tr);
	}
	return out;
}

void Home_draw(void) {
	Hid_info key;
	Util_hid_query_key_state(&key);

	thumbnail_set_active_scene(SceneType::HOME);

	bool video_playing_bar_show = video_is_playing();
	CONTENT_Y_HIGH = video_playing_bar_show ? 240 - VIDEO_PLAYING_BAR_HEIGHT : 240;

	if (!home_feed_requested && var_wifi_state == 2) {
		home_feed_requested = true;
		queue_async_task(load_home_page, NULL);
	}

	resource_lock.lock();
	if (main_tab_view && main_tab_view->selected_tab == HOME_TAB_DOWNLOADS) {
		update_downloads_views_wo_lock();
	}
	resource_lock.unlock();

	if (var_need_refresh || !var_eco_mode) {
		var_need_refresh = false;
		Draw_frame_ready();
		video_draw_top_screen();

		Draw_screen_ready(2, DEFAULT_BACK_COLOR);

		resource_lock.lock();
		main_view->draw();
		if (action_dialog && action_dialog->is_visible) {
			action_dialog->draw();
		}
		resource_lock.unlock();

		if (video_playing_bar_show) {
			video_draw_playing_bar();
		}
		draw_overlay_menu(CONTENT_Y_HIGH - OVERLAY_MENU_ICON_SIZE - main_tab_view->tab_selector_height);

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

	resource_lock.lock();

	if (Util_err_query_error_show_flag()) {
		Util_err_main(key);
	} else if (Util_expl_query_show_flag()) {
		Util_expl_main(key);
	} else if (action_dialog && action_dialog->is_visible) {
		action_dialog->update(key);
	} else {
		update_overlay_menu(&key);

		main_tab_view->update_y_range(0, CONTENT_Y_HIGH - TOP_HEIGHT);
		double tab_h = CONTENT_Y_HIGH - TOP_HEIGHT - main_tab_view->tab_selector_height;
		home_tab_view->update_y_range(0, tab_h);
		downloads_tab_view->update_y_range(0, tab_h);
		library_tab_view->update_y_range(0, tab_h);
		main_view->update(key);

		// the library is loaded the first time its tab is shown
		if (main_tab_view->selected_tab == HOME_TAB_LIBRARY && !library_loaded && OAuth::is_authenticated() &&
		    !is_async_task_running(load_library)) {
			queue_async_task(load_library, NULL);
		}
		if (clicked_library != -1) {
			int index = clicked_library;
			clicked_library = -1;
			std::string browse_id = index == 0 ? MUSIC_LIKED_MUSIC_BROWSE_ID
			                        : index - 1 < (int)library_info.playlists.size()
			                            ? library_info.playlists[index - 1].browse_id
			                            : "";
			if (browse_id != "") {
				global_intent.next_scene = SceneType::MUSIC_BROWSE;
				global_intent.arg = MUSIC_ACCOUNT_PREFIX + browse_id;
			}
		}

		// Downloads tab actions
		if (dl_action_button != -1) {
			int act = dl_action_button;
			dl_action_button = -1;
			if (act == 2) {
				Downloads::cancel_pending();
				music_player_show_notice(LOCALIZED(DOWNLOAD_CANCELLED));
			} else if (!dl_tracks.empty()) {
				bool shuffle = (act == 1);
				auto tracks = build_offline_track_list();
				MusicQueue::set_shuffle(shuffle);
				int start = shuffle ? rand() % tracks.size() : 0;
				MusicQueue::set(tracks, start);
				music_player_play_queue();
				global_intent.next_scene = SceneType::VIDEO_PLAYER;
				global_intent.arg = "";
			}
		}
		if (dl_clicked_collection != -1) {
			int idx = dl_clicked_collection;
			dl_clicked_collection = -1;
			if (idx >= 0 && idx < (int)dl_collections.size()) {
				global_intent.next_scene = SceneType::MUSIC_BROWSE;
				global_intent.arg = std::string(MUSIC_OFFLINE_PREFIX) + dl_collections[idx].id;
			}
		}
		if (dl_long_held_collection != -1) {
			int idx = dl_long_held_collection;
			dl_long_held_collection = dl_clicked_collection = -1;
			main_view->reset_holding_status();
			if (idx >= 0 && idx < (int)dl_collections.size()) {
				std::string col_id = dl_collections[idx].id;
				auto tlines = truncate_str(dl_collections[idx].title, 220, 1, 0.5, 0.5);
				std::string title = tlines.empty() ? col_id : tlines[0];
				action_dialog->get_message_view()
				    ->set_text(title)
				    ->update_y_range(0, 30);
				action_dialog->set_buttons<std::function<std::string()>>(
				    {[]() { return LOCALIZED(CANCEL); }, []() { return LOCALIZED(DELETE_DOWNLOAD); }},
				    [col_id](OverlayDialogView &, int btn) {
					    if (btn == 1) {
						    Downloads::delete_collection(col_id, false);
						    music_player_show_notice(LOCALIZED(DOWNLOAD_REMOVED));
					    }
					    return true;
				    });
				action_dialog->set_is_visible(true);
				var_need_refresh = true;
			}
		}
		if (dl_long_held_track != -1) {
			int idx = dl_long_held_track;
			dl_long_held_track = dl_clicked_track = -1;
			main_view->reset_holding_status();
			if (idx >= 0 && idx < (int)dl_tracks.size()) {
				MusicTrack tr = dl_tracks[idx].track;
				std::string art = Downloads::get_local_art_path(tr.video_id);
				if (!art.empty()) {
					tr.thumbnail_url = art;
				}
				auto tlines = truncate_str(tr.title.empty() ? tr.video_id : tr.title, 220, 1, 0.5, 0.5);
				std::string title = tlines.empty() ? tr.video_id : tlines[0];
				action_dialog->get_message_view()->set_text(title)->update_y_range(0, 30);
				action_dialog->set_buttons<std::function<std::string()>>(
				    {[]() { return LOCALIZED(PLAY_NEXT); }, []() { return LOCALIZED(DELETE_DOWNLOAD); }},
				    [tr](OverlayDialogView &, int btn) {
					    if (btn == 0) {
						    bool was_empty = !MusicQueue::has_current();
						    MusicQueue::add_next(tr);
						    if (was_empty) {
							    music_player_play_queue();
						    }
						    music_player_show_notice(LOCALIZED(ADDED_TO_QUEUE));
					    } else if (btn == 1) {
						    Downloads::delete_track(tr.video_id);
						    music_player_show_notice(LOCALIZED(DOWNLOAD_REMOVED));
					    }
					    return true;
				    });
				action_dialog->set_is_visible(true);
				var_need_refresh = true;
			}
		}
		if (dl_clicked_track != -1) {
			int idx = dl_clicked_track;
			dl_clicked_track = -1;
			if (idx >= 0 && idx < (int)dl_tracks.size()) {
				auto tracks = build_offline_track_list();
				MusicQueue::set(tracks, idx);
				music_player_play_queue();
				global_intent.next_scene = SceneType::VIDEO_PLAYER;
				global_intent.arg = "";
			}
		}

		// Home shelf long hold -> action dialog (Play Next / Download or Remove)
		if (long_held_shelf != -1) {
			int s = long_held_shelf, i = long_held_item;
			long_held_shelf = long_held_item = clicked_shelf = clicked_item = -1;
			main_view->reset_holding_status();
			if (s < (int)home_info.shelves.size() && i < (int)home_info.shelves[s].items.size()) {
				MusicTrack tr = home_info.shelves[s].items[i].track;
				bool saved = Downloads::is_downloaded(tr.video_id);
				auto tlines = truncate_str(tr.title.empty() ? tr.video_id : tr.title, 220, 1, 0.5, 0.5);
				std::string title = tlines.empty() ? tr.video_id : tlines[0];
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
						    music_player_show_notice(LOCALIZED(ADDED_TO_QUEUE));
					    } else if (btn == 1) {
						    if (saved) {
							    Downloads::delete_track(tr.video_id);
							    music_player_show_notice(LOCALIZED(DOWNLOAD_REMOVED));
						    } else if (Downloads::enqueue_track(tr)) {
							    music_player_show_notice(LOCALIZED(DOWNLOAD_QUEUED));
						    } else {
							    music_player_show_notice(LOCALIZED(DOWNLOADING));
						    }
					    }
					    return true;
				    });
				action_dialog->set_is_visible(true);
				var_need_refresh = true;
			}
		}
		if (clicked_shelf != -1) {
			int s = clicked_shelf, i = clicked_item;
			clicked_shelf = clicked_item = -1;
			if (s < (int)home_info.shelves.size() && i < (int)home_info.shelves[s].items.size()) {
				const auto &shelf = home_info.shelves[s];
				const auto &item = shelf.items[i];
				if (item.type == MusicItem::Type::SONG) {
					std::vector<MusicTrack> tracks;
					for (size_t j = i; j < shelf.items.size(); j++) {
						if (shelf.items[j].type == MusicItem::Type::SONG) {
							tracks.push_back(shelf.items[j].track);
						}
					}
					MusicQueue::set(tracks, 0);
					music_player_play_queue();
					global_intent.next_scene = SceneType::VIDEO_PLAYER;
					global_intent.arg = "";
				} else {
					global_intent.next_scene = SceneType::MUSIC_BROWSE;
					global_intent.arg = item.browse_id;
				}
			}
		}
		if (video_playing_bar_show) {
			video_update_playing_bar(key);
		}

		if (key.p_a) {
			Search_show_search_keyboard();
		}
		if (key.p_b) {
			global_intent.next_scene = SceneType::BACK;
		}
	}
	resource_lock.unlock();
}
