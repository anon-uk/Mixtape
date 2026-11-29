#include <functional>
#include "ui/views/view.hpp"
#include "ui/colors.hpp"
#include "ui/theme.hpp"
#include "variables.hpp"

const std::function<u32(const View &)> View::STANDARD_BACKGROUND = [](const View &view) {
	const auto &t = Theme::current();
	if (view.touch_darkness > 0 && view.touch_darkness < 1) {
		var_need_refresh = true;
	}
	return Theme::blend(t.surface, t.surface_container_high, (float)view.touch_darkness);
};

const std::function<u32(const View &)> View::CARD_BACKGROUND = [](const View &view) {
	const auto &t = Theme::current();
	if (view.touch_darkness > 0 && view.touch_darkness < 1) {
		var_need_refresh = true;
	}
	return Theme::blend(t.surface_container_low, t.secondary_container, (float)view.touch_darkness * 0.65f);
};
