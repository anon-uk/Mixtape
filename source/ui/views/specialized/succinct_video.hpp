#pragma once
#include <vector>
#include <string>
#include "network_decoder/thumbnail_loader.hpp"
#include "ui/ui_common.hpp"
#include "../view.hpp"

#define VIDEO_LIST_THUMBNAIL_HEIGHT 54
#define VIDEO_LIST_THUMBNAIL_WIDTH 96

struct SuccinctVideoView : public FixedSizeView {
  private:
	static constexpr double DURATION_FONT_SIZE = 0.38;

	std::vector<std::string> title_lines;
	std::vector<std::string> auxiliary_lines;
	std::string bottom_right_overlay;
	std::string badge_text;
	bool is_downloaded_badge = false;
	float get_thumbnail_height() const { return (y1 - y0) - 6.0f; }
	float get_thumbnail_width() const {
		return square_thumbnail ? get_thumbnail_height()
		                        : get_thumbnail_height() * VIDEO_LIST_THUMBNAIL_WIDTH / VIDEO_LIST_THUMBNAIL_HEIGHT;
	}

  public:
	int thumbnail_handle = -1;
	std::string thumbnail_url;
	// music style : square album art with Material 3 rounded corners
	bool square_thumbnail = false;
	ThumbnailType thumbnail_type = ThumbnailType::VIDEO_THUMBNAIL;

	bool is_playlist = false;

	SuccinctVideoView *set_square_thumbnail(bool square) {
		square_thumbnail = square;
		thumbnail_type = square ? ThumbnailType::ROUNDED_SQUARE : ThumbnailType::VIDEO_THUMBNAIL;
		return this;
	}

	SuccinctVideoView(double x0, double y0, double width, double height)
	    : View(x0, y0), FixedSizeView(x0, y0, width, height) {
		corner_radius = 10.0f;
		bg_inset_x = 4.0f;
		bg_inset_y = 1.0f;
	}
	virtual ~SuccinctVideoView() {}

	SuccinctVideoView *set_title_lines(const std::vector<std::string> &title_lines) {
		this->title_lines = title_lines;
		return this;
	}
	SuccinctVideoView *set_auxiliary_lines(const std::vector<std::string> &auxiliary_lines) {
		this->auxiliary_lines = auxiliary_lines;
		return this;
	}
	SuccinctVideoView *set_bottom_right_overlay(const std::string &bottom_right_overlay) {
		this->bottom_right_overlay = bottom_right_overlay;
		return this;
	}
	SuccinctVideoView *set_badge_text(const std::string &badge, bool downloaded = true) {
		this->badge_text = badge;
		this->is_downloaded_badge = downloaded;
		return this;
	}
	SuccinctVideoView *set_thumbnail_url(const std::string &thumbnail_url) {
		this->thumbnail_url = thumbnail_url;
		return this;
	}
	SuccinctVideoView *set_is_playlist(bool is_playlist) {
		this->is_playlist = is_playlist;
		return this;
	}
	float get_title_width() const { return x1 - x0 - (get_thumbnail_width() + 16); }

	void draw_() const override {
		const auto &t = Theme::current();
		float tx = (float)x0 + 7.0f;
		float ty = (float)y0 + 3.0f;
		float tw = get_thumbnail_width();
		float th = get_thumbnail_height();

		// Rounded placeholder behind thumbnail
		Draw_rounded_rect(tx, ty, tw, th, square_thumbnail ? 6.0f : 4.0f, t.surface_container_highest);
		thumbnail_draw(thumbnail_handle, (int)tx, (int)ty, (int)tw, (int)th);

		if (bottom_right_overlay.size()) {
			float overlay_width = Draw_get_width(bottom_right_overlay, DURATION_FONT_SIZE);
			float px = tx + tw - overlay_width - 5.0f;
			float py = ty + th - 11.0f;
			Draw_pill(px, py, overlay_width + 4.0f, 10.0f, 0xCC111111);
			Draw(bottom_right_overlay, px + 2.0f, py - 0.5f, DURATION_FONT_SIZE, DURATION_FONT_SIZE, 0xFFFFFFFF);
		}
		if (is_playlist) {
			double overlay_proportion = 0.34;
			Draw_rounded_rect(tx + tw * (1 - overlay_proportion), ty, tw * overlay_proportion, th, 4.0f, 0xAA000000);
			Draw_x_centered(LOCALIZED(PLAYLIST_SHORT), tx + tw * (1 - overlay_proportion), tx + tw,
			                ty + th * 0.5f - 6.0f, 0.45, 0.45, 0xFFFFFFFF);
		}

		float text_x = tx + tw + 7.0f;
		float y = (float)y0 + 4.0f;
		for (auto &line : title_lines) {
			Draw(line, text_x, y, 0.5, 0.5, t.on_surface);
			y += DEFAULT_FONT_INTERVAL;
		}
		y += 1.0f;
		for (auto &line : auxiliary_lines) {
			Draw(line, text_x, y, 0.44, 0.44, t.on_surface_variant);
			y += DEFAULT_FONT_INTERVAL - 1;
		}

		// Optional Material 3 tonal badge (e.g. Offline / Saved pill) on right edge
		if (!badge_text.empty()) {
			float bw = Draw_get_width(badge_text, 0.38f) + 8.0f;
			float bx = (float)x1 - bw - 8.0f;
			float by = (float)y1 - 14.0f;
			Draw_pill(bx, by, bw, 11.0f, is_downloaded_badge ? t.tertiary_container : t.secondary_container);
			Draw(badge_text, bx + 4.0f, by - 0.5f, 0.38f, 0.38f,
			     is_downloaded_badge ? t.on_tertiary_container : t.on_secondary_container);
		}
	}
	void update_(Hid_info key) override {}
};
