#pragma once
#include "types.hpp"

// Material 3 Expressive Dynamic Theme Engine
// All colors are stored in citro2d ABGR8888 format: 0xAABBGGRR.

namespace Theme {

struct ColorScheme {
	// Surfaces (lowest -> highest tonal elevation)
	u32 surface;
	u32 surface_container_lowest;
	u32 surface_container_low;
	u32 surface_container;
	u32 surface_container_high;
	u32 surface_container_highest;

	// Content on surfaces
	u32 on_surface;
	u32 on_surface_variant;
	u32 outline;
	u32 outline_variant;

	// Primary expressive accent
	u32 primary;
	u32 on_primary;
	u32 primary_container;
	u32 on_primary_container;

	// Secondary tonal accent (analogous hue)
	u32 secondary;
	u32 on_secondary;
	u32 secondary_container;
	u32 on_secondary_container;

	// Tertiary playful accent (triadic/shifted hue - used for downloads, badges)
	u32 tertiary;
	u32 on_tertiary;
	u32 tertiary_container;
	u32 on_tertiary_container;

	// Error / destructive actions
	u32 error;
	u32 on_error;
	u32 error_container;
	u32 on_error_container;

	// Inverse (floating snackbars / notices)
	u32 inverse_surface;
	u32 inverse_on_surface;

	// Top screen hero gradient wash
	u32 hero_top;
	u32 hero_bottom;
	u32 hero_blob;

	// Scrim for modal overlays
	u32 scrim;
};

// Default Mixtape Material 3 Expressive seed (vibrant berry-violet)
constexpr u8 DEFAULT_SEED_R = 0x7C;
constexpr u8 DEFAULT_SEED_G = 0x4D;
constexpr u8 DEFAULT_SEED_B = 0xFF;

void init(bool dark_mode, bool dynamic_enabled);

// Returns the currently rendered (smoothly animated) Material 3 Expressive palette.
const ColorScheme &current();

// Updates seed color extracted from cover art. Thread-safe.
void set_seed_color(u8 r, u8 g, u8 b);
// Resets seed color back to Mixtape's default expressive violet. Thread-safe.
void reset_seed_color();

// Updates light/dark mode or dynamic cover-art theming toggle.
void set_dark_mode(bool dark);
void set_dynamic_enabled(bool enabled);
bool is_dark_mode();
bool is_dynamic_enabled();

// Call once per frame on the UI thread to smoothly animate palette transitions.
// Returns true if colors changed this frame.
bool update();

// Extracts the most expressive dominant seed color from cover art pixels.
// Returns true if a vivid color was found; falls back to an appropriate seed otherwise.
bool extract_seed_from_rgb565(const u8 *rgb565, int width, int height, u8 *out_r, u8 *out_g, u8 *out_b);
bool extract_seed_from_rgba8(const u32 *rgba8, int width, int height, u8 *out_r, u8 *out_g, u8 *out_b);

// Color helpers (ABGR8888)
inline u32 abgr(u8 r, u8 g, u8 b, u8 a = 0xFF) {
	return ((u32)a << 24) | ((u32)b << 16) | ((u32)g << 8) | (u32)r;
}
inline u32 with_alpha(u32 color, u8 alpha) { return (color & 0x00FFFFFFu) | ((u32)alpha << 24); }
u32 blend(u32 a, u32 b, float t);

} // namespace Theme
