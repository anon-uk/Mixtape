#pragma once
#include "view.hpp"
#include "../ui_common.hpp"

// simple horizontal line
struct ProgressBarView : public FixedSizeView {
	std::function<u32()> get_color = []() { return DEFAULT_TEXT_COLOR; };
	double progress = 0;
	double progress_displayed = 0;
	double progress_displayed_change_speed = 0.05;

  public:
	ProgressBarView(double x0, double y0, double width, double height)
	    : View(x0, y0), FixedSizeView(x0, y0, width, height) {}
	virtual ~ProgressBarView() {}

	ProgressBarView *set_progress(double progress) {
		this->progress = progress;
		return this;
	}
	ProgressBarView *set_get_color(std::function<u32()> get_color) {
		this->get_color = get_color;
		return this;
	}

	void draw_() const override {
		const auto &t = Theme::current();
		float bx = (float)x0 + SMALL_MARGIN;
		float bw = get_width() - SMALL_MARGIN * 2.0f;
		float bh = std::max(4.0f, get_height());
		Draw_pill(bx, (float)y0, bw, bh, t.surface_container_highest);
		float fill_w = std::min(bw, std::max(0.0f, bw * (float)progress_displayed));
		if (fill_w > 1.0f) {
			Draw_pill(bx, (float)y0, std::max(fill_w, bh), bh, t.primary);
		}
	}
	void update_(Hid_info key) override {
		if (progress != progress_displayed) {
			var_need_refresh = true;
		}
		progress_displayed =
		    std::min(progress, progress_displayed + (progress - progress_displayed) * progress_displayed_change_speed);
	}
};
