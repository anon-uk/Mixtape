#include "ui/overlay.hpp"
#include "variables.hpp"
#include "headers.hpp"
#include "ui/ui.hpp"
#include "util/misc_tasks.hpp"

#define ICON_LINE_HEIGHT 2.5f
#define ICON_LINE_Y_MARGIN 3.5f
#define ICON_LINE_X_MARGIN 6.5f

#define CONTENT_HEIGHT 26
#define CONTENT_WIDTH 132

struct Content {
	std::string string;
	enum class Type {
		SEARCH,
		HISTORY,
		HOME,
		THEME_TOGGLE,
		EXIT,
		SETTINGS,
		ABOUT,
	};
	Type type;
};
static std::vector<Content> contents;

enum MenuStatus {
	CLOSED,
	OPEN,
	CONFIRMING_CLOSE,
};
static int menu_status = CLOSED;
static bool is_menu_drawn() { return menu_status == OPEN || menu_status == CONFIRMING_CLOSE; }

static int menu_icon_x = 320 - OVERLAY_MENU_ICON_SIZE - 4;
static int menu_icon_y;

static int last_touch_x = -1;
static int last_touch_y = -1;
static bool holding_touch = false;

static OverlayDialogView *dialog_view = (new OverlayDialogView(0, 0, 320, 240));

static bool in_icon(int x, int y) {
	return x >= menu_icon_x && x < menu_icon_x + OVERLAY_MENU_ICON_SIZE && y >= menu_icon_y &&
	       y < menu_icon_y + OVERLAY_MENU_ICON_SIZE;
}
static int content_at(int x, int y) {
	int menu_x = 320 - CONTENT_WIDTH - 4;
	if (x < menu_x || x >= menu_x + CONTENT_WIDTH) {
		return -1;
	}
	int y_base = menu_icon_y - 4 - (int)contents.size() * CONTENT_HEIGHT;
	if (y < y_base || y >= menu_icon_y - 4) {
		return -1;
	}
	return (y - y_base) / CONTENT_HEIGHT;
}

