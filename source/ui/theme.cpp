#include "ui/theme.hpp"
#include "system/libctru_wrapper.hpp"
#include "variables.hpp"
#include <cmath>
#include <algorithm>
#include <cstring>

namespace Theme {

namespace {

constexpr float PI_F = 3.14159265358979323846f;

struct Oklch {
	float L; // 0..1 perceptual lightness
	float C; // 0..0.4 chroma
	float H; // 0..360 hue degrees
};

static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

static inline float srgb_to_linear(float c) {
	return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

static inline float linear_to_srgb(float c) {
	c = clampf(c, 0.0f, 1.0f);
	return c <= 0.0031308f ? 12.92f * c : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

static Oklch rgb_to_oklch(u8 r8, u8 g8, u8 b8) {
	float r = srgb_to_linear(r8 / 255.0f);
	float g = srgb_to_linear(g8 / 255.0f);
	float b = srgb_to_linear(b8 / 255.0f);

	float l = 0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b;
	float m = 0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b;
	float s = 0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b;

	float l_ = std::cbrt(std::max(0.0f, l));
	float m_ = std::cbrt(std::max(0.0f, m));
	float s_ = std::cbrt(std::max(0.0f, s));

	float L = 0.2104542553f * l_ + 0.7936177850f * m_ - 0.0040720468f * s_;
	float a = 1.9779984951f * l_ - 2.4285922050f * m_ + 0.4505937099f * s_;
	float bb = 0.0259040371f * l_ + 0.7827717662f * m_ - 0.8086757660f * s_;

	float C = std::sqrt(a * a + bb * bb);
	float H = std::atan2(bb, a) * 180.0f / PI_F;
	if (H < 0.0f) {
		H += 360.0f;
	}
	return {clampf(L, 0.0f, 1.0f), C, H};
}

static bool oklch_in_srgb_gamut(float L, float C, float h_rad, float *out_r, float *out_g, float *out_b) {
	float a = C * std::cos(h_rad);
	float bb = C * std::sin(h_rad);

	float l_ = L + 0.3963377774f * a + 0.2158037573f * bb;
	float m_ = L - 0.1055613458f * a - 0.0638541728f * bb;
	float s_ = L - 0.0894841775f * a - 1.2914855480f * bb;

	float l = l_ * l_ * l_;
	float m = m_ * m_ * m_;
	float s = s_ * s_ * s_;

	float r = +4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s;
	float g = -1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s;
	float b = -0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s;

	*out_r = r;
	*out_g = g;
	*out_b = b;
	return r >= -0.001f && r <= 1.001f && g >= -0.001f && g <= 1.001f && b >= -0.001f && b <= 1.001f;
}

// Converts an OKLCH tone (tone in 0..100, chroma, hue deg) into gamut-mapped ABGR8888.
static u32 tonal_color(float hue_deg, float target_chroma, float tone, u8 alpha = 0xFF) {
	float L = clampf(tone / 100.0f, 0.0f, 1.0f);
	// Subtle perceptual curve matching Material HCT tones closely
	if (L > 0.0f && L < 1.0f) {
		L = clampf(std::pow(L, 0.88f), 0.0f, 1.0f);
	}
	float h_rad = std::fmod(hue_deg + 360.0f, 360.0f) * PI_F / 180.0f;

	float r = 0, g = 0, b = 0;
	if (!oklch_in_srgb_gamut(L, target_chroma, h_rad, &r, &g, &b)) {
		float lo = 0.0f, hi = target_chroma;
		for (int iter = 0; iter < 10; iter++) {
			float mid = 0.5f * (lo + hi);
			if (oklch_in_srgb_gamut(L, mid, h_rad, &r, &g, &b)) {
				lo = mid;
			} else {
				hi = mid;
			}
		}
		oklch_in_srgb_gamut(L, lo, h_rad, &r, &g, &b);
	}

	u8 r8 = (u8)clampf(std::round(linear_to_srgb(r) * 255.0f), 0.0f, 255.0f);
	u8 g8 = (u8)clampf(std::round(linear_to_srgb(g) * 255.0f), 0.0f, 255.0f);
	u8 b8 = (u8)clampf(std::round(linear_to_srgb(b) * 255.0f), 0.0f, 255.0f);
	return abgr(r8, g8, b8, alpha);
}

static ColorScheme generate_scheme(u8 seed_r, u8 seed_g, u8 seed_b, bool dark) {
	Oklch seed = rgb_to_oklch(seed_r, seed_g, seed_b);

	// Material 3 Expressive: rich chroma tuned for Nintendo 3DS LCDs so whole-app cover-art tinting pops
	bool low_chroma = seed.C < 0.025f;
	float h_primary = low_chroma ? 275.0f : seed.H;
	float c_primary = low_chroma ? 0.065f : clampf(seed.C * 1.25f, 0.15f, 0.25f);
	float h_secondary = std::fmod(h_primary + 18.0f, 360.0f);
	float c_secondary = low_chroma ? 0.045f : clampf(c_primary * 0.60f, 0.08f, 0.14f);
	float h_tertiary = std::fmod(h_primary + 65.0f, 360.0f);
	float c_tertiary = low_chroma ? 0.085f : clampf(c_primary * 0.95f, 0.13f, 0.22f);
	float c_neutral = low_chroma ? 0.012f : 0.034f;
	float c_neutral_var = low_chroma ? 0.022f : 0.058f;
	float h_error = 25.0f;
	float c_error = 0.18f;

	ColorScheme s{};
	if (dark) {
		s.surface = tonal_color(h_primary, c_neutral, 8.0f);
		s.surface_container_lowest = tonal_color(h_primary, c_neutral * 0.85f, 4.5f);
		s.surface_container_low = tonal_color(h_primary, c_neutral * 1.25f, 13.0f);
		s.surface_container = tonal_color(h_primary, c_neutral * 1.40f, 17.0f);
		s.surface_container_high = tonal_color(h_primary, c_neutral * 1.55f, 22.5f);
		s.surface_container_highest = tonal_color(h_primary, c_neutral * 1.70f, 28.0f);

		s.on_surface = tonal_color(h_primary, c_neutral * 0.6f, 94.0f);
		s.on_surface_variant = tonal_color(h_primary, c_neutral_var, 78.0f);
		s.outline = tonal_color(h_primary, c_neutral_var, 58.0f);
		s.outline_variant = tonal_color(h_primary, c_neutral_var, 34.0f);

		s.primary = tonal_color(h_primary, c_primary, 79.0f);
		s.on_primary = tonal_color(h_primary, c_primary * 0.7f, 14.0f);
		s.primary_container = tonal_color(h_primary, c_primary * 0.95f, 32.0f);
		s.on_primary_container = tonal_color(h_primary, c_primary * 0.45f, 95.0f);

		s.secondary = tonal_color(h_secondary, c_secondary, 80.0f);
		s.on_secondary = tonal_color(h_secondary, c_secondary, 16.0f);
		s.secondary_container = tonal_color(h_secondary, c_secondary * 1.15f, 30.0f);
		s.on_secondary_container = tonal_color(h_secondary, c_secondary * 0.6f, 93.0f);

		s.tertiary = tonal_color(h_tertiary, c_tertiary, 80.0f);
		s.on_tertiary = tonal_color(h_tertiary, c_tertiary * 0.7f, 15.0f);
		s.tertiary_container = tonal_color(h_tertiary, c_tertiary * 0.90f, 31.0f);
		s.on_tertiary_container = tonal_color(h_tertiary, c_tertiary * 0.45f, 94.0f);

		s.error = tonal_color(h_error, c_error, 78.0f);
		s.on_error = tonal_color(h_error, c_error, 16.0f);
		s.error_container = tonal_color(h_error, c_error * 0.9f, 29.0f);
		s.on_error_container = tonal_color(h_error, c_error * 0.5f, 93.0f);

		s.inverse_surface = tonal_color(h_primary, c_neutral, 91.0f);
		s.inverse_on_surface = tonal_color(h_primary, c_neutral, 16.0f);

		s.hero_top = tonal_color(h_primary, c_primary * 0.72f, 23.0f);
		s.hero_bottom = s.surface;
		s.hero_blob = tonal_color(h_primary, c_primary * 0.85f, 34.0f, 0x80);
		s.scrim = 0x99000000;
	} else {
		s.surface = tonal_color(h_primary, c_neutral * 0.9f, 96.0f);
		s.surface_container_lowest = tonal_color(h_primary, c_neutral * 0.45f, 99.5f);
		s.surface_container_low = tonal_color(h_primary, c_neutral * 1.2f, 92.5f);
		s.surface_container = tonal_color(h_primary, c_neutral * 1.4f, 89.0f);
		s.surface_container_high = tonal_color(h_primary, c_neutral * 1.55f, 85.0f);
		s.surface_container_highest = tonal_color(h_primary, c_neutral * 1.7f, 81.0f);

		s.on_surface = tonal_color(h_primary, c_neutral, 11.0f);
		s.on_surface_variant = tonal_color(h_primary, c_neutral_var, 30.0f);
		s.outline = tonal_color(h_primary, c_neutral_var, 46.0f);
		s.outline_variant = tonal_color(h_primary, c_neutral_var, 75.0f);

		s.primary = tonal_color(h_primary, c_primary, 42.0f);
		s.on_primary = tonal_color(h_primary, c_primary * 0.2f, 99.0f);
		s.primary_container = tonal_color(h_primary, c_primary * 0.78f, 86.0f);
		s.on_primary_container = tonal_color(h_primary, c_primary * 0.85f, 14.0f);

		s.secondary = tonal_color(h_secondary, c_secondary, 42.0f);
		s.on_secondary = tonal_color(h_secondary, c_secondary * 0.2f, 99.0f);
		s.secondary_container = tonal_color(h_secondary, c_secondary * 0.95f, 85.0f);
		s.on_secondary_container = tonal_color(h_secondary, c_secondary * 0.85f, 15.0f);

		s.tertiary = tonal_color(h_tertiary, c_tertiary, 42.0f);
		s.on_tertiary = tonal_color(h_tertiary, c_tertiary * 0.2f, 99.0f);
		s.tertiary_container = tonal_color(h_tertiary, c_tertiary * 0.78f, 86.0f);
		s.on_tertiary_container = tonal_color(h_tertiary, c_tertiary * 0.85f, 14.0f);

		s.error = tonal_color(h_error, c_error, 43.0f);
		s.on_error = tonal_color(h_error, 0.02f, 99.0f);
		s.error_container = tonal_color(h_error, c_error * 0.7f, 89.0f);
		s.on_error_container = tonal_color(h_error, c_error * 0.9f, 16.0f);

		s.inverse_surface = tonal_color(h_primary, c_neutral, 19.0f);
		s.inverse_on_surface = tonal_color(h_primary, c_neutral, 95.0f);

		s.hero_top = tonal_color(h_primary, c_primary * 0.62f, 84.5f);
		s.hero_bottom = s.surface;
		s.hero_blob = tonal_color(h_primary, c_primary * 0.80f, 76.0f, 0x78);
		s.scrim = 0x70000000;
	}
	return s;
}

static bool step_channel(u8 &cur, u8 target) {
	if (cur == target) {
		return false;
	}
	int diff = (int)target - (int)cur;
	int delta = (int)(diff * 0.22f);
	if (delta == 0) {
		delta = diff > 0 ? 1 : -1;
	}
	cur = (u8)((int)cur + delta);
	return true;
}

static bool step_color(u32 &cur, u32 target) {
	if (cur == target) {
		return false;
	}
	u8 r = cur & 0xFF, g = (cur >> 8) & 0xFF, b = (cur >> 16) & 0xFF, a = (cur >> 24) & 0xFF;
	u8 tr = target & 0xFF, tg = (target >> 8) & 0xFF, tb = (target >> 16) & 0xFF, ta = (target >> 24) & 0xFF;
	bool changed = false;
	changed |= step_channel(r, tr);
	changed |= step_channel(g, tg);
	changed |= step_channel(b, tb);
	changed |= step_channel(a, ta);
	cur = abgr(r, g, b, a);
	return changed;
}

Mutex theme_lock;
u8 cur_seed_r = DEFAULT_SEED_R;
u8 cur_seed_g = DEFAULT_SEED_G;
u8 cur_seed_b = DEFAULT_SEED_B;
bool cur_dark_mode = true;
bool cur_dynamic_enabled = true;
bool target_dirty = false;

ColorScheme current_scheme;
ColorScheme target_scheme;

static void rebuild_target_wo_lock() {
	u8 r = cur_dynamic_enabled ? cur_seed_r : DEFAULT_SEED_R;
	u8 g = cur_dynamic_enabled ? cur_seed_g : DEFAULT_SEED_G;
	u8 b = cur_dynamic_enabled ? cur_seed_b : DEFAULT_SEED_B;
	target_scheme = generate_scheme(r, g, b, cur_dark_mode);
	target_dirty = true;
	var_need_refresh = true;
}

struct HueBucket {
	double weight_sum = 0;
	double r_sum = 0;
	double g_sum = 0;
	double b_sum = 0;
	double chroma_sum = 0;
	int count = 0;
};

static bool finish_seed_extraction(const HueBucket buckets[36], int total_pixels, double fallback_r, double fallback_g,
                                   double fallback_b, u8 *out_r, u8 *out_g, u8 *out_b) {
	if (total_pixels <= 0) {
		*out_r = DEFAULT_SEED_R;
		*out_g = DEFAULT_SEED_G;
		*out_b = DEFAULT_SEED_B;
		return false;
	}
	int best_bin = -1;
	double best_score = 0.0;
	for (int i = 0; i < 36; i++) {
		if (buckets[i].count == 0) {
			continue;
		}
		// Smooth across neighbor bins so dominant hue regions combine nicely
		int prev = (i + 35) % 36;
		int next = (i + 1) % 36;
		double local_pop =
		    (buckets[i].count + 0.35 * buckets[prev].count + 0.35 * buckets[next].count) / (double)total_pixels;
		double avg_chroma = buckets[i].chroma_sum / buckets[i].count;
		double score = buckets[i].weight_sum * (0.35 + 0.65 * avg_chroma) * (0.4 + local_pop * 2.5);
		if (score > best_score) {
			best_score = score;
			best_bin = i;
		}
	}
	if (best_bin != -1 && buckets[best_bin].weight_sum > 0.0) {
		*out_r = (u8)clampf((float)(buckets[best_bin].r_sum / buckets[best_bin].weight_sum), 0.0f, 255.0f);
		*out_g = (u8)clampf((float)(buckets[best_bin].g_sum / buckets[best_bin].weight_sum), 0.0f, 255.0f);
		*out_b = (u8)clampf((float)(buckets[best_bin].b_sum / buckets[best_bin].weight_sum), 0.0f, 255.0f);
		return true;
	}
	*out_r = (u8)clampf((float)(fallback_r / total_pixels), 0.0f, 255.0f);
	*out_g = (u8)clampf((float)(fallback_g / total_pixels), 0.0f, 255.0f);
	*out_b = (u8)clampf((float)(fallback_b / total_pixels), 0.0f, 255.0f);
	return false;
}

static inline void accumulate_pixel(u8 r, u8 g, u8 b, HueBucket buckets[36], int &total_pixels, double &fb_r,
                                    double &fb_g, double &fb_b) {
	total_pixels++;
	fb_r += r;
	fb_g += g;
	fb_b += b;

	float rf = r / 255.0f, gf = g / 255.0f, bf = b / 255.0f;
	float mx = std::max(rf, std::max(gf, bf));
	float mn = std::min(rf, std::min(gf, bf));
	float delta = mx - mn;
	float lum = 0.5f * (mx + mn);
	float sat = (delta < 0.001f) ? 0.0f : delta / (1.0f - std::fabs(2.0f * lum - 1.0f));

	// Ignore very dark, very bright, or near-gray pixels for expressive hue extraction
	if (delta < 0.09f || sat < 0.16f || lum < 0.11f || lum > 0.90f) {
		return;
	}

	float hue = 0.0f;
	if (mx == rf) {
		hue = 60.0f * std::fmod((gf - bf) / delta + 6.0f, 6.0f);
	} else if (mx == gf) {
		hue = 60.0f * ((bf - rf) / delta + 2.0f);
	} else {
		hue = 60.0f * ((rf - gf) / delta + 4.0f);
	}
	int bin = ((int)(hue / 10.0f)) % 36;
	if (bin < 0) {
		bin += 36;
	}

	// Prefer rich mid-tone expressive colors
	float lum_weight = 1.0f - std::fabs(lum - 0.52f) * 1.4f;
	if (lum_weight < 0.15f) {
		lum_weight = 0.15f;
	}
	double w = (double)(sat * sat * lum_weight);
	buckets[bin].weight_sum += w;
	buckets[bin].r_sum += r * w;
	buckets[bin].g_sum += g * w;
	buckets[bin].b_sum += b * w;
	buckets[bin].chroma_sum += sat;
	buckets[bin].count++;
}

} // namespace

void init(bool dark_mode, bool dynamic_enabled) {
	theme_lock.lock();
	cur_dark_mode = dark_mode;
	cur_dynamic_enabled = dynamic_enabled;
	cur_seed_r = DEFAULT_SEED_R;
	cur_seed_g = DEFAULT_SEED_G;
	cur_seed_b = DEFAULT_SEED_B;
	current_scheme = generate_scheme(cur_seed_r, cur_seed_g, cur_seed_b, cur_dark_mode);
	target_scheme = current_scheme;
	target_dirty = false;
	theme_lock.unlock();
}

const ColorScheme &current() { return current_scheme; }

void set_seed_color(u8 r, u8 g, u8 b) {
	theme_lock.lock();
	if (cur_seed_r != r || cur_seed_g != g || cur_seed_b != b) {
		cur_seed_r = r;
		cur_seed_g = g;
		cur_seed_b = b;
		rebuild_target_wo_lock();
	}
	theme_lock.unlock();
}

void reset_seed_color() { set_seed_color(DEFAULT_SEED_R, DEFAULT_SEED_G, DEFAULT_SEED_B); }

void set_dark_mode(bool dark) {
	theme_lock.lock();
	if (cur_dark_mode != dark) {
		cur_dark_mode = dark;
		rebuild_target_wo_lock();
	}
	theme_lock.unlock();
}

void set_dynamic_enabled(bool enabled) {
	theme_lock.lock();
	if (cur_dynamic_enabled != enabled) {
		cur_dynamic_enabled = enabled;
		rebuild_target_wo_lock();
	}
	theme_lock.unlock();
}

bool is_dark_mode() { return cur_dark_mode; }
bool is_dynamic_enabled() { return cur_dynamic_enabled; }

bool update() {
	theme_lock.lock();
	if (!target_dirty) {
		theme_lock.unlock();
		return false;
	}
	ColorScheme tgt = target_scheme;
	theme_lock.unlock();

	bool changed = false;
	u32 *cur_fields = reinterpret_cast<u32 *>(&current_scheme);
	const u32 *tgt_fields = reinterpret_cast<const u32 *>(&tgt);
	constexpr size_t field_count = sizeof(ColorScheme) / sizeof(u32);
	for (size_t i = 0; i < field_count; i++) {
		changed |= step_color(cur_fields[i], tgt_fields[i]);
	}

	if (!changed) {
		theme_lock.lock();
		// Only clear dirty if target did not change again concurrently
		if (std::memcmp(&target_scheme, &tgt, sizeof(ColorScheme)) == 0) {
			target_dirty = false;
		}
		theme_lock.unlock();
	} else {
		var_need_refresh = true;
	}
	return changed;
}

bool extract_seed_from_rgb565(const u8 *rgb565, int width, int height, u8 *out_r, u8 *out_g, u8 *out_b) {
	if (!rgb565 || width <= 0 || height <= 0) {
		*out_r = DEFAULT_SEED_R;
		*out_g = DEFAULT_SEED_G;
		*out_b = DEFAULT_SEED_B;
		return false;
	}
	HueBucket buckets[36];
	int total = 0;
	double fb_r = 0, fb_g = 0, fb_b = 0;
	int step_x = std::max(1, width / 48);
	int step_y = std::max(1, height / 48);
	// Skip outer 6% border to avoid letterbox bars
	int x_margin = width / 16;
	int y_margin = height / 16;
	for (int y = y_margin; y < height - y_margin; y += step_y) {
		for (int x = x_margin; x < width - x_margin; x += step_x) {
			int idx = (y * width + x) * 2;
			u8 lo = rgb565[idx];
			u8 hi = rgb565[idx + 1];
			u8 b = lo & 0x1F;
			u8 g = (lo >> 5) | ((hi & 0x07) << 3);
			u8 r = hi >> 3;
			r = (r << 3) | (r >> 2);
			g = (g << 2) | (g >> 4);
			b = (b << 3) | (b >> 2);
			accumulate_pixel(r, g, b, buckets, total, fb_r, fb_g, fb_b);
		}
	}
	return finish_seed_extraction(buckets, total, fb_r, fb_g, fb_b, out_r, out_g, out_b);
}

bool extract_seed_from_rgba8(const u32 *rgba8, int width, int height, u8 *out_r, u8 *out_g, u8 *out_b) {
	if (!rgba8 || width <= 0 || height <= 0) {
		*out_r = DEFAULT_SEED_R;
		*out_g = DEFAULT_SEED_G;
		*out_b = DEFAULT_SEED_B;
		return false;
	}
	HueBucket buckets[36];
	int total = 0;
	double fb_r = 0, fb_g = 0, fb_b = 0;
	int step_x = std::max(1, width / 48);
	int step_y = std::max(1, height / 48);
	int x_margin = width / 16;
	int y_margin = height / 16;
	for (int y = y_margin; y < height - y_margin; y += step_y) {
		for (int x = x_margin; x < width - x_margin; x += step_x) {
			u32 px = rgba8[y * width + x];
			// Thumbnail RGBA8 is packed as R<<24 | G<<16 | B<<8 | A
			u8 a = px & 0xFF;
			if (a < 128) {
				continue;
			}
			u8 r = (px >> 24) & 0xFF;
			u8 g = (px >> 16) & 0xFF;
			u8 b = (px >> 8) & 0xFF;
			accumulate_pixel(r, g, b, buckets, total, fb_r, fb_g, fb_b);
		}
	}
	return finish_seed_extraction(buckets, total, fb_r, fb_g, fb_b, out_r, out_g, out_b);
}

u32 blend(u32 a, u32 b, float t) {
	t = clampf(t, 0.0f, 1.0f);
	float inv = 1.0f - t;
	u8 r = (u8)((a & 0xFF) * inv + (b & 0xFF) * t);
	u8 g = (u8)(((a >> 8) & 0xFF) * inv + ((b >> 8) & 0xFF) * t);
	u8 bl = (u8)(((a >> 16) & 0xFF) * inv + ((b >> 16) & 0xFF) * t);
	u8 al = (u8)(((a >> 24) & 0xFF) * inv + ((b >> 24) & 0xFF) * t);
	return abgr(r, g, bl, al);
}

} // namespace Theme