void draw_overlay_menu(int y) {
	menu_icon_y = y - 4;
	const auto &t = Theme::current();

	// Material 3 Expressive floating squircle FAB menu trigger
	bool icon_held = holding_touch && in_icon(last_touch_x, last_touch_y);
	u32 fab_bg = (menu_status != CLOSED || icon_held) ? t.primary : t.primary_container;
	u32 fab_fg = (menu_status != CLOSED || icon_held) ? t.on_primary : t.on_primary_container;
	Draw_rounded_rect(menu_icon_x, menu_icon_y, OVERLAY_MENU_ICON_SIZE, OVERLAY_MENU_ICON_SIZE, 9.0f, fab_bg);

	float total_lines_h = ICON_LINE_HEIGHT * 3.0f + ICON_LINE_Y_MARGIN * 2.0f;
	float start_y = menu_icon_y + (OVERLAY_MENU_ICON_SIZE - total_lines_h) * 0.5f;
	for (int i = 0; i < 3; i++) {
		float ly = start_y + i * (ICON_LINE_HEIGHT + ICON_LINE_Y_MARGIN);
		float lx = menu_icon_x + ICON_LINE_X_MARGIN;
		float lw = OVERLAY_MENU_ICON_SIZE - ICON_LINE_X_MARGIN * 2.0f;
		Draw_pill(lx, ly, lw, ICON_LINE_HEIGHT, fab_fg);
	}

	if (is_menu_drawn()) {
		int menu_x = 320 - CONTENT_WIDTH - 4;
		int total_h = (int)contents.size() * CONTENT_HEIGHT + 8;
		int y_base = menu_icon_y - 4 - (int)contents.size() * CONTENT_HEIGHT;
		Draw_rounded_rect_outline(menu_x, y_base - 4, CONTENT_WIDTH, total_h, 14.0f, 1.0f, t.surface_container_high,
		                          t.outline_variant);
		for (int i = 0; i < (int)contents.size(); i++) {
			bool hovered = holding_touch && content_at(last_touch_x, last_touch_y) == i;
			float item_y = y_base + i * CONTENT_HEIGHT;
			if (hovered) {
				Draw_pill(menu_x + 4, item_y + 1, CONTENT_WIDTH - 8, CONTENT_HEIGHT - 2, t.secondary_container);
			}
			u32 text_col = hovered                                     ? t.on_secondary_container
			               : contents[i].type == Content::Type::EXIT   ? t.error
			               : contents[i].type == Content::Type::THEME_TOGGLE ? t.primary
			                                                                 : t.on_surface;
			Draw_x_centered(contents[i].string, menu_x + 4, menu_x + CONTENT_WIDTH - 4, item_y + 5.5f, 0.48f, 0.48f,
			                text_col);
		}
	}
	if (menu_status == CONFIRMING_CLOSE) {
		dialog_view->draw();
	}
}
void update_overlay_menu(Hid_info *key) {
	static bool exit_confirmed = false;
	static SceneType prev_scene = SceneType::SEARCH;
	if (prev_scene != global_current_scene) {
		var_need_refresh = true;
		prev_scene = global_current_scene;
	}
	contents.clear();
	if (global_current_scene != SceneType::HOME) {
		contents.push_back({LOCALIZED(HOME), Content::Type::HOME});
	}
	if (global_current_scene != SceneType::SEARCH) {
		contents.push_back({LOCALIZED(GOTO_SEARCH), Content::Type::SEARCH});
	}
	if (global_current_scene != SceneType::HISTORY) {
		contents.push_back({LOCALIZED(WATCH_HISTORY), Content::Type::HISTORY});
	}
	// Quick 1-tap Light / Dark mode toggle!
	contents.push_back({var_night_mode ? LOCALIZED(SWITCH_LIGHT_MODE) : LOCALIZED(SWITCH_DARK_MODE),
	                    Content::Type::THEME_TOGGLE});
	if (global_current_scene != SceneType::SETTINGS) {
		contents.push_back({LOCALIZED(SETTINGS), Content::Type::SETTINGS});
	}
	if (global_current_scene != SceneType::ABOUT) {
		contents.push_back({LOCALIZED(ABOUT), Content::Type::ABOUT});
	}
	contents.push_back({LOCALIZED(EXIT_APP), Content::Type::EXIT});

	if (menu_status == CONFIRMING_CLOSE) {
		holding_touch = false;
		var_need_refresh = true;

		dialog_view->update(*key);

		key->touch_x = key->touch_y = -1;
		key->p_touch = false;
	} else {
		if (holding_touch && key->touch_x == -1 && last_touch_x != -1) {
			if (in_icon(last_touch_x, last_touch_y)) {
				menu_status = (menu_status == CLOSED) ? OPEN : CLOSED;
			} else if (menu_status != CLOSED && content_at(last_touch_x, last_touch_y) != -1) {
				int id = content_at(last_touch_x, last_touch_y);
				if (contents[id].type == Content::Type::SEARCH) {
					global_intent.next_scene = SceneType::SEARCH;
					global_intent.arg = "";
				} else if (contents[id].type == Content::Type::THEME_TOGGLE) {
					var_night_mode = !var_night_mode;
					Theme::set_dark_mode(var_night_mode);
					misc_tasks_request(TASK_SAVE_SETTINGS);
					menu_status = CLOSED;
				} else if (contents[id].type == Content::Type::EXIT) {
					dialog_view->get_message_view()
					    ->set_text([]() { return LOCALIZED(EXIT_CONFIRM); })
					    ->update_y_range(0, 30);
					dialog_view->set_buttons<std::function<std::string()>>(
					    {[]() { return LOCALIZED(CANCEL); }, []() { return LOCALIZED(EXIT_APP); }},
					    [](OverlayDialogView &, int button_pressed) {
						    if (button_pressed == 0) {
							    menu_status = OPEN;
						    } else if (button_pressed == 1) {
							    exit_confirmed = true;
						    }
						    return true; // close
					    });
					dialog_view->set_is_visible(true);
					dialog_view->set_on_cancel([](OverlayView &view) {
						menu_status = OPEN;
						view.set_is_visible(false);
						var_need_refresh = true;
					});
					var_need_refresh = true;
					menu_status = CONFIRMING_CLOSE;
				} else if (contents[id].type == Content::Type::ABOUT) {
					global_intent.next_scene = SceneType::ABOUT;
					global_intent.arg = "";
				} else if (contents[id].type == Content::Type::SETTINGS) {
					global_intent.next_scene = SceneType::SETTINGS;
					global_intent.arg = "";
				} else if (contents[id].type == Content::Type::HISTORY) {
					global_intent.next_scene = SceneType::HISTORY;
					global_intent.arg = "";
				} else if (contents[id].type == Content::Type::HOME) {
					global_intent.next_scene = SceneType::HOME;
					global_intent.arg = "";
				}
			} else {
				menu_status = CLOSED;
			}
			var_need_refresh = true;
		}

		if (holding_touch && last_touch_x != -1 && key->touch_x == -1) {
			var_need_refresh = true;
		}

		if (key->p_touch) {
			if (in_icon(key->touch_x, key->touch_y)) {
				holding_touch = true;
			} else if (menu_status != CLOSED && content_at(key->touch_x, key->touch_y) != -1) {
				holding_touch = true;
			} else {
				menu_status = CLOSED;
			}
		}

		last_touch_x = key->touch_x;
		last_touch_y = key->touch_y;

		if (key->touch_x == -1) {
			holding_touch = false;
		}
		if (holding_touch) {
			key->touch_x = key->touch_y = -1;
			key->p_touch = false;
		}
	}
	if (exit_confirmed) {
		exit_confirmed = false;
		global_intent.next_scene = SceneType::EXIT;
		global_intent.arg = "";
	}
}
void close_overlay_menu() {
	menu_status = CLOSED;
	var_need_refresh = true;
}
void overlay_menu_on_resume() {
	last_touch_x = -1;
	last_touch_y = -1;
	menu_status = CLOSED;
	holding_touch = false;
	var_need_refresh = true;
}
